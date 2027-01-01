/*
 * rmr_catalog.c -- text index of the recordings under one storage root
 *
 * {root}/index/YYYY-MM-DD.idx: one line per closed file, seven fields and
 * a newline, in one write(2) with O_APPEND:
 *
 *   start_us length_us size kind stream tag path
 *
 * kind is segment, clip or timelapse; tag is "-" when empty; path is the
 * file relative to root (absolute when it lies outside root) and is last,
 * so it may not hold a space. The day key is the YYYY-MM-DD folder in the
 * path (rmr's day folders), or "undated". CATALOG.md has the reader's
 * rules.
 *
 * An event (a mark with no file of its own) is a line of five fields or
 * more:
 *
 *   start_us length_us event stream value [key=value ...]
 *
 * in the day file of its start's local day. Its third field is not a
 * number, so a reader of file lines skips it.
 *
 * The recorder only appends. A delete writes nothing (a reader passes
 * over a line whose file is gone) and a lock appends the line again with
 * the new path. Only the jobs (rmr_reindex.c) rewrite a day file, put
 * together aside and renamed over it.
 *
 * Every file under index/ is opened through a descriptor of index/ that
 * is not a symbolic link, and is itself never one: the card can be
 * written by anyone who holds it.
 *
 * Threads: the close lines come from the io sync thread, deletes from the
 * storage cleanup thread, holds, locks and status from the main thread,
 * the events from a thread of theirs, and the jobs run on their own.
 * c->lock guards memory only and is never held over card I/O; c->append
 * orders the appends and a job's rename.
 */

#include "rmr_catalog_int.h"

#include "rmr_io.h"

#include <rss_common.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char *const kind_names[] = {"segment", "clip", "timelapse"};

#define EV_KINDS (sizeof(ev_names) / sizeof(ev_names[0]))

static const char *const ev_names[] = {"sound", "motion", "detect", "alert"};

/* c->append held */
static void fail_log(rmr_catalog_t *c, const char *what, int err)
{
	if (c->warned)
		return;
	c->warned = true;
	RSS_WARN("catalog %s: %s: %s; recording goes on without the catalog", c->root, what,
		 strerror(err));
}

int strs_add(strs_t *s, const char *str)
{
	if (s->n == s->cap) {
		int cap = s->cap ? s->cap * 2 : 16;
		char **v = realloc(s->v, (size_t)cap * sizeof(*v));
		if (!v)
			return -1;
		s->v = v;
		s->cap = cap;
	}
	char *d = strdup(str);
	if (!d)
		return -1;
	s->v[s->n++] = d;
	return 0;
}

void strs_drop(strs_t *s, int i)
{
	free(s->v[i]);
	s->v[i] = s->v[--s->n];
}

void strs_free(strs_t *s)
{
	for (int i = 0; i < s->n; i++)
		free(s->v[i]);
	free(s->v);
	*s = (strs_t){0};
}

void strs_take(strs_t *s, const char *str)
{
	for (int i = s->n - 1; i >= 0; i--)
		if (!strcmp(s->v[i], str))
			strs_drop(s, i);
}

bool strs_has(const strs_t *s, const char *str)
{
	for (int i = 0; i < s->n; i++)
		if (!strcmp(s->v[i], str))
			return true;
	return false;
}

static bool token_ok(const char *s)
{
	if (!s || !*s)
		return false;
	for (const char *p = s; *p; p++)
		if (isspace((unsigned char)*p))
			return false;
	return true;
}

/* The path relative to the root, or the path itself when it lies outside */
void cat_rel_of(const rmr_catalog_t *c, const char *path, char *out, size_t cap)
{
	size_t n = strlen(c->root);
	if (n && strncmp(path, c->root, n) == 0 && path[n] == '/') {
		const char *p = path + n;
		while (*p == '/')
			p++;
		snprintf(out, cap, "%s", p);
	} else {
		snprintf(out, cap, "%s", path);
	}
}

static bool under(const char *path, const char *dir)
{
	size_t n = strlen(dir);
	return n && !strncmp(path, dir, n) && path[n] == '/';
}

bool cat_path_ok(const rmr_catalog_t *c, const char *path)
{
	size_t n = strlen(path);
	if (n < 4 || strcmp(path + n - 4, ".mp4"))
		return false;
	/* one spelling per file: no empty, "." or ".." part */
	for (const char *s = path + (path[0] == '/');; s++) {
		size_t len = strcspn(s, "/");
		if (!len || (len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.'))
			return false;
		s += len;
		if (!*s)
			break;
	}
	if (path[0] != '/')
		return true;
	if (under(path, c->root))
		return true;
	for (int i = 0; i < c->nroots; i++)
		if (under(path, c->roots[i]))
			return true;
	return false;
}

bool cat_is_day(const char *s, size_t n)
{
	if (n != 10)
		return false;
	for (size_t i = 0; i < n; i++) {
		if (i == 4 || i == 7) {
			if (s[i] != '-')
				return false;
		} else if (!isdigit((unsigned char)s[i])) {
			return false;
		}
	}
	return true;
}

/* The day key of a relative path: its first YYYY-MM-DD folder */
void cat_day_key(const char *rel, char *out, size_t cap)
{
	const char *p = rel;
	for (;;) {
		size_t len = strcspn(p, "/");
		if (p[len] != '/')
			break;
		if (cat_is_day(p, len)) {
			snprintf(out, cap, "%.*s", (int)len, p);
			return;
		}
		p += len + 1;
	}
	snprintf(out, cap, "undated");
}

void cat_day_name(const char *key, char *out, size_t cap)
{
	snprintf(out, cap, "%s.idx", key);
}

const char *cat_kind_name(rmr_cat_kind_t k)
{
	return (unsigned)k <= RMR_CAT_TIMELAPSE ? kind_names[k] : NULL;
}

/* ── Files under index/ ── */

int cat_dir_open(const rmr_catalog_t *c, bool make)
{
	/* Only index/, never the root above it: with no card that would put
	 * the folder, and then the recordings, on the root filesystem.
	 * mkdir does not follow a link left in its place. */
	if (make)
		mkdir(c->dir, 0755);
	return open(c->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

int cat_open(int dfd, const char *name, int flags)
{
	struct stat st;
	if (flags & O_EXCL) {
		/* what is in the way goes: a file, a link, an empty folder */
		if (unlinkat(dfd, name, 0) != 0 && errno != ENOENT &&
		    (errno != EISDIR || unlinkat(dfd, name, AT_REMOVEDIR) != 0))
			return -1;
		flags |= O_CREAT;
	} else if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
		/* nothing but a regular file is opened: not a link, and not a
		 * device, whose open would run its driver */
		if (!S_ISREG(st.st_mode)) {
			errno = S_ISLNK(st.st_mode) ? ELOOP : EINVAL;
			return -1;
		}
	} else if (errno != ENOENT || !(flags & O_CREAT)) {
		return -1;
	}
	/* O_NOFOLLOW, and the type checked again on the descriptor: the name
	 * can change in between. O_NONBLOCK: a FIFO put there meanwhile does
	 * not hang the open. */
	int fd = openat(dfd, name, flags | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	bool writes = (flags & O_ACCMODE) != O_RDONLY;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || (writes && st.st_nlink != 1)) {
		close(fd);
		errno = EINVAL;
		return -1;
	}
	return fd;
}

FILE *cat_fopen_read(int dfd, const char *name)
{
	int fd = cat_open(dfd, name, O_RDONLY);
	if (fd < 0)
		return NULL;
	FILE *f = fdopen(fd, "rb");
	if (!f)
		close(fd);
	return f;
}

/* ── Lines ── */

/* One space-separated field of at most cap - 1 bytes */
static bool take_field(const char **s, char *out, size_t cap)
{
	const char *p = *s;
	while (*p == ' ')
		p++;
	size_t n = strcspn(p, " ");
	if (!n || n >= cap)
		return false;
	memcpy(out, p, n);
	out[n] = '\0';
	*s = p + n;
	return true;
}

static bool take_number(const char **s, unsigned long long max, unsigned long long *out)
{
	char f[24];
	if (!take_field(s, f, sizeof(f)) || !isdigit((unsigned char)f[0]))
		return false;
	char *end;
	errno = 0;
	*out = strtoull(f, &end, 10);
	return !*end && errno != ERANGE && *out <= max;
}

/* A complete line, no newline, or false */
bool cat_parse_line(const char *line, rmr_cat_line_t *p)
{
	unsigned long long start, length, size;
	char kind[16], tag[64];
	const char *s = line;
	if (!take_number(&s, INT64_MAX, &start) || !take_number(&s, INT64_MAX, &length) ||
	    !take_number(&s, UINT64_MAX, &size) || !take_field(&s, kind, sizeof(kind)) ||
	    !take_field(&s, p->stream, sizeof(p->stream)) || !take_field(&s, tag, sizeof(tag)) ||
	    !take_field(&s, p->path, sizeof(p->path)) || s[strspn(s, " ")])
		return false;
	int k = -1;
	for (int i = 0; i <= RMR_CAT_TIMELAPSE; i++)
		if (!strcmp(kind, kind_names[i]))
			k = i;
	if (k < 0)
		return false;
	p->start_us = (long long)start;
	p->length_us = (long long)length;
	p->size = size;
	p->kind = (rmr_cat_kind_t)k;
	snprintf(p->tag, sizeof(p->tag), "%s", strcmp(tag, "-") ? tag : "");
	return true;
}

static bool take_int(const char **s, long long min, long long max, long long *out)
{
	char f[24];
	if (!take_field(s, f, sizeof(f)))
		return false;
	const char *d = f[0] == '-' ? f + 1 : f;
	if (!isdigit((unsigned char)*d))
		return false;
	char *end;
	errno = 0;
	*out = strtoll(f, &end, 10);
	return !*end && errno != ERANGE && *out >= min && *out <= max;
}

/* The form of an event's name and of an extra's key */
static bool word_ok(const char *s, size_t n)
{
	if (!n || !(s[0] >= 'a' && s[0] <= 'z'))
		return false;
	for (size_t i = 1; i < n; i++)
		if (!(s[i] >= 'a' && s[i] <= 'z') && !(s[i] >= '0' && s[i] <= '9') && s[i] != '_' &&
		    s[i] != '-')
			return false;
	return true;
}

int rmr_cat_event_kind(const char *name)
{
	for (size_t i = 0; name && i < EV_KINDS; i++)
		if (!strcmp(name, ev_names[i]))
			return (int)i;
	return -1;
}

/* Any well-formed event, one this rmr does not write included: no
 * recording holds an event, so one a job drops is gone. */
bool cat_is_event_line(const char *line)
{
	unsigned long long start, length;
	long long value;
	char kind[16], stream[64], extra[CAT_LINE];
	const char *s = line;
	for (const char *p = line; *p; p++)
		if (iscntrl((unsigned char)*p))
			return false;
	if (!take_number(&s, INT64_MAX, &start) || !take_number(&s, INT64_MAX, &length) ||
	    !take_field(&s, kind, sizeof(kind)) || !word_ok(kind, strlen(kind)) ||
	    !take_field(&s, stream, sizeof(stream)) || !take_int(&s, INT32_MIN, INT32_MAX, &value))
		return false;
	if (!strcmp(kind, ev_names[RMR_CAT_EV_SOUND]) && (value < -120 || value > 0))
		return false;
	while (s[strspn(s, " ")]) {
		if (!take_field(&s, extra, sizeof(extra)))
			return false;
		size_t n = strcspn(extra, "=");
		if (!word_ok(extra, n) || extra[n] != '=' || !extra[n + 1])
			return false;
	}
	return true;
}

/* A line with no newline is torn and is not returned */
bool cat_next_line(FILE *f, char *out, size_t cap, int *bad)
{
	size_t n = 0;
	bool skip = false;
	int ch;
	while ((ch = getc(f)) != EOF) {
		if (ch == '\n') {
			if (!skip && n) {
				out[n] = '\0';
				return true;
			}
			if (bad)
				(*bad)++;
			n = 0;
			skip = false;
		} else if (ch == '\0' || n + 1 >= cap) {
			skip = true;
		} else if (!skip) {
			out[n++] = (char)ch;
		}
	}
	if ((n || skip) && bad)
		(*bad)++;
	return false;
}

/* The line of a file, newline included, and its day: the line's length,
 * or -1 when a field cannot go in a line */
static int format_line(const rmr_catalog_t *c, const cat_hold_t *f, char *line, size_t cap,
		       char *key, size_t key_cap)
{
	const char *kind = cat_kind_name(f->kind);
	char rel[CAT_PATH];
	if (!kind || !token_ok(f->stream) || (f->tag[0] && !token_ok(f->tag)))
		return -1;
	cat_rel_of(c, f->path, rel, sizeof(rel));
	if (!token_ok(rel) || f->start_us < 0 || f->length_us < 0)
		return -1;
	cat_day_key(rel, key, key_cap);
	int l = snprintf(line, cap, "%lld %lld %llu %s %s %s %s\n", (long long)f->start_us,
			 (long long)f->length_us, (unsigned long long)f->size, kind, f->stream,
			 f->tag[0] ? f->tag : "-", rel);
	return l > 0 && (size_t)l < cap ? l : -1;
}

/* A row's fields, copied; false when one does not fit */
static bool row_copy(cat_hold_t *f, const rmr_cat_row_t *row)
{
	f->kind = row->kind;
	f->start_us = row->start_us;
	f->length_us = row->length_us;
	f->size = row->size;
	const char *tag = row->tag ? row->tag : "";
	return row->stream &&
	       snprintf(f->stream, sizeof(f->stream), "%s", row->stream) < (int)sizeof(f->stream) &&
	       snprintf(f->tag, sizeof(f->tag), "%s", tag) < (int)sizeof(f->tag) && row->path &&
	       snprintf(f->path, sizeof(f->path), "%s", row->path) < (int)sizeof(f->path);
}

/* ── Lock held: holds, counts and what a job is told ── */

static uint32_t path_hash(const char *s)
{
	uint32_t h = 2166136261u; /* FNV-1a */
	for (; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

static cat_day_t *day_find(rmr_catalog_t *c, const char *key)
{
	for (int i = 0; i < c->ndays; i++)
		if (!strcmp(c->days[i].key, key))
			return &c->days[i];
	return NULL;
}

static void day_drop(rmr_catalog_t *c, cat_day_t *d)
{
	free(d->h);
	*d = c->days[--c->ndays];
}

void cat_day_drop_locked(rmr_catalog_t *c, int i)
{
	day_drop(c, &c->days[i]);
}

static void day_add(rmr_catalog_t *c, const char *key, uint32_t h)
{
	cat_day_t *d = day_find(c, key);
	if (!d) {
		if (c->ndays == c->days_cap) {
			int cap = c->days_cap ? c->days_cap * 2 : 16;
			cat_day_t *v = realloc(c->days, (size_t)cap * sizeof(*v));
			if (!v)
				return;
			c->days = v;
			c->days_cap = cap;
		}
		d = &c->days[c->ndays++];
		*d = (cat_day_t){0};
		snprintf(d->key, sizeof(d->key), "%s", key);
	}
	if (d->n == d->cap) {
		int cap = d->cap ? d->cap * 2 : 16;
		uint32_t *v = realloc(d->h, (size_t)cap * sizeof(*v));
		if (!v) {
			if (!d->n)
				day_drop(c, d);
			return;
		}
		d->h = v;
		d->cap = cap;
	}
	d->h[d->n++] = h;
}

/* Takes rel off its day's count; whether it was on it */
static bool day_take(rmr_catalog_t *c, const char *rel)
{
	char key[CAT_KEY];
	cat_day_key(rel, key, sizeof(key));
	cat_day_t *d = day_find(c, key);
	if (!d)
		return false;
	uint32_t h = path_hash(rel);
	for (int i = 0; i < d->n; i++)
		if (d->h[i] == h) {
			d->h[i] = d->h[--d->n];
			if (!d->n)
				day_drop(c, d);
			return true;
		}
	return false;
}

/* One lookup of the day, then its hashes in one array: the main thread
 * waits on this lock */
void cat_day_set_locked(rmr_catalog_t *c, const char *key, const strs_t *rels)
{
	cat_day_t *d = day_find(c, key);
	if (d)
		day_drop(c, d);
	if (!rels->n)
		return;
	uint32_t *h = malloc((size_t)rels->n * sizeof(*h));
	if (!h)
		return;
	for (int i = 0; i < rels->n; i++)
		h[i] = path_hash(rels->v[i]);
	if (c->ndays == c->days_cap) {
		int cap = c->days_cap ? c->days_cap * 2 : 16;
		cat_day_t *v = realloc(c->days, (size_t)cap * sizeof(*v));
		if (!v) {
			free(h);
			return;
		}
		c->days = v;
		c->days_cap = cap;
	}
	d = &c->days[c->ndays++];
	*d = (cat_day_t){.h = h, .n = rels->n, .cap = rels->n};
	snprintf(d->key, sizeof(d->key), "%s", key);
}

/* A file has no line: its close or the line's write failed */
void cat_mark_unindexed_locked(rmr_catalog_t *c, const char *rel)
{
	char key[CAT_KEY];
	cat_day_key(rel, key, sizeof(key));
	if (!strcmp(key, "undated"))
		return;
	if (!strcmp(key, c->ev.key)) {
		strs_take(&c->ev.removed, rel); /* made again since */
		if (!strs_has(&c->ev.lost, rel))
			strs_add(&c->ev.lost, rel);
	}
	day_take(c, rel);
	day_add(c, key, path_hash(rel));
}

void cat_ev_clear_locked(rmr_catalog_t *c)
{
	for (int i = 0; i < c->ev.nwritten; i++)
		free(c->ev.written[i].line);
	free(c->ev.written);
	c->ev.written = NULL;
	c->ev.nwritten = c->ev.written_cap = 0;
	strs_free(&c->ev.removed);
	strs_free(&c->ev.lost);
}

static bool line_path(const char *line, char *out, size_t cap)
{
	rmr_cat_line_t p;
	if (!cat_parse_line(line, &p))
		return false;
	snprintf(out, cap, "%s", p.path);
	return true;
}

/* An earlier note of the same file is superseded */
static void ev_unwrite(rmr_catalog_t *c, const char *rel)
{
	char path[CAT_PATH];
	for (int i = c->ev.nwritten - 1; i >= 0; i--)
		if (line_path(c->ev.written[i].line, path, sizeof(path)) && !strcmp(path, rel)) {
			free(c->ev.written[i].line);
			memmove(&c->ev.written[i], &c->ev.written[i + 1],
				(size_t)(c->ev.nwritten - i - 1) * sizeof(c->ev.written[0]));
			c->ev.nwritten--;
		}
}

static void ev_removed(rmr_catalog_t *c, const char *rel)
{
	char key[CAT_KEY];
	cat_day_key(rel, key, sizeof(key));
	if (strcmp(key, c->ev.key))
		return;
	ev_unwrite(c, rel);
	strs_take(&c->ev.lost, rel);
	if (!strs_has(&c->ev.removed, rel))
		strs_add(&c->ev.removed, rel);
}

/* line has no newline; rel is NULL for an event */
static void ev_written(rmr_catalog_t *c, const char *key, const char *rel, const char *line)
{
	if (strcmp(key, c->ev.key))
		return;
	if (rel) {
		strs_take(&c->ev.removed, rel);
		strs_take(&c->ev.lost, rel);
		ev_unwrite(c, rel);
	}
	if (c->ev.nwritten == c->ev.written_cap) {
		int cap = c->ev.written_cap ? c->ev.written_cap * 2 : 16;
		cat_note_t *v = realloc(c->ev.written, (size_t)cap * sizeof(*v));
		if (!v)
			return;
		c->ev.written = v;
		c->ev.written_cap = cap;
	}
	char *d = strdup(line);
	if (!d)
		return;
	c->ev.written[c->ev.nwritten++] = (cat_note_t){.line = d, .seq = ++c->ev.seq};
}

static void recent_add(rmr_catalog_t *c, const char *line)
{
	char *d = strdup(line);
	if (!d)
		return;
	free(c->recent[c->recent_at]);
	c->recent[c->recent_at] = d;
	c->recent_at = (c->recent_at + 1) % CAT_RECENT;
}

/* The line rmr wrote last for rel, or false */
static bool recent_find(const rmr_catalog_t *c, const char *rel, rmr_cat_line_t *p)
{
	for (int i = 1; i <= CAT_RECENT; i++) {
		const char *l = c->recent[(c->recent_at + CAT_RECENT - i) % CAT_RECENT];
		if (l && cat_parse_line(l, p) && !strcmp(p->path, rel))
			return true;
	}
	return false;
}

int cat_skip_find_locked(const rmr_catalog_t *c, const char *rel)
{
	for (int i = 0; i < c->nskips; i++)
		if (!strcmp(c->skips[i].rel, rel))
			return i;
	return -1;
}

void cat_skip_drop_locked(rmr_catalog_t *c, int i)
{
	free(c->skips[i].rel);
	c->skips[i] = c->skips[--c->nskips];
}

int cat_skip_add_locked(rmr_catalog_t *c, const char *rel, unsigned long long size)
{
	if (c->nskips == c->skips_cap) {
		int cap = c->skips_cap ? c->skips_cap * 2 : 16;
		cat_skip_t *v = realloc(c->skips, (size_t)cap * sizeof(*v));
		if (!v)
			return -1;
		c->skips = v;
		c->skips_cap = cap;
	}
	char *d = strdup(rel);
	if (!d)
		return -1;
	c->skips[c->nskips++] = (cat_skip_t){.size = size, .rel = d};
	return 0;
}

static cat_hold_t *hold_find(const rmr_catalog_t *c, const char *rel, bool closing_too)
{
	for (cat_hold_t *h = c->holds; h; h = h->next) {
		char r[CAT_PATH];
		if (h->closing && !closing_too)
			continue;
		cat_rel_of(c, h->path, r, sizeof(r));
		if (!strcmp(r, rel))
			return h;
	}
	return NULL;
}

bool cat_held_locked(const rmr_catalog_t *c, const char *rel)
{
	return hold_find(c, rel, true) != NULL;
}

static cat_hold_t *hold_add(rmr_catalog_t *c, const char *path)
{
	cat_hold_t *h = calloc(1, sizeof(*h));
	if (!h)
		return NULL;
	snprintf(h->path, sizeof(h->path), "%s", path);
	h->next = c->holds;
	c->holds = h;
	return h;
}

static void hold_del(rmr_catalog_t *c, cat_hold_t *h)
{
	for (cat_hold_t **pp = &c->holds; *pp; pp = &(*pp)->next)
		if (*pp == h) {
			*pp = h->next;
			free(h);
			return;
		}
}

/* ── Appends ── */

/* c->append held, c->lock not. line ends in '\n', l bytes. 0 or -1. */
static int append_line(rmr_catalog_t *c, const char *key, const char *line, int l)
{
	char name[CAT_KEY + 8];
	cat_day_name(key, name, sizeof(name));
	int dfd = cat_dir_open(c, true);
	int fd = dfd < 0 ? -1 : cat_open(dfd, name, O_RDWR | O_CREAT | O_APPEND);
	int err = errno;
	if (dfd >= 0)
		close(dfd);
	if (fd < 0) {
		fail_log(c, "cannot open the day's index", err);
		return -1;
	}
	/* A crash can leave a torn line with no newline at the end. End it
	 * first, so this line does not glue onto it: the torn fragment is then
	 * a malformed line of its own, which readers skip. */
	struct stat st;
	char last = '\n';
	const char *out = line;
	size_t n = (size_t)l;
	char fixed[CAT_LINE + 1];
	if (fstat(fd, &st) == 0 && st.st_size > 0 && pread(fd, &last, 1, st.st_size - 1) == 1 &&
	    last != '\n' && (size_t)l < sizeof(fixed)) {
		fixed[0] = '\n';
		memcpy(fixed + 1, line, (size_t)l);
		out = fixed;
		n = (size_t)l + 1;
	}
	ssize_t w = write(fd, out, n);
	err = errno;
	close(fd);
	if (w != (ssize_t)n) {
		fail_log(c, "write failed", w < 0 ? err : EIO);
		return -1;
	}
	c->warned = false;
	return 0;
}

/* c->append held, c->lock not: append a file's line and note it */
static int write_file_line(rmr_catalog_t *c, const char *key, char *line, int l)
{
	int ret = append_line(c, key, line, l);
	line[l - 1] = '\0';
	char rel[CAT_PATH];
	bool named = line_path(line, rel, sizeof(rel));
	pthread_mutex_lock(&c->lock);
	if (ret == 0) {
		recent_add(c, line);
		if (named) {
			day_take(c, rel); /* counted before a lock wrote it */
			ev_written(c, key, rel, line);
		}
	} else if (named) {
		cat_mark_unindexed_locked(c, rel);
	}
	pthread_mutex_unlock(&c->lock);
	return ret;
}

rmr_catalog_t *rmr_catalog_open(const char *root)
{
	if (!root || !*root)
		return NULL;
	rmr_catalog_t *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	snprintf(c->root, sizeof(c->root), "%s", root);
	for (size_t n = strlen(c->root); n > 1 && c->root[n - 1] == '/'; n--)
		c->root[n - 1] = '\0';
	snprintf(c->dir, sizeof(c->dir), "%s/index", c->root);
	pthread_mutex_init(&c->lock, NULL);
	pthread_mutex_init(&c->append, NULL);
	pthread_mutex_init(&c->ev_lock, NULL);
	pthread_cond_init(&c->ev_wake, NULL);
	c->ev_tail = &c->ev_head;
	/* monotonic: NTP steps the wall clock back at boot, which would
	 * hold a timed wait back by as much */
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&c->wake, &ca);
	pthread_condattr_destroy(&ca);
	pthread_cond_init(&c->idle, NULL);
	c->fresh_s = 5;
	c->open_ns = cat_file_clock_ns();
	return c;
}

int64_t cat_file_clock_ns(void)
{
	struct timespec ts;
#ifdef CLOCK_REALTIME_COARSE
	if (clock_gettime(CLOCK_REALTIME_COARSE, &ts) != 0)
#endif
		clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void ev_thread_stop(rmr_catalog_t *c);

void rmr_catalog_close(rmr_catalog_t *c)
{
	if (!c)
		return;
	ev_thread_stop(c);
	rmr_catalog_job_stop(c);
	while (c->holds)
		hold_del(c, c->holds);
	while (c->nskips)
		cat_skip_drop_locked(c, 0);
	free(c->skips);
	while (c->ndays)
		day_drop(c, &c->days[0]);
	free(c->days);
	strs_free(&c->gone);
	strs_free(&c->check);
	free(c->ev_days);
	for (int i = 0; i < CAT_RECENT; i++)
		free(c->recent[i]);
	cat_ev_clear_locked(c);
	pthread_cond_destroy(&c->idle);
	pthread_cond_destroy(&c->wake);
	pthread_cond_destroy(&c->ev_wake);
	pthread_mutex_destroy(&c->ev_lock);
	pthread_mutex_destroy(&c->append);
	pthread_mutex_destroy(&c->lock);
	free(c);
}

void rmr_catalog_add_root(rmr_catalog_t *c, const char *root)
{
	if (!c || !root || root[0] != '/' || c->nroots >= CAT_ROOTS)
		return;
	char *r = c->roots[c->nroots];
	snprintf(r, sizeof(c->roots[0]), "%s", root);
	for (size_t n = strlen(r); n > 1 && r[n - 1] == '/'; n--)
		r[n - 1] = '\0';
	if (strcmp(r, "/") && !under(r, c->root) && strcmp(r, c->root))
		c->nroots++;
}

int rmr_catalog_write(rmr_catalog_t *c, const rmr_cat_row_t *row)
{
	cat_hold_t f = {0};
	char key[CAT_KEY], line[CAT_LINE];
	int l;
	if (!c || !row || !row_copy(&f, row) ||
	    (l = format_line(c, &f, line, sizeof(line), key, sizeof(key))) < 0)
		return -1;
	pthread_mutex_lock(&c->append);
	int ret = write_file_line(c, key, line, l);
	pthread_mutex_unlock(&c->append);
	return ret;
}

static void utc_day(int64_t us, char out[16]);

static bool ev_is_noise(rmr_cat_ev_kind_t k)
{
	return k == RMR_CAT_EV_SOUND || k == RMR_CAT_EV_MOTION;
}

/* The event's line and the day it goes to; false for a bad event */
static bool ev_format(const rmr_cat_event_t *ev, cat_ev_line_t *out)
{
	/* the stream as a reader takes it: under 64 bytes, no space */
	if (!ev || (unsigned)ev->kind >= EV_KINDS || !token_ok(ev->stream) ||
	    strlen(ev->stream) >= 64 || ev->start_us < 0 || ev->length_us < 0 ||
	    ev->utc_off_s < -86400 || ev->utc_off_s > 86400 ||
	    ev->start_us > INT64_MAX - 86400 * 1000000LL)
		return false;
	/* checked here and not by a job, which keeps what a later rmr wrote */
	bool sound = ev->kind == RMR_CAT_EV_SOUND;
	if (ev->value < (sound ? -120 : 0) || ev->value > (sound ? 0 : 100))
		return false;
	/* the local day, as rmr names its day folders, at the offset the
	 * caller took as rmr names its files */
	utc_day(ev->start_us + (int64_t)ev->utc_off_s * 1000000, out->key);
	const char *extras = ev->extras ? ev->extras : "";
	int l = snprintf(out->line, sizeof(out->line), "%lld %lld %s %s %d%s%s",
			 (long long)ev->start_us, (long long)ev->length_us, ev_names[ev->kind],
			 ev->stream, ev->value, *extras ? " " : "", extras);
	if (l <= 0 || (size_t)l + 1 >= sizeof(out->line))
		return false;
	if (!cat_is_event_line(out->line)) /* what a job would drop */
		return false;
	out->line[l] = '\n';
	out->line[l + 1] = '\0';
	out->len = l + 1;
	out->noise = ev_is_noise(ev->kind);
	return true;
}

/* The day's counts, a new day's at 0; NULL out of memory. c->append held */
static struct cat_ev_day *ev_day(rmr_catalog_t *c, const char *key)
{
	for (int i = 0; i < c->nev_days; i++)
		if (!strcmp(c->ev_days[i].key, key))
			return &c->ev_days[i];
	if (c->nev_days == c->ev_days_cap) {
		int cap = c->ev_days_cap ? c->ev_days_cap * 2 : 4;
		struct cat_ev_day *v = realloc(c->ev_days, (size_t)cap * sizeof(*v));
		if (!v)
			return NULL;
		c->ev_days = v;
		c->ev_days_cap = cap;
	}
	struct cat_ev_day *d = &c->ev_days[c->nev_days++];
	*d = (struct cat_ev_day){0};
	snprintf(d->key, sizeof(d->key), "%s", key);
	return d;
}

/* What a day keeps, counted for each day since rmr started, whichever
 * day the one before went to. Past it rmr writes no more to that day, and
 * says so once. c->append held */
static bool ev_has_room(struct cat_ev_day *d, const cat_ev_line_t *e)
{
	size_t len = (size_t)e->len;
	if (d->n >= CAT_DAY_EVENTS || d->size + len > CAT_EVENT_SIZE) {
		if (!d->full_said)
			RSS_WARN("catalog: %s: %d events, no more are written to the day", d->key,
				 d->n);
		d->full_said = true;
		return false;
	}
	if (e->noise && (d->noise_n >= CAT_DAY_NOISE || d->noise_size + len > CAT_NOISE_SIZE)) {
		if (!d->noise_said)
			RSS_WARN("catalog: %s: %d sound and motion events, no more of them are "
				 "written to the day",
				 d->key, d->noise_n);
		d->noise_said = true;
		return false;
	}
	return true;
}

static int ev_append(rmr_catalog_t *c, cat_ev_line_t *e)
{
	pthread_mutex_lock(&c->append);
	struct cat_ev_day *d = ev_day(c, e->key);
	int ret = d && ev_has_room(d, e) ? append_line(c, e->key, e->line, e->len) : -1;
	if (ret == 0) {
		d->n++;
		d->size += (size_t)e->len;
		if (e->noise) {
			d->noise_n++;
			d->noise_size += (size_t)e->len;
		}
		/* a job on this day carries it into the new file */
		e->line[e->len - 1] = '\0';
		pthread_mutex_lock(&c->lock);
		ev_written(c, e->key, NULL, e->line);
		pthread_mutex_unlock(&c->lock);
	}
	pthread_mutex_unlock(&c->append);
	return ret;
}

int rmr_catalog_write_event(rmr_catalog_t *c, const rmr_cat_event_t *ev)
{
	cat_ev_line_t e;
	if (!c || !ev_format(ev, &e))
		return -1;
	return ev_append(c, &e);
}

static void *ev_thread(void *arg)
{
	rmr_catalog_t *c = arg;
	pthread_mutex_lock(&c->ev_lock);
	for (;;) {
		while (!c->ev_head && !c->ev_stop)
			pthread_cond_wait(&c->ev_wake, &c->ev_lock);
		cat_ev_line_t *e = c->ev_head;
		if (!e)
			break; /* stopping, and all written */
		c->ev_head = e->next;
		if (!c->ev_head)
			c->ev_tail = &c->ev_head;
		c->ev_queued--;
		pthread_mutex_unlock(&c->ev_lock);
		ev_append(c, e);
		free(e);
		pthread_mutex_lock(&c->ev_lock);
	}
	pthread_mutex_unlock(&c->ev_lock);
	return NULL;
}

/* c->ev_lock held */
static int ev_thread_start(rmr_catalog_t *c)
{
	if (c->ev_started)
		return 0;
	pthread_attr_t ta;
	pthread_attr_init(&ta);
	pthread_attr_setstacksize(&ta, 128 * 1024);
	int err = pthread_create(&c->ev_thr, &ta, ev_thread, c);
	pthread_attr_destroy(&ta);
	c->ev_started = !err;
	return -err;
}

int rmr_catalog_queue_event(rmr_catalog_t *c, const rmr_cat_event_t *ev)
{
	if (!c)
		return -EINVAL;
	cat_ev_line_t *e = malloc(sizeof(*e));
	if (!e)
		return -ENOMEM;
	if (!ev_format(ev, e)) {
		free(e);
		return -EINVAL;
	}
	e->next = NULL;
	pthread_mutex_lock(&c->ev_lock);
	int ret = c->ev_queued < CAT_EV_QUEUE ? ev_thread_start(c) : -ENOBUFS;
	if (ret == -ENOBUFS && !c->ev_full_said)
		RSS_WARN("catalog: the card is behind, events are lost");
	c->ev_full_said = ret == -ENOBUFS;
	if (ret == 0) {
		*c->ev_tail = e;
		c->ev_tail = &e->next;
		c->ev_queued++;
		pthread_cond_signal(&c->ev_wake);
	}
	pthread_mutex_unlock(&c->ev_lock);
	if (ret != 0)
		free(e);
	return ret;
}

/* Writes what is queued, and ends the event thread */
static void ev_thread_stop(rmr_catalog_t *c)
{
	pthread_mutex_lock(&c->ev_lock);
	bool started = c->ev_started;
	c->ev_stop = true;
	pthread_cond_signal(&c->ev_wake);
	pthread_mutex_unlock(&c->ev_lock);
	if (started)
		pthread_join(c->ev_thr, NULL);
}

void rmr_catalog_hold(rmr_catalog_t *c, const char *path)
{
	if (!c || !path)
		return;
	pthread_mutex_lock(&c->lock);
	hold_add(c, path);
	pthread_mutex_unlock(&c->lock);
}

void rmr_catalog_forget(rmr_catalog_t *c, const char *path)
{
	if (!c || !path)
		return;
	char rel[CAT_PATH];
	cat_rel_of(c, path, rel, sizeof(rel));
	pthread_mutex_lock(&c->lock);
	cat_hold_t *h = hold_find(c, rel, true);
	if (h)
		h->gone = true;
	ev_removed(c, rel);
	int s = cat_skip_find_locked(c, rel);
	if (s >= 0)
		cat_skip_drop_locked(c, s);
	day_take(c, rel); /* a file that had no line is one less to index */
	/* the day's last file, maybe: the job thread looks at its folders */
	char key[CAT_KEY];
	cat_day_key(rel, key, sizeof(key));
	if (c->thr_started && strcmp(key, "undated") && !strs_has(&c->check, key) &&
	    c->check.n < 64 && strs_add(&c->check, key) == 0)
		pthread_cond_signal(&c->wake);
	pthread_mutex_unlock(&c->lock);
}

void rmr_catalog_moved(rmr_catalog_t *c, const char *from, const char *to)
{
	if (!c || !from || !to)
		return;
	char rel[CAT_PATH], to_rel[CAT_PATH];
	cat_rel_of(c, from, rel, sizeof(rel));
	cat_rel_of(c, to, to_rel, sizeof(to_rel));
	/* c->append first: a close writing this file's line is done with it */
	pthread_mutex_lock(&c->append);
	pthread_mutex_lock(&c->lock);
	bool held = false;
	for (cat_hold_t *h = c->holds; h; h = h->next) {
		char r[CAT_PATH];
		cat_rel_of(c, h->path, r, sizeof(r));
		if (!strcmp(r, rel)) {
			snprintf(h->path, sizeof(h->path), "%s", to); /* its close writes it */
			held = true;
		}
	}
	ev_removed(c, rel);
	rmr_cat_line_t p;
	bool found = !held && recent_find(c, rel, &p);
	if (!held) {
		/* One to index at its new path, until the line below is there,
		 * and for good when rmr knows of none */
		day_take(c, rel);
		cat_mark_unindexed_locked(c, to_rel);
	}
	pthread_mutex_unlock(&c->lock);
	if (found) {
		cat_hold_t f = {.kind = p.kind,
				.start_us = p.start_us,
				.length_us = p.length_us,
				.size = p.size};
		snprintf(f.stream, sizeof(f.stream), "%s", p.stream);
		snprintf(f.tag, sizeof(f.tag), "%s", p.tag);
		snprintf(f.path, sizeof(f.path), "%s", to);
		char key[CAT_KEY], line[CAT_LINE];
		int l = format_line(c, &f, line, sizeof(line), key, sizeof(key));
		if (l > 0)
			write_file_line(c, key, line, l);
	}
	pthread_mutex_unlock(&c->append);
}

/* ── Search ── */

typedef struct {
	char *line;
	const char *path; /* in line */
	int at;
} found_t;

static int found_cmp(const void *a, const void *b)
{
	const found_t *x = a, *y = b;
	int r = strcmp(x->path, y->path);
	return r ? r : x->at - y->at;
}

static int found_at_cmp(const void *a, const void *b)
{
	return ((const found_t *)a)->at - ((const found_t *)b)->at;
}

static int key_cmp(const void *a, const void *b)
{
	return strcmp(a, b);
}

/* "YYYY-MM-DD" of a UTC time, in 64-bit arithmetic and not through
 * time_t, which is 32 bits on some cameras' C libraries: the civil date
 * of a day count (H. Hinnant's days-to-civil) */
static void utc_day(int64_t us, char out[16])
{
	int64_t z = us / 86400000000LL - (us % 86400000000LL < 0) + 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	int d = (int)(doy - (153 * mp + 2) / 5 + 1), m = (int)(mp < 10 ? mp + 3 : mp - 9);
	int64_t y = yoe + era * 400 + (m <= 2);
	int yy = y < 0 ? 0 : y > 9999 ? 9999 : (int)y; /* the callers clamp to 1970-9999 */
	const int v[] = {yy / 1000, yy / 100 % 10, yy / 10 % 10, yy % 10, -1,
			 m / 10,    m % 10,	   -1,		 d / 10,  d % 10};
	for (int i = 0; i < 10; i++)
		out[i] = v[i] < 0 ? '-' : (char)('0' + v[i]);
	out[10] = '\0';
}

static bool file_there(const rmr_catalog_t *c, const char *path)
{
	char abs[sizeof(c->root) + CAT_PATH + 2]; /* root, '/', a whole path */
	if (path[0] == '/')
		snprintf(abs, sizeof(abs), "%s", path);
	else
		snprintf(abs, sizeof(abs), "%s/%s", c->root, path);
	return access(abs, F_OK) == 0;
}

/* The matching lines of one day file whose file is there, the last of
 * each path, in file order */
static int find_day(rmr_catalog_t *c, int dfd, const char *key, const rmr_cat_query_t *q,
		    rmr_catalog_visit_fn fn, void *ctx)
{
	char name[CAT_KEY + 8], line[CAT_LINE];
	cat_day_name(key, name, sizeof(name));
	FILE *f = cat_fopen_read(dfd, name);
	if (!f)
		return 0;
	found_t *v = NULL;
	int n = 0, cap = 0, count = 0;
	while (cat_next_line(f, line, sizeof(line), NULL)) {
		rmr_cat_line_t p;
		if (!cat_parse_line(line, &p) || !cat_path_ok(c, p.path))
			continue;
		if (n == cap) {
			int nc = cap ? cap * 2 : 64;
			found_t *nv = realloc(v, (size_t)nc * sizeof(*nv));
			if (!nv)
				break;
			v = nv;
			cap = nc;
		}
		char *d = strdup(line);
		if (!d)
			break;
		v[n] = (found_t){.line = d, .path = strrchr(d, ' ') + 1, .at = n};
		n++;
	}
	fclose(f);
	/* a path twice: the last line is the file's, and only that one is
	 * matched against the query */
	if (n > 1)
		qsort(v, (size_t)n, sizeof(*v), found_cmp);
	int keep = 0;
	for (int i = 0; i < n; i++) {
		if (i + 1 < n && !strcmp(v[i].path, v[i + 1].path)) {
			free(v[i].line);
			continue;
		}
		v[keep++] = v[i];
	}
	if (keep > 1)
		qsort(v, (size_t)keep, sizeof(*v), found_at_cmp);
	for (int i = 0; i < keep; i++) {
		rmr_cat_line_t p;
		if (cat_parse_line(v[i].line, &p) && p.start_us >= q->from_us &&
		    p.start_us < q->to_us && (!q->stream || !strcmp(q->stream, p.stream)) &&
		    (!q->tag || !strcmp(q->tag, p.tag)) &&
		    (q->kind < 0 || q->kind == (int)p.kind) && file_there(c, p.path)) {
			rmr_cat_row_t row = {.kind = p.kind,
					     .stream = p.stream,
					     .tag = p.tag,
					     .path = p.path,
					     .start_us = p.start_us,
					     .length_us = p.length_us,
					     .size = p.size};
			fn(ctx, &row);
			count++;
		}
		free(v[i].line);
	}
	free(v);
	return count;
}

int rmr_catalog_find(rmr_catalog_t *c, const rmr_cat_query_t *q, rmr_catalog_visit_fn fn, void *ctx)
{
	if (!c || !q || !fn)
		return -1;
	/* Day files from a day before the window to a day after it: a
	 * file's day folder is local time, the window is UTC. The window is
	 * clamped to years 1970 to 9999, and only the day files there are
	 * read, so a wide one costs no more than the folder. */
	const int64_t day_us = 86400LL * 1000000LL, end_us = 253402300800LL * 1000000LL;
	int64_t from = q->from_us < day_us ? 0 : q->from_us - day_us;
	int64_t to = q->to_us > end_us - day_us ? end_us - 1 : q->to_us + day_us;
	if (q->from_us >= q->to_us || q->to_us <= 0 || q->from_us >= end_us)
		return 0;
	char first[CAT_KEY], last[CAT_KEY];
	utc_day(from, first);
	utc_day(to, last);
	int dfd = cat_dir_open(c, false);
	int lfd = dfd >= 0 ? dup(dfd) : -1;
	DIR *dir = lfd >= 0 ? fdopendir(lfd) : NULL;
	if (!dir) {
		if (lfd >= 0)
			close(lfd);
		if (dfd >= 0)
			close(dfd);
		return 0;
	}
	char(*keys)[CAT_KEY] = NULL;
	int nkeys = 0, cap = 0;
	struct dirent *e;
	while ((e = readdir(dir)) != NULL) {
		if (strlen(e->d_name) != 14 || strcmp(e->d_name + 10, ".idx") ||
		    !cat_is_day(e->d_name, 10))
			continue;
		char key[CAT_KEY];
		snprintf(key, sizeof(key), "%.10s", e->d_name);
		if (strcmp(key, first) < 0 || strcmp(key, last) > 0)
			continue;
		if (nkeys == cap) {
			int nc = cap ? cap * 2 : 16;
			char(*nk)[CAT_KEY] = realloc(keys, (size_t)nc * sizeof(*keys));
			if (!nk)
				break;
			keys = nk;
			cap = nc;
		}
		memcpy(keys[nkeys++], key, CAT_KEY);
	}
	closedir(dir);
	if (nkeys > 1)
		qsort(keys, (size_t)nkeys, sizeof(*keys), key_cmp);
	int count = 0;
	for (int i = 0; i < nkeys; i++)
		count += find_day(c, dfd, keys[i], q, fn, ctx);
	free(keys);
	close(dfd);
	return count;
}

/* ── Closes ── */

/* On the io sync thread, the file closed: the close numbered num on w */
static void close_done(rmr_io_watch_t *w, uint32_t num, bool ok)
{
	rmr_catalog_t *c = w->ctx;
	pthread_mutex_lock(&c->append);
	pthread_mutex_lock(&c->lock);
	cat_hold_t *h = c->holds;
	while (h && !(h->closing && h->w == w && h->num == num))
		h = h->next;
	char key[CAT_KEY], line[CAT_LINE], rel[CAT_PATH];
	int l = -1;
	if (h && !h->gone) {
		cat_rel_of(c, h->path, rel, sizeof(rel)); /* where a lock has moved it */
		if (ok)
			l = format_line(c, h, line, sizeof(line), key, sizeof(key));
		else
			RSS_DEBUG("catalog: no line for %s, its close failed", h->path);
		if (l < 0)
			cat_mark_unindexed_locked(c, rel);
	}
	pthread_mutex_unlock(&c->lock);
	/* The hold stays until the line is there: a job leaves the file
	 * alone meanwhile, and a lock waits on c->append */
	if (l > 0)
		write_file_line(c, key, line, l);
	pthread_mutex_lock(&c->lock);
	if (h)
		hold_del(c, h);
	pthread_mutex_unlock(&c->lock);
	pthread_mutex_unlock(&c->append);
}

void rmr_catalog_watch(rmr_catalog_t *c, rmr_io_watch_t *w)
{
	if (!c || !w)
		return;
	w->ctx = c;
	w->closed = close_done;
}

void rmr_catalog_close_file(rmr_io_t *io, int fd, rmr_io_watch_t *w, rmr_catalog_t *c,
			    const rmr_cat_row_t *row)
{
	if (!c || !row || !row->path || !w || w->ctx != c || w->closed != close_done) {
		rmr_io_close(io, fd);
		return;
	}
	char rel[CAT_PATH];
	cat_rel_of(c, row->path, rel, sizeof(rel));
	/* w->queued is this thread's: the close's number is the next one */
	uint32_t num = w->queued + 1;
	pthread_mutex_lock(&c->lock);
	cat_hold_t *h = hold_find(c, rel, false);
	if (!h)
		h = hold_add(c, row->path);
	if (h) {
		char path[CAT_PATH];
		snprintf(path, sizeof(path), "%s", h->path); /* a lock may have moved it */
		if (!row_copy(h, row))
			h->stream[0] = '\0'; /* no line: format_line refuses it */
		snprintf(h->path, sizeof(h->path), "%s", path);
		h->closing = true;
		h->w = w;
		h->num = num;
	} else {
		cat_mark_unindexed_locked(c, rel);
	}
	pthread_mutex_unlock(&c->lock);
	if (rmr_io_close(io, fd) == num || !h)
		return;
	/* fd reports to no watch: no word of its close will come */
	pthread_mutex_lock(&c->lock);
	hold_del(c, h);
	cat_mark_unindexed_locked(c, rel);
	pthread_mutex_unlock(&c->lock);
}
