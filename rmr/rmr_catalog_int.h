/*
 * rmr_catalog_int.h -- what rmr_catalog.c (the lines) and rmr_reindex.c
 * (the jobs) share. Not for other users.
 */

#ifndef RMR_CATALOG_INT_H
#define RMR_CATALOG_INT_H

#include "rmr_catalog.h"
#include "rmr_streams.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define CAT_PATH       512   /* a path or a day file name */
#define CAT_LINE       1024  /* a whole line, path included */
#define CAT_KEY	       16    /* "YYYY-MM-DD", "undated" */
#define CAT_RECENT     32    /* lines rmr wrote last, for a lock to find */
#define CAT_DAY_EVENTS 20000 /* event lines a day keeps */
#define CAT_ROOTS      4     /* storage roots besides the catalog's own */
#define CAT_EV_QUEUE   64    /* events waiting for the event thread */

/* The size of the event lines a day keeps: a job holds them in memory */
#define CAT_EVENT_SIZE 2097152

/* sound and motion stop at three quarters of either limit: a noisy day
 * leaves room for what was detected */
#define CAT_DAY_NOISE  15000
#define CAT_NOISE_SIZE 1572864

/* An event's line, ready to append */
typedef struct cat_ev_line {
	struct cat_ev_line *next;
	char key[CAT_KEY];
	bool noise; /* sound or motion */
	int len;
	char line[CAT_LINE]; /* newline included */
} cat_ev_line_t;

/* A parsed line; strings are copies */
typedef struct {
	long long start_us, length_us;
	unsigned long long size;
	rmr_cat_kind_t kind;
	char stream[64];
	char tag[64];
	char path[CAT_PATH];
} rmr_cat_line_t;

/* A growing list of strings */
typedef struct {
	char **v;
	int n, cap;
} strs_t;

int strs_add(strs_t *s, const char *str);
void strs_drop(strs_t *s, int i);
void strs_free(strs_t *s);
bool strs_has(const strs_t *s, const char *str);
void strs_take(strs_t *s, const char *str); /* drops every copy */

/* A file rmr has open, or closed and not yet written. A close in flight
 * carries the line's fields until the io sync thread says how it went. */
typedef struct cat_hold {
	struct cat_hold *next;
	bool closing; /* its close is queued */
	bool gone;    /* deleted meanwhile: no line */
	rmr_io_watch_t *w;
	uint32_t num; /* the close's number on w */
	rmr_cat_kind_t kind;
	int64_t start_us, length_us;
	uint64_t size;
	char stream[64];
	char tag[64];
	char path[CAT_PATH]; /* where it is now: a lock moves it */
} cat_hold_t;

/* A file a job found unplayable: not counted as unindexed at this size */
typedef struct {
	unsigned long long size;
	char *rel;
} cat_skip_t;

/* A day with recordings that have no line: a hash of each one's path, so
 * that a delete takes it off the count without reading anything */
typedef struct {
	char key[CAT_KEY];
	uint32_t *h;
	int n, cap;
} cat_day_t;

/* Which filesystem a root is on: its device number, the root folder's
 * inode, and the mount's id in /proc/self/mountinfo (0 when not found) */
typedef struct {
	dev_t dev;
	ino_t ino;
	int mnt;
} cat_fs_id_t;

/* A line rmr appended to the day a job is working on */
typedef struct {
	char *line; /* no newline */
	uint64_t seq;
} cat_note_t;

struct rmr_catalog {
	char root[256];
	char dir[280];
	/* Never held over card I/O: the holds, the counts, what a job
	 * needs to know. The recorder's main thread takes only this. */
	pthread_mutex_t lock;
	/* One append at a time, and a job's rename between two of them;
	 * taken before lock, never while it is held. */
	pthread_mutex_t append;
	bool warned; /* append: a failure is logged until the next success */
	/* append: the events rmr wrote to each day since it started */
	struct cat_ev_day {
		char key[CAT_KEY];
		int n, noise_n;		    /* all, and the sound and motion among them */
		size_t size, noise_size;    /* the same, in bytes */
		bool full_said, noise_said; /* logged */
	} *ev_days;
	int nev_days, ev_days_cap;

	/* Events on their way to the event thread. ev_lock guards memory
	 * only, and is taken with no other lock held. */
	pthread_mutex_t ev_lock;
	pthread_cond_t ev_wake;
	pthread_t ev_thr;
	bool ev_started, ev_stop, ev_full_said;
	cat_ev_line_t *ev_head, **ev_tail;
	int ev_queued;

	cat_hold_t *holds;

	/* The lines rmr wrote last, for a lock that moves one */
	char *recent[CAT_RECENT];
	int recent_at;

	/* Other storage roots (clips on another card): an absolute path in
	 * a line is believed only under one of them or the root. Set
	 * before the first job; read without the lock. */
	char roots[CAT_ROOTS][256];
	int nroots;

	/* Days with files that have no line */
	cat_day_t *days;
	int ndays, days_cap;
	/* Days whose day file names no file that exists, with no recording
	 * left in any tree: an index removes the day file */
	strs_t gone;
	strs_t check;  /* days retention deleted from: maybe gone now */
	bool checking; /* the job thread is looking at some of them */
	cat_skip_t *skips;
	int nskips, skips_cap;

	/* What rmr did to the day a job is working on, since it started
	 * to: the job's rewrite must not lose it */
	struct {
		char key[CAT_KEY]; /* "" = none */
		cat_note_t *written;
		int nwritten, written_cap;
		strs_t removed; /* relative paths deleted or moved away */
		strs_t lost;	/* relative paths that got no line */
		uint64_t seq;	/* the last note's */
	} ev;

	/* The job thread */
	pthread_t thr;
	pthread_cond_t wake, idle;
	bool thr_started;
	int stop;    /* atomic */
	int preempt; /* atomic: a scan is to give way */
	rmr_cat_job_t want, running;
	int64_t recount_us; /* monotonic: count again then (0 = no) */
	bool recounting;    /* the jobs since that count: none more */
	int done_files, total_files;
	bool scanned;
	bool scan_failed;
	cat_fs_id_t scan_id; /* the root the counts are of */
	bool has_last;
	rmr_cat_report_t last;

	/* Set before the first job */
	rmr_stream_spec_t tracks[RMR_MAX_TRACKS];
	int ntracks;
	bool (*busy)(void *ctx);
	void *busy_ctx;
	bool auto_index; /* a count that finds files with no line indexes them */
	int fresh_s;	 /* a file modified this recently may be opening: passed over */
	int64_t open_ns; /* the file clock at open: older files are not opening */
};

/* rmr_catalog.c */
bool cat_is_day(const char *s, size_t n);
int64_t cat_file_clock_ns(void); /* the wall clock file times come from */
void cat_day_key(const char *rel, char *out, size_t cap);
void cat_day_name(const char *key, char *out, size_t cap);
const char *cat_kind_name(rmr_cat_kind_t k);
bool cat_parse_line(const char *line, rmr_cat_line_t *p);
/* A whole event line ("start_us length_us event stream value [key=value ...]"),
 * its name known here or not, or false */
bool cat_is_event_line(const char *line);
/* The next complete line of f that fits out; torn, overlong and NUL-holding
 * ones are passed over and counted in *bad (may be NULL). */
bool cat_next_line(FILE *f, char *out, size_t cap, int *bad);
void cat_rel_of(const rmr_catalog_t *c, const char *path, char *out, size_t cap);
/* A path from a line worth believing: an .mp4 with no ".." part, relative
 * or under one of the roots */
bool cat_path_ok(const rmr_catalog_t *c, const char *path);

/* index/ as a directory, never through a symbolic link; made first when
 * make is set. -1 with errno. */
int cat_dir_open(const rmr_catalog_t *c, bool make);
/* name in index/ (dfd): only a regular file with one link, never through
 * a symbolic link. flags as open(2): with O_EXCL a file of that name is
 * removed first, so a new one is made. -1 with errno. */
int cat_open(int dfd, const char *name, int flags);
/* The same, read through stdio; NULL with errno */
FILE *cat_fopen_read(int dfd, const char *name);

/* Lock held */
bool cat_held_locked(const rmr_catalog_t *c, const char *rel);
void cat_skip_drop_locked(rmr_catalog_t *c, int i);
int cat_skip_find_locked(const rmr_catalog_t *c, const char *rel);
int cat_skip_add_locked(rmr_catalog_t *c, const char *rel, unsigned long long size);
/* The day's files with no line are these (relative paths) */
void cat_day_set_locked(rmr_catalog_t *c, const char *key, const strs_t *rels);
void cat_day_drop_locked(rmr_catalog_t *c, int i);
/* A file has no line: its close or the line's write failed */
void cat_mark_unindexed_locked(rmr_catalog_t *c, const char *rel);
void cat_ev_clear_locked(rmr_catalog_t *c);

#endif /* RMR_CATALOG_INT_H */
