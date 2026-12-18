# The recording catalog: format and reader rules

rmr keeps one text line per closed recording file under its storage root,
so a reader (the WebUI's CGI, a shell) can list and search recordings by
time, stream, kind and tag without walking the folders. `rmr/rmr_catalog.c`
keeps the lines.

## Where it is

- Folder: `{root}/index/`, where `{root}` is the storage root rmr opened at
  start-up (the picked card's `raptor` folder, or the configured
  `storage_path`).
- One file per day: `{root}/index/YYYY-MM-DD.idx`. The day is the
  `YYYY-MM-DD` folder in the file's path (rmr's day folders, local time).
  A file with no such folder goes to `undated.idx`.
- Switched off by `[recording] catalog = false`.
- `index/` is created with the first line written, and the storage root is
  never created by the catalog: with no card nothing is made on the root
  filesystem.
- rmr opens nothing under `index/` through a symbolic link, `index/` itself
  included, and writes only to a regular file with one name. The card can
  be written by anyone who holds it: a link there makes the write fail, it
  never sends it somewhere else.

## One line

    start_us length_us size kind stream tag path

- Seven fields separated by single spaces, then a newline (LF).
- `start_us`: wall clock (UTC) at the start of the file's content (a
  segment or a timelapse: when the file opened; a clip: the capture time
  of its first frame, the pre-roll's), microseconds since the epoch,
  decimal.
- `length_us`: how long the content lasts: a segment from its open to its
  close, a clip as long as the file plays (pre-roll included), a
  timelapse from its open to its close in wall time. Microseconds,
  decimal.
- `size`: bytes in the file, decimal.
- `kind`: `segment` (a continuous-recording file), `clip` (a motion clip),
  or `timelapse`.
- `stream`: the track's ring name (e.g. `main`, `sub`). No spaces.
- `tag`: the track's tag, the part of the file name after the `_`, without
  it (`S` for `00-00-30_S.mp4`), or `-` when the name has none.
- `path`: the file's path relative to `{root}` (e.g.
  `2026-12-13/00-05-00.mp4`, `clips/2026-12-13/00-00-30_S.mp4`,
  `locked/2026-12-13/00-02-00.mp4`). A file outside `{root}` (clips on
  another card) is written with its absolute path (leading `/`). It is
  always the last field, and contains no spaces.

Example, two lines of one day file:

    1797120000000000 300000000 4194304 segment main - 2026-12-13/00-00-00.mp4
    1797120028000000 7000000 393216 clip sub S clips/2026-12-13/00-00-30_S.mp4

## How lines are written and kept

rmr only appends to a day file; it never rewrites one.

- One line per closed file, written after the close succeeds (every write
  reached the file and its close-time fsync held). A failed close writes no
  line.
- A line is one `write(2)` with `O_APPEND`; it is not fsynced. Each line
  costs, on the io sync thread: opening `index/` (made when missing),
  checking and opening the day file, reading its last byte (to end a torn
  tail first; usually in the page cache), the write, and two closes.
  `rmr_catalog_write` does that on its caller's thread before it returns,
  under the lock that orders the appends: rmr calls it from the io sync
  thread (and the main thread in a lock), never on the frame path.
- A retention delete writes nothing: the line stays, and rule 3 skips it
  once its file is gone.
- A lock that moves a recording into `{root}/locked/` appends its line
  again with the new path (the day key stays the same). The old line's file
  is gone, so rule 3 skips it. A file still open, or closed and not yet
  written, gets its one line at the new path.
- So a day file can hold lines for files that are gone, and, should a path
  be used again, two lines with the same path.
- A catalog that cannot be written logs once per outage and recording goes
  on. rmr's main thread never waits on the catalog's card I/O, except in
  a lock, which makes one append and can wait for one other append.
- Files on a card from before the catalog, or recorded while it was off,
  have no line; rmr adds none for them. Neither does a lock of a file whose
  line is not among the last 32 lines rmr wrote since it started.
- A file rmr did not close (a crash, a power cut: the last segment of a
  drive on a dashcam) has no line either. So a day file can lack files
  that are in the day's folders.

## Reader rules

A reader must:

1. Read only complete lines: a line with no final newline is torn (a
   power cut) and is skipped.
2. Skip any line that does not have exactly seven fields, whose
   `start_us`, `length_us` or `size` is not a non-negative integer, or whose
   `kind` is not one of the three names.
3. Check that the file exists under `{root}` (or at the absolute path)
   before listing it. A line whose file is gone is skipped: this covers
   deletes, locks, and lines left while rmr was not running. Of two lines
   with the same path, take the later one, before any filter: the later
   line can name another stream or kind. A reader that serves files must
   also refuse a path that does not end in `.mp4` or has an empty, `.` or
   `..` part (rmr writes one spelling of a path, with none of these), and
   an absolute path that is not under one of rmr's storage roots (the
   `[recording]` `storage_path`, the clips', locked and timelapse trees
   under it or on the card rmr picked for them): the card can be written by
   anyone who holds it.
4. For a time window `[from, to)` in UTC: read the day files from the day
   before `from` through the day after `to`. A file's day folder is local
   time, so the neighbouring days can hold lines inside the window.
5. For a day with no index file, or an empty one, scan the day folder for
   files (`{root}/YYYY-MM-DD/`, `{root}/clips/YYYY-MM-DD/`) and list them,
   with the start and length unknown.
6. Lines are in the order rmr closed the files, not in start order: sort
   if the order matters.

## Searching with BusyBox awk

The camera's shell has BusyBox awk. A range search over a window, with
the stream, kind and tag filters, is one command per day file:

    awk -v a=1797120000000000 -v b=1797206400000000 -v s=main -v k=segment '
      NF == 7 && $1 ~ /^[0-9]+$/ && $2 ~ /^[0-9]+$/ && $3 ~ /^[0-9]+$/ &&
      $7 ~ /\.mp4$/ && $1 >= a && $1 < b && $5 == s && $4 == k { print $7 }' \
      /mnt/mmcblk0p1/raptor/index/2026-12-13.idx

Leave `$5 == s` out to search every stream, `$4 == k` out for every kind,
and add `&& $6 == t` for a tag. Run it once per day file of the
window (rule 4). The file-existence check (rule 3) is a `test -e` on each
`$7` under `{root}`. The example applies neither rule 1 nor all of rule
3: awk reads a last line with no newline as a line (a torn last line is
still dropped by the field checks, or, torn inside its path, by the
`.mp4` check), it prints a path once per line, not only its later line,
and it does not refuse a `..` or an absolute path outside the roots. A
reader that serves files applies rules 1 and 3 in full.

## Power cut

rmr's own writes are appends:

- A line that was appended but not yet on the card can be lost, and a
  partial line can remain at the end of a day file: rule 1 skips it. rmr's
  next append ends it with a newline first, and from then on it is a
  complete line: rule 2 skips it, or, when it was cut inside its path
  (seven valid fields, the path short), rule 3 does (not `.mp4`, or no such
  file). On FAT and exFAT the tail of a day file can also read back as zero
  bytes, which rule 2 skips too.
- A day file that rmr had just created can be empty or gone after the cut
  (rule 5).
- No line is written twice. The catalog does not fsync per line (that
  would delay the closes). Whether a line survives a cut depends on the
  filesystem's own write ordering. Not measured on a card.

The recording itself is not affected.

## Limits

- The root is fixed when rmr starts: the configured `storage_path`, or
  the card rmr picks then. When the recordings go to another root later (a
  card that appears after rmr started, picked then), rmr goes on appending
  to the first root's `index/` if that folder exists, with the
  recordings' absolute paths. Those paths lie under no root rmr knew at
  start, so readers refuse them (rule 3). With no `index/` there, the
  appends fail and are logged once. Either way those recordings have no
  line a reader takes until rmr starts again on their root.
- Clip files on another card use their absolute path; the reader must
  check it at that path, under rule 3.
- Time is UTC in the line; the day key is the local day folder.
