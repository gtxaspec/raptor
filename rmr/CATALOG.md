# The recording catalog: format and reader rules

rmr keeps one text line per closed recording file under its storage root,
so a reader (the WebUI's CGI, a shell) can list and search recordings by
time, stream, kind and tag without walking the folders. `rmr/rmr_catalog.c`
keeps the lines, `rmr/rmr_reindex.c` runs the jobs that read them back from
the files, `rmr/rmr_probe.c` reads a file.

## Where it is

- Folder: `{root}/index/`, where `{root}` is the storage root rmr opened at
  start-up (the picked card's `raptor` folder, or the configured
  `storage_path`).
- One file per day: `{root}/index/YYYY-MM-DD.idx`. The day is the
  `YYYY-MM-DD` folder in the file's path (rmr's day folders, local time).
  A file with no such folder goes to `undated.idx`.
- So `index/` holds a day file for each day rmr wrote a line to, and keeps
  it after retention deletes the day's recordings, until an index or a
  rebuild removes it, or leaves its events alone in it (see "Jobs"): rmr
  notes such a day when retention
  deletes its last recording, or when its count at start-up finds one, and
  its automatic index removes the day file.
- Switched off by `[recording] catalog = false`.
- `index/` is created with the first line written, and the storage root is
  never created by the catalog: with no card nothing is made on the root
  filesystem.
- `index/skipped.lst`: the files a job found unplayable, one `size path` per
  line (see "Files a job skips").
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

## An event line

Something that happened on a stream with no file of its own, a mark for a
timeline, is a line of five fields or more in the same day files:

    start_us length_us event stream value [key=value ...]

- `start_us`, `length_us`: as in a file's line. `length_us` is how long
  the event lasted.
- `event`: a lower-case letter, then lower-case letters, digits, `_` or
  `-`, 15 bytes at most. rmr writes those in the table below.
- `stream`: the track's ring name, under 64 bytes.
- `value`: an integer of 32 bits, in the event's range.
- `key=value`: what else an event says. A key has the form of an event's
  name, at any length. A value is not empty.
- No field holds a space or a control character, and the line is under
  1024 bytes, its newline included.
- The day file is the local day of `start_us`, the day rmr's day folders
  use, at the zone offset its writer takes as rmr names its files.
- An event line is appended as a file's line is (see "How lines are
  written and kept"), on a thread of rmr's own, never on the frame path.
- Only rmr writes to a day file. Another program sends rmr the event (see
  "The event command"): a line it appended itself while a job works on that
  day would be lost.

| Event | `value` | Keys |
|---|---|---|
| `sound`: the audio held above the threshold | peak level, whole dBFS, `-120` to `0` | none |
| `motion`: part of the picture moved | peak strength, percent of the detector's zones, `0` to `100` | `step`, `s` |
| `detect`: an object, or a class of them, was in view | best score, percent, `0` to `100` | `class`, `id`, `zone`, `n`, `end` |
| `alert`: the same, for one the user asked to be told of | as `detect` | as `detect` |

- `s`: the strength over time, numbers separated by commas, one for every
  `step` milliseconds from the start: the highest seen in each. rmd looks
  every `poll_interval_ms`, so a peak between two looks can be missed, in
  `value` too.
- `class`: the object's class, as `person`.
- `id`: the object's number, where the detector gives each object one: the
  line is about what had that number. Left out where it does not: the line
  is then about all objects of the class. The number is the detector's best
  guess: an object that was lost can come back with another, and two that
  cross can swap theirs, so a count of numbers is not a count of objects.
  Numbers begin again at 1 when the detector's daemon starts, so a reader
  does not take lines far apart for one object by it either. An object that
  left and came back can have several lines with one number.
- `zone`: the zones it was in, separated by commas. Left out when in none.
- `n`: the most of them at once. Left out when 1.
- `end`: `still` when the event ended because the object came to rest, a
  parked car: it was still there. Left out otherwise.
- In a class or a zone, a space, `%`, `,`, `;` and a control character are
  written `%XX`.
- A long event is written in pieces, so that it shows while it lasts and a
  power cut loses only what was not on the card yet: the next piece starts
  where the one before ended, on the same stream and with the same class,
  and the same `id` if it has one (an object's class can still change).
  Each start is turned into UTC on its own, so two pieces can be a little
  apart or overlap: a reader that wants the whole joins those less than a
  second apart. A step of the clock between them can part them.
- rmd cuts `motion` every 60 seconds, and takes motion again within 10
  seconds as the same event, with `0` in `s` for the still part. A step
  rmd did not look in is `0` too, with a `poll_interval_ms` over `step`.
  A look that rvd did not answer ends the event: what follows is a new one.
- rmd cuts `detect` and `alert` every 5 minutes, one event for each object
  with a number, or for each class where objects have none. One seen again
  within 10 seconds never left. An event ends when it was last seen, or at
  a look the detector did not answer.
- An object without a number yet, from a detector that gives them, is not
  noted. The class of one with a number is the one the detector gave it
  last, and its event begins with the look that has the number.
- An object the detector says is still for 60 seconds without a break is at
  rest: its event ends there, with `end=still`, and nothing is written for it
  until it moves. Then a new event begins, with the same `id`: at the look
  that no longer has it still, which can be a moment after it set off. One at
  rest that leaves unseen has no other line. rmd forgets who rests when the
  detector does not answer, or when it was not seen for 40 seconds: if it is
  there again, it has an event again. Only an object with a number can rest.
- A piece is an `alert` if its class is one to alert to, or if it, or an
  object of the class, was in a zone to alert to at any moment of the
  piece: with the classes and zones as they were then. A piece is written
  as one of the two, never as both; pieces that a reader joins are an alert
  if one of them is.
- rmd sees the newest result at each poll. A class, an object, a zone or a
  better score between two polls can be missed, and an object that is in some
  of the results only can have two events for one presence. A
  `poll_interval_ms` below the detector's interval avoids that.
- rmd follows 32 objects and classes at once. One at rest makes room for a new
  one; with none at rest, the new one is not noted.
- An object is in a zone when the middle of its box's lower edge is. `zone`
  has the one entered first, first.
- With a detector that finds objects there are no `motion` lines.

The third field tells an event from a file: a file's line has its size
there, a number. The count of fields does not, as an event with two extras
has seven. A reader of file lines (rule 2, and the `$3` of the awk search)
passes over an event by it. Example, between two file lines:

    1797120000000000 60000000 4194304 segment main - 2026-12-13/00-00-00.mp4
    1797120020000000 3000000 sound main -18
    1797120060000000 60000000 4194304 segment main - 2026-12-13/00-01-00.mp4

Events have no retention of their own, and rmr leaves them where they are
when it deletes or locks a recording. A job that writes a day file (see
"Jobs") keeps them while one of these holds, and otherwise drops them:

- it keeps a file line in that day;
- the day has a file with no line yet: one rmr has open or not yet written,
  one the job passed over as just modified, one it could not read (an I/O
  error; not a file with no playable recording in it), or one whose close
  failed, or that was locked, while the job ran;
- the day is not over, by the local clock: its first recording may be still
  to come. A clock not set yet, or set back, makes a later day one of these;
- the day before has a file named as a recording, in any of the trees, or
  cannot be listed. A recording goes to the day its file was opened and an
  event to the day of its start, so what the last recording of a day shows
  after midnight is in the next day's file, and that day may never get a
  recording of its own. The retention of `locked/` has a limit of its own
  (`lock_max_pct`), so a locked file can keep the next day's events much
  longer, as it does its own day's.

The other way round is not covered: a clip opened just after midnight shows
a few seconds from before it (the pre-roll), and does not keep the events
of a day that has nothing else.

A day with no recording of its own or near it loses its events at the next
rebuild, or at the next index that rewrites the day (an index rewrites a
day with a file that has no line and was not found unplayable before, and a
day file that names a file when none is left, and removes one that has
nothing left to hold). With an unplayable file alone in its day they go
when a job reads that file once the day is over. An index does not read it
again when it was found unplayable before: then they stay until a rebuild,
or until the file is deleted.

A day keeps at most 20000 events, and 2 MB of them. rmr counts what it
writes to each day file since it started, whichever days the others went
to, and writes no more than that to one (it logs that once): it does not
count what the file already held, so after a restart a day can pass
either limit. Of `sound` and `motion` it writes no more than 15000, and
1.5 MB, so that a noisy day leaves room for what was detected. A job
that finds more than either limit, duplicates aside, keeps the first and
drops the rest, counted in `removed`; an event there twice counts at its
later line. Events never make a day fail: its files are indexed whatever
its events.

A reader of events:

1. Reads only complete lines (rule 1).
2. Takes a line of five fields or more whose `start_us` and `length_us`
   are non-negative integers, whose `event` is a name it knows, and whose
   `value` is an integer in that event's range. It skips any other, and
   one with an extra that is not `key=value`. It passes over an extra
   whose key it does not know.
3. Reads the day files of a window as rule 4 says.

With BusyBox awk, the sound events of a day:

    awk 'NF >= 5 && $3 == "sound" && $1 ~ /^[0-9]+$/ && $2 ~ /^[0-9]+$/ &&
      $5 ~ /^-?[0-9]+$/ && $5 >= -120 && $5 <= 0 { print $1, $2, $4, $5 }' \
      /mnt/mmcblk0p1/raptor/index/2026-12-13.idx

awk reads a last line with no newline as a line, so this does not apply
rule 1, and a line torn inside `value` (`-1` of `-18`) passes its checks.
A script that must not take one checks the last byte first:
`[ -z "$(tail -c 1 FILE)" ]` is true when the last line is whole. It does
not check the extras either.

### The event command

rmr's control socket (`/var/run/rss/rmr.sock`) takes an event from another
daemon; rmd sends motion and objects this way:

    {"cmd":"event","event":"motion","stream":"sub","start_us":5120000000,
     "length_us":4000000,"value":31,"step":2000,"s":[31,13]}
    {"cmd":"event","event":"alert","stream":"sub","start_us":5120000000,
     "length_us":9500000,"value":91,"class":"person",
     "zone":["gate 1","drive"],"n":2}

- `start_us` is on the monotonic clock (`CLOCK_MONOTONIC`, microseconds),
  not UTC: rmr turns it into UTC when the command arrives. An event that
  ends more than a second in the future is refused.
- `class` is required for `detect` and `alert`; `id` is a whole number from
  1 to 4294967295; `zone` holds 16 names at most; `end` is `still` or left
  out. `step` and `s` come together, 60 values at most, none of a step that
  begins after the end.
- The names go in as they are: rmr writes the `%XX`.
- `ok` means the event is queued: it is on the card a moment later, unless
  the day is full or the card cannot be written, which rmr logs. An `error`
  says why not: a bad event, the catalog or recording off, or a card
  so far behind that 64 events wait.
- An event is sent when it is over, once; rmd knows that 10 seconds after
  the last motion, or the last time the object or class was seen, and at once
  for a cut and for an object that came to rest. One sent while
  recording is off or rmr is down has no line.

## How lines are written and kept

rmr only appends to a day file. The index and rebuild jobs are the only
writers that rewrite one.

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
  be used again, two lines with the same path. The next rebuild, or the
  next index that rewrites the day (one with a file that has no line),
  compacts it, and an index removes a day file that names no file left,
  or leaves its events alone in it (see "Jobs").
- A catalog that cannot be written logs once per outage and recording goes
  on. rmr's main thread never waits on the catalog's card I/O, except in
  a lock, which makes one append and can wait for one other append or a
  job's rename, and in the catalog commands, which run on rmr's main loop
  and `stat` the root (`catalog-status` also resolves it and reads
  `/proc/self/mountinfo`): cheap on a card that answers.
- Files on a card from before the catalog, or recorded while it was off,
  have no line until an index job adds one (see "Jobs"); rmr starts one
  itself when its count at start-up finds such files. Neither does a lock
  of a file whose line is not among the last 32 lines rmr wrote since it
  started: the file is counted as unindexed instead.
- A file rmr did not close (a crash, a power cut: the last segment of a
  drive on a dashcam) has no line either, until that index. So a day file
  can lack files that are in the day's folders; `catalog-status` lists
  those days (reader rule 5).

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
   with the start and length unknown, or offer the index job. Do the same
   for a day that `catalog-status` lists in `unindexed_day_keys`: its day
   file lacks files that are in its folders (files rmr did not close, or
   from before the catalog), so list the files that have no line besides
   the lines. The list names the latest days, at most 32; when
   `unindexed_day_keys_cut` is true there are more, and a reader that
   needs an older day compares its folders with its day file.
6. Lines are in start order after a job. Lines rmr appends afterwards go at
   the end: sort if the order matters.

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

## Commands

Through the control socket, as `raptorctl rmr <command>`. rmr must be
running (recording or timelapse enabled). The commands run on rmr's main
loop; each `stat`s the root.

| Command | What it does | Reply |
|---|---|---|
| `catalog-status` | State, from memory, a `stat` of the root and `/proc/self/mountinfo`: no walk. | the object below |
| `catalog-index` | Starts the index job. | `{"status":"ok"}` or `{"status":"error","reason":...}` |
| `catalog-rebuild` | Starts the rebuild job. | the same |

Error reasons: `catalog is off` (`[recording] catalog = false`),
`a job is running`, `no storage` (the root is not there),
`cannot start the job` (no thread). Index and rebuild reply when the job is
queued, not when it is done: poll `catalog-status`.

    {"catalog":true,"scanned":true,"scan_failed":false,"unindexed_days":2,
     "unindexed_files":57,"unindexed_day_keys":["2026-12-12","2026-12-13"],
     "unindexed_day_keys_cut":false,"job":"idle","done_files":0,
     "total_files":0,"last_result":null}

| Field | Meaning |
|---|---|
| `catalog` | The catalog is on and the storage root is there. |
| `scanned` | The two counts are known. False for a moment after start-up or a card change, while rmr counts in the background (listing every day folder and reading every day file), and after a count that failed. While it is false, the counts and the day list below hold only what is known so far (the days counted, and closes that failed), not the card. |
| `scan_failed` | The last count, or the last job, could not read every day (a folder or a day file that cannot be read) or write one: the counts are not known. rmr does not count again by itself until a status after the card changes; `catalog-index` or `catalog-rebuild` tries again. |
| `unindexed_days` | Days with at least one recording that has no line. |
| `unindexed_files` | Those recordings. Skipped files and files being recorded are not counted. |
| `unindexed_day_keys` | Those days, the latest 32, oldest first: their day files lack recordings that are in their folders (reader rule 5). Partial while `scanned` is false. |
| `unindexed_day_keys_cut` | There are more such days than listed. |
| `job` | `idle`, `index` or `rebuild`. The background count is not a job here; the index it starts is. |
| `done_files`, `total_files` | Progress of the running job; both 0 when idle, and `total_files` 0 while the job is still counting. |
| `last_result` | `null`, or what the last job since rmr started did. |

`last_result` holds `job` (`index`, `rebuild`), `result` (`ok`; `failed`: a
folder could not be read or a day file not written, those days are as they
were; `stopped`: rmr stopped), `days` (day files written or removed),
`added` (lines for files that had none), `fixed` (lines replaced by what the
file says), `removed` (lines dropped: no file, torn, malformed, duplicate,
or an event past the day's limits), `skipped` (unplayable files, no line)
and `errors` (files or folders that could not be read or written). A day
file can be rewritten with all of `added`, `fixed` and `removed` at 0:
its lines were only put in start order, which a rebuild does as it
writes a day.

## Jobs

One at a time, on one thread at nice 19, day by day; between two files the
job waits (up to 2 s) while the recorder's writer has more than 64 KB
queued. Those two keep a job behind the recording. The thread also asks for
the idle I/O class, which only the CFQ and BFQ schedulers honour (and
mq-deadline from Linux 5.14); Thingino's kernels use none of them (noop,
none, or mq-deadline on 5.10), so there it changes nothing. A file rmr does
not hold, modified in the last 5 s (not ahead of the clock: that is a clock
that moved) and since rmr started, is passed over, as one rmr may be
opening: it is neither counted, probed nor skipped, and a count runs again
6 s after the job that passed it over (once; a job asked for later gets its
own), timed on the monotonic clock. A file last written before rmr started
is not one it is opening: the start-up count takes it, or, when it was last
written in the 2 s before rmr started, the recount a few seconds later, so
the segment a crash left open gets its line however soon rmr is restarted.
rmr's start is read on the clock file times come from and taken down to
even seconds, as FAT keeps them; a job that finds the clock before it
(stepped back, as NTP does at boot) takes the clock as the start from then
on. A day's new file is put together in memory, written and flushed to
`index/YYYY-MM-DD.idx.new`, then renamed over the day file, and the folder
is flushed. The lines rmr appends to that day while the job works on it are
carried over: those appended before the job puts the day together are in
the new file, and those appended after it are appended to the new file
right after the rename. The rename and that append take the lock that
orders rmr's appends, so each line lands in one file or the other, once.
The job takes rmr's other lock only to copy what rmr noted, never over card
I/O. The job's reads and writes do share the card with the recording.

- **Index** works on the days that have a file with no line. rmr starts it
  itself when a count (at start-up, or after a card change at the next
  `catalog-status`) reads every day and finds such files: a file rmr did
  not close (a crash, a power cut) gets its line at the next start,
  unasked. After an upgrade, the first start indexes the whole card in the
  background: on a T31, about 0.15 s per one-minute file, so a week of one
  track of one-minute files (10,080 files) took about 25 minutes; a week of
  one track of 5-minute segments (the default) would take about 17 minutes
  (those files took about 0.5 s each), and two tracks of one-minute files
  about 50. It keeps one line for each file that exists, as it is, and adds
  the missing ones. A day with nothing missing has its day file read and
  its files not probed, and is not rewritten. A day file whose recordings
  are all gone (no file of the day in any tree, and no line naming a file
  that exists) is removed, or keeps its events alone for as long as "An
  event line" says. rmr notes such a day when retention deletes its
  last recording (the job thread then looks in the day's folders, up to
  their first recording) and when its count finds one, and the index it
  starts itself removes the day file, so a camera that runs for months
  without a restart keeps none. A day of events alone goes at the next
  index after nothing holds it, such as the one that removes the day
  before's.
- **Rebuild** checks every day with a folder or a day file, and rewrites
  only a day file that differs from what it puts together. A line is kept
  as rmr wrote it when it agrees with the file: same size, kind and tag;
  a start within 10 s either side of the file's first capture time (a
  timelapse: from a day before it to 10 s after, since it opens up to an
  interval before its first sample); without a capture time, a start that
  is within 5 s of the name's local time plus a whole number of quarter
  hours (any zone offset, up to 27 h); and a length within 15 s of the
  video in the complete fragments (a timelapse: wall time, at least the
  span between its first and last capture times less 10 s, at most 7
  days). Otherwise the line is derived again. A day whose files are all
  gone loses its day file, or keeps its events, as in an index.
- Both drop the lines of files that are gone, and keep one line for a path
  that has two.
- A day that cannot be listed, read or written is left as it is: it counts
  in `errors`, the job goes on to the next day, and its result is
  `failed`. A day file that is a link, or not a regular file, is read as
  no day file, and the job's new file takes its place. A folder there, or
  at the day's `.new`, is removed when it is empty; one with files in it
  leaves the day as it is.
- Both are safe to stop or cut at any point and to run again: each day file
  is the old one or the new one. A leftover `.new` is removed by the next
  job.
- Files rmr has open, or has closed and not yet written the line of, are
  left alone.
- Lines for files outside the root (absolute paths) stay while the file
  exists and lies under one of rmr's storage roots (rule 3). Those files
  are not listed, so none is added for them.
- `undated.idx` is not touched.
- A day file a job writes keeps each event line once, as it is, in start
  order with the file lines. That includes an event whose name or extras
  this rmr does not know, written by a later one: no recording holds an
  event, so one dropped here could not be made again. A malformed event
  line is dropped, and so are the day's events as "An event line" says.

A job opens the root's folder when it starts and does all its reads and
writes under that folder, so a card put in the slot while it runs is never
written by it; a job that finds another card at the root stops with
`failed`. The status takes another card for a card change when the root's
device number, the root folder's inode or its mount's id
(`/proc/self/mountinfo`) differs from the last count's. A card whose mount
gets the same id, in the same slot, with a root folder of the same inode,
is taken for the same card: its counts are corrected by the next job.
rmr does not watch the slot: a card change, or a card put in after rmr
started, is noticed at the next `catalog-status`, which starts the count
(and the index after it); until a status is asked, neither runs.

A job looks at `{root}/`, `{root}/clips/`, `{root}/locked/` and
`{root}/timelapse/`, in their `YYYY-MM-DD/[HH/]` folders, for files named as
rmr names them: `HH-MM-SS[_tag][.1-9].mp4`. Other files are ignored.

### What a derived line holds

| Field | From | Not exact when |
|---|---|---|
| `size` | the file | |
| `kind` | the tree: `clips/` clip, `timelapse/` timelapse, the root and `locked/` segment | |
| `tag` | the name | |
| `stream` | the old line for that path; else the configured track with that tag (no tag: the first track); else `unknown` | the stream settings changed since the recording: the file does not say which ring it came from |
| `start_us` | the capture time in the first video frame's timecode SEI (`sei_timecode`, on by default); else the old line's start when it agrees with the name; else the name and day folder as local time in the zone set now; else the file's mtime less its length | no SEI and the zone changed since (off by the difference); a second track that attached late shares the first one's name time |
| `length_us` | segment, clip: the video in the complete fragments. timelapse: last capture time less first; without SEI, the file's mtime less the start, or 0 | |

A clip line, rmr's or a derived one, starts at the clip's first frame,
the pre-roll's, and lasts as long as the file plays.

A derived segment or timelapse line starts at the capture time of its
first frame, which can be a little after the open rmr's line gives; the
tolerances above keep rmr's line.

### Files a job skips

A file with no playable recording in it gets no line: empty, not MP4, no
`moov`, or not one complete video fragment (cut off before the first one
ended). rmr logs each (the first 20 of a job), counts them in `skipped`, and
lists them in `index/skipped.lst` so that they are not counted as unindexed
again while their size stays the same. Skipped files are not deleted.

A file cut off later (a power cut) gets a line: its size is the file's, its
length that of the complete fragments.

A file that cannot be read (an I/O error) keeps the line it has; with none
it stays counted as unindexed, and `errors` counts it.

## Power cut

rmr's own writes are appends:

- A line that was appended but not yet on the card can be lost, and a
  partial line can remain at the end of a day file: rule 1 skips it. rmr's
  next append ends it with a newline first, and from then on it is a
  complete line: rule 2 skips it, or, when it was cut inside its path
  (seven valid fields, the path short), rule 3 does (not `.mp4`, or no such
  file). On FAT and exFAT the tail of a day file can also read back as zero
  bytes, which rule 2 skips too.
- An event line names no file to check. One that was cut in its `value` or
  its extras and then ended this way can read as a whole one, with a short
  number, a short last value, or fewer extras, and a job keeps it.
- A day file that rmr had just created can be empty or gone after the cut
  (rule 5).
- No line is written twice. The catalog does not fsync per line (that
  would delay the closes). Whether a line survives a cut depends on the
  filesystem's own write ordering. Not measured on a card.

A job's rewrite is flushed before its rename, and the folder after it. On
FAT and exFAT a rename is not guaranteed across a power cut: the day file
can be the old one, the new one, or gone, and lines rmr appended in the
moment around the rename can be lost. A day file lost this way shows its
files as unindexed again (rule 5). The recording itself is not affected,
and an index or rebuild puts such a day right.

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
