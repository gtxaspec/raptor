/*
 * rmr_reindex.c -- the catalog from the files on the card
 *
 * One background thread, one job at a time: a scan counts the recordings
 * that have no line, an index adds their lines, a rebuild rewrites every
 * day file from the files. A job goes day by day: list the day's folders
 * (files rmr has open are left out), read its day file, read what the
 * files say (rmr_probe.c), write {day}.idx.new, flush it and rename it
 * over {day}.idx. A reader sees the old file or the new one, and a job
 * cut short at any point only has days left to do. The jobs are the only
 * writers that rewrite a day file; the recorder only appends.
 *
 * The recorder goes on meanwhile. What it appends to the day being
 * rewritten is noted (rmr_catalog.c, ev): the lines noted before the job
 * puts the day together go into the new file, and the ones after are
 * appended to it right after the rename, which takes c->append so that
 * every line lands in one file or the other. c->lock is taken only to
 * copy what is noted. CATALOG.md says what each field is derived from.
 */

#include "rmr_catalog_int.h"

#include "rmr_probe.h"
#include "rmr_storage.h"

#include <rss_common.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define DAY_FILES_MAX 20000 /* a day with more is left as it is */
#define DAYS_MAX      4000
#define SKIPS_MAX     10000
#define SKIP_LOG_MAX  20   /* skipped files named in the log, per job */
#define BUSY_WAITS    100  /* 20 ms each, before a file is read anyway */
#define FILE_GAP_US   2000 /* a breath between two files */

#define S_US	      1000000LL

/* The recording trees under the root, and what their files are */
static const struct {
	const char *dir;
	rmr_cat_kind_t kind;
} trees[] = {
	{"", RMR_CAT_SEGMENT},
	{"clips/", RMR_CAT_CLIP},
	{"locked/", RMR_CAT_SEGMENT}, /* only segments are locked */
	{"timelapse/", RMR_CAT_TIMELAPSE},
};
#define TREES ((int)(sizeof(trees) / sizeof(trees[0])))

enum { PR_UNREAD, PR_OK, PR_UNPLAYABLE, PR_ERROR };

typedef struct {
	char *rel;
	unsigned long long size;
	int64_t mtime_us;
	char *old; /* its line in the day file now */
	int state;
	int64_t media_us, first_utc_us, last_utc_us;
	int64_t name_us; /* what the name says, taken before the lock */
} jfile_t;

typedef struct {
	char key[CAT_KEY];
	jfile_t *f;
	int n, cap;
	strs_t others; /* lines for files outside the listing that exist */
	strs_t events; /* event lines, once each */
	int raw;       /* lines the day file had, the bad ones too */
	bool passed;   /* a file was passed over: held, or as fresh */
	bool near;     /* not over yet, or the day before has a recording */
} jday_t;

/* What rmr has done to the day, copied: the job puts the day together
 * from this without the lock */
typedef struct {
	strs_t written; /* lines appended, no newline */
	strs_t removed; /* relative paths deleted or moved away */
	strs_t held;	/* the day's files rmr has open or closing */
	bool lost;	/* a file of the day got no line: its close failed, or a lock moved it */
	uint64_t seq;	/* the last line in written */
} snap_t;

typedef struct {
	rmr_catalog_t *c;
	rmr_cat_job_t job;
	rmr_cat_report_t rep;
	int rootfd;	   /* the root the job started on: all its I/O is under it */
	bool passed_fresh; /* a file not held was passed over as fresh */
	int64_t rec_day;   /* the last day seen with a recording, see day_number() */
	cat_fs_id_t id;
	int skip_logged;
} job_t;

/* index/ under the job's root, never through a link */
static int job_dir(const job_t *j, bool make)
{
	if (make)
		mkdirat(j->rootfd, "index", 0755);
	return openat(j->rootfd, "index", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

/* A name in index/ gone: a file, a link, or an empty folder in the way */
static int remove_name(int dfd, const char *name)
{
	if (unlinkat(dfd, name, 0) == 0 || errno == ENOENT)
		return 0;
	if ((errno == EISDIR || errno == EPERM) && unlinkat(dfd, name, AT_REMOVEDIR) == 0)
		return 0;
	return -1;
}

static bool aborted(const rmr_catalog_t *c)
{
	return __atomic_load_n(&c->stop, __ATOMIC_RELAXED) ||
	       __atomic_load_n(&c->preempt, __ATOMIC_RELAXED);
}

static bool probe_stop(void *ctx)
{
	return aborted(ctx);
}

/* ── File names ── */

typedef struct {
	int h, m, s;
	char tag[64];
} name_t;

static int two(const char *p)
{
	return isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1])
		       ? (p[0] - '0') * 10 + (p[1] - '0')
		       : -1;
}

/* rmr's file names: HH-MM-SS[_tag][.1-9].mp4 (rmr_storage.c) */
static bool parse_name(const char *name, name_t *out)
{
	size_t len = strlen(name);
	if (len < 12 || len > 80 || strcmp(name + len - 4, ".mp4"))
		return false;
	len -= 4;
	if (len >= 10 && name[len - 2] == '.' && name[len - 1] >= '1' && name[len - 1] <= '9')
		len -= 2;
	out->h = two(name);
	out->m = two(name + 3);
	out->s = two(name + 6);
	if (out->h < 0 || out->h > 23 || out->m < 0 || out->m > 59 || out->s < 0 || out->s > 60 ||
	    name[2] != '-' || name[5] != '-')
		return false;
	out->tag[0] = '\0';
	if (len == 8)
		return true;
	if (name[8] != '_' || len < 10 || len - 9 >= sizeof(out->tag))
		return false;
	for (size_t i = 9; i < len; i++)
		if (!isalnum((unsigned char)name[i]) && name[i] != '_' && name[i] != '-')
			return false;
	memcpy(out->tag, name + 9, len - 9);
	out->tag[len - 9] = '\0';
	return true;
}

static const char *base_of(const char *rel)
{
	const char *s = strrchr(rel, '/');
	return s ? s + 1 : rel;
}

static rmr_cat_kind_t kind_of(const char *rel)
{
	for (int i = 1; i < TREES; i++)
		if (!strncmp(rel, trees[i].dir, strlen(trees[i].dir)))
			return trees[i].kind;
	return RMR_CAT_SEGMENT;
}

/* The zone's offset at a time, as rmr_tz_offset() gives it but without
 * its tzset(): that frees and allocates the zone's name, and rmr's main
 * thread calls it at every file it opens. localtime_r reads the zone the
 * main thread keeps current. */
static int job_tz_offset(int64_t us)
{
	time_t t = (time_t)(us / S_US);
	struct tm tm;
	return localtime_r(&t, &tm) ? (int)tm.tm_gmtoff : 0;
}

/* The name's local time as UTC, in the zone in force now; 0 = none */
static int64_t name_utc_us(const char *key, const name_t *n)
{
	struct tm tm = {0};
	int y, mo, d;
	if (sscanf(key, "%4d-%2d-%2d", &y, &mo, &d) != 3 || y < 2000 || y > 2099 || mo < 1 ||
	    mo > 12 || d < 1 || d > 31)
		return 0;
	tm.tm_year = y - 1900;
	tm.tm_mon = mo - 1;
	tm.tm_mday = d;
	tm.tm_hour = n->h;
	tm.tm_min = n->m;
	tm.tm_sec = n->s;
	time_t t = timegm(&tm);
	if (t == (time_t)-1)
		return 0; /* past a 32-bit time_t: no time from the name */
	int64_t local = (int64_t)t;
	int64_t utc = local - job_tz_offset(local * S_US);
	utc = local - job_tz_offset(utc * S_US);
	return utc * S_US;
}

/* Days since 1970-01-01 of a day's key */
static int64_t day_number(const char *key)
{
	struct tm tm = {0};
	if (sscanf(key, "%4d-%2d-%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) != 3)
		return 0;
	tm.tm_year -= 1900;
	tm.tm_mon--;
	return (int64_t)timegm(&tm) / 86400;
}

/* The same of the day it is now, local time. Before 1970 when the clock is
 * not set and the zone is west: rounded down, as utc_day() does */
static int64_t today(void)
{
	int64_t now = (int64_t)time(NULL);
	now += job_tz_offset(now * S_US);
	return now / 86400 - (now % 86400 < 0);
}

/* ── Listing ── */

static void day_free(jday_t *d)
{
	for (int i = 0; i < d->n; i++) {
		free(d->f[i].rel);
		free(d->f[i].old);
	}
	free(d->f);
	strs_free(&d->others);
	strs_free(&d->events);
	memset(d, 0, sizeof(*d));
}

/* One folder of recordings, and its hour folders when hours is set.
 * 0, or -1 when something that is there could not be read. */
static int list_dir(job_t *j, jday_t *d, const char *rel_dir, bool hours)
{
	rmr_catalog_t *c = j->c;
	int fd = openat(j->rootfd, rel_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
	if (!dir) {
		int err = errno;
		if (fd >= 0)
			close(fd);
		return err == ENOENT || err == ENOTDIR ? 0 : -1;
	}
	int ret = 0;
	for (;;) {
		errno = 0;
		struct dirent *e = readdir(dir);
		if (!e) {
			if (errno)
				ret = -1;
			break;
		}
		if (e->d_name[0] == '.')
			continue;
		char rel[CAT_PATH];
		if (snprintf(rel, sizeof(rel), "%s/%s", rel_dir, e->d_name) >= (int)sizeof(rel))
			continue;
		bool hour = hours && strlen(e->d_name) == 2 && two(e->d_name) >= 0;
		name_t nm;
		if (!hour && !parse_name(e->d_name, &nm))
			continue;
		struct stat st;
		if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			if (errno != ENOENT)
				ret = -1;
			continue;
		}
		if (hour) {
			if (S_ISDIR(st.st_mode) && list_dir(j, d, rel, false) != 0)
				ret = -1;
			continue;
		}
		if (!S_ISREG(st.st_mode))
			continue;
		pthread_mutex_lock(&c->lock);
		bool held = cat_held_locked(c, rel);
		pthread_mutex_unlock(&c->lock);
		if (held) { /* rmr's own: its close writes the line, or fails */
			d->passed = true;
			continue;
		}
		/* rmr holds a file only once it is open and its muxer made:
		 * one modified just now, since this rmr started, may be in
		 * between, so it waits for a count fresh_s later (a time
		 * ahead is a clock that moved, not a file being written). One
		 * last written before rmr started is not opening; the start is
		 * taken down to even seconds, as FAT keeps file times. */
		int64_t mt = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
		time_t now = time(NULL); /* after the stat: a listing takes time */
		if (st.st_mtime > now - c->fresh_s && st.st_mtime <= now &&
		    mt >= c->open_ns - c->open_ns % 2000000000) {
			j->passed_fresh = d->passed = true;
			continue;
		}
		if (d->n == d->cap) {
			int cap = d->cap ? d->cap * 2 : 64;
			jfile_t *f = cap <= 2 * DAY_FILES_MAX
					     ? realloc(d->f, (size_t)cap * sizeof(*f))
					     : NULL;
			if (!f) {
				ret = -1;
				break;
			}
			d->f = f;
			d->cap = cap;
		}
		jfile_t *f = &d->f[d->n];
		*f = (jfile_t){.rel = strdup(rel),
			       .size = (unsigned long long)st.st_size,
			       .mtime_us = (int64_t)st.st_mtime * S_US};
		if (!f->rel) {
			ret = -1;
			break;
		}
		d->n++;
	}
	closedir(dir);
	return ret;
}

static int file_cmp(const void *a, const void *b)
{
	return strcmp(((const jfile_t *)a)->rel, ((const jfile_t *)b)->rel);
}

static int list_day(job_t *j, jday_t *d, const char *key)
{
	snprintf(d->key, sizeof(d->key), "%s", key);
	/* a clock stepped back since rmr started: files written from now on
	 * are newer than that start, as far as this rule can tell */
	int64_t now_ns = cat_file_clock_ns();
	if (now_ns < j->c->open_ns)
		j->c->open_ns = now_ns;
	for (int i = 0; i < TREES; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "%s%s", trees[i].dir, key);
		if (list_dir(j, d, rel, true) != 0)
			return -1;
	}
	if (d->n > DAY_FILES_MAX)
		return -1;
	if (d->n > 1)
		qsort(d->f, (size_t)d->n, sizeof(*d->f), file_cmp);
	return 0;
}

static jfile_t *find_file(const jday_t *d, const char *rel)
{
	jfile_t key = {.rel = (char *)rel};
	return d->n ? bsearch(&key, d->f, (size_t)d->n, sizeof(*d->f), file_cmp) : NULL;
}

#define in_list strs_has

typedef struct {
	const char *path; /* in the line */
	int i;
} other_t;

static int other_cmp(const void *a, const void *b)
{
	const other_t *x = a, *y = b;
	int r = strcmp(x->path, y->path);
	return r ? r : (x->i > y->i) - (x->i < y->i);
}

/* Of two lines with the same path (by_path), or the same line, the later
 * one: sorted, not one scan of the list per line. The order stays. */
static int lines_dedup(strs_t *o, bool by_path)
{
	if (o->n < 2)
		return 0;
	other_t *v = malloc((size_t)o->n * sizeof(*v));
	if (!v)
		return -1;
	for (int i = 0; i < o->n; i++) {
		/* the path is the last field */
		const char *sp = by_path ? strrchr(o->v[i], ' ') : NULL;
		v[i] = (other_t){sp ? sp + 1 : o->v[i], i};
	}
	qsort(v, (size_t)o->n, sizeof(*v), other_cmp);
	for (int k = 0; k + 1 < o->n; k++)
		if (!strcmp(v[k].path, v[k + 1].path)) {
			free(o->v[v[k].i]);
			o->v[v[k].i] = NULL;
		}
	free(v);
	int n = 0;
	for (int i = 0; i < o->n; i++)
		if (o->v[i])
			o->v[n++] = o->v[i];
	o->n = n;
	return 0;
}

/* A day's events once each, cut to what a day keeps: 1 when some were
 * past it, 0 when all fit, -1 out of memory. *bytes is their size. */
static int events_trim(strs_t *ev, size_t *bytes)
{
	if (lines_dedup(ev, false) != 0)
		return -1;
	*bytes = 0;
	for (int i = 0; i < ev->n; i++) {
		size_t len = strlen(ev->v[i]) + 1;
		if (i >= CAT_DAY_EVENTS || *bytes + len > CAT_EVENT_SIZE) {
			while (ev->n > i)
				free(ev->v[--ev->n]);
			return 1;
		}
		*bytes += len;
	}
	return 0;
}

/* The day file's lines: each file's, the others worth keeping, and the
 * events. A day file that is not a regular file is read as none: the
 * rewrite puts a file in its place. */
static int read_day_file(job_t *j, jday_t *d)
{
	rmr_catalog_t *c = j->c;
	char name[CAT_KEY + 8], line[CAT_LINE];
	cat_day_name(d->key, name, sizeof(name));
	int dfd = job_dir(j, false);
	if (dfd < 0)
		return errno == ENOENT ? 0 : -1;
	FILE *in = cat_fopen_read(dfd, name);
	int err = errno;
	close(dfd);
	if (!in)
		return err == ENOENT || err == ELOOP || err == EINVAL ? 0 : -1;
	int bad = 0, ret = 0;
	bool ev_full = false;
	size_t ev_bytes = 0;
	while (!ret && !aborted(c) && cat_next_line(in, line, sizeof(line), &bad)) {
		rmr_cat_line_t p;
		d->raw++;
		if (!cat_parse_line(line, &p)) {
			/* an event is kept as it is, once. Past the day's limit
			 * it is dropped (counted in removed): events never keep
			 * a day from its files. */
			if (!cat_is_event_line(line) || ev_full)
				continue;
			if (strs_add(&d->events, line) != 0) {
				ret = -1;
				continue;
			}
			ev_bytes += strlen(line) + 1;
			/* trimmed at twice the limit, so that each sort frees
			 * a limit's worth or is the last */
			if (d->events.n >= 2 * CAT_DAY_EVENTS || ev_bytes >= 2 * CAT_EVENT_SIZE) {
				int r = events_trim(&d->events, &ev_bytes);
				ev_full = r > 0;
				if (r < 0)
					ret = -1;
			}
			continue;
		}
		jfile_t *f = find_file(d, p.path);
		if (f) {
			char *dup = strdup(line);
			if (!dup) {
				ret = -1;
				break;
			}
			free(f->old);
			f->old = dup;
			continue;
		}
		if (!cat_path_ok(c, p.path))
			continue;
		/* A file elsewhere (another card's clips), or one made since
		 * the listing: its line stays while the file is there */
		struct stat st; /* through a link, as a reader's test is */
		if (fstatat(j->rootfd, p.path, &st, 0) != 0 &&
		    (errno == ENOENT || errno == ENOTDIR))
			continue;
		if (d->others.n >= DAY_FILES_MAX && lines_dedup(&d->others, true) != 0)
			ret = -1;
		if (!ret && (d->others.n >= DAY_FILES_MAX || strs_add(&d->others, line) != 0))
			ret = -1;
	}
	if (!ret && (lines_dedup(&d->others, true) != 0 || events_trim(&d->events, &ev_bytes) < 0))
		ret = -1;
	d->raw += bad;
	if (ferror(in))
		ret = -1;
	fclose(in);
	return ret;
}

/* The day as it is now: files, lines, and from here on rmr's changes */
static int survey_day(job_t *j, jday_t *d, const char *key)
{
	rmr_catalog_t *c = j->c;
	memset(d, 0, sizeof(*d));
	pthread_mutex_lock(&c->lock);
	snprintf(c->ev.key, sizeof(c->ev.key), "%s", key);
	cat_ev_clear_locked(c);
	pthread_mutex_unlock(&c->lock);
	if (list_day(j, d, key) != 0 || read_day_file(j, d) != 0)
		return -1;
	return 0;
}

static bool skipped_before(rmr_catalog_t *c, const jfile_t *f)
{
	pthread_mutex_lock(&c->lock);
	int i = cat_skip_find_locked(c, f->rel);
	bool r = i >= 0 && c->skips[i].size == f->size;
	pthread_mutex_unlock(&c->lock);
	return r;
}

/* The day's files with no line, into rels */
static int count_missing(job_t *j, const jday_t *d, strs_t *rels)
{
	for (int i = 0; i < d->n; i++)
		if (!d->f[i].old && !skipped_before(j->c, &d->f[i]) &&
		    strs_add(rels, d->f[i].rel) != 0)
			return -1;
	return rels->n;
}

/* Lock held: rmr has a file of the day open or closing */
static bool day_held_locked(rmr_catalog_t *c, const char *key)
{
	for (cat_hold_t *h = c->holds; h; h = h->next) {
		char rel[CAT_PATH], k[CAT_KEY];
		cat_rel_of(c, h->path, rel, sizeof(rel));
		cat_day_key(rel, k, sizeof(k));
		if (!strcmp(k, key))
			return true;
	}
	return false;
}

/* The day's counts are what was found, less what rmr wrote, deleted or
 * moved since, and what rmr could not write since; gone: the day file
 * names nothing on the card. The job is done with the day. */
static void day_done(rmr_catalog_t *c, const char *key, strs_t *rels, bool gone)
{
	pthread_mutex_lock(&c->lock);
	for (int i = 0; i < c->ev.nwritten; i++) {
		rmr_cat_line_t p;
		if (cat_parse_line(c->ev.written[i].line, &p))
			strs_take(rels, p.path);
	}
	for (int i = 0; i < c->ev.removed.n; i++)
		strs_take(rels, c->ev.removed.v[i]);
	for (int i = 0; i < c->ev.lost.n; i++)
		if (!in_list(rels, c->ev.lost.v[i]))
			strs_add(rels, c->ev.lost.v[i]);
	cat_day_set_locked(c, key, rels);
	strs_take(&c->gone, key);
	if (gone && !c->ev.nwritten && !day_held_locked(c, key))
		strs_add(&c->gone, key);
	c->ev.key[0] = '\0';
	cat_ev_clear_locked(c);
	pthread_mutex_unlock(&c->lock);
}

/* ── Reading the files ── */

static void progress(rmr_catalog_t *c, int n)
{
	pthread_mutex_lock(&c->lock);
	c->done_files += n;
	if (c->done_files > c->total_files)
		c->total_files = c->done_files;
	pthread_mutex_unlock(&c->lock);
}

static void probe_day(job_t *j, jday_t *d)
{
	rmr_catalog_t *c = j->c;
	for (int i = 0; i < d->n && !aborted(c); i++) {
		jfile_t *f = &d->f[i];
		if (j->job == RMR_CAT_JOB_INDEX && f->old) {
			progress(c, 1);
			continue;
		}
		for (int w = 0; w < BUSY_WAITS && c->busy && c->busy(c->busy_ctx) && !aborted(c);
		     w++)
			usleep(20000);
		rmr_probe_t p;
		int r = rmr_probe_file(j->rootfd, f->rel, &p, probe_stop, c);
		if (r == -ECANCELED)
			return;
		name_t nm;
		if (parse_name(base_of(f->rel), &nm))
			f->name_us = name_utc_us(d->key, &nm);
		if (r == 0) {
			f->state = PR_OK;
			f->media_us = p.media_us;
			f->first_utc_us = p.first_utc_us;
			f->last_utc_us = p.last_utc_us;
		} else if (r == 1) {
			f->state = PR_UNPLAYABLE;
			j->rep.skipped++;
			if (j->skip_logged++ < SKIP_LOG_MAX)
				RSS_WARN("catalog: skipped %s: no playable recording in it",
					 f->rel);
		} else if (r != -ENOENT) { /* gone meanwhile: nothing to say */
			f->state = PR_ERROR;
			j->rep.errors++;
			RSS_WARN("catalog: %s: %s", f->rel, strerror(-r));
		}
		progress(c, 1);
		usleep(FILE_GAP_US);
	}
}

/* ── Lines from files ── */

/* Is a start consistent with the name's local time, whatever the zone
 * was then? Offsets are whole quarter hours. */
static bool fits_name(int64_t start_us, int64_t name_us)
{
	int64_t d = start_us - name_us;
	if (d > 27 * 3600 * S_US || d < -27 * 3600 * S_US)
		return false;
	int64_t r = d % (900 * S_US);
	if (r < 0)
		r += 900 * S_US;
	return r <= 5 * S_US || r >= 895 * S_US;
}

/* Does a line agree with its file? Then a rebuild keeps it: what rmr
 * wrote at the close is finer than anything read back. */
static bool line_is_sound(const jfile_t *f, const rmr_cat_line_t *l, const name_t *nm,
			  int64_t name_us)
{
	rmr_cat_kind_t kind = kind_of(f->rel);
	if (l->size != f->size || l->kind != kind || strcmp(l->tag, nm->tag))
		return false;
	if (f->first_utc_us) {
		int64_t d = l->start_us - f->first_utc_us;
		/* a timelapse opens up to an interval before its first sample */
		int64_t early = kind == RMR_CAT_TIMELAPSE ? 86400 * S_US : 10 * S_US;
		if (d > 10 * S_US || d < -early)
			return false;
	} else if (name_us && !fits_name(l->start_us, name_us)) {
		return false;
	}
	if (kind == RMR_CAT_TIMELAPSE) { /* wall time, not playing time */
		int64_t span =
			f->first_utc_us && f->last_utc_us ? f->last_utc_us - f->first_utc_us : 0;
		return l->length_us <= 7 * 86400 * S_US && l->length_us >= span - 10 * S_US;
	}
	int64_t d = l->length_us - f->media_us;
	return d <= 15 * S_US && d >= -15 * S_US;
}

static const char *stream_of(const rmr_catalog_t *c, const char *tag)
{
	for (int i = 0; i < c->ntracks; i++)
		if (!strcmp(c->tracks[i].tag, tag))
			return c->tracks[i].ring;
	return "unknown";
}

/* The line a file gives, on the heap, or NULL */
static char *derive_line(const rmr_catalog_t *c, const jfile_t *f, const rmr_cat_line_t *old,
			 const name_t *nm, int64_t name_us)
{
	rmr_cat_kind_t kind = kind_of(f->rel);
	int64_t start = f->first_utc_us;
	if (!start && old && name_us && fits_name(old->start_us, name_us))
		start = old->start_us;
	if (!start)
		start = name_us;
	if (!start)
		start = f->mtime_us - f->media_us;
	if (start < 0)
		start = 0;
	int64_t length = f->media_us;
	if (kind == RMR_CAT_TIMELAPSE) {
		if (f->first_utc_us && f->last_utc_us >= f->first_utc_us)
			length = f->last_utc_us - f->first_utc_us;
		else
			length = f->mtime_us - start; /* the last write */
		if (length < 0 || length > 7 * 86400 * S_US)
			length = 0;
	}
	char line[CAT_LINE];
	int n = snprintf(line, sizeof(line), "%lld %lld %llu %s %s %s %s", (long long)start,
			 (long long)length, f->size, cat_kind_name(kind),
			 old ? old->stream : stream_of(c, nm->tag), nm->tag[0] ? nm->tag : "-",
			 f->rel);
	return n > 0 && (size_t)n < sizeof(line) ? strdup(line) : NULL;
}

/* ── Writing a day ── */

typedef struct {
	long long start;
	char *line;
} out_t;

static int out_cmp(const void *a, const void *b)
{
	const out_t *x = a, *y = b;
	if (x->start != y->start)
		return x->start < y->start ? -1 : 1;
	return strcmp(x->line, y->line);
}

typedef struct {
	char *buf; /* the new day file */
	size_t len;
	int added, fixed, removed;
	strs_t missing; /* files left with no line: unreadable */
} composed_t;

/* Lock held: what rmr did to the day so far, copied */
static int snap_take(rmr_catalog_t *c, const char *key, snap_t *s)
{
	memset(s, 0, sizeof(*s));
	for (int i = 0; i < c->ev.nwritten; i++)
		if (strs_add(&s->written, c->ev.written[i].line) != 0)
			return -1;
	for (int i = 0; i < c->ev.removed.n; i++)
		if (strs_add(&s->removed, c->ev.removed.v[i]) != 0)
			return -1;
	for (cat_hold_t *h = c->holds; h; h = h->next) {
		char rel[CAT_PATH], k[CAT_KEY];
		cat_rel_of(c, h->path, rel, sizeof(rel));
		cat_day_key(rel, k, sizeof(k));
		if (!strcmp(k, key) && strs_add(&s->held, rel) != 0)
			return -1;
	}
	s->lost = c->ev.lost.n != 0;
	s->seq = c->ev.seq;
	return 0;
}

static void snap_free(snap_t *s)
{
	strs_free(&s->written);
	strs_free(&s->removed);
	strs_free(&s->held);
}

/* The day file as it should be, from the files, the day file as read and
 * what rmr did since (s): 0, or -1 (no memory) */
static int compose(job_t *j, const jday_t *d, const snap_t *s, composed_t *out)
{
	rmr_catalog_t *c = j->c;
	memset(out, 0, sizeof(*out));
	int max = d->n + d->others.n + d->events.n + s->written.n;
	out_t *v = max ? calloc((size_t)max, sizeof(*v)) : NULL;
	strs_t written = {0}; /* paths */
	int n = 0, kept = 0, ret = -1;
	bool left = false; /* a file with no line is not where it was listed */
	rmr_cat_line_t p;

	if (max && !v)
		return -1;
	for (int i = 0; i < s->written.n; i++)
		if (cat_parse_line(s->written.v[i], &p) && strs_add(&written, p.path) != 0)
			goto done;

	for (int i = 0; i < d->n; i++) {
		const jfile_t *f = &d->f[i];
		if (in_list(&s->removed, f->rel))
			continue;
		if (in_list(&written, f->rel)) {
			kept += f->old != NULL;
			continue;
		}
		/* opened under this name since the listing (a lock): its close
		 * writes the line */
		if (in_list(&s->held, f->rel) && !f->old)
			continue;
		name_t nm;
		rmr_cat_line_t old;
		if (!parse_name(base_of(f->rel), &nm))
			continue;
		int64_t name_us = f->name_us;
		bool has_old = f->old && cat_parse_line(f->old, &old);
		bool keep =
			has_old && (j->job == RMR_CAT_JOB_INDEX || f->state == PR_ERROR ||
				    f->state == PR_UNREAD ||
				    (f->state == PR_OK && line_is_sound(f, &old, &nm, name_us)));
		char *line = NULL;
		if (keep) {
			line = strdup(f->old);
			kept++;
			if (!line)
				goto done;
		} else if (f->state == PR_OK) {
			line = derive_line(c, f, has_old ? &old : NULL, &nm, name_us);
			if (!line)
				goto done;
			if (has_old) {
				kept++; /* replaced, not dropped */
				out->fixed += strcmp(line, f->old) != 0;
			} else {
				out->added++;
			}
		} else if (f->state == PR_ERROR) {
			if (strs_add(&out->missing, f->rel) != 0)
				goto done;
		} else if (f->state == PR_UNREAD) {
			left = true;
		} /* else unplayable */
		if (line)
			v[n++].line = line;
	}
	for (int i = 0; i < d->others.n; i++) {
		if (!cat_parse_line(d->others.v[i], &p) || in_list(&s->removed, p.path))
			continue;
		if (in_list(&written, p.path)) {
			kept++;
			continue;
		}
		if (!(v[n].line = strdup(d->others.v[i])))
			goto done;
		n++;
		kept++;
	}
	for (int i = 0; i < s->written.n; i++) {
		if (cat_is_event_line(s->written.v[i]))
			continue;
		if (!(v[n].line = strdup(s->written.v[i])))
			goto done;
		n++;
	}
	/* Events, read and written since: kept while the day keeps a file
	 * line, or has a file with none yet (one rmr has open or closing, one
	 * passed over, one that could not be read, one that got none since, one
	 * that left and rmr has not noted yet why: a lock or a delete), or may
	 * still get one or lie in the day before's (near) */
	if (n || s->held.n || s->lost || left || d->passed || out->missing.n || d->near) {
		for (int i = 0; i < d->events.n; i++) {
			if (in_list(&s->written, d->events.v[i]))
				continue;
			if (!(v[n].line = strdup(d->events.v[i])))
				goto done;
			n++;
			kept++;
		}
		for (int i = 0; i < s->written.n; i++) {
			if (!cat_is_event_line(s->written.v[i]))
				continue;
			kept += in_list(&d->events, s->written.v[i]);
			if (!(v[n].line = strdup(s->written.v[i])))
				goto done;
			n++;
		}
	}
	out->removed = d->raw > kept ? d->raw - kept : 0;

	size_t len = 0;
	for (int i = 0; i < n; i++) {
		v[i].start = strtoll(v[i].line, NULL, 10);
		len += strlen(v[i].line) + 1;
	}
	if (n > 1)
		qsort(v, (size_t)n, sizeof(*v), out_cmp);
	out->buf = malloc(len + 1);
	if (!out->buf)
		goto done;
	for (int i = 0; i < n; i++) {
		size_t l = strlen(v[i].line);
		memcpy(out->buf + out->len, v[i].line, l);
		out->buf[out->len + l] = '\n';
		out->len += l + 1;
	}
	ret = 0;
done:
	for (int i = 0; i < max; i++)
		free(v[i].line);
	free(v);
	strs_free(&written);
	if (ret) {
		free(out->buf);
		out->buf = NULL;
		strs_free(&out->missing);
	}
	return ret;
}

static bool same_content(int dfd, const char *name, const char *buf, size_t len)
{
	int fd = cat_open(dfd, name, O_RDONLY);
	if (fd < 0)
		return errno == ENOENT && !len;
	struct stat st;
	bool same = len && fstat(fd, &st) == 0 && (size_t)st.st_size == len;
	char b[1024];
	size_t at = 0;
	while (same && at < len) {
		ssize_t n = read(fd, b, sizeof(b));
		if (n <= 0 || (size_t)n > len - at || memcmp(b, buf + at, (size_t)n))
			break;
		at += (size_t)n;
	}
	close(fd);
	return same && at == len;
}

static int write_all(int fd, const char *buf, size_t len)
{
	size_t at = 0;
	while (at < len) {
		ssize_t n = write(fd, buf + at, len - at);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		at += (size_t)n;
	}
	return 0;
}

/* A new file name in index/, written and flushed */
static int write_new(int dfd, const char *name, const char *buf, size_t len)
{
	int fd = cat_open(dfd, name, O_WRONLY | O_EXCL);
	if (fd < 0)
		return -1;
	int ret = write_all(fd, buf, len) == 0 && fsync(fd) == 0 ? 0 : -1;
	if (close(fd) != 0)
		ret = -1;
	if (ret)
		unlinkat(dfd, name, 0);
	return ret;
}

/* "/mnt/a\040b" as "/mnt/a b": mountinfo's escapes, in place */
static void unescape(char *s)
{
	char *o = s;
	for (; *s; s++) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' && s[2] >= '0' && s[2] <= '7' &&
		    s[3] >= '0' && s[3] <= '7') {
			*o++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0'));
			s += 3;
		} else {
			*o++ = *s;
		}
	}
	*o = '\0';
}

/* The mount a root is on: of the mounts of its device, the one whose
 * mount point is the longest prefix of the root's real path (the last
 * one listed, when mounts are stacked). 0 when none is found. */
static int mount_id(const char *root, dev_t dev)
{
	char real[PATH_MAX], line[1024];
	if (!realpath(root, real))
		return 0;
	FILE *f = fopen("/proc/self/mountinfo", "re");
	if (!f)
		return 0;
	int id = 0;
	size_t best = 0;
	while (fgets(line, sizeof(line), f)) {
		int mid, pid;
		unsigned ma, mi;
		char mroot[256], mp[512];
		if (sscanf(line, "%d %d %u:%u %255s %511s", &mid, &pid, &ma, &mi, mroot, mp) != 6 ||
		    makedev(ma, mi) != dev)
			continue;
		unescape(mp);
		size_t n = strlen(mp);
		bool under =
			!strcmp(mp, "/") || (!strncmp(real, mp, n) && (real[n] == '/' || !real[n]));
		if (under && n >= best) {
			best = n;
			id = mid;
		}
	}
	fclose(f);
	return id;
}

/* The filesystem at root now; -1 when the root is not a folder */
static int fs_id(const char *root, cat_fs_id_t *out)
{
	struct stat st;
	if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode))
		return -1;
	*out = (cat_fs_id_t){st.st_dev, st.st_ino, mount_id(root, st.st_dev)};
	return 0;
}

static bool fs_same(const cat_fs_id_t *a, const cat_fs_id_t *b)
{
	return a->dev == b->dev && a->ino == b->ino && a->mnt == b->mnt;
}

/* The card the job started on, still at the root: a card pulled leaves an
 * empty mount point, where every file looks deleted. Another card put in
 * its place is a stop too; the job's own I/O is on the first one's
 * folder, whatever the root's path names now. */
static bool root_same(const job_t *j)
{
	cat_fs_id_t now;
	return fs_id(j->c->root, &now) == 0 && fs_same(&now, &j->id);
}

/* c->append held: the lines rmr appended to the day since s was taken
 * went to the file that the rename has just replaced. Append them to the
 * new one, in one write. */
static void carry_late_lines(rmr_catalog_t *c, int dfd, const char *name, const snap_t *s)
{
	strs_t late = {0};
	size_t len = 0;
	pthread_mutex_lock(&c->lock);
	for (int i = 0; i < c->ev.nwritten; i++)
		if (c->ev.written[i].seq > s->seq && strs_add(&late, c->ev.written[i].line) == 0)
			len += strlen(c->ev.written[i].line) + 1;
	pthread_mutex_unlock(&c->lock);
	char *buf = len ? malloc(len) : NULL;
	size_t at = 0;
	for (int i = 0; buf && i < late.n; i++) {
		size_t l = strlen(late.v[i]);
		memcpy(buf + at, late.v[i], l);
		buf[at + l] = '\n';
		at += l + 1;
	}
	int fd = -1;
	if (len && (!buf || (fd = cat_open(dfd, name, O_WRONLY | O_CREAT | O_APPEND)) < 0 ||
		    write_all(fd, buf, len) != 0)) {
		RSS_WARN("catalog: %s: %d lines written during the job lost", name, late.n);
		pthread_mutex_lock(&c->lock);
		for (int i = 0; i < late.n; i++) {
			rmr_cat_line_t p;
			if (cat_parse_line(late.v[i], &p))
				cat_mark_unindexed_locked(c, p.path);
		}
		pthread_mutex_unlock(&c->lock);
	}
	if (fd >= 0)
		close(fd);
	free(buf);
	strs_free(&late);
}

/* A folder where the day file goes: an empty one is removed, one with
 * files in it stays and fails the day. 0 when the name is free for the
 * rename. Not under c->append: the appends refuse a folder anyway. */
static int folder_in_the_way(int dfd, const char *name)
{
	struct stat st;
	if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode))
		return 0;
	return unlinkat(dfd, name, AT_REMOVEDIR);
}

/* Put the day file in place. 0, or -1 with the old one left */
static int commit_day(job_t *j, const jday_t *d)
{
	rmr_catalog_t *c = j->c;
	char name[CAT_KEY + 8], tmp[CAT_KEY + 16];
	cat_day_name(d->key, name, sizeof(name));
	snprintf(tmp, sizeof(tmp), "%s.new", name);

	snap_t s;
	composed_t o = {0};
	pthread_mutex_lock(&c->lock);
	int ret = snap_take(c, d->key, &s);
	pthread_mutex_unlock(&c->lock);
	if (ret == 0)
		ret = compose(j, d, &s, &o);
	int dfd = ret == 0 ? job_dir(j, true) : -1;
	if (dfd < 0 || !root_same(j))
		ret = -1;
	bool wrote = false;
	if (ret == 0 && !aborted(c) && !same_content(dfd, name, o.buf, o.len)) {
		if (o.len && write_new(dfd, tmp, o.buf, o.len) != 0) {
			RSS_WARN("catalog: %s/%s: %s", c->dir, tmp, strerror(errno));
			ret = -1;
		} else if (aborted(c)) {
			/* stopping: the day stays as it is */
		} else if (!root_same(j)) {
			ret = -1;
		} else if (folder_in_the_way(dfd, name) != 0) {
			RSS_WARN("catalog: %s/%s is a folder with files in it, day left as it is",
				 c->dir, name);
			ret = -1;
		} else {
			pthread_mutex_lock(&c->append);
			if (o.len)
				ret = renameat(dfd, tmp, dfd, name);
			else if (unlinkat(dfd, name, 0) != 0 && errno != ENOENT)
				ret = -1;
			if (ret == 0)
				carry_late_lines(c, dfd, name, &s);
			pthread_mutex_unlock(&c->append);
			wrote = ret == 0;
		}
		if (!wrote && o.len)
			unlinkat(dfd, tmp, 0);
	}
	if (wrote) {
		fsync(dfd); /* the rename */
		j->rep.days++;
		j->rep.added += o.added;
		j->rep.fixed += o.fixed;
		j->rep.removed += o.removed;
	}
	if (ret == 0 && !aborted(c))
		day_done(c, d->key, &o.missing, false);
	if (dfd >= 0)
		close(dfd);
	free(o.buf);
	strs_free(&o.missing);
	snap_free(&s);
	return ret;
}

/* ── The skipped files, kept across restarts ── */

#define SKIPS_NAME "skipped.lst"

/* Read with no lock held, then swapped in: the read is card I/O */
static void skips_load(job_t *j)
{
	rmr_catalog_t *c = j->c;
	char line[CAT_LINE];
	int dfd = job_dir(j, false);
	FILE *f = dfd >= 0 ? cat_fopen_read(dfd, SKIPS_NAME) : NULL;
	if (dfd >= 0)
		close(dfd);
	strs_t rels = {0};
	unsigned long long *sizes = NULL;
	int cap = 0;
	while (f && rels.n < SKIPS_MAX && cat_next_line(f, line, sizeof(line), NULL)) {
		char *end;
		unsigned long long size = strtoull(line, &end, 10);
		if (end == line || *end != ' ' || !end[1])
			continue;
		if (rels.n == cap) {
			int nc = cap ? cap * 2 : 64;
			unsigned long long *ns = realloc(sizes, (size_t)nc * sizeof(*ns));
			if (!ns)
				break;
			sizes = ns;
			cap = nc;
		}
		sizes[rels.n] = size;
		if (strs_add(&rels, end + 1) != 0)
			break;
	}
	if (f)
		fclose(f);
	pthread_mutex_lock(&c->lock);
	while (c->nskips)
		cat_skip_drop_locked(c, 0);
	for (int i = 0; i < rels.n; i++)
		cat_skip_add_locked(c, rels.v[i], sizes[i]);
	pthread_mutex_unlock(&c->lock);
	free(sizes);
	strs_free(&rels);
}

static void skips_save(job_t *j)
{
	rmr_catalog_t *c = j->c;
	pthread_mutex_lock(&c->lock);
	size_t len = 0, at = 0;
	for (int i = 0; i < c->nskips; i++)
		len += strlen(c->skips[i].rel) + 24;
	char *buf = len ? malloc(len) : NULL;
	for (int i = 0; buf && i < c->nskips; i++)
		at += (size_t)snprintf(buf + at, len - at, "%llu %s\n", c->skips[i].size,
				       c->skips[i].rel);
	pthread_mutex_unlock(&c->lock);
	int dfd = job_dir(j, len != 0);
	if (dfd >= 0 && !len)
		unlinkat(dfd, SKIPS_NAME, 0);
	else if (dfd >= 0 && buf && !same_content(dfd, SKIPS_NAME, buf, at) &&
		 write_new(dfd, SKIPS_NAME ".new", buf, at) == 0 &&
		 renameat(dfd, SKIPS_NAME ".new", dfd, SKIPS_NAME) != 0)
		unlinkat(dfd, SKIPS_NAME ".new", 0);
	if (dfd >= 0)
		close(dfd);
	free(buf);
}

/* A processed day's skips are what was found now */
static void skips_of_day(job_t *j, const jday_t *d)
{
	rmr_catalog_t *c = j->c;
	bool changed = false;
	pthread_mutex_lock(&c->lock);
	for (int i = c->nskips - 1; i >= 0; i--) {
		char key[CAT_KEY];
		cat_day_key(c->skips[i].rel, key, sizeof(key));
		if (!strcmp(key, d->key)) {
			cat_skip_drop_locked(c, i);
			changed = true;
		}
	}
	for (int i = 0; i < d->n && c->nskips < SKIPS_MAX; i++)
		if (d->f[i].state == PR_UNPLAYABLE &&
		    cat_skip_add_locked(c, d->f[i].rel, d->f[i].size) == 0)
			changed = true;
	pthread_mutex_unlock(&c->lock);
	if (changed)
		skips_save(j);
}

/* ── The days ── */

static int key_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Every day with a folder in a tree, and, for the jobs, with a day file */
static int list_keys(job_t *j, strs_t *keys)
{
	for (int i = 0; i <= TREES; i++) {
		bool idx = i == TREES;
		DIR *dir = NULL;
		int dfd = idx ? job_dir(j, false)
			      : openat(j->rootfd, *trees[i].dir ? trees[i].dir : ".",
				       O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (dfd >= 0 && !(dir = fdopendir(dfd))) {
			int err = errno;
			close(dfd);
			errno = err;
		}
		if (!dir) {
			/* no index/, or a link in its place: no day files */
			if (errno == ENOENT || errno == ENOTDIR || (idx && errno == ELOOP))
				continue;
			return -1;
		}
		struct dirent *e;
		while ((errno = 0, e = readdir(dir)) != NULL) {
			size_t len = strlen(e->d_name);
			char key[CAT_KEY];
			if (idx ? len != 14 || strcmp(e->d_name + 10, ".idx") : len != 10)
				continue;
			if (!cat_is_day(e->d_name, 10))
				continue;
			snprintf(key, sizeof(key), "%.10s", e->d_name);
			if (!in_list(keys, key) && (keys->n >= DAYS_MAX || strs_add(keys, key))) {
				closedir(dir);
				return -1;
			}
		}
		int err = errno;
		closedir(dir);
		if (err)
			return -1;
	}
	if (keys->n > 1)
		qsort(keys->v, (size_t)keys->n, sizeof(*keys->v), key_cmp);
	return 0;
}

/* Leftovers of a job cut short. Only this thread writes *.new. */
static void remove_leftovers(const job_t *j)
{
	int dfd = job_dir(j, false);
	int lfd = dfd >= 0 ? dup(dfd) : -1;
	DIR *dir = lfd >= 0 ? fdopendir(lfd) : NULL;
	if (!dir && lfd >= 0)
		close(lfd);
	struct dirent *e;
	while (dir && (e = readdir(dir)) != NULL) {
		size_t len = strlen(e->d_name);
		if (len > 4 && !strcmp(e->d_name + len - 4, ".new"))
			remove_name(dfd, e->d_name); /* a link goes, not what it names */
	}
	if (dir)
		closedir(dir);
	if (dfd >= 0)
		close(dfd);
}

static rmr_cat_result_t run_days(job_t *j, const strs_t *keys)
{
	rmr_catalog_t *c = j->c;
	bool failed = false;

	if (j->job != RMR_CAT_JOB_SCAN) {
		int total = 0;
		for (int i = 0; i < keys->n && !aborted(c); i++) {
			jday_t d = {0};
			if (list_day(j, &d, keys->v[i]) == 0)
				total += d.n;
			day_free(&d);
		}
		pthread_mutex_lock(&c->lock);
		c->total_files = total;
		pthread_mutex_unlock(&c->lock);
	}

	for (int i = 0; i < keys->n && !aborted(c); i++) {
		jday_t d;
		if (!root_same(j))
			return RMR_CAT_FAILED;
		int64_t day = day_number(keys->v[i]);
		if (survey_day(j, &d, keys->v[i]) != 0) {
			j->rec_day = day; /* it may have one */
			/* what cannot be read is not rewritten */
			RSS_WARN("catalog: day %s could not be read, left as it is", keys->v[i]);
			j->rep.errors++;
			failed = true;
			day_free(&d);
			continue;
		}
		strs_t missing = {0};
		/* A recording goes to the day its file was opened, an event to
		 * the day of its start: the day's first recording may be still
		 * to come, or the day before's last one run into it. */
		d.near = day >= today() || day == j->rec_day + 1;
		/* a day file whose recordings are all gone (retention): no
		 * file in any tree, and no line names one that exists. One of
		 * events alone, near a recording, is as it should be. */
		bool none = !d.n && !d.passed && !d.others.n;
		bool gone = none && d.raw && !(d.near && d.raw == d.events.n);
		if (!none)
			j->rec_day = day;
		if (count_missing(j, &d, &missing) < 0) {
			j->rep.errors++;
			failed = true;
		} else if (j->job == RMR_CAT_JOB_SCAN ||
			   (j->job == RMR_CAT_JOB_INDEX && !missing.n && !gone)) {
			day_done(c, d.key, &missing, gone);
			if (j->job == RMR_CAT_JOB_INDEX)
				progress(c, d.n);
		} else {
			probe_day(j, &d);
			if (!aborted(c)) {
				if (commit_day(j, &d) == 0) {
					skips_of_day(j, &d);
				} else {
					/* as a day that cannot be read: left, and
					 * the job goes on to the next */
					RSS_WARN("catalog: day %s could not be written, left as it "
						 "is",
						 d.key);
					j->rep.errors++;
					failed = true;
				}
			}
		}
		strs_free(&missing);
		day_free(&d);
	}
	return failed ? RMR_CAT_FAILED : RMR_CAT_OK;
}

static rmr_cat_result_t run_job(job_t *j)
{
	rmr_catalog_t *c = j->c;
	/* the root's folder, held for the whole job: a card put in the
	 * slot meanwhile is another folder, and never written by this job */
	j->rootfd = open(c->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	struct stat st;
	if (j->rootfd < 0 || fstat(j->rootfd, &st) != 0 || fs_id(c->root, &j->id) != 0 ||
	    st.st_dev != j->id.dev || st.st_ino != j->id.ino) {
		if (j->rootfd >= 0)
			close(j->rootfd);
		return RMR_CAT_FAILED;
	}
	remove_leftovers(j);
	skips_load(j);

	strs_t keys = {0};
	rmr_cat_result_t res = RMR_CAT_FAILED;
	if (list_keys(j, &keys) == 0) {
		/* days no longer on the card are not unindexed */
		pthread_mutex_lock(&c->lock);
		for (int i = c->ndays - 1; i >= 0; i--)
			if (!in_list(&keys, c->days[i].key))
				cat_day_drop_locked(c, i);
		for (int i = c->gone.n - 1; i >= 0; i--)
			if (!in_list(&keys, c->gone.v[i]))
				strs_drop(&c->gone, i);
		pthread_mutex_unlock(&c->lock);
		res = run_days(j, &keys);
	}
	strs_free(&keys);
	close(j->rootfd);

	bool same = root_same(j); /* not under the lock: a stat of the card */
	pthread_mutex_lock(&c->lock);
	c->ev.key[0] = '\0';
	cat_ev_clear_locked(c);
	/* the counts are known only when every day was read */
	if (!aborted(c) && same) {
		c->scanned = res == RMR_CAT_OK;
		c->scan_failed = res != RMR_CAT_OK;
		c->scan_id = j->id;
	}
	pthread_mutex_unlock(&c->lock);
	return __atomic_load_n(&c->stop, __ATOMIC_RELAXED) ? RMR_CAT_STOPPED : res;
}

/* Whether a recording of the day is left in the folder (rel_dir, under
 * the root), looking one hour folder down; an error is taken for yes */
static bool files_left(int rootfd, const char *rel_dir, bool hours)
{
	int fd = openat(rootfd, rel_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	DIR *dir = fd >= 0 ? fdopendir(fd) : NULL;
	if (!dir) {
		int err = errno;
		if (fd >= 0)
			close(fd);
		return !(err == ENOENT || err == ENOTDIR);
	}
	bool left = false;
	struct dirent *e;
	name_t nm;
	while (!left && (e = readdir(dir))) {
		if (e->d_name[0] == '.')
			continue;
		if (hours && strlen(e->d_name) == 2 && two(e->d_name) >= 0) {
			char rel[CAT_PATH];
			snprintf(rel, sizeof(rel), "%s/%s", rel_dir, e->d_name);
			left = files_left(rootfd, rel, false);
		} else {
			left = parse_name(e->d_name, &nm);
		}
	}
	closedir(dir);
	return left;
}

/* Lock not held. Retention deleted from these days: a day with no
 * recording left in any tree, whose day file is there, is noted gone,
 * and the automatic index removes its day file. Reads a folder only up
 * to its first recording. */
static void check_days(rmr_catalog_t *c, strs_t *keys)
{
	int rootfd = open(c->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (rootfd < 0) {
		strs_free(keys); /* no card to look at: none is gone */
		return;
	}
	for (int i = keys->n - 1; i >= 0; i--) {
		char name[CAT_KEY + 16];
		snprintf(name, sizeof(name), "index/%s.idx", keys->v[i]);
		/* fstatat, not faccessat: musl's with a flag needs faccessat2
		 * (Linux 5.8) and fails with EINVAL on older kernels */
		struct stat st;
		bool left = fstatat(rootfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0;
		for (int t = 0; t < TREES && !left; t++) {
			char rel[64];
			snprintf(rel, sizeof(rel), "%s%s", trees[t].dir, keys->v[i]);
			left = files_left(rootfd, rel, true);
		}
		if (left)
			strs_drop(keys, i);
	}
	close(rootfd);
}

static const char *const job_names[] = {"idle", "scan", "index", "rebuild"};

static void *job_thread(void *arg)
{
	rmr_catalog_t *c = arg;
	/* Behind everything else: this thread alone, on Linux */
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
#ifdef SYS_ioprio_set
	syscall(SYS_ioprio_set, 1 /* this thread */, 0, 3 << 13 /* idle class */);
#endif
	pthread_mutex_lock(&c->lock);
	for (;;) {
		while (!c->want && !c->stop) {
			if (c->check.n) {
				strs_t keys = c->check;
				c->check = (strs_t){0};
				c->checking = true;
				pthread_mutex_unlock(&c->lock);
				check_days(c, &keys);
				pthread_mutex_lock(&c->lock);
				c->checking = false;
				for (int i = 0; i < keys.n; i++)
					if (!strs_has(&c->gone, keys.v[i]))
						strs_add(&c->gone, keys.v[i]);
				if (keys.n && c->auto_index && !c->want && !c->stop)
					c->want = RMR_CAT_JOB_INDEX;
				strs_free(&keys);
				continue;
			}
			int64_t left = c->recount_us ? c->recount_us - rss_timestamp_us() : 0;
			if (!c->recount_us) {
				pthread_cond_wait(&c->wake, &c->lock);
			} else if (left > 0) {
				struct timespec ts; /* c->wake waits on the monotonic clock */
				clock_gettime(CLOCK_MONOTONIC, &ts);
				ts.tv_sec += (time_t)(left / S_US);
				ts.tv_nsec += (long)(left % S_US) * 1000;
				if (ts.tv_nsec >= 1000000000) {
					ts.tv_sec++;
					ts.tv_nsec -= 1000000000;
				}
				pthread_cond_timedwait(&c->wake, &c->lock, &ts);
			} else {
				/* the files passed over as fresh are not any more */
				c->recount_us = 0;
				c->recounting = true;
				c->want = RMR_CAT_JOB_SCAN;
			}
		}
		if (c->stop)
			break;
		job_t j = {.c = c, .job = c->want, .rec_day = INT64_MIN};
		c->running = c->want;
		c->want = RMR_CAT_JOB_IDLE;
		c->done_files = c->total_files = 0;
		__atomic_store_n(&c->preempt, 0, __ATOMIC_RELAXED);
		pthread_mutex_unlock(&c->lock);

		j.rep.job = j.job;
		int64_t t0 = rss_timestamp_us();
		j.rep.result = run_job(&j);

		pthread_mutex_lock(&c->lock);
		c->running = RMR_CAT_JOB_IDLE;
		/* files with no line, found by a count that read every day: an
		 * index follows, on this thread, before anyone waits idle */
		if (j.job == RMR_CAT_JOB_SCAN && j.rep.result == RMR_CAT_OK && c->auto_index &&
		    (c->ndays || c->gone.n) && !c->want && !c->stop)
			c->want = RMR_CAT_JOB_INDEX;
		/* a file passed over as fresh is counted once it is not, by
		 * one more count (not one after each) */
		if (j.passed_fresh && !c->recounting && !c->recount_us)
			c->recount_us = rss_timestamp_us() + (int64_t)(c->fresh_s + 1) * S_US;
		if (j.job != RMR_CAT_JOB_SCAN) {
			c->last = j.rep;
			c->has_last = true;
			RSS_INFO("catalog %s: %s: %d days written, %d added, %d fixed, %d removed, "
				 "%d skipped, %d errors, %lld s",
				 job_names[j.job],
				 j.rep.result == RMR_CAT_OK	  ? "done"
				 : j.rep.result == RMR_CAT_FAILED ? "failed"
								  : "stopped",
				 j.rep.days, j.rep.added, j.rep.fixed, j.rep.removed, j.rep.skipped,
				 j.rep.errors, (long long)((rss_timestamp_us() - t0) / S_US));
		}
		pthread_cond_broadcast(&c->idle);
	}
	c->want = RMR_CAT_JOB_IDLE;
	pthread_cond_broadcast(&c->idle);
	pthread_mutex_unlock(&c->lock);
	return NULL;
}

void rmr_catalog_add_track(rmr_catalog_t *c, const char *ring, const char *tag)
{
	if (!c || !ring || !*ring || c->ntracks >= RMR_MAX_TRACKS)
		return;
	rmr_stream_spec_t *s = &c->tracks[c->ntracks++];
	snprintf(s->ring, sizeof(s->ring), "%s", ring);
	snprintf(s->tag, sizeof(s->tag), "%s", tag ? tag : "");
}

void rmr_catalog_set_auto_index(rmr_catalog_t *c, bool on)
{
	if (!c)
		return;
	pthread_mutex_lock(&c->lock);
	c->auto_index = on;
	pthread_mutex_unlock(&c->lock);
}

void rmr_catalog_set_busy(rmr_catalog_t *c, bool (*busy)(void *ctx), void *ctx)
{
	if (!c)
		return;
	c->busy = busy;
	c->busy_ctx = ctx;
}

/* Lock held */
static int start_locked(rmr_catalog_t *c, rmr_cat_job_t job)
{
	bool busy = c->want >= RMR_CAT_JOB_INDEX || c->running >= RMR_CAT_JOB_INDEX;
	if (job == RMR_CAT_JOB_SCAN) {
		if (busy || c->want || c->running)
			return 0;
	} else if (busy) {
		return -EBUSY;
	}
	if (!c->thr_started) {
		pthread_attr_t ta;
		pthread_attr_init(&ta);
		pthread_attr_setstacksize(&ta, 256 * 1024);
		int err = pthread_create(&c->thr, &ta, job_thread, c);
		pthread_attr_destroy(&ta);
		if (err)
			return -err;
		c->thr_started = true;
	}
	c->want = job;
	c->recounting = false; /* asked for: its fresh files get a count */
	if (c->running == RMR_CAT_JOB_SCAN)
		__atomic_store_n(&c->preempt, 1, __ATOMIC_RELAXED);
	c->done_files = c->total_files = 0;
	pthread_cond_signal(&c->wake);
	return 0;
}

int rmr_catalog_job_start(rmr_catalog_t *c, rmr_cat_job_t job)
{
	if (!c || job <= RMR_CAT_JOB_IDLE || job > RMR_CAT_JOB_REBUILD)
		return -EINVAL;
	struct stat st;
	if (stat(c->root, &st) != 0 || !S_ISDIR(st.st_mode))
		return -ENOENT;
	pthread_mutex_lock(&c->lock);
	int r = start_locked(c, job);
	pthread_mutex_unlock(&c->lock);
	return r;
}

void rmr_catalog_job_wait(rmr_catalog_t *c)
{
	if (!c)
		return;
	pthread_mutex_lock(&c->lock);
	while (c->want || c->running)
		pthread_cond_wait(&c->idle, &c->lock);
	pthread_mutex_unlock(&c->lock);
}

void rmr_catalog_job_stop(rmr_catalog_t *c)
{
	if (!c)
		return;
	pthread_mutex_lock(&c->lock);
	if (!c->thr_started) {
		pthread_mutex_unlock(&c->lock);
		return;
	}
	__atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
	pthread_cond_signal(&c->wake);
	pthread_mutex_unlock(&c->lock);
	pthread_join(c->thr, NULL);
	pthread_mutex_lock(&c->lock);
	c->thr_started = false;
	c->stop = 0;
	c->recount_us = 0;
	pthread_mutex_unlock(&c->lock);
}

void rmr_catalog_status(rmr_catalog_t *c, rmr_cat_status_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!c)
		return;
	cat_fs_id_t now;
	bool there = fs_id(c->root, &now) == 0;
	pthread_mutex_lock(&c->lock);
	/* a card gone or changed: the counts were the other one's */
	if ((c->scanned || c->scan_failed) && (!there || !fs_same(&now, &c->scan_id))) {
		c->scanned = c->scan_failed = false;
		while (c->ndays)
			cat_day_drop_locked(c, 0);
		strs_free(&c->gone);
		strs_free(&c->check);
	}
	/* a count that failed is tried again by a job, not by every status */
	if (there && !c->scanned && !c->scan_failed)
		start_locked(c, RMR_CAT_JOB_SCAN);
	out->available = there;
	out->scanned = c->scanned;
	out->scan_failed = c->scan_failed;
	out->unindexed_days = c->ndays;
	for (int i = 0; i < c->ndays; i++) {
		out->unindexed_files += c->days[i].n;
		/* the latest days, kept in order: insert, the oldest falls off */
		const char *k = c->days[i].key;
		int at = out->nkeys;
		while (at > 0 && strcmp(out->unindexed_keys[at - 1], k) > 0)
			at--;
		if (out->nkeys == RMR_CAT_DAYS_LISTED) {
			out->keys_cut = true;
			if (at == 0)
				continue; /* older than every one listed */
			memmove(out->unindexed_keys[0], out->unindexed_keys[1],
				(size_t)(at - 1) * sizeof(out->unindexed_keys[0]));
			at--;
		} else {
			memmove(out->unindexed_keys[at + 1], out->unindexed_keys[at],
				(size_t)(out->nkeys - at) * sizeof(out->unindexed_keys[0]));
			out->nkeys++;
		}
		snprintf(out->unindexed_keys[at], sizeof(out->unindexed_keys[at]), "%s", k);
	}
	rmr_cat_job_t job = c->want ? c->want : c->running;
	if (job >= RMR_CAT_JOB_INDEX) {
		out->job = job;
		out->done_files = c->done_files;
		out->total_files = c->total_files;
	}
	out->has_last = c->has_last;
	out->last = c->last;
	pthread_mutex_unlock(&c->lock);
}
