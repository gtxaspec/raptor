/*
 * rmr_catalog.h -- text index of the recordings under one storage root
 *
 * One line per closed file, one file per day: {root}/index/YYYY-MM-DD.idx.
 * The format, the day keys, the reader's rules and the jobs that index
 * or rebuild from the files are in CATALOG.md.
 * Best effort: a catalog that cannot open or write is logged and skipped;
 * recording goes on without it.
 */

#ifndef RMR_CATALOG_H
#define RMR_CATALOG_H

#include "rmr_io.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct rmr_catalog rmr_catalog_t;

typedef enum {
	RMR_CAT_SEGMENT,
	RMR_CAT_CLIP,
	RMR_CAT_TIMELAPSE,
} rmr_cat_kind_t;

/* One file. path is absolute when written; a found row's path is relative
 * to the root, or absolute for a file outside it. */
typedef struct {
	rmr_cat_kind_t kind;
	const char *stream; /* the track's ring name; no spaces */
	const char *tag;    /* file suffix; "" on the first track; no spaces */
	const char *path;
	int64_t start_us;  /* wall clock (UTC): its open (a clip: its first frame) */
	int64_t length_us; /* open to close (a clip: how long it plays) */
	uint64_t size;	   /* bytes in the file */
} rmr_cat_row_t;

/* Something that happened on a stream, with no file of its own: a mark
 * for a timeline. */
typedef enum {
	RMR_CAT_EV_SOUND,  /* the audio held above the threshold; value is its peak, dBFS */
	RMR_CAT_EV_MOTION, /* value is the peak strength, percent */
	RMR_CAT_EV_DETECT, /* an object of a class; value is the best score, percent */
	RMR_CAT_EV_ALERT,  /* the same, one the user asked to be told of */
} rmr_cat_ev_kind_t;

/* The kind of an event's name, or -1 */
int rmr_cat_event_kind(const char *name);

typedef struct {
	rmr_cat_ev_kind_t kind;
	const char *stream; /* the track's ring name; no spaces */
	int64_t start_us;   /* wall clock (UTC) */
	int64_t length_us;
	int value;	    /* sound: -120..0 dBFS; the others 0..100 */
	int utc_off_s;	    /* the zone's offset at start_us, seconds east of UTC */
	const char *extras; /* "key=value ...", or NULL or "" for none */
} rmr_cat_event_t;

/* Search: a row matches when its start is in [from_us, to_us) and the
 * optional fields match. NULL stream or tag, or kind < 0, matches any. */
typedef struct {
	const char *stream;
	const char *tag;
	int kind;
	int64_t from_us;
	int64_t to_us;
} rmr_cat_query_t;

typedef void (*rmr_catalog_visit_fn)(void *ctx, const rmr_cat_row_t *row);

/* The catalog of root. Nothing is created until a line is written, and
 * never root itself: that is storage's to create, on the card. NULL on
 * no root or no memory. */
rmr_catalog_t *rmr_catalog_open(const char *root);
void rmr_catalog_close(rmr_catalog_t *c);

/* Another storage root whose files can have lines (clips on another
 * card): an absolute path in a line is believed only under the root or
 * one of these. Call before the first job or find. */
void rmr_catalog_add_root(rmr_catalog_t *c, const char *root);

/* Append the file's line to its day's index, on the card, before it
 * returns, under the lock that orders the appends: never call it on the
 * frame path. 0, or -1 (logged once per outage; the next success re-arms
 * the log). */
int rmr_catalog_write(rmr_catalog_t *c, const rmr_cat_row_t *row);

/* Append an event's line to the day file of its start, the local day at
 * utc_off_s, as rmr's day folders. Its lines go with the day's last
 * recording. The caller takes the offset as rmr names its files, with
 * rmr_tz_offset() on the thread that calls it there (rmr's main loop);
 * that goes through time_t, so where it is 32 bits an event after 2038
 * near midnight can go to the day before or after. Like
 * rmr_catalog_write it appends to the card before it returns, under the
 * lock that orders the appends, on the caller's thread: call it from a
 * thread of its own, never on the frame path.
 * 0, or -1: a bad event (a stream of 64 bytes or more, or a line past
 * 1023 among them), what a day keeps of events already written to it
 * since rmr started (logged once), or a failed write (logged as a line
 * write is). An offset beyond a day is refused, and a start the offset
 * would carry past INT64_MAX. */
int rmr_catalog_write_event(rmr_catalog_t *c, const rmr_cat_event_t *ev);

/* The same, on the catalog's own event thread: returns at once, so the
 * main loop can call it. Memory only; the thread starts with the first
 * event. Events queued are written before rmr_catalog_close returns.
 * 0, -EINVAL for a bad event, -ENOBUFS when the card is so far behind
 * that the queue is full (logged once until it has room), or -errno when
 * no thread starts. */
int rmr_catalog_queue_event(rmr_catalog_t *c, const rmr_cat_event_t *ev);

/* Rows matching q, in day order (file order within a day). Lines that
 * are torn or malformed are skipped, and so are lines whose path is not
 * a recording's under a root and lines whose file no longer exists; of
 * lines with the same path, the last. Returns the count, or -1 on a bad
 * argument. */
int rmr_catalog_find(rmr_catalog_t *c, const rmr_cat_query_t *q, rmr_catalog_visit_fn fn,
		     void *ctx);

/* A file was opened for recording: the jobs leave it alone until its
 * close (rmr_catalog_close_file) has written its line. */
void rmr_catalog_hold(rmr_catalog_t *c, const char *path);

/* A file was deleted. Nothing is written: its line stays, and readers
 * pass over a line whose file is gone (CATALOG.md). Memory only, so a
 * delete never waits for the card. */
void rmr_catalog_forget(rmr_catalog_t *c, const char *path);

/* A file moved (a lock): its line is appended again with the new path.
 * One append; the old line's file is gone. A line rmr did not write
 * since it started is not known: the file is counted as unindexed. */
void rmr_catalog_moved(rmr_catalog_t *c, const char *from, const char *to);

/* The closes of the files that report to w (rmr_io_watch) can write
 * their lines: call once, before the first. */
void rmr_catalog_watch(rmr_catalog_t *c, rmr_io_watch_t *w);

/* Queue the file's close on io and, when the close succeeds, write its
 * line (row copied now, written from the io sync thread; row->path is
 * the file's path at this call, a later move is followed). fd reports
 * to w, which rmr_catalog_watch gave to c. A failed close writes no
 * line. c may be NULL: then only the close. */
void rmr_catalog_close_file(rmr_io_t *io, int fd, rmr_io_watch_t *w, rmr_catalog_t *c,
			    const rmr_cat_row_t *row);

/* ── Jobs: the catalog from the files on the card ── */

typedef enum {
	RMR_CAT_JOB_IDLE,
	RMR_CAT_JOB_SCAN,    /* count the files with no line; writes nothing */
	RMR_CAT_JOB_INDEX,   /* add lines for those */
	RMR_CAT_JOB_REBUILD, /* rewrite every day file from the files */
} rmr_cat_job_t;

typedef enum {
	RMR_CAT_OK,
	RMR_CAT_FAILED,	 /* a folder could not be read or a day file not written */
	RMR_CAT_STOPPED, /* rmr was stopping */
} rmr_cat_result_t;

/* What the last index or rebuild did */
typedef struct {
	rmr_cat_job_t job;
	rmr_cat_result_t result;
	int days;    /* day files written or removed */
	int added;   /* lines for files that had none */
	int fixed;   /* lines replaced by what the file says */
	int removed; /* lines dropped: no file, torn, malformed, duplicate, an
		      * event past the day's limits */
	int skipped; /* files left without a line: not playable */
	int errors;  /* files or folders that could not be read or written */
} rmr_cat_report_t;

#define RMR_CAT_DAYS_LISTED 32

typedef struct {
	bool available;	  /* the storage root is there */
	bool scanned;	  /* the unindexed counts are known */
	bool scan_failed; /* the last count could not read every day */
	int unindexed_days, unindexed_files;
	/* Those days, the latest RMR_CAT_DAYS_LISTED, oldest first; cut when
	 * there are more */
	char unindexed_keys[RMR_CAT_DAYS_LISTED][16];
	int nkeys;
	bool keys_cut;
	rmr_cat_job_t job; /* index or rebuild, queued or running; else idle */
	int done_files, total_files;
	bool has_last;
	rmr_cat_report_t last;
} rmr_cat_status_t;

/* The recorded tracks, to name the stream of a file from its tag; call
 * before the first job. ring and tag strings are copied. */
void rmr_catalog_add_track(rmr_catalog_t *c, const char *ring, const char *tag);

/* Asked between files: true while the recorder's writer is behind, and
 * the job waits (up to 2 s a file). Runs on the job thread. */
void rmr_catalog_set_busy(rmr_catalog_t *c, bool (*busy)(void *ctx), void *ctx);

/* A count (at start-up, or at the first status after a card change)
 * that finds files with no line, or day files that name no file left,
 * starts the index job itself: a file rmr did not close (a crash, a
 * power cut) gets its line without being asked. Off until set. */
void rmr_catalog_set_auto_index(rmr_catalog_t *c, bool on);

/* Start a job on the background thread. A scan gives way to an index or
 * a rebuild. 0, -EBUSY while one of those is queued or running, -ENOENT
 * with no storage root, or -errno when no thread starts. */
int rmr_catalog_job_start(rmr_catalog_t *c, rmr_cat_job_t job);

/* Wait until no job is queued or running */
void rmr_catalog_job_wait(rmr_catalog_t *c);

/* Stop the running job (between two files) and end its thread */
void rmr_catalog_job_stop(rmr_catalog_t *c);

/* From memory, a stat of the root and /proc/self/mountinfo: no walk.
 * Starts the scan when the counts are not known and the root is there. */
void rmr_catalog_status(rmr_catalog_t *c, rmr_cat_status_t *out);

#endif /* RMR_CATALOG_H */
