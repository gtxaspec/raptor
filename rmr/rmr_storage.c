/*
 * rmr_storage.c -- Recording file rotation and storage management
 *
 * Directory layout: {base_path}/YYYY-MM-DD/[HH/]HH-MM-SS.mp4 (hour level with hour_dirs)
 * One directory per day. Cleanup deletes the oldest segments first, and
 * only names rmr gives its files: other files and folders under base_path
 * are never counted or deleted.
 */

#include "rmr_storage.h"

#include <rss_common.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/* 16 KB: 512 front+rear pairs, over eight hours of one-minute segments;
 * older files of this run are ordered by mtime like earlier runs' */
#define RMR_MADE_MAX 1024

struct rmr_storage {
	char base_path[256];
	int segment_minutes;
	int segment_seconds;
	int max_storage_mb;
	int max_storage_pct;
	int min_free_mb;
	int min_free_pct;
	bool floor_default;
	/* base_path follows the largest card. The picker thread reads
	 * /proc/mounts and statvfs()s every card mount, which can block for
	 * seconds on a dying card: never on the frame path. It hands its
	 * pick over in picked; the main loop applies it. */
	bool auto_root;
	char subdir[32];
	pthread_t pick_thr;
	pthread_mutex_t pick_lock; /* never held across a pick */
	pthread_cond_t pick_cv;
	bool pick_started, pick_stop, pick_now;
	int repick_ms;
	char picked[256];  /* under pick_lock */
	bool picked_new;   /* set by the picker, taken by the main loop */
	char pending[256]; /* main loop: picked, not applied yet */
	bool pending_set;
	int64_t next_wake_us;
	bool root_checked, root_small; /* main loop: size of the root, once per mount */
	bool small_warned;	       /* main loop: the small-root warning, once per root */
	/* Files this run wrote, oldest first (a ring): cleanup takes them
	 * last and in this order, because their names can sort before older
	 * files after a timezone change or a clock stepped back. */
	pthread_mutex_t made_lock; /* held only to append or copy */
	struct made_file {
		dev_t dev;
		ino_t ino;
	} *made; /* RMR_MADE_MAX, only when loop recording deletes */
	int made_n, made_head;
	/* cleanup off the main loop: deleting 100+ MB files on a busy card
	 * took up to 0.8 s there, enough to overflow a 32-slot ring */
	pthread_mutex_t clean_lock;
	pthread_mutex_t req_lock;
	pthread_cond_t req_cv;
	pthread_t clean_thr;
	bool clean_started, clean_pending, clean_stop;
	int cleanup_delay_ms;
	bool hour_dirs;
	bool pacing;		   /* set while the thread runs a delayed cleanup */
	bool refuse_logged;	   /* rootfs auto-create refusal logged once */
	int64_t last_wait_warn_us; /* rate-limit for the waiting log       */
	int64_t full_idle_us;	   /* a full card's last enforce, freed nothing */
	int64_t full_freed_us;	   /* the last full-card enforce that freed */
	int64_t full_last_bytes;   /* bytes the last full-card enforce freed */
	bool full_fresh;	   /* the last make_room call ran an enforce */
	bool short_warned;	   /* the limit could not be met: warned, once */
	atomic_bool halted;	   /* stopped at a full card under the default
				    * floor: delete nothing until a segment
				    * opens again */
};

static const char *pick_mounts = "/proc/mounts";
static const char *pick_prefix = "/mnt/";
static rmr_statvfs_fn pick_fs = statvfs;
static const char *pick_fallback = RMR_STORAGE_DEFAULT_ROOT;

void rmr_storage_set_pick_source(const char *mounts, const char *mnt_prefix, rmr_statvfs_fn fs,
				 const char *fallback_root)
{
	pick_mounts = mounts ? mounts : "/proc/mounts";
	pick_prefix = mnt_prefix ? mnt_prefix : "/mnt/";
	pick_fs = fs ? fs : statvfs;
	pick_fallback = fallback_root ? fallback_root : RMR_STORAGE_DEFAULT_ROOT;
}

static void *pick_thread(void *arg);

rmr_storage_t *rmr_storage_create(const rmr_storage_config_t *cfg)
{
	if (!cfg)
		return NULL;

	rmr_storage_t *st = calloc(1, sizeof(*st));
	if (!st)
		return NULL;

	if (cfg->base_path && cfg->base_path[0]) {
		snprintf(st->base_path, sizeof(st->base_path), "%s", cfg->base_path);
	} else {
		char root[sizeof(st->base_path) - sizeof(st->subdir)];
		st->auto_root = true;
		snprintf(st->subdir, sizeof(st->subdir), "%s", cfg->subdir ? cfg->subdir : "");
		rmr_storage_pick_root(root, sizeof(root));
		snprintf(st->base_path, sizeof(st->base_path), "%s%s", root, st->subdir);
	}
	st->segment_minutes = cfg->segment_minutes > 0 ? cfg->segment_minutes : 5;
	st->segment_seconds = cfg->segment_seconds;
	st->max_storage_mb = cfg->max_storage_mb;
	st->max_storage_pct = cfg->max_storage_pct;
	st->min_free_mb = cfg->min_free_mb;
	st->min_free_pct = cfg->min_free_pct;
	st->floor_default = cfg->floor_default;
	st->cleanup_delay_ms = cfg->cleanup_delay_ms;
	st->hour_dirs = cfg->hour_dirs;
	pthread_mutex_init(&st->clean_lock, NULL);
	pthread_mutex_init(&st->req_lock, NULL);
	pthread_cond_init(&st->req_cv, NULL);
	pthread_mutex_init(&st->pick_lock, NULL);
	pthread_mutex_init(&st->made_lock, NULL);
	if (rmr_storage_loops(st))
		st->made = calloc(RMR_MADE_MAX, sizeof(*st->made));
	/* monotonic: NTP steps the wall clock back at boot, which would
	 * stall a CLOCK_REALTIME wait by as much */
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&st->pick_cv, &ca);
	pthread_condattr_destroy(&ca);
	if (st->auto_root) {
		st->repick_ms = cfg->repick_ms > 0 ? cfg->repick_ms : 10000;
		snprintf(st->picked, sizeof(st->picked), "%s", st->base_path);
		pthread_attr_t ta;
		pthread_attr_init(&ta);
		pthread_attr_setstacksize(&ta, 64 * 1024);
		st->pick_started = pthread_create(&st->pick_thr, &ta, pick_thread, st) == 0;
		pthread_attr_destroy(&ta);
	}

	return st;
}

void rmr_storage_destroy(rmr_storage_t *st)
{
	if (!st)
		return;
	if (st->pick_started) {
		pthread_mutex_lock(&st->pick_lock);
		st->pick_stop = true;
		pthread_cond_signal(&st->pick_cv);
		pthread_mutex_unlock(&st->pick_lock);
		pthread_join(st->pick_thr, NULL);
	}
	if (st->clean_started) {
		pthread_mutex_lock(&st->req_lock);
		__atomic_store_n(&st->clean_stop, true, __ATOMIC_RELAXED);
		pthread_cond_signal(&st->req_cv);
		pthread_mutex_unlock(&st->req_lock);
		pthread_join(st->clean_thr, NULL);
	}
	pthread_cond_destroy(&st->req_cv);
	pthread_mutex_destroy(&st->req_lock);
	pthread_mutex_destroy(&st->clean_lock);
	pthread_cond_destroy(&st->pick_cv);
	pthread_mutex_destroy(&st->pick_lock);
	pthread_mutex_destroy(&st->made_lock);
	free(st->made);
	free(st);
}

int rmr_tz_offset(int64_t rt_us)
{
	/* tzset() so a TZ or /etc/TZ change since the last call is seen even where
	 * localtime_r alone would keep the zone it parsed first */
	tzset();
	time_t t = (time_t)(rt_us / 1000000);
	struct tm tm;
	localtime_r(&t, &tm);
	return (int)tm.tm_gmtoff;
}

int rmr_storage_open_file(rmr_storage_t *st, int64_t rt_us, const char *suffix, char *path_out,
			  int path_out_size)
{
	return rmr_storage_open_file_at(st, rt_us, rmr_tz_offset(rt_us), suffix, path_out,
					path_out_size);
}

/* An open that found the card full: enforce the limit, at most every
 * RMR_FULL_RETRY_US while it frees nothing. A card full of what the
 * limit keeps (other files, a limit larger than the card) stays full,
 * and each try would size every day folder on the record loop. */
#define RMR_FULL_RETRY_US 30000000LL
/* within RMR_FULL_RETRY_US of a free, the bound is this short instead */
#define RMR_FULL_FLOOR_US 1000000LL
static int enforce_limit_locked(rmr_storage_t *st, int64_t cap, int64_t *freed, bool *cut);
static int enforce_when_full(rmr_storage_t *st)
{
	int64_t now = rss_timestamp_us();
	st->full_fresh = false; /* the verdict is this call's, or none */
	if (st->full_idle_us && now - st->full_idle_us < RMR_FULL_RETRY_US)
		return 0;
	/* Never wait on a cleanup under way: a paced pass holds clean_lock
	 * for seconds or minutes and is itself making room. The caller tries
	 * again later; the open at the next keyframe, a lock from the retry. */
	if (pthread_mutex_trylock(&st->clean_lock) != 0)
		return -1;
	/* The record loop frees what the next segments need; the clean
	 * thread, paced, takes the rest (a floor raised on a full card can be
	 * gigabytes short). */
	const int64_t cap = (int64_t)RMR_SYNC_FREE_MB * 1024 * 1024;
	int64_t freed = 0;
	bool cut = false;
	int n = enforce_limit_locked(st, cap, &freed, &cut);
	pthread_mutex_unlock(&st->clean_lock);
	st->full_fresh = true;
	st->full_last_bytes = freed;
	if (cut) /* the cap cut it short: the rest, paced */
		rmr_storage_request_cleanup(st);
	/* Nothing over budget just after a free (another track's write, the
	 * folder after the file) is that free's work, not a card the limit
	 * keeps: within RMR_FULL_RETRY_US of a free the next walk waits only
	 * RMR_FULL_FLOOR_US; a card that stays full for the whole interval
	 * waits the full time. */
	if (n > 0) {
		st->full_idle_us = 0;
		st->full_freed_us = now;
	} else if (st->full_freed_us && now - st->full_freed_us < RMR_FULL_RETRY_US) {
		st->full_idle_us = now - RMR_FULL_RETRY_US + RMR_FULL_FLOOR_US;
	} else {
		st->full_idle_us = now;
	}
	return n;
}

int rmr_storage_make_room(rmr_storage_t *st)
{
	return st ? enforce_when_full(st) : 0;
}

int rmr_storage_open_file_at(rmr_storage_t *st, int64_t rt_us, int utc_off_s, const char *suffix,
			     char *path_out, int path_out_size)
{
	if (!st)
		return -1;

	time_t t = (time_t)(rt_us / 1000000) + utc_off_s;
	struct tm tm;
	gmtime_r(&t, &tm);

	/* {base}/YYYY-MM-DD/[HH/] */
	char dir[320];
	int dn = snprintf(dir, sizeof(dir), "%s/%04d-%02d-%02d", st->base_path, tm.tm_year + 1900,
			  tm.tm_mon + 1, tm.tm_mday);
	if (st->hour_dirs && dn > 0 && (size_t)dn < sizeof(dir))
		snprintf(dir + dn, sizeof(dir) - (size_t)dn, "/%02d", tm.tm_hour);
	/* A full card fails the new folder before the file: free space for
	 * it here, as for the file below, or no segment opens, none closes,
	 * and the cleanup a close requests never comes. */
	if (rss_mkdir_p(dir) < 0 && errno == ENOSPC) {
		int r = enforce_when_full(st) > 0 ? rss_mkdir_p(dir) : (errno = ENOSPC, -1);
		if (r < 0) {
			/* say why, not the open's ENOENT in a folder never made */
			RSS_ERROR("failed to open segment: %s: %m", dir);
			return -1;
		}
	}

	/* Filename: HH-MM-SS.mp4, HH-MM-SS_<suffix>.mp4. A name already taken
	 * (a resume within the same second, whose predecessor may still have
	 * writes queued on the writer thread) gets .1 to .9 before .mp4:
	 * truncating it would mix the two files in one inode. */
	bool tagged = suffix && suffix[0];
	int fd = -1;
	for (int n = 0; n < 10; n++) {
		char dup[3] = "";
		if (n) {
			dup[0] = '.';
			dup[1] = (char)('0' + n);
		}
		snprintf(path_out, path_out_size, "%s/%02d-%02d-%02d%s%s%s.mp4", dir, tm.tm_hour,
			 tm.tm_min, tm.tm_sec, tagged ? "_" : "", tagged ? suffix : "", dup);
		fd = open(path_out, O_WRONLY | O_CREAT | O_EXCL, 0644);
		if (fd < 0 && errno == ENOSPC) {
			if (enforce_when_full(st) > 0)
				fd = open(path_out, O_WRONLY | O_CREAT | O_EXCL, 0644);
			else
				errno = ENOSPC; /* not the cleanup's own */
		}
		if (fd >= 0 || errno != EEXIST)
			break;
	}
	if (fd < 0) {
		RSS_ERROR("failed to open segment: %s: %m", path_out);
		return fd;
	}
	atomic_store(&st->halted, false); /* recording again: the floor holds */
	struct stat sb;
	if (st->made && fstat(fd, &sb) == 0) {
		pthread_mutex_lock(&st->made_lock);
		int at = (st->made_head + st->made_n) % RMR_MADE_MAX;
		st->made[at] = (struct made_file){.dev = sb.st_dev, .ino = sb.st_ino};
		if (st->made_n < RMR_MADE_MAX)
			st->made_n++;
		else
			st->made_head = (st->made_head + 1) % RMR_MADE_MAX;
		pthread_mutex_unlock(&st->made_lock);
	}
	return fd;
}

int rmr_storage_open_segment(rmr_storage_t *st, char *path_out, int path_out_size)
{
	return rmr_storage_open_file(st, (int64_t)time(NULL) * 1000000, NULL, path_out,
				     path_out_size);
}

int64_t rmr_name_stamp_take(rmr_name_stamp_t *s, uint32_t *used, int64_t now, int64_t rt_us,
			    int64_t until)
{
	if (s->gen != 0 && *used != s->gen && now < s->until) {
		*used = s->gen;
		return s->rt_us;
	}
	s->gen = s->gen + 1 ? s->gen + 1 : 1;
	s->rt_us = rt_us;
	s->utc_off_s = rmr_tz_offset(rt_us);
	s->until = until;
	*used = s->gen;
	return rt_us;
}

void rmr_storage_close_segment(int fd)
{
	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
}

int64_t rmr_storage_next_boundary(int64_t now_rt_us, int segment_len_sec)
{
	int64_t period = (int64_t)segment_len_sec * 1000000LL;
	return (now_rt_us / period + 1) * period;
}

int rmr_storage_segment_len_sec(rmr_storage_t *st)
{
	if (!st)
		return 300;
	return st->segment_seconds > 0 ? st->segment_seconds : st->segment_minutes * 60;
}

#define RMR_MIN_SEGMENT_US (5 * 1000000LL)

bool rmr_storage_should_rotate_at(rmr_storage_t *st, int64_t start_rt_us, int64_t now_rt_us)
{
	if (!st)
		return false;
	if (now_rt_us - start_rt_us < RMR_MIN_SEGMENT_US)
		return false;
	return now_rt_us >= rmr_storage_next_boundary(start_rt_us, rmr_storage_segment_len_sec(st));
}

/*
 * Auto-create base_path, but only when it lands on a different
 * filesystem than "/". The default path lives under an SD mountpoint;
 * with the card absent the mountpoint directory sits on the root
 * (overlay) filesystem and a blind mkdir -p would silently record
 * onto flash. Comparing the deepest existing ancestor's st_dev
 * against "/" allows mounted media (SD, NFS, tmpfs) and refuses the
 * bare rootfs.
 */
static bool storage_try_create(rmr_storage_t *st)
{
	char anc[sizeof(st->base_path)];
	snprintf(anc, sizeof(anc), "%s", st->base_path);

	struct stat s;
	while (stat(anc, &s) != 0) {
		char *slash = strrchr(anc, '/');
		if (!slash)
			return false;
		if (slash == anc) {
			anc[1] = '\0'; /* reached "/" */
			break;
		}
		*slash = '\0';
	}
	if (stat(anc, &s) != 0)
		return false;

	struct stat root;
	if (stat("/", &root) != 0)
		return false;

	if (s.st_dev == root.st_dev) {
		if (!st->refuse_logged) {
			RSS_WARN("storage %s is on the root filesystem — not auto-creating "
				 "(mount media or create the directory manually)",
				 st->base_path);
			st->refuse_logged = true;
		}
		return false;
	}

	rss_mkdir_p(st->base_path);
	if (access(st->base_path, W_OK) != 0)
		return false;

	RSS_INFO("created storage directory: %s", st->base_path);
	st->refuse_logged = false;
	return true;
}

int rmr_storage_pick_root(char *out, int out_size)
{
	uint64_t best = 0;
	char line[512], dev[128], mnt[256];
	FILE *f = fopen(pick_mounts, "r");

	out[0] = '\0';
	while (f && fgets(line, sizeof(line), f)) {
		struct statvfs v;
		if (sscanf(line, "%127s %255s", dev, mnt) != 2 ||
		    strncmp(dev, "/dev/mmcblk", 11) != 0 ||
		    strncmp(mnt, pick_prefix, strlen(pick_prefix)) != 0 || pick_fs(mnt, &v) != 0)
			continue;
		uint64_t size = (uint64_t)v.f_blocks * v.f_frsize;
		if (size < RMR_AUTO_ROOT_MIN_MB * 1024ULL * 1024ULL)
			continue;
		if (size > best) {
			best = size;
			snprintf(out, out_size, "%s/raptor", mnt);
		}
	}
	if (f)
		fclose(f);
	if (out[0])
		return 0;
	snprintf(out, out_size, "%s", pick_fallback);
	return -1;
}

bool rmr_storage_loops(const rmr_storage_t *st)
{
	return st && (st->max_storage_mb > 0 || st->max_storage_pct > 0 || st->min_free_mb > 0 ||
		      st->min_free_pct > 0);
}

const char *rmr_storage_path(const rmr_storage_t *st)
{
	return st ? st->base_path : "";
}

/* Look for the largest card partition every repick_ms, and at once when
 * the main loop finds its root unusable. A card mounts its partitions one
 * by one, so the first to appear after a reinsert need not be the largest. */
static void *pick_thread(void *arg)
{
	rmr_storage_t *st = arg;
	pthread_mutex_lock(&st->pick_lock);
	while (!st->pick_stop) {
		if (!st->pick_now) {
			struct timespec until;
			clock_gettime(CLOCK_MONOTONIC, &until);
			until.tv_sec += st->repick_ms / 1000;
			until.tv_nsec += (long)(st->repick_ms % 1000) * 1000000L;
			if (until.tv_nsec >= 1000000000L) {
				until.tv_sec++;
				until.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&st->pick_cv, &st->pick_lock, &until);
			if (st->pick_stop)
				break;
		}
		st->pick_now = false;
		pthread_mutex_unlock(&st->pick_lock);

		char root[sizeof(st->base_path) - sizeof(st->subdir)], path[sizeof(st->base_path)];
		/* no card big enough: keep the current root and wait there,
		 * rather than fall back to what may be the small partition */
		bool found = rmr_storage_pick_root(root, sizeof(root)) == 0;
		snprintf(path, sizeof(path), "%s%s", root, st->subdir);

		pthread_mutex_lock(&st->pick_lock);
		if (found && strcmp(path, st->picked) != 0) {
			snprintf(st->picked, sizeof(st->picked), "%s", path);
			__atomic_store_n(&st->picked_new, true, __ATOMIC_RELEASE);
		}
	}
	pthread_mutex_unlock(&st->pick_lock);
	return NULL;
}

/* Main loop: take the picker's choice. The cleanup thread walks base_path
 * under clean_lock and a paced pass holds it for minutes, so never wait on
 * it here: a busy lock leaves the change pending for the next call, and
 * the next segment opens on the new root. */
static void storage_take_pick(rmr_storage_t *st)
{
	if (__atomic_load_n(&st->picked_new, __ATOMIC_ACQUIRE)) {
		pthread_mutex_lock(&st->pick_lock);
		snprintf(st->pending, sizeof(st->pending), "%s", st->picked);
		st->picked_new = false;
		pthread_mutex_unlock(&st->pick_lock);
		st->pending_set = true;
	}
	if (!st->pending_set)
		return;
	if (strcmp(st->pending, st->base_path) == 0) {
		st->pending_set = false;
		return;
	}
	if (pthread_mutex_trylock(&st->clean_lock) != 0)
		return;
	RSS_INFO("storage: %s", st->pending);
	snprintf(st->base_path, sizeof(st->base_path), "%s", st->pending);
	st->refuse_logged = false;
	st->root_checked = false;
	/* a new root is sized afresh, not held back by the old one's bound */
	st->full_idle_us = 0;
	st->full_freed_us = 0;
	st->full_fresh = false;
	st->short_warned = false;
	atomic_store(&st->halted, false);
	st->small_warned = false;
	st->pending_set = false;
	pthread_mutex_unlock(&st->clean_lock);
}

/* Root unusable: have the picker look now rather than at its next period. */
static void storage_wake_picker(rmr_storage_t *st)
{
	int64_t now = rss_timestamp_us();
	if (!st->pick_started || now < st->next_wake_us)
		return;
	st->next_wake_us = now + 1000000LL;
	pthread_mutex_lock(&st->pick_lock);
	st->pick_now = true;
	pthread_cond_signal(&st->pick_cv);
	pthread_mutex_unlock(&st->pick_lock);
}

/* Is path on a card partition (/dev/mmcblk* in the pick mount table)? */
static bool on_card_mount(const char *path)
{
	char line[512], dev[128], mnt[256];
	bool on = false;
	FILE *f = fopen(pick_mounts, "r");
	while (f && !on && fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%127s %255s", dev, mnt) != 2 ||
		    strncmp(dev, "/dev/mmcblk", 11) != 0)
			continue;
		size_t n = strlen(mnt);
		on = strncmp(path, mnt, n) == 0 && (path[n] == '\0' || path[n] == '/');
	}
	if (f)
		fclose(f);
	return on;
}

/* Is the file system under the auto root smaller than RMR_AUTO_ROOT_MIN_MB?
 * Sized on the deepest existing directory (the mount point before the
 * root is created). Cached once the root is writable; until then the
 * main loop only polls about once a second. Warns once per root. */
static bool root_is_small(rmr_storage_t *st, bool writable)
{
	if (st->root_checked)
		return st->root_small;
	char anc[sizeof(st->base_path)];
	snprintf(anc, sizeof(anc), "%s", st->base_path);
	struct stat sb;
	while (stat(anc, &sb) != 0) {
		char *slash = strrchr(anc, '/');
		if (!slash || slash == anc)
			return false;
		*slash = '\0';
	}
	/* no card at all leaves only rootfs directories here: that is a
	 * missing card, for the rootfs refusal and the waiting log to report */
	if (!on_card_mount(anc))
		return false;
	struct statvfs v;
	bool small = pick_fs(anc, &v) == 0 &&
		     (uint64_t)v.f_blocks * v.f_frsize < RMR_AUTO_ROOT_MIN_MB * 1024ULL * 1024ULL;
	if (small && !st->small_warned) {
		RSS_WARN("storage: %s is under %d MB, not recording there", st->base_path,
			 RMR_AUTO_ROOT_MIN_MB);
		st->small_warned = true;
	}
	if (writable) {
		st->root_checked = true;
		st->root_small = small;
	}
	return small;
}

bool rmr_storage_available(rmr_storage_t *st)
{
	if (!st)
		return false;
	if (st->auto_root)
		storage_take_pick(st);
	bool ok = access(st->base_path, W_OK) == 0;
	if (!ok && st->auto_root) {
		st->root_checked = false;
		storage_wake_picker(st);
	}
	/* the fallback root, picked when no card was big enough, can be the
	 * small partition itself: stand by instead of filling it, and check
	 * before auto-creating anything there */
	if (st->auto_root && root_is_small(st, ok)) {
		storage_wake_picker(st);
		return false;
	}
	if (ok || storage_try_create(st))
		return true;

	int64_t now = rss_timestamp_us();
	if (now - st->last_wait_warn_us >= 60000000LL) {
		RSS_WARN("waiting for storage: %s", st->base_path);
		st->last_wait_warn_us = now;
	}
	return false;
}

/* ── Storage cleanup ── */

/* Compare strings for qsort (alphabetical = chronological for our naming) */
static int str_cmp(const void *a, const void *b)
{
	return strcmp(*(const char **)a, *(const char **)b);
}

/*
 * Scan a directory and return sorted list of entry names.
 * Caller must free each name and the array.
 */
static char **scan_dir_sorted(const char *path, int *count)
{
	DIR *d = opendir(path);
	if (!d) {
		*count = 0;
		return NULL;
	}

	int cap = 64;
	int n = 0;
	char **names = malloc(cap * sizeof(char *));
	if (!names) {
		closedir(d);
		*count = 0;
		return NULL;
	}

	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.')
			continue;
		if (n >= cap) {
			cap *= 2;
			char **tmp = realloc(names, cap * sizeof(char *));
			if (!tmp)
				break; /* use what we have */
			names = tmp;
		}
		char *dup = strdup(ent->d_name);
		if (!dup)
			break;
		names[n++] = dup;
	}
	closedir(d);

	if (n > 1)
		qsort(names, n, sizeof(char *), str_cmp);

	*count = n;
	return names;
}

static void free_names(char **names, int count)
{
	for (int i = 0; i < count; i++)
		free(names[i]);
	free(names);
}

static bool is_rec_mp4(const char *n);

static bool is_hour_dir(const char *n)
{
	return strlen(n) == 2 && n[0] >= '0' && n[0] <= '2' && n[1] >= '0' && n[1] <= '9';
}

typedef struct {
	size_t name_off; /* basename in path; an offset survives realloc and qsort */
	char path[1024];
} day_file_t;

#define DF_NAME(f) ((f)->path + (f)->name_off)

static int day_file_cmp(const void *a, const void *b)
{
	return strcmp(DF_NAME((const day_file_t *)a), DF_NAME((const day_file_t *)b));
}

/* Files of one day, flat or in hour subdirectories, oldest name first.
 * Names are HH-MM-SS[_tag].mp4 in both layouts, so they sort together. */
static day_file_t *collect_day(const char *day_path, int *count)
{
	int n = 0, cap = 64;
	day_file_t *out = malloc(cap * sizeof(*out));
	int top_n;
	char **top = scan_dir_sorted(day_path, &top_n);
	*count = 0;
	if (!out || !top) {
		free(out);
		if (top)
			free_names(top, top_n);
		return NULL;
	}
	for (int i = 0; i < top_n; i++) {
		char sub[768];
		snprintf(sub, sizeof(sub), "%s/%s", day_path, top[i]);
		int sub_n = 0;
		char **names = NULL;
		bool hour = is_hour_dir(top[i]);
		if (hour)
			names = scan_dir_sorted(sub, &sub_n);
		int m = hour ? sub_n : 1;
		for (int k = 0; k < m; k++) {
			if (n == cap) {
				day_file_t *t = realloc(out, (size_t)cap * 2 * sizeof(*out));
				if (!t)
					break;
				out = t;
				cap *= 2;
			}
			if (hour)
				snprintf(out[n].path, sizeof(out[n].path), "%s/%s", sub, names[k]);
			else
				snprintf(out[n].path, sizeof(out[n].path), "%s", sub);
			out[n].name_off = (size_t)(strrchr(out[n].path, '/') + 1 - out[n].path);
			n++;
		}
		if (names)
			free_names(names, sub_n);
	}
	free_names(top, top_n);
	if (n > 1)
		qsort(out, (size_t)n, sizeof(*out), day_file_cmp);
	*count = n;
	return out;
}

/* Remove a day's emptied hour directories, then the day itself */
static void prune_day(const char *day_path)
{
	int n;
	char **names = scan_dir_sorted(day_path, &n);
	for (int i = 0; names && i < n; i++) {
		if (!is_hour_dir(names[i]))
			continue;
		char sub[768];
		snprintf(sub, sizeof(sub), "%s/%s", day_path, names[i]);
		rmdir(sub);
	}
	if (names)
		free_names(names, n);
	rmdir(day_path);
}

/* Get total size of .mp4 files in a day directory */
static int64_t dir_mp4_size(const char *dir_path)
{
	int n;
	day_file_t *f = collect_day(dir_path, &n);
	int64_t total = 0;
	for (int i = 0; f && i < n; i++) {
		struct stat st;
		if (is_rec_mp4(DF_NAME(&f[i])) && stat(f[i].path, &st) == 0)
			total += st.st_size;
	}
	free(f);
	return total;
}

static bool all_digits(const char *s, int n)
{
	for (int i = 0; i < n; i++)
		if (s[i] < '0' || s[i] > '9')
			return false;
	return true;
}

/* YYYY-MM-DD, as rmr_storage_open_file() names a day */
static bool is_day_dir(const char *n)
{
	return strlen(n) == 10 && all_digits(n, 4) && n[4] == '-' && all_digits(n + 5, 2) &&
	       n[7] == '-' && all_digits(n + 8, 2);
}

/* HH-MM-SS[_tag][.N].mp4, as rmr_storage_open_file() names a recording.
 * A base_path shared with other folders, or set to a card's root, holds
 * files that were never ours: those are neither counted nor deleted. */
static bool is_rec_mp4(const char *n)
{
	if (strlen(n) < 8 || !all_digits(n, 2) || n[2] != '-' || !all_digits(n + 3, 2) ||
	    n[5] != '-' || !all_digits(n + 6, 2))
		return false;
	const char *p = n + 8;
	if (*p == '_') {
		/* a tag is what rmr_streams.c takes: letters, digits, '_', '-' */
		const char *tag = ++p;
		while ((*p >= '0' && *p <= '9') || (*p >= 'A' && *p <= 'Z') ||
		       (*p >= 'a' && *p <= 'z') || *p == '_' || *p == '-')
			p++;
		if (p == tag)
			return false;
	}
	if (p[0] == '.' && p[1] >= '1' && p[1] <= '9' && p[2] == '.')
		p += 2;
	return strcmp(p, ".mp4") == 0;
}

/* A lock that found the card full: free by the recordings' limit, as an
 * open does. errno is kept for the caller when nothing was freed. */
static bool room_freed(rmr_storage_t *room)
{
	int err = errno;
	bool freed = err == ENOSPC && room && enforce_when_full(room) > 0;
	errno = err;
	return freed;
}

/* Moves a recording into the locked tree, keeping its YYYY-MM-DD[/HH]/name
 * part. The same filesystem: a rename, so an open file goes on being written. */
int rmr_storage_lock_file(const rmr_storage_t *locked, rmr_storage_t *room, const char *path,
			  char *out, int out_size)
{
	if (!locked || !path || !out)
		return -1;
	size_t blen = strlen(locked->base_path);
	if (strncmp(path, locked->base_path, blen) == 0 && path[blen] == '/') {
		snprintf(out, (size_t)out_size, "%s", path);
		return 1;
	}

	const char *rel = NULL;
	for (const char *p = path; *p && !rel; p++) {
		if (*p != '/')
			continue;
		char comp[16];
		const char *e = strchr(p + 1, '/');
		size_t n = e ? (size_t)(e - p - 1) : strlen(p + 1);
		if (n == 10 && n < sizeof(comp)) {
			memcpy(comp, p + 1, n);
			comp[n] = '\0';
			if (is_day_dir(comp))
				rel = p + 1;
		}
	}
	if (!rel) {
		errno = EINVAL;
		return -1;
	}

	char dst[512];
	int n = snprintf(dst, sizeof(dst), "%s/%s", locked->base_path, rel);
	if (n <= 0 || (size_t)n >= sizeof(dst) || n >= out_size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	char dir[512];
	snprintf(dir, sizeof(dir), "%s", dst);
	*strrchr(dir, '/') = '\0';
	/* Held open while it moves: freeing room deletes no file rmr holds
	 * open, and this one is in the tree that frees. */
	int hold = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (hold < 0 && errno == ENOENT)
		return -1; /* gone: nothing to lock, no folder to make for it */
	bool moved = (rss_mkdir_p(dir) == 0 || (room_freed(room) && rss_mkdir_p(dir) == 0)) &&
		     (rename(path, dst) == 0 || (room_freed(room) && rename(path, dst) == 0));
	if (hold >= 0) {
		int err = errno;
		close(hold);
		errno = err;
	}
	if (!moved)
		return -1;
	snprintf(out, (size_t)out_size, "%s", dst);
	return 0;
}

/* Bytes to free: over the size cap (max_storage_mb, max_storage_pct of
 * the medium, the smaller), or short of the free floor (min_free_mb,
 * min_free_pct of the medium, the larger) */
static int64_t storage_need(rmr_storage_t *st, char **days, int day_count)
{
	int64_t need = 0, cap = -1;
	struct statvfs v;
	bool have_v = pick_fs(st->base_path, &v) == 0;
	if (st->max_storage_mb > 0)
		cap = (int64_t)st->max_storage_mb * 1024 * 1024;
	if (st->max_storage_pct > 0 && have_v) {
		int64_t share = (int64_t)v.f_blocks * v.f_frsize / 100 * st->max_storage_pct;
		if (cap < 0 || share < cap)
			cap = share;
	}
	if (cap >= 0) {
		int64_t total = 0;
		for (int i = 0; i < day_count; i++) {
			if (!is_day_dir(days[i]))
				continue;
			char dir_path[512];
			snprintf(dir_path, sizeof(dir_path), "%s/%s", st->base_path, days[i]);
			total += dir_mp4_size(dir_path);
		}
		need = total - cap;
	}
	int64_t floor = 0;
	if (st->min_free_mb > 0)
		floor = (int64_t)st->min_free_mb * 1024 * 1024;
	if (st->min_free_pct > 0 && have_v) {
		int64_t share = (int64_t)v.f_blocks * v.f_frsize / 100 * st->min_free_pct;
		if (share > floor)
			floor = share;
	}
	if (floor > 0 && have_v) {
		int64_t short_by = floor - (int64_t)v.f_bavail * v.f_frsize;
		if (short_by > need)
			need = short_by;
	}
	return need;
}

/* Files this process holds open: the segments and clips being written.
 * Matched by inode, so a storage_path spelled differently from the
 * kernel's canonical path (trailing slash, symlink) still matches. */
typedef struct {
	dev_t dev;
	ino_t ino;
} held_file_t;

static int open_files(held_file_t *held, int max)
{
	DIR *d = opendir("/proc/self/fd");
	int n = 0;
	struct dirent *e;
	while (d && n < max && (e = readdir(d)) != NULL) {
		char link[300];
		struct stat fst;
		snprintf(link, sizeof(link), "/proc/self/fd/%s", e->d_name);
		if (stat(link, &fst) == 0 && S_ISREG(fst.st_mode)) {
			held[n].dev = fst.st_dev;
			held[n].ino = fst.st_ino;
			n++;
		}
	}
	if (d)
		closedir(d);
	return n;
}

static bool held_st(const held_file_t *held, int n, const struct stat *sb)
{
	for (int i = 0; i < n; i++)
		if (held[i].dev == sb->st_dev && held[i].ino == sb->st_ino)
			return true;
	return false;
}

/* This run's files, sorted by inode for lookup; seq = write order */
typedef struct {
	dev_t dev;
	ino_t ino;
	int seq;
} made_ix_t;

static int made_ix_cmp(const void *a, const void *b)
{
	const made_ix_t *x = a, *y = b;
	if (x->dev != y->dev)
		return x->dev < y->dev ? -1 : 1;
	return x->ino < y->ino ? -1 : x->ino > y->ino;
}

static made_ix_t *made_snapshot(rmr_storage_t *st, int *n)
{
	*n = 0;
	if (!st->made)
		return NULL;
	pthread_mutex_lock(&st->made_lock);
	int c = st->made_n;
	made_ix_t *ix = c ? malloc((size_t)c * sizeof(*ix)) : NULL;
	for (int i = 0; ix && i < c; i++) {
		const struct made_file *m = &st->made[(st->made_head + i) % RMR_MADE_MAX];
		ix[i] = (made_ix_t){.dev = m->dev, .ino = m->ino, .seq = i};
	}
	pthread_mutex_unlock(&st->made_lock);
	if (ix) {
		*n = c;
		qsort(ix, (size_t)c, sizeof(*ix), made_ix_cmp);
	}
	return ix;
}

static int made_seq(const made_ix_t *ix, int n, const struct stat *sb)
{
	if (!n)
		return -1;
	made_ix_t key = {.dev = sb->st_dev, .ino = sb->st_ino};
	const made_ix_t *m = bsearch(&key, ix, (size_t)n, sizeof(*ix), made_ix_cmp);
	return m ? m->seq : -1;
}

/* A segment and its tagged siblings (X.mp4, X_R.mp4), deleted together */
typedef struct {
	int64_t age; /* earlier runs: newest mtime; this run: write order */
	int day;     /* index into the day list, for pruning */
	int n;
	char *paths[4];
} group_t;

static int group_age_cmp(const void *a, const void *b)
{
	const group_t *x = a, *y = b;
	if (x->age != y->age)
		return x->age < y->age ? -1 : 1;
	return strcmp(x->paths[0], y->paths[0]); /* equal ages: by name */
}

static int64_t unlink_paced(rmr_storage_t *st, const char *path, int *deleted, int64_t *need)
{
	struct stat fst;
	if (stat(path, &fst) != 0)
		return 0;
	if (st->pacing) {
		/* A paced pass runs for seconds or minutes: a file opened since
		 * it read the open files (a lock holds the one it moves) is kept. */
		held_file_t held[128];
		if (held_st(held, open_files(held, 128), &fst))
			return 0;
	}
	if (unlink(path) != 0)
		return 0;
	(*deleted)++;
	/* a fragmented segment's truncate holds f2fs locks the writer needs:
	 * give it the card between files */
	if (st->pacing)
		usleep(500000);
	if (__atomic_load_n(&st->clean_stop, __ATOMIC_RELAXED))
		*need = 0; /* shutting down: the next pass resumes */
	return fst.st_size;
}

#define CLEAN_WINDOW 64	 /* earlier runs' groups sorted together by age */
#define CLEAN_LATER  256 /* this run's groups set aside per pass */

typedef struct {
	rmr_storage_t *st;
	char **days;
	int64_t need, freed;
	int deleted;
	group_t win[CLEAN_WINDOW];
	int win_n;
	group_t *later;
	int later_n;
} clean_t;

/* Delete groups (front with rear) in order until the budget holds; free
 * every path either way */
static void clean_delete(clean_t *c, group_t *g, int n)
{
	for (int i = 0; i < n; i++) {
		bool go = c->freed < c->need;
		for (int k = 0; k < g[i].n; k++) {
			if (go)
				c->freed +=
					unlink_paced(c->st, g[i].paths[k], &c->deleted, &c->need);
			free(g[i].paths[k]);
		}
		if (go) {
			char dir_path[512];
			snprintf(dir_path, sizeof(dir_path), "%s/%s", c->st->base_path,
				 c->days[g[i].day]);
			prune_day(dir_path); /* only what is empty */
		}
	}
}

static void clean_flush_window(clean_t *c)
{
	if (c->win_n > 1)
		qsort(c->win, (size_t)c->win_n, sizeof(*c->win), group_age_cmp);
	clean_delete(c, c->win, c->win_n);
	c->win_n = 0;
}

/* Loop recording: whole segments go oldest first, a file with its
 * tagged siblings (X.mp4, X_R.mp4), until the budget holds. Only files
 * this process has open are kept, so a clock that steps (RTC before NTP,
 * a GPS fix) never stops the cleanup or takes a file being written.
 * Names can lie about age (a timezone change, a clock stepped back):
 * what earlier runs left goes by when it was written (mtime, which no
 * timezone moves), and this run's own files go last, in the order they
 * were written. Clips live elsewhere and are not touched. */
static int enforce_limit_locked(rmr_storage_t *st, int64_t cap, int64_t *freed, bool *cut)
{
	if (!rmr_storage_loops(st) || atomic_load(&st->halted))
		return 0;

	int day_count;
	char **days = scan_dir_sorted(st->base_path, &day_count);
	if (!days)
		return 0;

	clean_t c = {.st = st, .days = days, .need = storage_need(st, days, day_count)};
	const int64_t over = c.need; /* the whole shortfall, for the log */
	bool capped = cap >= 0 && c.need > cap;
	if (capped)
		c.need = cap;
	if (c.need <= 0) {
		st->short_warned = false; /* the limit holds */
		free_names(days, day_count);
		return 0;
	}
	held_file_t held[128];
	int held_n = open_files(held, 128);
	int made_n = 0;
	made_ix_t *made = made_snapshot(st, &made_n);
	c.later = made_n ? malloc(CLEAN_LATER * sizeof(*c.later)) : NULL;
	bool kept_open = false;

	/* Names first, as written: a window of earlier runs' groups at a time
	 * goes oldest written first, until the budget holds. */
	for (int i = 0; i < day_count && c.freed < c.need; i++) {
		if (!is_day_dir(days[i]))
			continue;
		char dir_path[512];
		snprintf(dir_path, sizeof(dir_path), "%s/%s", st->base_path, days[i]);
		int file_count;
		day_file_t *files = collect_day(dir_path, &file_count);
		if (!files)
			continue;
		int j = 0;
		while (j < file_count && c.freed < c.need) {
			const char *first = DF_NAME(&files[j]);
			size_t key = strcspn(first, "_.");
			int g = j, seq = -1;
			int64_t mtime = 0;
			bool in_use = false;
			while (g < file_count && strncmp(DF_NAME(&files[g]), first, key) == 0 &&
			       (DF_NAME(&files[g])[key] == '_' || DF_NAME(&files[g])[key] == '.')) {
				struct stat fst; /* one stat per file serves all three */
				if (stat(files[g].path, &fst) == 0) {
					in_use = in_use || held_st(held, held_n, &fst);
					int sq = made_seq(made, made_n, &fst);
					if (sq > seq)
						seq = sq;
					if (fst.st_mtime > mtime)
						mtime = fst.st_mtime;
				}
				g++;
			}
			if (g == j)
				g = j + 1; /* a name that groups with nothing */
			if (in_use) {
				kept_open = true;
				j = g;
				continue;
			}
			bool later = seq >= 0;
			if (later && (!c.later || c.later_n == CLEAN_LATER)) {
				j = g; /* this run's, set aside list full: a later pass */
				continue;
			}
			group_t *gr = later ? &c.later[c.later_n] : &c.win[c.win_n];
			gr->age = later ? seq : mtime;
			gr->day = i;
			gr->n = 0;
			for (int k = j; k < g && gr->n < 4; k++)
				if (is_rec_mp4(DF_NAME(&files[k])))
					gr->paths[gr->n++] = strdup(files[k].path);
			if (gr->n) {
				if (later)
					c.later_n++;
				else if (++c.win_n == CLEAN_WINDOW)
					clean_flush_window(&c);
			}
			j = g;
		}
		free(files);
	}
	clean_flush_window(&c);

	/* Only then this run's own files, in the order they were written */
	if (c.later_n > 1)
		qsort(c.later, (size_t)c.later_n, sizeof(*c.later), group_age_cmp);
	clean_delete(&c, c.later, c.later_n);
	free(c.later);
	free(made);
	free_names(days, day_count);

	if (c.deleted > 0)
		RSS_INFO("storage cleanup: deleted %d files, %.1f MB", c.deleted,
			 (double)c.freed / (1024.0 * 1024.0));
	else if (c.need > 0 && kept_open)
		RSS_WARN("storage cleanup: %.1f MB over budget, only open files left",
			 (double)over / (1024.0 * 1024.0));
	/* The closed recordings gone and still short: other files hold the
	 * card past the limit, and each cleanup keeps only the newest. Say so
	 * once, until a cleanup meets the limit again. */
	if (!capped && c.deleted > 0 && c.freed < c.need) {
		if (!st->short_warned)
			RSS_WARN(
				"storage cleanup: still %.1f MB short of the limit with the closed "
				"recordings deleted: other files hold the card past it",
				(double)(c.need - c.freed) / (1024.0 * 1024.0));
		st->short_warned = true;
	} else if (!capped && c.freed >= c.need) {
		st->short_warned = false;
	}

	if (freed)
		*freed = c.freed;
	if (cut) /* stopped at the cap with more of the shortfall left */
		*cut = capped && c.freed >= c.need;
	return c.deleted;
}

int rmr_storage_enforce_limit(rmr_storage_t *st)
{
	if (!st)
		return 0;
	pthread_mutex_lock(&st->clean_lock);
	int n = enforce_limit_locked(st, -1, NULL, NULL);
	pthread_mutex_unlock(&st->clean_lock);
	return n;
}

bool rmr_storage_short_of_limit(rmr_storage_t *st)
{
	return st && st->short_warned;
}

bool rmr_storage_full_stops(rmr_storage_t *st)
{
	if (!rmr_storage_loops(st))
		return true;
	/* A key or another limit keeps retrying. Under the default floor, a
	 * write's ENOSPC whose own make_room freed no bytes stops, as with no
	 * limit; one that freed bytes, or none ran (a cleanup under way, the
	 * 30 s bound), goes on. */
	if (!st->floor_default || !st->full_fresh || st->full_last_bytes > 0)
		return false;
	struct statvfs v;
	if (pick_fs(st->base_path, &v) != 0)
		return false;
	int64_t frsize = (int64_t)v.f_frsize;
	int64_t floor = (int64_t)v.f_blocks * frsize / 100 * st->min_free_pct;
	if ((int64_t)v.f_bavail * frsize >= floor)
		return false;
	/* Stopped: what is left of rmr's is the newest, the segment this
	 * write was in among it; no cleanup takes it while recording is off */
	atomic_store(&st->halted, true);
	return true;
}

int rmr_storage_floor_pct(const char *pct_key, int min_free_mb, int max_storage_mb,
			  const char *storage_path, bool *is_default, bool *clamped)
{
	*is_default = false;
	*clamped = false;
	long pct = 0;
	bool set = pct_key && pct_key[0];
	if (set) {
		/* a whole number, "10%" allowed; anything else is as unset */
		char *digits_end;
		pct = strtol(pct_key, &digits_end, 10);
		const char *end = digits_end;
		while (*end == ' ' || *end == '\t')
			end++;
		if (*end == '%')
			end++;
		while (*end == ' ' || *end == '\t')
			end++;
		if (digits_end == pct_key || *end) {
			*clamped = true;
			set = false;
		}
	}
	if (!set) {
		bool other =
			min_free_mb > 0 || max_storage_mb > 0 || (storage_path && storage_path[0]);
		*is_default = !other;
		return other ? 0 : 10;
	}
	if (pct < 0 || pct > 90) {
		*clamped = true;
		pct = pct < 0 ? 0 : 90;
	}
	return (int)pct;
}

static void *clean_thread(void *arg)
{
	rmr_storage_t *st = arg;
	pthread_mutex_lock(&st->req_lock);
	while (!st->clean_stop) {
		if (!st->clean_pending) {
			pthread_cond_wait(&st->req_cv, &st->req_lock);
			continue;
		}
		st->clean_pending = false;
		if (st->cleanup_delay_ms > 0) {
			/* away from the rotation's burst of closes and opens */
			struct timespec until;
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec += st->cleanup_delay_ms / 1000;
			until.tv_nsec += (long)(st->cleanup_delay_ms % 1000) * 1000000L;
			if (until.tv_nsec >= 1000000000L) {
				until.tv_sec++;
				until.tv_nsec -= 1000000000L;
			}
			while (!st->clean_stop &&
			       pthread_cond_timedwait(&st->req_cv, &st->req_lock, &until) == 0)
				;
			if (st->clean_stop)
				break;
		}
		pthread_mutex_unlock(&st->req_lock);
		pthread_mutex_lock(&st->clean_lock);
		st->pacing = st->cleanup_delay_ms > 0;
		enforce_limit_locked(st, -1, NULL, NULL);
		st->pacing = false;
		pthread_mutex_unlock(&st->clean_lock);
		pthread_mutex_lock(&st->req_lock);
	}
	pthread_mutex_unlock(&st->req_lock);
	return NULL;
}

void rmr_storage_request_cleanup(rmr_storage_t *st)
{
	if (!rmr_storage_loops(st))
		return;
	pthread_mutex_lock(&st->req_lock);
	if (!st->clean_started && pthread_create(&st->clean_thr, NULL, clean_thread, st) == 0)
		st->clean_started = true;
	st->clean_pending = true;
	pthread_cond_signal(&st->req_cv);
	pthread_mutex_unlock(&st->req_lock);
	if (!st->clean_started)
		rmr_storage_enforce_limit(st); /* no thread: do it here */
}
