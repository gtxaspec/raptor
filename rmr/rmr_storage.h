/*
 * rmr_storage.h -- Recording file rotation and storage management
 */

#ifndef RMR_STORAGE_H
#define RMR_STORAGE_H

#include <stdint.h>
#include <stdbool.h>

typedef struct rmr_storage rmr_storage_t;

typedef struct {
	const char *base_path; /* e.g. /mnt/mmcblk0p1/raptor; NULL or "" = the
				* largest card partition (rmr_storage_pick_root) */
	const char *subdir;    /* under a picked root, e.g. "/clips" */
	int segment_minutes;   /* segment duration (default 5) */
	int segment_seconds;   /* nonzero overrides minutes (debug/test) */
	int max_storage_mb;    /* 0 = unlimited */
	int max_storage_pct;   /* cap as a share of the medium, 0 = off; with
				* max_storage_mb as well, the smaller cap holds */
	int min_free_mb;       /* keep this much free on the medium, 0 = off */
	int min_free_pct;      /* keep this share of the medium free, 0 = off;
				* with min_free_mb as well, the larger holds */
	bool floor_default;    /* min_free_pct is rmr_storage_floor_pct()'s
				* default, not a key: a full card whose
				* recordings are gone stops recording */
	bool hour_dirs;	       /* YYYY-MM-DD/HH/ instead of YYYY-MM-DD/ */
	int cleanup_delay_ms;  /* background cleanup waits this long after a
				* request and paces its deletes; 0 = at once */
	int repick_ms;	       /* picked root: how often to look for a larger
				* card partition; 0 = 10 s */
} rmr_storage_config_t;

#define RMR_STORAGE_DEFAULT_ROOT "/mnt/mmcblk0p1/raptor"

/* A picked root is never a card partition smaller than this: the small
 * FAT boot/update partition beside a recording one is not for video. */
#define RMR_AUTO_ROOT_MIN_MB 512

/* "<mount>/raptor" on the largest mounted card partition (/dev/mmcblk*
 * under /mnt) of at least RMR_AUTO_ROOT_MIN_MB. Returns 0, or -1 with
 * RMR_STORAGE_DEFAULT_ROOT when there is none. */
int rmr_storage_pick_root(char *out, int out_size);

/* Tests: where rmr_storage_pick_root reads mounts, which mount points
 * count, how it sizes them and what it falls back to. NULL restores each
 * default (/proc/mounts, "/mnt/", statvfs, RMR_STORAGE_DEFAULT_ROOT). */
struct statvfs;
typedef int (*rmr_statvfs_fn)(const char *path, struct statvfs *buf);
void rmr_storage_set_pick_source(const char *mounts, const char *mnt_prefix, rmr_statvfs_fn fs,
				 const char *fallback_root);

/* True when a quota or a free-space floor makes room for new files */
bool rmr_storage_loops(const rmr_storage_t *st);

/* The directory files go to now */
const char *rmr_storage_path(const rmr_storage_t *st);

/* Create/destroy storage manager */
rmr_storage_t *rmr_storage_create(const rmr_storage_config_t *cfg);
void rmr_storage_destroy(rmr_storage_t *st);

/* Open a new segment file. Creates date directory if needed.
 * Returns fd on success, -1 on error. Writes path to path_out. */
int rmr_storage_open_segment(rmr_storage_t *st, char *path_out, int path_out_size);

/* Open a file named for the wall-clock time rt_us, "_<suffix>" before
 * ".mp4" when suffix is non-empty. Returns fd or -1. */
int rmr_storage_open_file(rmr_storage_t *st, int64_t rt_us, const char *suffix, char *path_out,
			  int path_out_size);

/* Seconds east of UTC at rt_us in the zone now in force (TZ, else /etc/TZ
 * or /etc/localtime, re-read on every call). */
int rmr_tz_offset(int64_t rt_us);

/* As rmr_storage_open_file, naming the file for the local time at the
 * given UTC offset instead of the zone in force at this call. */
int rmr_storage_open_file_at(rmr_storage_t *st, int64_t rt_us, int utc_off_s, const char *suffix,
			     char *path_out, int path_out_size);

/* One file name shared by every track that opens a file for the same
 * period, so a front HH-MM-SS.mp4 pairs with its HH-MM-SS_R.mp4. */
typedef struct {
	int64_t rt_us; /* wall clock the shared name is formed from */
	int64_t until; /* shared while now < until, in the caller's clock */
	int utc_off_s; /* zone offset taken with rt_us: every track's name
			* of this stamp is the same local time, even if the
			* zone changes between their opens */
	uint32_t gen;  /* 0 = none yet */
} rmr_name_stamp_t;

/* Name time for a track opening a file now. The current stamp is reused
 * while it is live and this track (*used) has not opened a file under it
 * yet; otherwise rt_us starts a new stamp valid until `until`. A track
 * reopening within one period never reuses its own name, so it cannot
 * truncate the file it just closed. */
int64_t rmr_name_stamp_take(rmr_name_stamp_t *s, uint32_t *used, int64_t now, int64_t rt_us,
			    int64_t until);

/* Move the recording at path into the tree of the `locked` storage, which
 * has its own quota. On a full card, `room` (the recordings' storage, or
 * NULL) frees space by its own limit, as an open does. Returns 0 (new path
 * in out), 1 if already there, or -1 (errno; ENOENT when the file is gone). */
int rmr_storage_lock_file(const rmr_storage_t *locked, rmr_storage_t *room, const char *path,
			  char *out, int out_size);

/* Close a segment file. */
void rmr_storage_close_segment(int fd);

/* Next wall-clock boundary at a multiple of the segment length,
 * strictly after now_rt_us. Pure -- times injected for testability. */
int64_t rmr_storage_next_boundary(int64_t now_rt_us, int segment_len_sec);

/* Segment length in seconds (segment_seconds override or minutes). */
int rmr_storage_segment_len_sec(rmr_storage_t *st);

/* Wall-clock-aligned rotation: rotate once now crosses the first
 * boundary after the segment's open time (both CLOCK_REALTIME), with
 * a 5s floor so a boundary-adjacent open or a backward NTP step
 * cannot spray micro-clips. */
bool rmr_storage_should_rotate_at(rmr_storage_t *st, int64_t start_rt_us, int64_t now_rt_us);

/* Delete oldest recordings until total size is under max_storage_mb.
 * Returns number of files deleted, or -1 on error. */
int rmr_storage_enforce_limit(rmr_storage_t *st);

/* The record loop, when a write or an open meets ENOSPC, frees until this
 * much is freed (whole segments, so one segment group at least); the rest
 * of the shortfall goes to the paced cleanup. */
#define RMR_SYNC_FREE_MB 64

/* On a full card: enforce the limit now, until RMR_SYNC_FREE_MB, and have
 * the clean thread take the rest; unless a cleanup is under way (never
 * waits for it: returns -1) or an enforce freed nothing in the last 30 s
 * (returns 0). Returns the files deleted. */
int rmr_storage_make_room(rmr_storage_t *st);

/* Right after a write's ENOSPC and its rmr_storage_make_room(): does
 * recording stop? Yes with no limit. With the default floor, when that
 * call ran an enforce that freed no bytes and the medium is short of the
 * floor (what fills the card is not rmr's to delete); the storage then
 * deletes nothing until a segment opens again. An explicit limit keeps
 * retrying. */
bool rmr_storage_full_stops(rmr_storage_t *st);

/* Did the last cleanup that ran out of recordings to delete leave the
 * medium still short of the limit (other files hold it)? Warned once. */
bool rmr_storage_short_of_limit(rmr_storage_t *st);

/* [recording] min_free_pct as rmr reads it. pct_key is the key's text
 * ("" or NULL when unset). Unset, it is 10 only when no other limit is
 * set and the storage is the picked card (storage_path empty): an
 * explicit limit or path is kept as set. A value outside 0-90 is
 * clamped, and one that is not a whole number (an optional "%" after
 * it) is taken as unset; *clamped is set for both, to warn.
 * *is_default tells the default from a key. */
int rmr_storage_floor_pct(const char *pct_key, int min_free_mb, int max_storage_mb,
			  const char *storage_path, bool *is_default, bool *clamped);

/* Run the cleanup on a background thread (started on first use) */
void rmr_storage_request_cleanup(rmr_storage_t *st);

/* Check if storage path is mounted and writable. */
bool rmr_storage_available(rmr_storage_t *st);

#endif /* RMR_STORAGE_H */
