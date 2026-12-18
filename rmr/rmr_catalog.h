/*
 * rmr_catalog.h -- text index of the recordings under one storage root
 *
 * One line per closed file, one file per day: {root}/index/YYYY-MM-DD.idx.
 * The format, the day keys and the reader's rules are in CATALOG.md.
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
 * one of these. Call before the first find. */
void rmr_catalog_add_root(rmr_catalog_t *c, const char *root);

/* Append the file's line to its day's index, on the card, before it
 * returns, under the lock that orders the appends: never call it on the
 * frame path. 0, or -1 (logged once per outage; the next success re-arms
 * the log). */
int rmr_catalog_write(rmr_catalog_t *c, const rmr_cat_row_t *row);

/* Rows matching q, in day order (file order within a day). Lines that
 * are torn or malformed are skipped, and so are lines whose path is not
 * a recording's under a root and lines whose file no longer exists; of
 * lines with the same path, the last. Returns the count, or -1 on a bad
 * argument. */
int rmr_catalog_find(rmr_catalog_t *c, const rmr_cat_query_t *q, rmr_catalog_visit_fn fn,
		     void *ctx);

/* A file was deleted. Nothing is written: its line stays, and readers
 * pass over a line whose file is gone (CATALOG.md). Memory only, so a
 * delete never waits for the card. */
void rmr_catalog_forget(rmr_catalog_t *c, const char *path);

/* A file moved (a lock): its line is appended again with the new path.
 * One append; the old line's file is gone. A line rmr did not write
 * since it started is not known, and none is appended. */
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

#endif /* RMR_CATALOG_H */
