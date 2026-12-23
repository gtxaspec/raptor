#include "greatest.h"
#include "rmr_catalog.h"
#include "rmr_io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_HITS 32
#define T0	 1797120000000000LL /* 2026-12-13T00:00:00Z */
#define MIN	 60000000LL

typedef struct {
	int n;
	int kinds[MAX_HITS];
	int64_t starts[MAX_HITS];
	uint64_t sizes[MAX_HITS];
	char streams[MAX_HITS][64];
	char tags[MAX_HITS][64];
	char paths[MAX_HITS][256];
} hits_t;

static void collect(void *ctx, const rmr_cat_row_t *row)
{
	hits_t *h = ctx;
	if (h->n >= MAX_HITS)
		return;
	int i = h->n++;
	h->kinds[i] = row->kind;
	h->starts[i] = row->start_us;
	h->sizes[i] = row->size;
	snprintf(h->streams[i], sizeof(h->streams[i]), "%s", row->stream);
	snprintf(h->tags[i], sizeof(h->tags[i]), "%s", row->tag);
	snprintf(h->paths[i], sizeof(h->paths[i]), "%s", row->path);
}

/* A scratch storage root per test, with its files */
static char root[64];

static void root_new(void)
{
	snprintf(root, sizeof(root), "/tmp/rmr_catalog_test_XXXXXX");
	if (!mkdtemp(root))
		abort();
}

static void make_file(const char *rel, size_t bytes)
{
	char p[320], dir[320];
	snprintf(p, sizeof(p), "%s/%s", root, rel);
	snprintf(dir, sizeof(dir), "%s", p);
	*strrchr(dir, '/') = '\0';
	char cmd[700];
	snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dir);
	if (system(cmd) != 0)
		abort();
	FILE *f = fopen(p, "wb");
	if (f) {
		for (size_t i = 0; i < bytes; i++)
			fputc('r', f);
		fclose(f);
	}
}

static void root_free(void)
{
	char cmd[700];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
	if (system(cmd) != 0)
		abort();
}

static void abs_path(const char *rel, char *out, size_t cap)
{
	snprintf(out, cap, "%s/%s", root, rel);
}

static char *index_file(const char *day, char *out, size_t cap)
{
	snprintf(out, cap, "%s/index/%s.idx", root, day);
	return out;
}

static int line_count(const char *file)
{
	FILE *f = fopen(file, "rb");
	if (!f)
		return -1;
	int n = 0, c;
	while ((c = fgetc(f)) != EOF)
		if (c == '\n')
			n++;
	fclose(f);
	return n;
}

static void append_raw(const char *file, const char *text)
{
	char dir[320];
	snprintf(dir, sizeof(dir), "%s/index", root);
	mkdir(dir, 0755); /* rmr makes it with its first line */
	FILE *f = fopen(file, "ab");
	if (!f)
		abort();
	fputs(text, f);
	fclose(f);
}

static char *slurp_file(const char *file, char *out, size_t cap)
{
	out[0] = '\0';
	FILE *f = fopen(file, "rb");
	if (!f)
		return out;
	size_t n = fread(out, 1, cap - 1, f);
	out[n] = '\0';
	fclose(f);
	return out;
}

TEST catalog_lines_round_trip(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char p1[320], p2[320], p3[320], p4[320], idx[320];
	abs_path("2026-12-13/00-00-00.mp4", p1, sizeof(p1));
	abs_path("2026-12-13/00-01-00.mp4", p2, sizeof(p2));
	abs_path("clips/2026-12-13/00-00-30_S.mp4", p3, sizeof(p3));
	abs_path("2026-12-13/timelapse.mp4", p4, sizeof(p4));
	make_file("2026-12-13/00-00-00.mp4", 10);
	make_file("2026-12-13/00-01-00.mp4", 20);
	make_file("clips/2026-12-13/00-00-30_S.mp4", 30);
	make_file("2026-12-13/timelapse.mp4", 40);

	rmr_cat_row_t rows[] = {
		{RMR_CAT_SEGMENT, "main", "", p1, T0, MIN, 10},
		{RMR_CAT_SEGMENT, "sub", "", p2, T0 + MIN, MIN, 20},
		{RMR_CAT_CLIP, "main", "S", p3, T0 + 30 * 1000000LL, 5000000, 30},
		{RMR_CAT_TIMELAPSE, "main", "", p4, T0 + 2 * MIN, 60 * MIN, 40},
	};
	for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
		ASSERT_EQ(0, rmr_catalog_write(c, &rows[i]));
	rmr_catalog_close(c);

	/* the day file holds the four lines, in the documented shape */
	ASSERT_EQ(4, line_count(index_file("2026-12-13", idx, sizeof(idx))));
	FILE *f = fopen(idx, "rb");
	ASSERT(f != NULL);
	char line[512];
	ASSERT(fgets(line, sizeof(line), f) != NULL);
	ASSERT_STR_EQ("1797120000000000 60000000 10 segment main - 2026-12-13/00-00-00.mp4\n",
		      line);
	ASSERT(fgets(line, sizeof(line), f) != NULL);
	ASSERT_STR_EQ("1797120060000000 60000000 20 segment sub - 2026-12-13/00-01-00.mp4\n", line);
	ASSERT(fgets(line, sizeof(line), f) != NULL);
	ASSERT_STR_EQ("1797120030000000 5000000 30 clip main S clips/2026-12-13/00-00-30_S.mp4\n",
		      line);
	fclose(f);

	/* reopened: the search finds them, the tag and kind and stream filters work */
	c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(4, rmr_catalog_find(c, &q, collect, &h));
	ASSERT_EQ(RMR_CAT_SEGMENT, h.kinds[0]);
	ASSERT_STR_EQ("2026-12-13/00-00-00.mp4", h.paths[0]); /* relative to root */
	ASSERT_STR_EQ("clips/2026-12-13/00-00-30_S.mp4", h.paths[2]);
	ASSERT_STR_EQ("S", h.tags[2]);
	ASSERT_EQ(40, (int)h.sizes[3]);

	memset(&h, 0, sizeof(h));
	rmr_cat_query_t qs = {"main", NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(3, rmr_catalog_find(c, &qs, collect, &h));
	memset(&h, 0, sizeof(h));
	rmr_cat_query_t qk = {NULL, NULL, RMR_CAT_CLIP, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(1, rmr_catalog_find(c, &qk, collect, &h));
	memset(&h, 0, sizeof(h));
	rmr_cat_query_t qt = {NULL, "S", -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(1, rmr_catalog_find(c, &qt, collect, &h));
	/* [from, to): a start equal to from matches, one equal to to does not */
	memset(&h, 0, sizeof(h));
	rmr_cat_query_t qr = {NULL, NULL, -1, T0 + MIN, T0 + 2 * MIN};
	ASSERT_EQ(1, rmr_catalog_find(c, &qr, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-01-00.mp4", h.paths[0]);

	ASSERT_EQ(-1, rmr_catalog_write(c, NULL)); /* refused */
	rmr_catalog_close(c);
	root_free();
	PASS();
}

TEST catalog_torn_and_malformed_lines_skipped(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	make_file("2026-12-13/00-00-00.mp4", 10);
	make_file("2026-12-13/00-01-00.mp4", 10);
	char idx[320];
	index_file("2026-12-13", idx, sizeof(idx));
	append_raw(idx, "1797120000000000 60000000 10 segment main - 2026-12-13/00-00-00.mp4\n");
	append_raw(idx, "1797120060000000 60000000 10 segment main\n");		    /* 6 fields */
	append_raw(idx, "xx 60000000 10 segment main - 2026-12-13/00-01-00.mp4\n"); /* bad start */
	append_raw(
		idx,
		"1797120060000000 60000000 10 movie main - 2026-12-13/00-01-00.mp4\n"); /* kind */
	/* torn: the last line has no newline */
	append_raw(idx, "1797120060000000 60000000 10 segment main - 2026-12-13/00-01-00.m");
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(1, rmr_catalog_find(c, &q, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-00-00.mp4", h.paths[0]);

	/* the next line after a torn tail starts clean and is found */
	make_file("2026-12-13/00-02-00.mp4", 10);
	char d[320];
	abs_path("2026-12-13/00-02-00.mp4", d, sizeof(d));
	rmr_cat_row_t after = {RMR_CAT_SEGMENT, "main", "", d, T0 + 2 * MIN, MIN, 10};
	ASSERT_EQ(0, rmr_catalog_write(c, &after));
	memset(&h, 0, sizeof(h));
	ASSERT_EQ(2, rmr_catalog_find(c, &q, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-02-00.mp4", h.paths[1]);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Only appends: a delete writes nothing, a lock appends the line again */
TEST catalog_forget_and_move_follow_the_files(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char a[320], b[320], d[320], idx[320];
	abs_path("2026-12-13/00-00-00.mp4", a, sizeof(a));
	abs_path("2026-12-13/00-01-00.mp4", b, sizeof(b));
	abs_path("2026-12-13/00-02-00.mp4", d, sizeof(d));
	make_file("2026-12-13/00-00-00.mp4", 10);
	make_file("2026-12-13/00-01-00.mp4", 10);
	make_file("2026-12-13/00-02-00.mp4", 10);
	rmr_cat_row_t r1 = {RMR_CAT_SEGMENT, "main", "", a, T0, MIN, 10};
	rmr_cat_row_t r2 = {RMR_CAT_SEGMENT, "main", "", b, T0 + MIN, MIN, 10};
	rmr_cat_row_t r3 = {RMR_CAT_SEGMENT, "main", "", d, T0 + 2 * MIN, MIN, 10};
	rmr_catalog_write(c, &r1);
	rmr_catalog_write(c, &r2);
	rmr_catalog_write(c, &r3);

	/* retention deletes b: the day file is not touched, the search
	 * passes over its line */
	index_file("2026-12-13", idx, sizeof(idx));
	static char before[4096], after[4096];
	slurp_file(idx, before, sizeof(before));
	unlink(b);
	rmr_catalog_forget(c, b);
	ASSERT_STR_EQ(before, slurp_file(idx, after, sizeof(after)));
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(2, rmr_catalog_find(c, &q, collect, &h));

	/* a lock moves d into a locked tree: its line is appended again with
	 * the new path, and the old one's file is gone */
	char locked[320];
	snprintf(locked, sizeof(locked), "%s/locked/2026-12-13/00-02-00.mp4", root);
	make_file("locked/2026-12-13/00-02-00.mp4", 10);
	unlink(d);
	rmr_catalog_moved(c, d, locked);
	ASSERT_EQ(4, line_count(idx));
	ASSERT(strstr(slurp_file(idx, after, sizeof(after)),
		      "1797120120000000 60000000 10 segment main - "
		      "locked/2026-12-13/00-02-00.mp4\n") != NULL);
	memset(&h, 0, sizeof(h));
	ASSERT_EQ(2, rmr_catalog_find(c, &q, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-00-00.mp4", h.paths[0]);
	ASSERT_STR_EQ("locked/2026-12-13/00-02-00.mp4", h.paths[1]); /* under the root: relative */
	rmr_catalog_close(c);

	/* a lock of a file whose line this run did not write appends nothing:
	 * the line is not known (the index job adds one) */
	c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char a2[320];
	snprintf(a2, sizeof(a2), "%s/locked/2026-12-13/00-00-00.mp4", root);
	make_file("locked/2026-12-13/00-00-00.mp4", 10);
	unlink(a);
	rmr_catalog_moved(c, a, a2);
	ASSERT_EQ(4, line_count(idx));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* What the search believes: a path twice is the last line's; an absolute
 * path only under a root; never a path out through "..", nor one that is
 * not a recording */
TEST catalog_find_checks_paths(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char idx[320], other[] = "/tmp/rmr_catalog_other_XXXXXX", line[1024];
	ASSERT(mkdtemp(other) != NULL);
	make_file("2026-12-13/00-00-00.mp4", 10);
	make_file("2026-12-13/x.txt", 10);
	make_file("2026-12-13/00-01-00.mp4", 10);
	index_file("2026-12-13", idx, sizeof(idx));
	append_raw(idx, "1797120000000000 1 10 segment main - 2026-12-13/00-00-00.mp4\n");
	append_raw(idx, "1797120000000000 2 10 segment main - 2026-12-13/00-00-00.mp4\n");
	append_raw(idx, "1797120000000001 1 10 segment main - 2026-12-13/x.txt\n");
	append_raw(idx,
		   "1797120000000002 1 10 segment main - 2026-12-13/../2026-12-13/00-01-00.mp4\n");
	/* one file, one spelling: the others are not lines of it */
	append_raw(idx, "1797120000000000 3 10 segment main - ./2026-12-13/00-00-00.mp4\n");
	append_raw(idx, "1797120000000000 4 10 segment main - 2026-12-13//00-00-00.mp4\n");
	append_raw(idx, "1797120000000000 5 10 segment main - 2026-12-13/./00-00-00.mp4\n");
	char cmd[400];
	snprintf(cmd, sizeof(cmd), "touch '%s/a.mp4'", other);
	ASSERT_EQ(0, system(cmd));
	snprintf(line, sizeof(line), "1797120000000003 1 10 clip main - %s/a.mp4\n", other);
	append_raw(idx, line);
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(1, rmr_catalog_find(c, &q, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-00-00.mp4", h.paths[0]);

	/* past 2038: the day keys do not go through time_t, which is 32 bits
	 * on some cameras' C libraries */
	{
		char i40[320];
		make_file("2040-03-01/12-00-00.mp4", 10);
		index_file("2040-03-01", i40, sizeof(i40));
		/* 2040-03-01T12:00:00Z */
		append_raw(i40, "2214216000000000 1 10 segment main - 2040-03-01/12-00-00.mp4\n");
		rmr_cat_query_t q40 = {NULL, NULL, -1, 2214129600000000LL, 2214216000000001LL};
		memset(&h, 0, sizeof(h));
		ASSERT_EQ(1, rmr_catalog_find(c, &q40, collect, &h));
		ASSERT_STR_EQ("2040-03-01/12-00-00.mp4", h.paths[0]);
	}

	/* the widest window: no overflow, and only the day files there read */
	rmr_cat_query_t all = {NULL, NULL, -1, INT64_MIN, INT64_MAX};
	memset(&h, 0, sizeof(h));
	ASSERT_EQ(2, rmr_catalog_find(c, &all, collect, &h));
	rmr_cat_query_t none = {NULL, NULL, -1, INT64_MAX, INT64_MIN};
	ASSERT_EQ(0, rmr_catalog_find(c, &none, collect, &h));
	rmr_catalog_close(c);

	/* the other card is a storage root of rmr's: its file is listed */
	c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	rmr_catalog_add_root(c, other);
	memset(&h, 0, sizeof(h));
	ASSERT_EQ(2, rmr_catalog_find(c, &q, collect, &h));

	/* a path's last line is matched, not an earlier one */
	append_raw(idx, "1797120000000004 1 10 segment sub - 2026-12-13/00-01-00.mp4\n");
	append_raw(idx, "1797120000000005 1 10 segment main - 2026-12-13/00-01-00.mp4\n");
	append_raw(idx, "1797120000000006 1 10 segment main - 2026-12-13/00-00-00.mp4\n");
	append_raw(idx, "1797120000000007 1 10 segment sub - 2026-12-13/00-00-00.mp4\n");
	rmr_cat_query_t qm = {"main", NULL, RMR_CAT_SEGMENT, T0, T0 + 3600 * 1000000LL};
	memset(&h, 0, sizeof(h));
	ASSERT_EQ(1, rmr_catalog_find(c, &qm, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-01-00.mp4", h.paths[0]);
	rmr_cat_query_t qs = {"sub", NULL, RMR_CAT_SEGMENT, T0, T0 + 3600 * 1000000LL};
	memset(&h, 0, sizeof(h));
	ASSERT_EQ(1, rmr_catalog_find(c, &qs, collect, &h));
	ASSERT_STR_EQ("2026-12-13/00-00-00.mp4", h.paths[0]);
	rmr_catalog_close(c);
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", other);
	ASSERT_EQ(0, system(cmd));
	root_free();
	PASS();
}

/* The card can be written by anyone who holds it: nothing under index/ is
 * opened through a symbolic link, index/ included */
TEST catalog_never_follows_a_link(void)
{
	root_new();
	char victim[320], idx[320], got[256], a[320];
	abs_path("victim", victim, sizeof(victim));
	abs_path("2026-12-13/00-00-00.mp4", a, sizeof(a));
	make_file("victim", 0);
	append_raw(victim, "precious\n");
	make_file("2026-12-13/00-00-00.mp4", 10);
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);

	/* a day file that is a link: no line, the target as it was */
	index_file("2026-12-13", idx, sizeof(idx));
	ASSERT_EQ(0, symlink(victim, idx));
	rmr_cat_row_t r = {RMR_CAT_SEGMENT, "main", "", a, T0, MIN, 10};
	ASSERT(rmr_catalog_write(c, &r) < 0);
	unlink(a);
	rmr_catalog_forget(c, a);
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(0, rmr_catalog_find(c, &q, collect, &h));
	ASSERT_STR_EQ("precious\n", slurp_file(victim, got, sizeof(got)));
	/* a FIFO in a day file's place: refused, not waited on */
	char idx14[320], b[320];
	index_file("2026-12-14", idx14, sizeof(idx14));
	ASSERT_EQ(0, mkfifo(idx14, 0644));
	abs_path("2026-12-14/00-00-00.mp4", b, sizeof(b));
	rmr_cat_row_t r14 = {RMR_CAT_SEGMENT, "main", "", b, T0 + 1440 * MIN, MIN, 10};
	ASSERT(rmr_catalog_write(c, &r14) < 0);
	/* a second name of another file (a hard link): not written */
	unlink(idx14);
	ASSERT_EQ(0, link(victim, idx14));
	ASSERT(rmr_catalog_write(c, &r14) < 0);
	ASSERT_STR_EQ("precious\n", slurp_file(victim, got, sizeof(got)));
	rmr_catalog_close(c);

	/* index/ itself a link to another folder: nothing written there */
	char cmd[700], dir[320], elsewhere[320];
	snprintf(dir, sizeof(dir), "%s/index", root);
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	ASSERT_EQ(0, system(cmd));
	abs_path("elsewhere", elsewhere, sizeof(elsewhere));
	ASSERT_EQ(0, mkdir(elsewhere, 0755));
	ASSERT_EQ(0, symlink(elsewhere, dir));
	make_file("2026-12-13/00-00-00.mp4", 10);
	c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	ASSERT(rmr_catalog_write(c, &r) < 0);
	ASSERT_EQ(0, rmr_catalog_find(c, &q, collect, &h));
	snprintf(cmd, sizeof(cmd), "test -z \"$(ls -A '%s')\"", elsewhere);
	ASSERT_EQ(0, system(cmd));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

TEST catalog_missing_file_not_found(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char a[320];
	abs_path("2026-12-13/00-00-00.mp4", a, sizeof(a));
	rmr_cat_row_t r = {RMR_CAT_SEGMENT, "main", "", a, T0, MIN, 10};
	rmr_catalog_write(c, &r); /* the file was never made */
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(0, rmr_catalog_find(c, &q, collect, &h));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

TEST catalog_bad_input_refused(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char sp[320];
	abs_path("2026-12-13/my clip.mp4", sp, sizeof(sp));
	rmr_cat_row_t bad = {RMR_CAT_SEGMENT, "main", "", sp, T0, MIN, 10};
	ASSERT(rmr_catalog_write(c, &bad) < 0); /* a path with a space: no line */
	rmr_cat_row_t tag = {RMR_CAT_CLIP, "main", "a b", "/x/y.mp4", T0, MIN, 10};
	ASSERT(rmr_catalog_write(c, &tag) < 0);
	rmr_catalog_close(c);
	/* no card: nothing is made, not the root and not a line */
	char gone[320], under[400];
	abs_path("no-card/raptor", gone, sizeof(gone));
	c = rmr_catalog_open(gone);
	ASSERT(c != NULL);
	snprintf(under, sizeof(under), "%s/2026-12-13/00-00-00.mp4", gone);
	rmr_cat_row_t nc = {RMR_CAT_SEGMENT, "main", "", under, T0, MIN, 10};
	ASSERT(rmr_catalog_write(c, &nc) < 0);
	ASSERT(access(gone, F_OK) != 0);
	rmr_cat_status_t st;
	rmr_catalog_status(c, &st);
	ASSERT(!st.available && !st.scanned);
	ASSERT_EQ(-ENOENT, rmr_catalog_job_start(c, RMR_CAT_JOB_INDEX));
	rmr_catalog_close(c);
	ASSERT(rmr_catalog_open("") == NULL);
	root_free();
	PASS();
}

/* An event line: its day is the local day of its start, and a reader of
 * file lines passes over it. A delete or a lock leaves it (a job drops
 * the events of a day with no recording left). */
TEST catalog_event_lines(void)
{
	root_new();
	setenv("TZ", "UTC0", 1);
	tzset();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	char a[320], b[320], idx[320], got[2048];
	abs_path("2026-12-13/00-00-00.mp4", a, sizeof(a));
	abs_path("2026-12-13/00-01-00.mp4", b, sizeof(b));
	make_file("2026-12-13/00-00-00.mp4", 10);
	make_file("2026-12-13/00-01-00.mp4", 10);
	rmr_cat_row_t r1 = {RMR_CAT_SEGMENT, "main", "", a, T0, MIN, 10};
	rmr_cat_row_t r2 = {RMR_CAT_SEGMENT, "main", "", b, T0 + MIN, MIN, 10};
	ASSERT_EQ(0, rmr_catalog_write(c, &r1));
	rmr_cat_event_t ev = {RMR_CAT_EV_SOUND, "main", T0 + 20 * 1000000LL, 3000000, -18};
	ASSERT_EQ(0, rmr_catalog_write_event(c, &ev));
	ASSERT_EQ(0, rmr_catalog_write(c, &r2));
	index_file("2026-12-13", idx, sizeof(idx));
	ASSERT_STR_EQ("1797120000000000 60000000 10 segment main - 2026-12-13/00-00-00.mp4\n"
		      "1797120020000000 3000000 sound main -18\n"
		      "1797120060000000 60000000 10 segment main - 2026-12-13/00-01-00.mp4\n",
		      slurp_file(idx, got, sizeof(got)));

	/* the search lists files only */
	hits_t h = {0};
	rmr_cat_query_t q = {NULL, NULL, -1, T0, T0 + 3600 * 1000000LL};
	ASSERT_EQ(2, rmr_catalog_find(c, &q, collect, &h));

	/* deletes and a lock leave it where it is */
	unlink(a);
	rmr_catalog_forget(c, a);
	char locked[320];
	snprintf(locked, sizeof(locked), "%s/locked/2026-12-13/00-01-00.mp4", root);
	make_file("locked/2026-12-13/00-01-00.mp4", 10);
	unlink(b);
	rmr_catalog_moved(c, b, locked);
	unlink(locked);
	rmr_catalog_forget(c, locked);
	ASSERT_EQ(4, line_count(idx));
	ASSERT(strstr(slurp_file(idx, got, sizeof(got)),
		      "1797120020000000 3000000 sound main -18\n") != NULL);

	/* the local day at the caller's offset: an hour west of UTC, T0 is
	 * the 12th */
	rmr_cat_event_t west = ev;
	west.utc_off_s = -3600;
	ASSERT_EQ(0, rmr_catalog_write_event(c, &west));
	char idx12[320];
	ASSERT_EQ(1, line_count(index_file("2026-12-12", idx12, sizeof(idx12))));

	/* past 2038: the day key does not go through time_t */
	rmr_cat_event_t late = ev;
	late.start_us = 2214216000000000LL; /* 2040-03-01T12:00:00Z */
	ASSERT_EQ(0, rmr_catalog_write_event(c, &late));
	char idx40[320];
	ASSERT_EQ(1, line_count(index_file("2040-03-01", idx40, sizeof(idx40))));

	/* refused: a peak out of range, a stream with a space, a bad kind */
	rmr_cat_event_t bad = ev;
	bad.value = 3;
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	bad.value = -121;
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	bad = ev;
	bad.stream = "a b";
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	bad.stream = "main\x01"; /* a job would drop its line */
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	/* a stream a reader would drop: 64 bytes or more */
	char longest[80];
	memset(longest, 's', sizeof(longest));
	longest[64] = '\0';
	bad = ev;
	bad.stream = longest;
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	longest[63] = '\0';
	ASSERT_EQ(0, rmr_catalog_write_event(c, &bad));
	bad = ev;
	bad.kind = (rmr_cat_ev_kind_t)7;
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	bad = ev;
	bad.utc_off_s = 86401;
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	/* a start the offset would overflow */
	bad = ev;
	bad.start_us = INT64_MAX - 5;
	bad.utc_off_s = 3600;
	ASSERT(rmr_catalog_write_event(c, &bad) < 0);
	ASSERT(rmr_catalog_write_event(c, NULL) < 0);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

TEST catalog_failed_close_writes_no_line(void)
{
	root_new();
	rmr_catalog_t *c = rmr_catalog_open(root);
	ASSERT(c != NULL);
	rmr_io_t *io = rmr_io_create(256 * 1024);
	ASSERT(io != NULL);
	char good[320], idx[320];
	abs_path("2026-12-13/00-00-00.mp4", good, sizeof(good));
	make_file("2026-12-13/00-00-00.mp4", 0);
	int fg = open(good, O_WRONLY | O_TRUNC);
	int fb = open("/dev/full", O_WRONLY); /* every write fails with ENOSPC */
	ASSERT(fg >= 0 && fb >= 0);
	rmr_io_watch_t wb = {0}, wg = {0};
	rmr_catalog_watch(c, &wb);
	rmr_catalog_watch(c, &wg);
	ASSERT_EQ(0, rmr_io_watch(io, fb, &wb));
	ASSERT_EQ(0, rmr_io_watch(io, fg, &wg));
	char buf[4096];
	memset(buf, 'x', sizeof(buf));
	ASSERT_EQ(0, rmr_io_write(io, fb, buf, sizeof(buf)));
	ASSERT_EQ(0, rmr_io_write(io, fg, buf, sizeof(buf)));
	rmr_cat_row_t rb = {RMR_CAT_SEGMENT, "main", "", "/dev/full", T0, MIN, 4096};
	rmr_cat_row_t rg = {RMR_CAT_SEGMENT, "main", "", good, T0 + MIN, MIN, 4096};
	rmr_catalog_close_file(io, fb, &wb, c, &rb);
	rmr_catalog_close_file(io, fg, &wg, c, &rg);
	rmr_io_drain(io);
	/* only the good file has a line */
	index_file("2026-12-13", idx, sizeof(idx));
	ASSERT_EQ(1, line_count(idx));

	/* a file that reports to no watch: closed, and no line */
	char un[320];
	abs_path("2026-12-13/00-02-00.mp4", un, sizeof(un));
	make_file("2026-12-13/00-02-00.mp4", 0);
	int fu = open(un, O_WRONLY);
	ASSERT(fu >= 0);
	rmr_io_watch_t wu = {0};
	rmr_catalog_watch(c, &wu);
	rmr_cat_row_t ru = {RMR_CAT_SEGMENT, "main", "", un, T0 + 2 * MIN, MIN, 0};
	rmr_catalog_close_file(io, fu, &wu, c, &ru);
	rmr_io_drain(io);
	ASSERT_EQ(1, line_count(idx));
	ASSERT(fcntl(fu, F_GETFD) < 0); /* closed */
	rmr_io_destroy(io);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

static struct {
	int calls;
	uint32_t num;
	bool ok;
} notes;

static void note_close(rmr_io_watch_t *w, uint32_t num, bool ok)
{
	(void)w;
	notes.calls++;
	notes.num = num;
	notes.ok = ok;
}

/* rmr_io's watch tells its owner of each close as it runs */
TEST io_watch_tells_of_each_close(void)
{
	root_new();
	rmr_io_t *io = rmr_io_create(256 * 1024);
	ASSERT(io != NULL);
	char data[320];
	abs_path("data.bin", data, sizeof(data));
	int good = open(data, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	ASSERT(good >= 0);
	rmr_io_watch_t w = {.closed = note_close};
	memset(&notes, 0, sizeof(notes));
	ASSERT_EQ(0, rmr_io_watch(io, good, &w));
	ASSERT_EQ(0, rmr_io_write(io, good, "ok", 2));
	rmr_io_sync(io, good);
	ASSERT_EQ(2u, rmr_io_close(io, good)); /* after the sync */
	rmr_io_drain(io);
	ASSERT_EQ(1, notes.calls); /* the close only, not the sync */
	ASSERT_EQ(2u, notes.num);
	ASSERT(notes.ok);

	int bad = open("/dev/full", O_WRONLY);
	ASSERT(bad >= 0);
	memset(&notes, 0, sizeof(notes));
	ASSERT_EQ(0, rmr_io_watch(io, bad, &w));
	ASSERT_EQ(0, rmr_io_write(io, bad, "x", 1));
	ASSERT_EQ(3u, rmr_io_close(io, bad));
	rmr_io_drain(io);
	ASSERT_EQ(1, notes.calls);
	ASSERT_EQ(3u, notes.num);
	ASSERT(!notes.ok);

	/* a file reporting to no watch: number 0, no word */
	int none = open(data, O_WRONLY);
	ASSERT(none >= 0);
	memset(&notes, 0, sizeof(notes));
	ASSERT_EQ(0u, rmr_io_close(io, none));
	ASSERT_EQ(0u, rmr_io_close(io, -1));
	rmr_io_drain(io);
	ASSERT_EQ(0, notes.calls);

	rmr_io_destroy(io);
	root_free();
	PASS();
}

SUITE(catalog_suite)
{
	RUN_TEST(catalog_lines_round_trip);
	RUN_TEST(catalog_torn_and_malformed_lines_skipped);
	RUN_TEST(catalog_forget_and_move_follow_the_files);
	RUN_TEST(catalog_find_checks_paths);
	RUN_TEST(catalog_never_follows_a_link);
	RUN_TEST(catalog_missing_file_not_found);
	RUN_TEST(catalog_bad_input_refused);
	RUN_TEST(catalog_event_lines);
	RUN_TEST(catalog_failed_close_writes_no_line);
	RUN_TEST(io_watch_tells_of_each_close);
}
