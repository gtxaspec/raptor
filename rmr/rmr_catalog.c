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
 * rmr only appends. A delete writes nothing (a reader passes over a line
 * whose file is gone) and a lock appends the line again with the new
 * path.
 *
 * Every file under index/ is opened through a descriptor of index/ that
 * is not a symbolic link, and is itself never one: the card can be
 * written by anyone who holds it.
 *
 * Threads: the close lines come from the io sync thread, deletes from the
 * storage cleanup thread, closes and locks from the main thread. c->lock
 * guards memory only and is never held over card I/O; c->append orders
 * the appends.
 */

#include "rmr_catalog.h"

#include "rmr_io.h"

#include <rss_common.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CAT_PATH   512	/* a path or a day file name */
#define CAT_LINE   1024 /* a whole line, path included */
#define CAT_KEY	   16	/* "YYYY-MM-DD", "undated" */
#define CAT_RECENT 32	/* lines rmr wrote last, for a lock to find */
#define CAT_ROOTS  4	/* storage roots besides the catalog's own */

/* A parsed line; strings are copies */
typedef struct {
	long long start_us, length_us;
	unsigned long long size;
	rmr_cat_kind_t kind;
	char stream[64];
	char tag[64];
	char path[CAT_PATH];
} rmr_cat_line_t;

/* A file closed and not yet written: the line's fields until the io sync
 * thread says how the close went */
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

struct rmr_catalog {
	char root[256];
	char dir[280];
	/* Never held over card I/O: the holds, the lines rmr wrote last.
	 * The recorder's main thread takes only this. */
	pthread_mutex_t lock;
	/* One append at a time; taken before lock, never while it is held */
	pthread_mutex_t append;
	bool warned; /* append: a failure is logged until the next success */
	cat_hold_t *holds;

	/* The lines rmr wrote last, for a lock that moves one */
	char *recent[CAT_RECENT];
	int recent_at;

	/* Other storage roots (clips on another card): an absolute path in
	 * a line is believed only under one of them or the root. Set
	 * before the first find; read without the lock. */
	char roots[CAT_ROOTS][256];
	int nroots;
};

static const char *const kind_names[] = {"segment", "clip", "timelapse"};

/* c->append held */
static void fail_log(rmr_catalog_t *c, const char *what, int err)
{
	if (c->warned)
		return;
	c->warned = true;
	RSS_WARN("catalog %s: %s: %s; recording goes on without the catalog", c->root, what,
		 strerror(err));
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
static void cat_rel_of(const rmr_catalog_t *c, const char *path, char *out, size_t cap)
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

static bool cat_path_ok(const rmr_catalog_t *c, const char *path)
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

static bool cat_is_day(const char *s, size_t n)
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
static void cat_day_key(const char *rel, char *out, size_t cap)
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

static void cat_day_name(const char *key, char *out, size_t cap)
{
	snprintf(out, cap, "%s.idx", key);
}

static const char *cat_kind_name(rmr_cat_kind_t k)
{
	return (unsigned)k <= RMR_CAT_TIMELAPSE ? kind_names[k] : NULL;
}

/* ── Files under index/ ── */

static int cat_dir_open(const rmr_catalog_t *c, bool make)
{
	/* Only index/, never the root above it: with no card that would put
	 * the folder, and then the recordings, on the root filesystem.
	 * mkdir does not follow a link left in its place. */
	if (make)
		mkdir(c->dir, 0755);
	return open(c->dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static int cat_open(int dfd, const char *name, int flags)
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

static FILE *cat_fopen_read(int dfd, const char *name)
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
static bool cat_parse_line(const char *line, rmr_cat_line_t *p)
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

/* A line with no newline is torn and is not returned */
static bool cat_next_line(FILE *f, char *out, size_t cap, int *bad)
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

/* ── Lock held: holds and the lines rmr wrote last ── */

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

/* c->append held, c->lock not: append a file's line and keep it */
static int write_file_line(rmr_catalog_t *c, const char *key, char *line, int l)
{
	int ret = append_line(c, key, line, l);
	line[l - 1] = '\0';
	if (ret == 0) {
		pthread_mutex_lock(&c->lock);
		recent_add(c, line);
		pthread_mutex_unlock(&c->lock);
	}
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
	return c;
}

void rmr_catalog_close(rmr_catalog_t *c)
{
	if (!c)
		return;
	while (c->holds)
		hold_del(c, c->holds);
	for (int i = 0; i < CAT_RECENT; i++)
		free(c->recent[i]);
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

void rmr_catalog_forget(rmr_catalog_t *c, const char *path)
{
	if (!c || !path)
		return;
	char rel[CAT_PATH];
	cat_rel_of(c, path, rel, sizeof(rel));
	pthread_mutex_lock(&c->lock);
	cat_hold_t *h = hold_find(c, rel, true);
	if (h)
		h->gone = true; /* its close writes no line */
	pthread_mutex_unlock(&c->lock);
}

void rmr_catalog_moved(rmr_catalog_t *c, const char *from, const char *to)
{
	if (!c || !from || !to)
		return;
	char rel[CAT_PATH];
	cat_rel_of(c, from, rel, sizeof(rel));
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
	/* a line rmr did not write since it started is not known: none */
	rmr_cat_line_t p;
	bool found = !held && recent_find(c, rel, &p);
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
	char key[CAT_KEY], line[CAT_LINE];
	int l = -1;
	if (h && !h->gone) {
		if (ok) /* at the path a lock has moved it to */
			l = format_line(c, h, line, sizeof(line), key, sizeof(key));
		else
			RSS_DEBUG("catalog: no line for %s, its close failed", h->path);
	}
	pthread_mutex_unlock(&c->lock);
	/* The hold stays until the line is there: a lock waits on c->append */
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
	}
	pthread_mutex_unlock(&c->lock);
	if (rmr_io_close(io, fd) == num || !h)
		return;
	/* fd reports to no watch: no word of its close will come */
	pthread_mutex_lock(&c->lock);
	hold_del(c, h);
	pthread_mutex_unlock(&c->lock);
}
