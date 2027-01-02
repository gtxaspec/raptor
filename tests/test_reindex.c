/*
 * The catalog's jobs: what a file says (rmr_probe.c), and the scan, index
 * and rebuild (rmr_reindex.c) on files written by rmr's own muxer.
 */

#include "greatest.h"
#include "rmr_catalog.h"
#include "rmr_catalog_int.h"
#include "rmr_io.h"
#include "rmr_mux.h"
#include "rmr_probe.h"

#include <rss_sei.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SEC 1000000LL
#define T0  1797120000000000LL /* 2026-12-13T00:00:00Z */

static char root[64];

static void sh(const char *fmt, const char *a)
{
	char cmd[800];
	snprintf(cmd, sizeof(cmd), fmt, a);
	if (system(cmd) != 0)
		abort();
}

/* Names are local time: the tests say which zone */
static void zone(const char *tz)
{
	setenv("TZ", tz, 1);
	tzset();
}

static void root_new(void)
{
	zone("UTC0");
	snprintf(root, sizeof(root), "/tmp/rmr_reindex_test_XXXXXX");
	if (!mkdtemp(root))
		abort();
}

static void root_free(void)
{
	sh("chmod -R u+rwx '%s'", root);
	sh("rm -rf '%s'", root);
}

static char *at(const char *rel)
{
	static char p[8][400];
	static int i;
	i = (i + 1) % 8;
	snprintf(p[i], sizeof(p[i]), "%s/%s", root, rel);
	return p[i];
}

static void parent_of(const char *path)
{
	char dir[400];
	snprintf(dir, sizeof(dir), "%s", path);
	*strrchr(dir, '/') = '\0';
	sh("mkdir -p '%s'", dir);
}

static void put(const char *rel, const void *data, size_t len)
{
	parent_of(at(rel));
	FILE *f = fopen(at(rel), "wb");
	if (!f || fwrite(data, 1, len, f) != len)
		abort();
	fclose(f);
}

static void append(const char *rel, const char *text)
{
	parent_of(at(rel));
	FILE *f = fopen(at(rel), "ab");
	if (!f)
		abort();
	fputs(text, f);
	fclose(f);
}

/* The whole file; "" when there is none */
static const char *slurp(const char *rel)
{
	static char b[4][32768];
	static int i;
	i = (i + 1) % 4;
	b[i][0] = '\0';
	FILE *f = fopen(at(rel), "rb");
	if (f) {
		size_t n = fread(b[i], 1, sizeof(b[i]) - 1, f);
		b[i][n] = '\0';
		fclose(f);
	}
	return b[i];
}

static long long size_of(const char *rel)
{
	struct stat st;
	return stat(at(rel), &st) == 0 ? (long long)st.st_size : -1;
}

/* How many fragments the file holds, of any track */
static int moofs_of(const char *rel)
{
	uint8_t h[8];
	int n = 0;
	FILE *f = fopen(at(rel), "rb");
	if (!f)
		return -1;
	while (fread(h, 1, sizeof(h), f) == sizeof(h)) {
		uint32_t len = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
		n += !memcmp(h + 4, "moof", 4);
		if (len < sizeof(h) || fseek(f, (long)len - (long)sizeof(h), SEEK_CUR))
			break;
	}
	fclose(f);
	return n;
}

/* How many lines of the day file name this path */
static int lines_of(const char *idx, const char *path)
{
	const char *s = slurp(idx);
	size_t n = strlen(path);
	int count = 0;
	while (*s) {
		const char *nl = strchr(s, '\n');
		if (!nl)
			break;
		if ((size_t)(nl - s) > n && !strncmp(nl - n, path, n) && nl[-(long)n - 1] == ' ')
			count++;
		s = nl + 1;
	}
	return count;
}

static int line_total(const char *idx)
{
	int n = 0;
	for (const char *s = slurp(idx); *s; s++)
		n += *s == '\n';
	return n;
}

static int to_file(const void *buf, uint32_t len, void *ctx)
{
	return fwrite(buf, 1, len, ctx) == len ? 0 : -1;
}

/* record() loses this many seconds before frame at, all but some sound */
static struct {
	int at, sec;
} lost;

/* A recording as rmr writes one: frames at 10 fps, a fragment every
 * gop frames, each sample led by its capture time when utc_us is set.
 * closed: the mfra tail is there. */
static void record(const char *rel, int64_t utc_us, int frames, int gop, bool closed)
{
	static const uint8_t sps[] = {0x67, 0x64, 0x00, 0x28, 0xac};
	static const uint8_t pps[] = {0x68, 0xee, 0x3c, 0x80};
	parent_of(at(rel));
	FILE *f = fopen(at(rel), "wb");
	if (!f)
		abort();
	rmr_mux_t *m = rmr_mux_create(to_file, f);
	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 360, .timescale = 90000};
	rmr_mux_set_video(m, &vp, sps, sizeof(sps), pps, sizeof(pps), NULL, 0);
	if (lost.sec) {
		rmr_audio_params_t ap = {
			.codec = RMR_AUDIO_PCMU, .sample_rate = 8000, .channels = 1};
		rmr_mux_set_audio(m, &ap);
	}
	rmr_mux_start(m);
	int64_t gap = 0; /* in tenths of a second, a frame's time */
	for (int i = 0; i < frames; i++) {
		uint8_t s[128];
		int n = 0;
		if (lost.sec && i == lost.at) {
			uint8_t snd[160] = {0};
			rmr_audio_sample_t as = {
				.data = snd, .size = sizeof(snd), .dts = i * 800LL};
			rmr_mux_flush_fragment(m);
			rmr_mux_write_audio(m, &as);
			gap = lost.sec * 10LL;
		}
		if (utc_us)
			n = rss_sei_build_timestamp(s, sizeof(s), RSS_SEI_CODEC_H264,
						    RSS_SEI_PREFIX_AVCC,
						    (uint64_t)(utc_us + (i + gap) * SEC / 10), 0);
		static const uint8_t slice[24] = {0, 0, 0, 20, 0x65, 1, 2, 3};
		memcpy(s + n, slice, sizeof(slice));
		if (i % gop == 0)
			rmr_mux_flush_fragment(m);
		rmr_video_sample_t vs = {.data = s,
					 .size = (uint32_t)n + sizeof(slice),
					 .dts = (i + gap) * 9000LL,
					 .pts = (i + gap) * 9000LL,
					 .is_key = i % gop == 0};
		rmr_mux_write_video(m, &vs);
	}
	if (closed)
		rmr_mux_finalize(m);
	else
		rmr_mux_flush_fragment(m);
	rmr_mux_destroy(m);
	fclose(f);
}

static rmr_catalog_t *open_cat(void)
{
	rmr_catalog_t *c = rmr_catalog_open(root);
	if (!c)
		abort();
	c->fresh_s = 0; /* the tests' files are all just written */
	rmr_catalog_add_track(c, "main", "");
	rmr_catalog_add_track(c, "s1_main", "R");
	return c;
}

static rmr_cat_status_t run_job(rmr_catalog_t *c, rmr_cat_job_t job)
{
	if (rmr_catalog_job_start(c, job) != 0)
		abort();
	rmr_catalog_job_wait(c);
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	return s;
}

/* The status once its scan is done */
static rmr_cat_status_t scanned(rmr_catalog_t *c)
{
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s); /* starts the scan when needed */
	rmr_catalog_job_wait(c);
	rmr_catalog_status(c, &s);
	return s;
}

static const char *line(char *out, size_t cap, long long start, long long len, const char *rel,
			const char *kind, const char *stream, const char *tag)
{
	snprintf(out, cap, "%lld %lld %lld %s %s %s %s\n", start, len, size_of(rel), kind, stream,
		 tag, rel);
	return out;
}

/* ── What a file says ── */

TEST probe_reads_rmr_files(void)
{
	root_new();
	record("a.mp4", T0 + 123456, 50, 10, true);
	rmr_probe_t p;
	ASSERT_EQ(0, rmr_probe_file(AT_FDCWD, at("a.mp4"), &p, NULL, NULL));
	ASSERT_EQ(5 * SEC, p.media_us);
	ASSERT_EQ(T0 + 123456, p.first_utc_us);
	ASSERT_EQ(T0 + 123456 + 49 * SEC / 10, p.last_utc_us);
	ASSERT_EQ(5, p.fragments);
	ASSERT(!p.truncated);

	record("b.mp4", 0, 30, 10, false); /* no SEI, never closed */
	ASSERT_EQ(0, rmr_probe_file(AT_FDCWD, at("b.mp4"), &p, NULL, NULL));
	ASSERT_EQ(3 * SEC, p.media_us);
	ASSERT_EQ(0, p.first_utc_us);

	/* cut inside the last fragment's data: the ones before it count */
	ASSERT_EQ(0, truncate(at("b.mp4"), size_of("b.mp4") - 5));
	ASSERT_EQ(0, rmr_probe_file(AT_FDCWD, at("b.mp4"), &p, NULL, NULL));
	ASSERT_EQ(2 * SEC, p.media_us);
	ASSERT(p.truncated);

	put("empty.mp4", "", 0);
	ASSERT_EQ(1, rmr_probe_file(AT_FDCWD, at("empty.mp4"), &p, NULL, NULL));
	put("text.mp4", "this is not a recording at all", 30);
	ASSERT_EQ(1, rmr_probe_file(AT_FDCWD, at("text.mp4"), &p, NULL, NULL));
	record("init.mp4", 0, 0, 10, true); /* opened, no frame */
	ASSERT_EQ(1, rmr_probe_file(AT_FDCWD, at("init.mp4"), &p, NULL, NULL));
	ASSERT_EQ(-ENOENT, rmr_probe_file(AT_FDCWD, at("none.mp4"), &p, NULL, NULL));
	ASSERT_EQ(0, symlink(at("a.mp4"), at("link.mp4")));
	ASSERT(rmr_probe_file(AT_FDCWD, at("link.mp4"), &p, NULL, NULL) < 0);
	root_free();
	PASS();
}

/* Every prefix of a file, and thousands of damaged copies: an answer,
 * no crash, no read past a box (ASan), no hang */
TEST probe_takes_damaged_files(void)
{
	root_new();
	record("a.mp4", T0, 12, 4, true);
	static uint8_t orig[8192], b[8192];
	FILE *f = fopen(at("a.mp4"), "rb");
	ASSERT(f != NULL);
	size_t n = fread(orig, 1, sizeof(orig), f);
	fclose(f);
	ASSERT(n > 500 && n < sizeof(orig));
	rmr_probe_t p;
	int64_t most = 0;
	for (size_t len = 0; len <= n; len++) {
		put("cut.mp4", orig, len);
		int r = rmr_probe_file(AT_FDCWD, at("cut.mp4"), &p, NULL, NULL);
		ASSERT(r == 0 || r == 1);
		if (r == 0) {
			ASSERT(p.media_us >= most); /* more file, never less of it */
			most = p.media_us;
		}
	}
	ASSERT_EQ(12 * SEC / 10, most);

	uint32_t seed = 1;
	for (int round = 0; round < 6000; round++) {
		memcpy(b, orig, n);
		int hits = 1 + round % 8;
		for (int i = 0; i < hits; i++) {
			seed = seed * 1103515245u + 12345u;
			size_t where = (seed >> 8) % (n - 4);
			seed = seed * 1103515245u + 12345u;
			static const uint8_t vals[] = {0, 1, 7, 8, 0x7f, 0x80, 0xfe, 0xff};
			if (round % 2)
				b[where] = vals[(seed >> 16) % sizeof(vals)];
			else /* a whole length field */
				memset(b + where, vals[(seed >> 16) % sizeof(vals)], 4);
		}
		put("mut.mp4", b, n);
		int r = rmr_probe_file(AT_FDCWD, at("mut.mp4"), &p, NULL, NULL);
		ASSERT(r == 0 || r == 1);
	}
	root_free();
	PASS();
}

/* ── Scan and index ── */

/* A card from before the catalog, and a day half indexed */
TEST index_adds_the_missing_lines(void)
{
	root_new();
	const char *seg = "2026-12-12/10/10-00-00.mp4";
	const char *rear = "2026-12-12/10/10-00-00_R.mp4";
	const char *dup = "2026-12-12/10/10-00-00.1.mp4";
	const char *clip = "clips/2026-12-12/11-00-00.mp4";
	const char *lock = "locked/2026-12-12/12/12-00-00.mp4";
	const char *tl = "timelapse/2026-12-12/00-00-00.mp4";
	const char *old = "2026-12-13/00-00-00.mp4"; /* has its line */
	const char *new = "2026-12-13/00-05-00.mp4"; /* does not */
	int64_t d = T0 - 86400 * SEC;
	record(seg, d + 36000 * SEC + 250000, 20, 10, true);
	record(rear, d + 36000 * SEC + 260000, 20, 10, true);
	record(dup, d + 36000 * SEC + 3 * SEC, 10, 10, true);
	record(clip, d + 39595 * SEC, 80, 10, true);
	record(lock, d + 43200 * SEC, 10, 10, true);
	record(tl, d + 1 * SEC, 30, 1, true); /* its capture times: 3 s apart */
	record(old, T0, 10, 10, true);
	record(new, T0 + 300 * SEC, 10, 10, true);
	/* what rmr wrote for the old one, finer than the file says */
	char kept[256];
	line(kept, sizeof(kept), T0 + 12345, SEC + 7, old, "segment", "main", "-");
	append("index/2026-12-13.idx", kept);
	put("2026-12-12/notes.txt", "x", 1); /* not rmr's: left out */
	put("2026-12-12/holiday.mp4", "x", 1);

	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.available && s.scanned);
	ASSERT_EQ(RMR_CAT_JOB_IDLE, s.job);
	ASSERT_EQ(2, s.unindexed_days);
	ASSERT_EQ(7, s.unindexed_files);
	ASSERT(!s.has_last);
	ASSERT_EQ(-1, size_of("index/2026-12-12.idx")); /* a scan writes nothing */

	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT(s.has_last);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(2, s.last.days);
	ASSERT_EQ(7, s.last.added);
	ASSERT_EQ(0, s.last.fixed);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_EQ(0, s.last.skipped);
	ASSERT_EQ(0, s.last.errors);
	ASSERT_EQ(0, s.unindexed_days);
	ASSERT_EQ(0, s.unindexed_files);

	/* the lines, sorted by start */
	char want[2048] = "", l[256];
	strcat(want, line(l, sizeof(l), d + SEC, 29 * SEC / 10, tl, "timelapse", "main", "-"));
	strcat(want,
	       line(l, sizeof(l), d + 36000 * SEC + 250000, 2 * SEC, seg, "segment", "main", "-"));
	strcat(want, line(l, sizeof(l), d + 36000 * SEC + 260000, 2 * SEC, rear, "segment",
			  "s1_main", "R"));
	strcat(want, line(l, sizeof(l), d + 36003 * SEC, SEC, dup, "segment", "main", "-"));
	strcat(want, line(l, sizeof(l), d + 39595 * SEC, 8 * SEC, clip, "clip", "main", "-"));
	strcat(want, line(l, sizeof(l), d + 43200 * SEC, SEC, lock, "segment", "main", "-"));
	ASSERT_STR_EQ(want, slurp("index/2026-12-12.idx"));
	snprintf(want, sizeof(want), "%s%s", kept,
		 line(l, sizeof(l), T0 + 300 * SEC, SEC, new, "segment", "main", "-"));
	ASSERT_STR_EQ(want, slurp("index/2026-12-13.idx"));

	/* again: nothing to do, and nothing rewritten */
	struct stat a, b;
	ASSERT_EQ(0, stat(at("index/2026-12-12.idx"), &a));
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(0, s.last.days);
	ASSERT_EQ(0, s.last.added);
	ASSERT_EQ(0, stat(at("index/2026-12-12.idx"), &b));
	ASSERT_EQ(a.st_ino, b.st_ino);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Time lost inside a recording counts in its length, a fragment of sound alone
 * does not, and a rebuild keeps a length only while it is near the file's own */
TEST lost_time_is_in_the_length(void)
{
	const char *rel = "2026-12-13/00-00-00.mp4", *idx = "index/2026-12-13.idx";
	const int64_t own = 24 * SEC; /* 4 s of video and the 20 s between */
	char want[256];
	rmr_probe_t p;
	root_new();
	lost.at = 20;
	lost.sec = 20;
	record(rel, T0, 40, 10, true);
	lost.sec = 0;
	ASSERT_EQ(0, rmr_probe_file(AT_FDCWD, at(rel), &p, NULL, NULL));
	ASSERT_EQ(5, moofs_of(rel));
	ASSERT_EQ(4, p.fragments); /* the sound's is none of them */
	ASSERT_EQ(own, p.media_us);

	rmr_catalog_t *c = open_cat();
	ASSERT_EQ(RMR_CAT_OK, run_job(c, RMR_CAT_JOB_INDEX).last.result);
	ASSERT_STR_EQ(line(want, sizeof(want), T0, own, rel, "segment", "main", "-"), slurp(idx));
	/* a line some seconds off the file is rmr's own, from open to close */
	static const int off[] = {14, -14, 16, -16};
	for (int i = 0; i < 4; i++) {
		line(want, sizeof(want), T0, own + off[i] * SEC, rel, "segment", "main", "-");
		put(idx, want, strlen(want));
		ASSERT_EQ(RMR_CAT_OK, run_job(c, RMR_CAT_JOB_REBUILD).last.result);
		if (abs(off[i]) > 15)
			line(want, sizeof(want), T0, own, rel, "segment", "main", "-");
		ASSERT_STR_EQ(want, slurp(idx));
	}
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* No capture time in the file: the name, in the zone now set */
TEST index_without_capture_times_reads_the_name(void)
{
	root_new();
	zone("EST5");
	const char *seg = "2026-12-12/10-30-00.mp4";
	const char *unk = "2026-12-12/10-30-00_q.mp4"; /* a tag no track has */
	record(seg, 0, 20, 10, true);
	record(unk, 0, 20, 10, true);
	rmr_catalog_t *c = open_cat();
	run_job(c, RMR_CAT_JOB_INDEX);
	int64_t start = T0 - 86400 * SEC + (15 * 3600 + 1800) * SEC; /* 15:30Z */
	char want[512], l[256];
	snprintf(want, sizeof(want), "%s",
		 line(l, sizeof(l), start, 2 * SEC, seg, "segment", "main", "-"));
	strcat(want, line(l, sizeof(l), start, 2 * SEC, unk, "segment", "unknown", "q"));
	ASSERT_STR_EQ(want, slurp("index/2026-12-12.idx"));
	rmr_catalog_close(c);
	zone("UTC0");
	root_free();
	PASS();
}

/* ── Rebuild ── */

TEST rebuild_repairs_a_damaged_catalog(void)
{
	root_new();
	const char *good = "2026-12-13/00-00-00.mp4";
	const char *size = "2026-12-13/00-01-00.mp4";
	const char *when = "2026-12-13/00-02-00.mp4";
	const char *twice = "2026-12-13/00-03-00.mp4";
	const char *cut = "2026-12-13/00-04-00.mp4";
	record(good, T0, 20, 10, true);
	record(size, T0 + 60 * SEC, 20, 10, true);
	record(when, T0 + 120 * SEC, 20, 10, true);
	record(twice, T0 + 180 * SEC, 20, 10, true);
	record(cut, T0 + 240 * SEC, 20, 10, false);
	ASSERT_EQ(0, truncate(at(cut), size_of(cut) - 3));

	char keep[256], l[512], outside[400];
	line(keep, sizeof(keep), T0 + 4321, 2 * SEC + 99, good, "segment", "sub", "-");
	append("index/2026-12-13.idx", keep);
	snprintf(l, sizeof(l), "%lld %lld 7 segment sub - %s\n", T0 + 60 * SEC, 2 * SEC, size);
	append("index/2026-12-13.idx", l); /* wrong size; its stream is kept */
	append("index/2026-12-13.idx", line(l, sizeof(l), T0 + 7200 * SEC + 33 * SEC, 2 * SEC, when,
					    "segment", "main", "-")); /* wrong start */
	line(l, sizeof(l), T0 + 180 * SEC + 1, 2 * SEC, twice, "segment", "main", "-");
	append("index/2026-12-13.idx", l);
	append("index/2026-12-13.idx", l); /* twice */
	append("index/2026-12-13.idx",
	       "1 2 3 segment main - 2026-12-13/23-59-59.mp4\n"); /* stale */
	append("index/2026-12-13.idx", "garbage\n\n99999999999999999999 1 1 segment main - x\n");
	/* a file outside the root (clips on another card) keeps its line */
	char other[] = "/tmp/rmr_reindex_other_XXXXXX.mp4";
	ASSERT(mkstemps(other, 4) >= 0);
	snprintf(outside, sizeof(outside), "%lld 5 0 clip main - %s\n", T0 + 500 * SEC, other);
	append("index/2026-12-13.idx", outside);
	/* and one outside every root of rmr's is not believed */
	char stray[] = "/var/tmp/rmr_reindex_stray_XXXXXX.mp4", l2[512];
	ASSERT(mkstemps(stray, 4) >= 0);
	snprintf(l2, sizeof(l2), "%lld 5 0 clip main - %s\n", T0 + 501 * SEC, stray);
	append("index/2026-12-13.idx", l2);
	append("index/2026-12-13.idx", "17971200000"); /* torn */
	/* a day whose files are all gone, and a day never indexed */
	append("index/2026-12-01.idx", "1 2 3 segment main - 2026-12-01/00-00-00.mp4\n");
	record("2026-12-11/00-00-00.mp4", T0 - 2 * 86400 * SEC, 10, 10, true);

	rmr_catalog_t *c = open_cat();
	rmr_catalog_add_root(c, "/tmp");
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(3, s.last.days);
	ASSERT_EQ(2, s.last.added); /* the cut file and the 11th's */
	ASSERT_EQ(2, s.last.fixed); /* size and start */
	ASSERT_EQ(0, s.last.errors);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(-1, size_of("index/2026-12-01.idx"));
	ASSERT_EQ(1, line_total("index/2026-12-11.idx"));

	char want[2048] = "";
	strcat(want, keep); /* sound: as rmr wrote it */
	strcat(want, line(l, sizeof(l), T0 + 60 * SEC, 2 * SEC, size, "segment", "sub", "-"));
	strcat(want, line(l, sizeof(l), T0 + 120 * SEC, 2 * SEC, when, "segment", "main", "-"));
	strcat(want,
	       line(l, sizeof(l), T0 + 180 * SEC + 1, 2 * SEC, twice, "segment", "main", "-"));
	strcat(want, line(l, sizeof(l), T0 + 240 * SEC, SEC, cut, "segment", "main", "-"));
	strcat(want, outside);
	ASSERT_STR_EQ(want, slurp("index/2026-12-13.idx"));

	/* again: the same files */
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, s.last.days);
	ASSERT_EQ(0, s.last.added + s.last.fixed + s.last.removed);
	ASSERT_STR_EQ(want, slurp("index/2026-12-13.idx"));
	rmr_catalog_close(c);
	unlink(other);
	unlink(stray);
	root_free();
	PASS();
}

/* Event lines: a rebuild keeps them once each, and drops a day's events
 * when no recording is left in it */
TEST rebuild_keeps_event_lines(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4";
	record(a, T0, 20, 10, true);
	char l[512], want[2048] = "";
	const char *ev = "1797120005000000 2000000 sound main -30\n";
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"));
	append("index/2026-12-13.idx", ev);
	append("index/2026-12-13.idx", ev);				     /* twice */
	append("index/2026-12-13.idx", "1797120006000000 1 sound main 5\n"); /* peak out of range */
	/* a day with events and no recording left */
	append("index/2026-12-12.idx", "1797033600000000 2000000 sound main -30\n");

	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	strcat(want, line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"));
	strcat(want, ev);
	ASSERT_STR_EQ(want, slurp("index/2026-12-13.idx"));
	ASSERT_EQ(-1, size_of("index/2026-12-12.idx"));

	/* again: nothing to change */
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, s.last.days);
	ASSERT_EQ(0, s.last.added + s.last.fixed + s.last.removed);
	ASSERT_STR_EQ(want, slurp("index/2026-12-13.idx"));

	/* an index of a day with a file to add keeps the events */
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 20, 10, true);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", "sound main -30"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

static void count_file(void *ctx, const rmr_cat_row_t *row)
{
	if (row->kind == RMR_CAT_SEGMENT)
		(*(int *)ctx)++;
}

/* An event of a later rmr, its name or its extras not known here: no
 * recording holds it, so a job keeps it as it is. Malformed ones go, and
 * the search for files passes over one of seven fields. */
TEST events_of_a_later_rmr_are_kept(void)
{
	static const char *const keep[] = {
		"1797120001000000 12000000 motion sub 62 step=2000 s=0,12,62,40,8,0\n",
		"1797120002000000 9500000 detect sub 87 class=person\n",
		"1797120003000000 9500000 alert sub 91 class=person zone=front%20door,drive n=2\n",
		"1797120004000000 0 a-1_b main -2147483648\n",
		/* a name of 15 bytes, a stream of 63 */
		"1797120004500000 0 abcdefghijklmno "
		"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijk 2147483647\n",
		"1797120005000000 2000000 sound main -30 later=1\n",
	};
	static const char *const drop[] = {
		"1797120006000000 1 detect sub\n",		     /* no value */
		"1797120006000000 1 detect sub high class=person\n", /* not a number */
		"1797120006000000 1 detect sub 2147483648\n",	     /* over 32 bits */
		"1797120006000000 1 detect sub 87 person\n",	     /* no key */
		"1797120006000000 1 detect sub 87 =person\n",	     /* an empty key */
		"1797120006000000 1 detect sub 87 class=\n",	     /* an empty value */
		"1797120006000000 1 detect sub 87 Class=person\n",   /* a key's form */
		"1797120006000000 1 detect sub 87 class=a\tb\n",     /* a control character */
		"1797120006000000 1 Detect sub 87\n",		     /* a name's form */
		"1797120006000000 1 abcdefghijklmnop sub 87\n",	     /* a name of 16 */
		"1797120006000000 1 sound main -121\n",
		"1797120006000000 1 sound main 5 later=1\n",		    /* sound's own range */
		"1797120006000000 1 detect sub 87 class=person zone=a b\n", /* a space in a value */
	};
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4";
	record(a, T0, 20, 10, true);
	char l[512], want[2048] = "";
	strcat(want, line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"));
	append("index/2026-12-13.idx", l);
	for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
		append("index/2026-12-13.idx", keep[i]);
		strcat(want, keep[i]);
	}
	for (size_t i = 0; i < sizeof(drop) / sizeof(drop[0]); i++)
		append("index/2026-12-13.idx", drop[i]);

	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ((int)(sizeof(drop) / sizeof(drop[0])), s.last.removed);
	ASSERT_STR_EQ(want, slurp("index/2026-12-13.idx"));

	/* an index that rewrites the day keeps them too */
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 20, 10, true);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(0, s.last.removed);
	for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++)
		ASSERT(strstr(slurp("index/2026-12-13.idx"), keep[i]) != NULL);

	rmr_cat_query_t q = {NULL, NULL, -1, 0, INT64_MAX};
	int files = 0;
	ASSERT_EQ(2, rmr_catalog_find(c, &q, count_file, &files));
	ASSERT_EQ(2, files);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Lines of a file of any size (slurp keeps 32 KB), all of them, or
 * those that end in " path" */
static int big_lines(const char *rel, const char *path)
{
	FILE *f = fopen(at(rel), "rb");
	char l[1100];
	int n = 0;
	size_t pn = path ? strlen(path) : 0;
	while (f && fgets(l, sizeof(l), f)) {
		size_t ln = strlen(l);
		if (ln && l[ln - 1] == '\n')
			l[--ln] = '\0';
		n += !path || (ln > pn && l[ln - pn - 1] == ' ' && !strcmp(l + ln - pn, path));
	}
	if (f)
		fclose(f);
	return n;
}

/* A day with more events than it keeps: rmr stops writing them, and a
 * job keeps the day's files whatever the events */
TEST too_many_events_never_fail_a_day(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4";
	record(a, T0, 20, 10, true);
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 20, 10, true); /* no line */
	char l[512];
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"));
	rmr_catalog_t *c = open_cat();
	rmr_cat_event_t ev = {RMR_CAT_EV_DETECT, "main", T0, SEC, 20};
	for (int i = 0; i < 20000; i++) {
		ev.start_us = T0 + i;
		ASSERT_EQ(0, rmr_catalog_write_event(c, &ev));
	}
	ev.start_us = T0 + 20000;
	ASSERT(rmr_catalog_write_event(c, &ev) < 0); /* the 20,001st */
	ASSERT(rmr_catalog_write_event(c, &ev) < 0);
	/* counted per day: another day takes events, and coming back to
	 * this one does not start its count again */
	ev.start_us = T0 + 86400 * SEC;
	ASSERT_EQ(0, rmr_catalog_write_event(c, &ev));
	ev.start_us = T0 + 20000;
	ASSERT(rmr_catalog_write_event(c, &ev) < 0);
	sh("rm -f '%s/index/2026-12-14.idx'", root);
	/* one more, as another run of rmr would add it */
	append("index/2026-12-13.idx", "1797120000020001 1000000 sound main -20\n");
	ASSERT_EQ(20002, big_lines("index/2026-12-13.idx", NULL));

	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned && !s.scan_failed);
	ASSERT_EQ(1, s.unindexed_files);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, s.last.removed); /* the event past the limit */
	ASSERT_EQ(0, s.last.errors);
	ASSERT_EQ(20002, big_lines("index/2026-12-13.idx", NULL));
	ASSERT_EQ(1, big_lines("index/2026-12-13.idx", "2026-12-13/00-01-00.mp4"));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(0, s.last.removed);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A job holds a day's events in memory, so their size has a limit too */
TEST events_past_their_size_are_dropped(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4";
	record(a, T0, 20, 10, true);
	char l[1024], x[941], path[600];
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"));
	memset(x, 'x', sizeof(x) - 1);
	x[sizeof(x) - 1] = '\0';
	snprintf(path, sizeof(path), "%s/index/2026-12-13.idx", root);
	FILE *f = fopen(path, "a");
	ASSERT(f != NULL);
	int len = 0;
	for (int i = 0; i < 3000; i++)
		len = fprintf(f, "%lld 1 detect sub 87 class=%s\n", (long long)T0 + 1000 + i, x);
	/* past the limit even a short one goes, and the day's file stays */
	fprintf(f, "%lld 1 detect sub 87\n", (long long)T0 + 9000);
	fclose(f);
	int fit = 2 * 1024 * 1024 / len;
	ASSERT(fit > 2000 && fit < 3000);

	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(0, s.last.errors);
	ASSERT_EQ(3001 - fit, s.last.removed);
	ASSERT_EQ(1 + fit, big_lines("index/2026-12-13.idx", NULL));
	ASSERT_EQ(1, big_lines("index/2026-12-13.idx", a));
	/* and the day is settled */
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_EQ(1 + fit, big_lines("index/2026-12-13.idx", NULL));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Past twice the limit the events are cut while the day is still being
 * read: what comes after the cut goes, though it would fit in the room
 * left, and a file's line there stays */
TEST a_day_cut_while_it_is_read_keeps_the_first(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4";
	record(a, T0, 20, 10, true);
	char l[1024], x[941], path[600];
	memset(x, 'x', sizeof(x) - 1);
	x[sizeof(x) - 1] = '\0';
	sh("mkdir -p '%s/index'", root);
	snprintf(path, sizeof(path), "%s/index/2026-12-13.idx", root);
	FILE *f = fopen(path, "a");
	ASSERT(f != NULL);
	const int limit = 2 * 1024 * 1024;
	int len = 0, n = 0;
	for (; n * len < 2 * limit; n++) /* the last of them brings the cut */
		len = fprintf(f, "%lld 1 detect sub 87 class=%s\n", (long long)T0 + 1000 + n, x);
	int one = fprintf(f, "%lld 1 detect sub 87\n", (long long)T0 + 9000);
	fputs(line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"), f);
	fclose(f);
	int fit = limit / len;
	ASSERT(limit - fit * len > one); /* room for the short one */

	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(n + 1 - fit, s.last.removed);
	ASSERT_EQ(1 + fit, big_lines("index/2026-12-13.idx", NULL));
	ASSERT_EQ(1, big_lines("index/2026-12-13.idx", a));
	ASSERT_EQ(0, big_lines("index/2026-12-13.idx", "87"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Duplicates take no room: a day of exactly the limit, its first half
 * there four times, keeps every event */
TEST duplicate_events_take_no_room(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4";
	record(a, T0, 20, 10, true);
	char l[1024], x[1024], path[600];
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, 2 * SEC, a, "segment", "main", "-"));
	/* a line of 1024 bytes with its newline: 2048 of them are 2 MB */
	int head = snprintf(l, sizeof(l), "%lld 1 detect sub 87 class=", (long long)T0 + 1000);
	memset(x, 'x', sizeof(x));
	x[1023 - head] = '\0';
	snprintf(path, sizeof(path), "%s/index/2026-12-13.idx", root);
	FILE *f = fopen(path, "a");
	ASSERT(f != NULL);
	for (int i = 0; i < 4 * 1024; i++)
		fprintf(f, "%lld 1 detect sub 87 class=%s\n", (long long)T0 + 1000 + i % 1024, x);
	for (int i = 1024; i < 2048; i++)
		fprintf(f, "%lld 1 detect sub 87 class=%s\n", (long long)T0 + 1000 + i, x);
	fclose(f);

	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(3 * 1024, s.last.removed);
	ASSERT_EQ(1 + 2048, big_lines("index/2026-12-13.idx", NULL));
	/* one more is past it */
	append("index/2026-12-13.idx", "1797120009000000 1 detect sub 87\n");
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(1, s.last.removed);
	ASSERT_EQ(1 + 2048, big_lines("index/2026-12-13.idx", NULL));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

TEST unplayable_files_are_skipped_and_remembered(void)
{
	root_new();
	put("2026-12-13/00-00-00.mp4", "", 0);
	put("2026-12-13/00-01-00.mp4", "junk junk junk junk", 19);
	record("2026-12-13/00-02-00.mp4", 0, 0, 10, true);
	record("2026-12-13/00-03-00.mp4", T0, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	ASSERT_EQ(4, scanned(c).unindexed_files);
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(3, s.last.skipped);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(1, line_total("index/2026-12-13.idx"));
	ASSERT_EQ(3, line_total("index/skipped.lst"));
	rmr_catalog_close(c);

	/* after a restart they are still not asked for */
	c = open_cat();
	ASSERT_EQ(0, scanned(c).unindexed_files);
	/* a skipped file that changed is looked at again */
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	rmr_catalog_close(c);
	c = open_cat();
	ASSERT_EQ(1, scanned(c).unindexed_files);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(2, line_total("index/skipped.lst"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* ── Alongside the recorder ── */

/* The close of a file rmr has open, as rmr_main does it, and its line */
static void settle(const char *rel, rmr_catalog_t *c, rmr_io_t *io, int fd, int64_t start)
{
	rmr_io_watch_t w = {0};
	rmr_catalog_watch(c, &w);
	if (rmr_io_watch(io, fd, &w) != 0)
		abort();
	rmr_cat_row_t r = {RMR_CAT_SEGMENT,	  "main", "", at(rel), start, SEC,
			   (uint64_t)size_of(rel)};
	rmr_catalog_close_file(io, fd, &w, c, &r);
	rmr_io_drain(io);
}

TEST open_files_are_left_alone(void)
{
	root_new();
	const char *open_now = "2026-12-13/00-01-00.mp4";
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record(open_now, T0 + 60 * SEC, 10, 10, false);
	rmr_io_t *io = rmr_io_create(256 * 1024);
	rmr_catalog_t *c = open_cat();
	int fd = open(at(open_now), O_WRONLY | O_APPEND);
	ASSERT(fd >= 0);
	rmr_catalog_hold(c, at(open_now));

	ASSERT_EQ(1, scanned(c).unindexed_files);
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, s.total_files == 0); /* idle: no progress shown */
	ASSERT_EQ(0, lines_of("index/2026-12-13.idx", open_now));

	settle(open_now, c, io, fd, T0 + 60 * SEC);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", open_now));
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(0, s.last.added);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", open_now));
	rmr_catalog_close(c);
	rmr_io_destroy(io);
	root_free();
	PASS();
}

/* The close's fsync waits for the test to say go: the lock comes between
 * the close being queued and its line, every time */
extern void (*test_fsync_hook)(int fd);
static int close_go;

static void hold_close(int fd)
{
	(void)fd;
	while (!__atomic_load_n(&close_go, __ATOMIC_ACQUIRE))
		usleep(1000);
}

/* A lock moves a file still open, or closing: its line has the new path */
TEST lock_of_a_file_not_yet_written(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4", *al = "locked/2026-12-13/00-00-00.mp4";
	const char *b = "2026-12-13/00-01-00.mp4", *bl = "locked/2026-12-13/00-01-00.mp4";
	record(a, T0, 10, 10, true);
	record(b, T0 + 60 * SEC, 10, 10, true);
	parent_of(at(al));
	rmr_io_t *io = rmr_io_create(256 * 1024);
	rmr_catalog_t *c = open_cat();
	rmr_catalog_hold(c, at(a));
	rmr_catalog_hold(c, at(b));
	ASSERT_EQ(0, rename(at(a), at(al)));
	rmr_catalog_moved(c, at(a), at(al));
	int fa = open(at(al), O_WRONLY | O_APPEND);
	settle(al, c, io, fa, T0);

	/* moved between the close being queued and its line */
	int fb = open(at(b), O_WRONLY | O_APPEND);
	rmr_io_watch_t w = {0};
	rmr_catalog_watch(c, &w);
	ASSERT_EQ(0, rmr_io_watch(io, fb, &w));
	rmr_cat_row_t r = {RMR_CAT_SEGMENT,	"main", "", at(b), T0 + 60 * SEC, SEC,
			   (uint64_t)size_of(b)};
	close_go = 0;
	test_fsync_hook = hold_close;
	rmr_catalog_close_file(io, fb, &w, c, &r);
	ASSERT_EQ(0, rename(at(b), at(bl)));
	rmr_catalog_moved(c, at(b), at(bl));
	__atomic_store_n(&close_go, 1, __ATOMIC_RELEASE);
	rmr_io_drain(io);
	test_fsync_hook = NULL;
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", al));
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", bl));
	ASSERT_EQ(2, line_total("index/2026-12-13.idx"));
	rmr_catalog_close(c);
	rmr_io_destroy(io);
	root_free();
	PASS();
}

TEST counts_follow_failed_closes_and_deletes(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 10, 10, true);
	rmr_io_t *io = rmr_io_create(256 * 1024);
	rmr_catalog_t *c = open_cat();
	run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(0, scanned(c).unindexed_files);

	/* a close that fails leaves a file with no line */
	const char *bad = "2026-12-13/00-02-00.mp4";
	record(bad, T0 + 120 * SEC, 10, 10, true);
	int fd = open("/dev/full", O_WRONLY);
	ASSERT(fd >= 0);
	rmr_catalog_hold(c, at(bad));
	ASSERT_EQ(0, rmr_io_write(io, fd, "x", 1));
	settle(bad, c, io, fd, T0 + 120 * SEC);
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	ASSERT_EQ(1, s.unindexed_days);
	ASSERT_EQ(1, s.unindexed_files);

	/* and retention deleting it, unindexed, takes it off the count */
	unlink(at(bad));
	rmr_catalog_forget(c, at(bad));
	rmr_catalog_status(c, &s);
	ASSERT_EQ(0, s.unindexed_files);
	rmr_catalog_close(c);
	rmr_io_destroy(io);
	root_free();
	PASS();
}

/* rmr's own writes, deletes and locks land in the middle of a job: the
 * busy question is asked between files, on the job's thread */
static struct {
	rmr_catalog_t *c;
	int calls;
} mid;

static bool meddle(void *ctx)
{
	(void)ctx;
	if (++mid.calls != 4)
		return false;
	record("2026-12-13/00-09-00.mp4", T0 + 540 * SEC, 10, 10, true);
	rmr_cat_row_t r = {RMR_CAT_SEGMENT,
			   "main",
			   "",
			   at("2026-12-13/00-09-00.mp4"),
			   T0 + 540 * SEC + 5,
			   SEC,
			   (uint64_t)size_of("2026-12-13/00-09-00.mp4")};
	rmr_catalog_write(mid.c, &r);
	/* one already read and one not yet, of each */
	unlink(at("2026-12-13/00-00-00.mp4"));
	rmr_catalog_forget(mid.c, at("2026-12-13/00-00-00.mp4"));
	unlink(at("2026-12-13/00-05-00.mp4"));
	rmr_catalog_forget(mid.c, at("2026-12-13/00-05-00.mp4"));
	parent_of(at("locked/2026-12-13/00-01-00.mp4"));
	if (rename(at("2026-12-13/00-01-00.mp4"), at("locked/2026-12-13/00-01-00.mp4")))
		abort();
	rmr_catalog_moved(mid.c, at("2026-12-13/00-01-00.mp4"),
			  at("locked/2026-12-13/00-01-00.mp4"));
	return false;
}

TEST changes_during_a_job_are_kept(void)
{
	root_new();
	rmr_catalog_t *c = open_cat();
	for (int i = 0; i < 8; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "2026-12-13/00-%02d-00.mp4", i);
		record(rel, T0 + i * 60 * SEC, 10, 10, true);
		if (i < 6 && i != 3) { /* some with lines (rmr's), some without */
			rmr_cat_row_t r = {
				RMR_CAT_SEGMENT,       "main", "", at(rel), T0 + i * 60 * SEC, SEC,
				(uint64_t)size_of(rel)};
			ASSERT_EQ(0, rmr_catalog_write(c, &r));
		}
	}
	mid.c = c;
	mid.calls = 0;
	rmr_catalog_set_busy(c, meddle, NULL);
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT(mid.calls > 4);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	const char *idx = "index/2026-12-13.idx";
	ASSERT_EQ(1, lines_of(idx, "2026-12-13/00-09-00.mp4"));
	ASSERT_EQ(0, lines_of(idx, "2026-12-13/00-00-00.mp4"));
	ASSERT_EQ(0, lines_of(idx, "2026-12-13/00-05-00.mp4"));
	ASSERT_EQ(0, lines_of(idx, "2026-12-13/00-01-00.mp4"));
	ASSERT_EQ(1, lines_of(idx, "locked/2026-12-13/00-01-00.mp4"));
	for (int i = 2; i < 8; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "2026-12-13/00-%02d-00.mp4", i);
		if (i != 5)
			ASSERT_EQ(1, lines_of(idx, rel));
	}
	ASSERT_EQ(7, line_total(idx));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Closes keep appending while rebuilds run over and over, the day's
 * rewrite included: every file has one line at the end */
static struct {
	rmr_catalog_t *c;
	int n;
	int stop;
} hammer;

static void *closer(void *arg)
{
	(void)arg;
	while (hammer.n < 150 && !__atomic_load_n(&hammer.stop, __ATOMIC_RELAXED)) {
		int i = hammer.n;
		char rel[64], path[400];
		snprintf(rel, sizeof(rel), "2026-12-13/01-%02d-%02d.mp4", i / 60, i % 60);
		snprintf(path, sizeof(path), "%s/%s", root, rel);
		rmr_catalog_hold(hammer.c, path);
		record(rel, T0 + 3600 * SEC + i * SEC, 2, 10, true);
		rmr_io_t *io = rmr_io_create(64 * 1024);
		int fd = open(path, O_WRONLY | O_APPEND);
		rmr_io_watch_t w = {0};
		rmr_catalog_watch(hammer.c, &w);
		rmr_io_watch(io, fd, &w);
		rmr_cat_row_t r = {RMR_CAT_SEGMENT,	      "main", "", path,
				   T0 + 3600 * SEC + i * SEC, SEC,    0};
		rmr_catalog_close_file(io, fd, &w, hammer.c, &r);
		rmr_io_destroy(io);
		hammer.n = i + 1;
		usleep(1500);
	}
	return NULL;
}

TEST closes_during_rebuilds_lose_nothing(void)
{
	root_new();
	for (int i = 0; i < 40; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "2026-12-13/00-00-%02d.mp4", i);
		record(rel, T0 + i * SEC, 10, 10, true);
	}
	parent_of(at("2026-12-13/x"));
	rmr_catalog_t *c = open_cat();
	hammer.c = c;
	hammer.n = hammer.stop = 0;
	pthread_t t;
	ASSERT_EQ(0, pthread_create(&t, NULL, closer, NULL));
	for (int i = 0; i < 4; i++) {
		rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
		ASSERT_EQ(RMR_CAT_OK, s.last.result);
	}
	__atomic_store_n(&hammer.stop, 1, __ATOMIC_RELAXED);
	pthread_join(t, NULL);
	ASSERT(hammer.n > 10);
	static char all[65536];
	FILE *f = fopen(at("index/2026-12-13.idx"), "rb");
	ASSERT(f != NULL);
	size_t len = fread(all, 1, sizeof(all) - 1, f);
	all[len] = '\0';
	fclose(f);
	for (int i = 0; i < hammer.n; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), " 2026-12-13/01-%02d-%02d.mp4\n", i / 60, i % 60);
		const char *first = strstr(all, rel);
		ASSERT(first != NULL);
		ASSERT(strstr(first + 1, rel) == NULL);
	}
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Lines land while the rewrite is being flushed: they go to the old day
 * file, and the job appends them to the new one right after the rename.
 * Nothing is lost, and the job never waits on rmr nor rmr on it. */
static int late_writes;
static bool in_hook;

static void late_write(int fd)
{
	(void)fd;
	if (in_hook || late_writes >= 20)
		return;
	in_hook = true;
	char rel[64];
	snprintf(rel, sizeof(rel), "2026-12-13/02-00-%02d.mp4", late_writes);
	record(rel, T0 + 7200 * SEC + late_writes * SEC, 2, 10, true);
	rmr_cat_row_t r = {RMR_CAT_SEGMENT,
			   "main",
			   "",
			   at(rel),
			   T0 + 7200 * SEC + late_writes * SEC,
			   SEC,
			   (uint64_t)size_of(rel)};
	rmr_catalog_write(mid.c, &r);
	late_writes++;
	in_hook = false;
}

TEST lines_written_during_the_flush_are_kept(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	mid.c = c;
	late_writes = 0;
	test_fsync_hook = late_write;
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	test_fsync_hook = NULL;
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT(late_writes >= 2); /* the .new file's flush and the folder's */
	const char *idx = "index/2026-12-13.idx";
	ASSERT_EQ(1, lines_of(idx, "2026-12-13/00-00-00.mp4"));
	for (int i = 0; i < late_writes; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "2026-12-13/02-00-%02d.mp4", i);
		ASSERT_EQ(1, lines_of(idx, rel));
	}
	ASSERT_EQ(1 + late_writes, line_total(idx));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Lines an index file should not be believed about */
TEST hostile_lines_are_dropped(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	static char big[5000];
	memset(big, '7', sizeof(big) - 1);
	append("index/2026-12-13.idx", "1 1 1 segment main - ../../../etc/hostname.mp4\n");
	append("index/2026-12-13.idx", "1 1 1 segment main - /etc/passwd\n");
	append("index/2026-12-13.idx", "1 1 1 segment main - 2026-12-13/../../x.mp4\n");
	append("index/2026-12-13.idx", "-1 1 1 segment main - 2026-12-13/00-00-00.mp4\n");
	append("index/2026-12-13.idx", "1 1 1 segment main - 2026-12-13/00-00-00.mp4 extra\n");
	append("index/2026-12-13.idx", big);
	append("index/2026-12-13.idx", "\n");
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(6, s.last.removed);
	char l[256];
	ASSERT_STR_EQ(
		line(l, sizeof(l), T0, SEC, "2026-12-13/00-00-00.mp4", "segment", "main", "-"),
		slurp("index/2026-12-13.idx"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* ── One job at a time, cut short, unreadable ── */

static int gate; /* 0: hold the job; 1: let it run */
static int gate_reached;

static bool gated(void *ctx)
{
	(void)ctx;
	__atomic_store_n(&gate_reached, 1, __ATOMIC_RELAXED);
	return !__atomic_load_n(&gate, __ATOMIC_RELAXED);
}

TEST one_job_at_a_time_and_stop_leaves_the_old_file(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 10, 10, true);
	const char *before = "not a line\n";
	append("index/2026-12-13.idx", before);
	rmr_catalog_t *c = open_cat();
	rmr_catalog_set_busy(c, gated, NULL);
	gate = gate_reached = 0;
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_REBUILD));
	ASSERT_EQ(-EBUSY, rmr_catalog_job_start(c, RMR_CAT_JOB_REBUILD));
	ASSERT_EQ(-EBUSY, rmr_catalog_job_start(c, RMR_CAT_JOB_INDEX));
	while (!__atomic_load_n(&gate_reached, __ATOMIC_RELAXED))
		usleep(1000);
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	ASSERT_EQ(RMR_CAT_JOB_REBUILD, s.job);
	ASSERT_EQ(2, s.total_files);

	/* rmr stops: the job ends, the day file is as it was */
	rmr_catalog_job_stop(c);
	rmr_catalog_status(c, &s);
	ASSERT(s.has_last);
	ASSERT_EQ(RMR_CAT_STOPPED, s.last.result);
	ASSERT_STR_EQ(before, slurp("index/2026-12-13.idx"));
	rmr_catalog_close(c);

	/* half a rewrite left over by a power cut: cleared, and done again */
	append("index/2026-12-13.idx.new", "179712");
	c = open_cat();
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(2, line_total("index/2026-12-13.idx"));
	ASSERT_EQ(-1, size_of("index/2026-12-13.idx.new"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* An index asked while the start-up scan runs takes over */
TEST index_takes_over_from_a_scan(void)
{
	root_new();
	for (int i = 0; i < 30; i++) {
		char rel[64];
		snprintf(rel, sizeof(rel), "2026-11-%02d/00-00-00.mp4", i + 1);
		record(rel, 0, 10, 10, true);
	}
	rmr_catalog_t *c = open_cat();
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_SCAN));
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_INDEX));
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_SCAN)); /* nothing to add */
	rmr_catalog_job_wait(c);
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	ASSERT(s.scanned);
	ASSERT_EQ(30, s.last.added);
	ASSERT_EQ(0, s.unindexed_days);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* SIGKILL in the middle of rebuilds, the nearest a test gets to a power
 * cut: every day file is the old one or the new one, never a part */
TEST killed_rebuild_leaves_whole_day_files(void)
{
	root_new();
	for (int day = 1; day <= 3; day++)
		for (int i = 0; i < 20; i++) {
			char rel[64], idx[64], l[128];
			snprintf(rel, sizeof(rel), "2026-11-%02d/00-00-%02d.mp4", day, i);
			record(rel, 0, 10, 10, true);
			snprintf(idx, sizeof(idx), "index/2026-11-%02d.idx", day);
			snprintf(l, sizeof(l), "1 1 1 segment main - %s\n", rel); /* wrong */
			append(idx, l);
		}
	int killed = 0;
	for (int round = 0; round < 25; round++) {
		pid_t pid = fork();
		ASSERT(pid >= 0);
		if (pid == 0) {
			rmr_catalog_t *c = open_cat();
			run_job(c, RMR_CAT_JOB_REBUILD);
			_exit(0);
		}
		usleep(5000 + (round * 7919) % 140000);
		killed += kill(pid, SIGKILL) == 0;
		int st;
		ASSERT_EQ(pid, waitpid(pid, &st, 0));
		for (int day = 1; day <= 3; day++) {
			char idx[64];
			snprintf(idx, sizeof(idx), "index/2026-11-%02d.idx", day);
			ASSERT_EQ(20, line_total(idx));
			const char *s = slurp(idx);
			ASSERT(s[strlen(s) - 1] == '\n');
		}
	}
	ASSERT(killed > 0);
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT(strstr(slurp("index/2026-11-01.idx"), "1 1 1 segment") == NULL);
	ASSERT_EQ(20, line_total("index/2026-11-03.idx"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

TEST unreadable_day_is_left_as_it_is(void)
{
	if (geteuid() == 0)
		SKIPm("root reads everything");
	root_new();
	record("2026-12-12/00-00-00.mp4", T0 - 86400 * SEC, 10, 10, true);
	record("clips/2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	const char *before = "1 2 3 segment main - 2026-12-13/00-00-00.mp4\n";
	append("index/2026-12-13.idx", before);
	ASSERT_EQ(0, chmod(at("clips/2026-12-13"), 0));
	rmr_catalog_t *c = open_cat();
	/* the count cannot finish: not "scanned", and the failure said */
	rmr_cat_status_t s = scanned(c);
	ASSERT(!s.scanned);
	ASSERT(s.scan_failed);
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_FAILED, s.last.result);
	ASSERT_EQ(1, s.last.errors);
	ASSERT(!s.scanned && s.scan_failed);
	ASSERT_STR_EQ(before, slurp("index/2026-12-13.idx"));
	ASSERT_EQ(1, line_total("index/2026-12-12.idx")); /* the rest is done */

	/* a catalog that cannot be written: failed, the old file stays */
	ASSERT_EQ(0, chmod(at("clips/2026-12-13"), 0755));
	ASSERT_EQ(0, chmod(at("index"), 0555));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_FAILED, s.last.result);
	ASSERT_STR_EQ(before, slurp("index/2026-12-13.idx"));
	ASSERT_EQ(0, chmod(at("index"), 0755));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT(s.scanned && !s.scan_failed);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A job writes nothing through a symbolic link: not the day file, its
 * .new, the skipped list or its .new, nor index/ itself */
TEST jobs_never_follow_a_link(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	put("2026-12-13/00-01-00.mp4", "", 0); /* unplayable: skipped.lst */
	put("victim", "precious\n", 9);
	sh("mkdir -p '%s/index'", root);
	const char *names[] = {"2026-12-13.idx", "2026-12-13.idx.new", "skipped.lst",
			       "skipped.lst.new"};
	for (int i = 0; i < 4; i++) {
		char l[128];
		snprintf(l, sizeof(l), "index/%s", names[i]);
		ASSERT_EQ(0, symlink(at("victim"), at(l)));
	}
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_STR_EQ("precious\n", slurp("victim"));
	/* the links are replaced by files of the catalog's own */
	struct stat st;
	ASSERT_EQ(0, lstat(at("index/2026-12-13.idx"), &st));
	ASSERT(S_ISREG(st.st_mode));
	ASSERT_EQ(1, line_total("index/2026-12-13.idx"));
	ASSERT_EQ(0, lstat(at("index/skipped.lst"), &st));
	ASSERT(S_ISREG(st.st_mode));
	ASSERT_EQ(1, line_total("index/skipped.lst"));
	ASSERT(lstat(at("index/2026-12-13.idx.new"), &st) != 0);
	rmr_catalog_close(c);

	/* index/ a link to another folder: the job fails, nothing written */
	sh("rm -rf '%s/index'", root);
	sh("mkdir '%s/elsewhere'", root);
	ASSERT_EQ(0, symlink(at("elsewhere"), at("index")));
	c = open_cat();
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_FAILED, s.last.result);
	sh("test -z \"$(ls -A '%s/elsewhere')\"", root);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* ── The card under the job ── */

static int64_t mono_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * SEC + ts.tv_nsec / 1000;
}

/* A slow card under index/skipped.lst: its stream reads through a
 * cookie that sleeps before each read */
FILE *__real_fdopen(int fd, const char *mode);
static int slow_skips;	 /* atomic: on */
static int in_slow_read; /* atomic */

static ssize_t slow_read(void *cookie, char *buf, size_t n)
{
	__atomic_store_n(&in_slow_read, 1, __ATOMIC_RELEASE);
	usleep(300000);
	return read((int)(intptr_t)cookie, buf, n);
}

static int slow_close(void *cookie)
{
	return close((int)(intptr_t)cookie);
}

/* Something done once on the job's thread, as it opens the file whose
 * path ends in on_open_name */
static void (*on_open)(void);
static const char *on_open_name;
static int on_open_armed; /* atomic */

static bool fd_named(int fd, const char *suffix)
{
	char link[64], target[512];
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	ssize_t n = readlink(link, target, sizeof(target) - 1);
	size_t len = strlen(suffix);
	return n >= (ssize_t)len && !memcmp(target + n - len, suffix, len);
}

FILE *__wrap_fdopen(int fd, const char *mode)
{
	if (__atomic_load_n(&on_open_armed, __ATOMIC_ACQUIRE) && fd_named(fd, on_open_name)) {
		__atomic_store_n(&on_open_armed, 0, __ATOMIC_RELEASE);
		on_open();
	}
	if (__atomic_load_n(&slow_skips, __ATOMIC_ACQUIRE) && fd_named(fd, "/index/skipped.lst")) {
		cookie_io_functions_t io = {.read = slow_read, .close = slow_close};
		return fopencookie((void *)(intptr_t)fd, mode, io);
	}
	return __real_fdopen(fd, mode);
}

/* The job reads the skipped list with no lock held: a file opened by
 * the recorder meanwhile does not wait for the card */
TEST a_hold_does_not_wait_for_the_skip_list(void)
{
	root_new();
	const char *opened = "2026-12-13/00-01-00.mp4";
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	append("index/skipped.lst", "0 2026-12-12/00-00-00.mp4\n");
	rmr_catalog_t *c = open_cat();
	__atomic_store_n(&in_slow_read, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&slow_skips, 1, __ATOMIC_RELEASE);
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_SCAN));
	while (!__atomic_load_n(&in_slow_read, __ATOMIC_ACQUIRE))
		usleep(1000);
	int64_t t0 = mono_us();
	rmr_catalog_hold(c, at(opened));
	int64_t took = mono_us() - t0;
	rmr_catalog_job_wait(c);
	__atomic_store_n(&slow_skips, 0, __ATOMIC_RELEASE);
	rmr_catalog_forget(c, at(opened));
	ASSERT_EQ(1, scanned(c).unindexed_files);
	rmr_catalog_close(c);
	root_free();
	ASSERTm("the hold waited for the read (300 ms a read)", took < 200000);
	PASS();
}

/* A file with no line, deleted by retention while the count reads its
 * day (after the day's listing): it is not counted */
static rmr_catalog_t *deleting;

static void delete_unindexed(void)
{
	unlink(at("2026-12-13/00-01-00.mp4"));
	rmr_catalog_forget(deleting, at("2026-12-13/00-01-00.mp4"));
}

TEST a_file_deleted_while_its_day_is_counted(void)
{
	root_new();
	char l[512];
	const char *a = "2026-12-13/00-00-00.mp4", *b = "2026-12-13/00-01-00.mp4";
	record(a, T0, 10, 10, true);
	record(b, T0 + 60 * SEC, 10, 10, true);
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, SEC, a, "segment", "main", "-"));
	rmr_catalog_t *c = deleting = open_cat();
	on_open = delete_unindexed;
	on_open_name = "/index/2026-12-13.idx";
	__atomic_store_n(&on_open_armed, 1, __ATOMIC_RELEASE);
	rmr_cat_status_t s = scanned(c);
	ASSERTm("the day file was not opened", !__atomic_load_n(&on_open_armed, __ATOMIC_ACQUIRE));
	ASSERT_EQ(-1, size_of(b));
	ASSERT(s.scanned);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(0, s.unindexed_days);
	ASSERT_EQ(0, s.nkeys);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A folder where a day file goes: an empty one is removed, one with
 * files in it leaves that day as it is, and the job goes on */
TEST a_folder_in_the_way_of_a_day_file(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record("2026-12-14/00-00-00.mp4", T0 + 86400 * SEC, 10, 10, true);
	sh("mkdir -p '%s/index/2026-12-13.idx'", root);
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(2, s.last.days);
	ASSERT_EQ(1, line_total("index/2026-12-13.idx"));
	ASSERT_EQ(1, line_total("index/2026-12-14.idx"));

	sh("rm -f '%s'/index/2026-12-1[34].idx", root);
	sh("mkdir -p '%s/index/2026-12-13.idx/x'", root);
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_FAILED, s.last.result);
	ASSERT_EQ(1, s.last.errors);
	ASSERT_EQ(1, s.last.days);
	ASSERT_EQ(1, line_total("index/2026-12-14.idx"));
	struct stat st;
	ASSERT_EQ(0, stat(at("index/2026-12-13.idx/x"), &st));
	ASSERT(stat(at("index/2026-12-13.idx.new"), &st) != 0);

	/* a .new folder left: removed, and the day written */
	sh("rm -rf '%s/index/2026-12-13.idx'", root);
	sh("mkdir -p '%s/index/2026-12-13.idx.new'", root);
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, line_total("index/2026-12-13.idx"));
	ASSERT(lstat(at("index/2026-12-13.idx.new"), &st) != 0);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Another card at the root's path (here another folder on the same
 * filesystem: the same st_dev): the counts are not the old card's, and a
 * job that was working on the old one writes nothing to the new one */
TEST another_card_at_the_root(void)
{
	root_new();
	char old[96];
	snprintf(old, sizeof(old), "%s.old", root);
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(2, s.unindexed_files);
	ASSERT_EQ(0, rename(root, old));
	ASSERT_EQ(0, mkdir(root, 0755));
	rmr_catalog_status(c, &s);
	ASSERT(!s.scanned);
	ASSERT_EQ(0, s.unindexed_files);
	rmr_catalog_job_wait(c);

	/* swapped while a rebuild works on the day */
	ASSERT_EQ(0, rmdir(root));
	ASSERT_EQ(0, rename(old, root));
	rmr_catalog_set_busy(c, gated, NULL);
	gate = gate_reached = 0;
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_REBUILD));
	while (!__atomic_load_n(&gate_reached, __ATOMIC_RELAXED))
		usleep(1000);
	ASSERT_EQ(0, rename(root, old));
	ASSERT_EQ(0, mkdir(root, 0755));
	__atomic_store_n(&gate, 1, __ATOMIC_RELAXED);
	rmr_catalog_job_wait(c);
	rmr_catalog_status(c, &s);
	ASSERT_EQ(RMR_CAT_FAILED, s.last.result);
	ASSERT_EQ(0, s.last.days);
	sh("test -z \"$(ls -A '%s')\"", root);
	rmr_catalog_close(c);
	sh("rm -rf '%s'", old);
	root_free();
	PASS();
}

/* rmr does not watch the slot: a card put in after rmr started, and
 * another card put in its place, are counted (and with the automatic
 * index, indexed) once a status is asked */
TEST a_card_is_counted_at_the_next_status(void)
{
	root_new();
	char card[96];
	snprintf(card, sizeof(card), "%s.card", root);
	const char *a = "2026-12-13/00-00-00.mp4", *b = "2026-12-14/00-00-00.mp4";
	ASSERT_EQ(0, rename(root, card)); /* no card yet */
	rmr_catalog_t *c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	ASSERT_EQ(-ENOENT, rmr_catalog_job_start(c, RMR_CAT_JOB_SCAN));
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	ASSERT(!s.available && !s.scanned);

	ASSERT_EQ(0, rename(card, root));
	record(a, T0, 10, 10, true);
	s = scanned(c);
	ASSERT(s.scanned);
	ASSERT(s.has_last);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", a));

	ASSERT_EQ(0, rename(root, card));
	ASSERT_EQ(0, mkdir(root, 0755));
	record(b, T0 + 86400 * SEC, 10, 10, true);
	s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(1, lines_of("index/2026-12-14.idx", b));
	rmr_catalog_close(c);
	sh("rm -rf '%s'", card);
	root_free();
	PASS();
}

/* One line per file whatever the spelling, and many lines of one path
 * cost a sort, not a scan per line */
TEST one_line_per_file(void)
{
	root_new();
	char other[] = "/tmp/rmr_reindex_other_XXXXXX", l[512], o[400];
	ASSERT(mkdtemp(other) != NULL);
	snprintf(o, sizeof(o), "%s/a.mp4", other);
	sh("touch '%s'", o);
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	record("2026-12-13/00-01-00.mp4", T0 + 60 * SEC, 10, 10, true);
	const char *spell[] = {"./2026-12-13/00-00-00.mp4", "2026-12-13//00-00-00.mp4",
			       "2026-12-13/./00-00-00.mp4", "2026-12-13/00-00-00.mp4"};
	for (int i = 0; i < 4; i++) {
		snprintf(l, sizeof(l), "%lld %lld %lld segment main - %s\n", T0, SEC,
			 size_of("2026-12-13/00-00-00.mp4"), spell[i]);
		append("index/2026-12-13.idx", l);
	}
	/* more than a day keeps, all one path: the 20000 limit is not hit */
	FILE *f = fopen(at("index/2026-12-13.idx"), "ab");
	ASSERT(f != NULL);
	for (int i = 0; i < 25000; i++)
		fprintf(f, "%lld 1000000 0 clip main - %s\n", T0 + i, o);
	fclose(f);
	rmr_catalog_t *c = open_cat();
	rmr_catalog_add_root(c, other);
	int64_t t0 = mono_us();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_INDEX);
	int64_t took = mono_us() - t0;
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(3, line_total("index/2026-12-13.idx"));
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", "2026-12-13/00-00-00.mp4"));
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", o));
	snprintf(l, sizeof(l), "%lld 1000000 0 clip main - %s\n", T0 + 24999, o);
	ASSERT(strstr(slurp("index/2026-12-13.idx"), l) != NULL); /* the later one */
	ASSERTm("25000 lines of one path took over 5 s", took < 5 * SEC);
	rmr_catalog_close(c);
	sh("rm -rf '%s'", other);
	root_free();
	PASS();
}

/* A file modified in the last seconds may be one rmr is opening (it holds
 * a file once its muxer is made): the jobs pass over it, and take it once
 * it is older */
TEST files_just_modified_are_passed_over(void)
{
	root_new();
	record("2026-12-13/00-00-00.mp4", T0, 10, 10, true);
	put("2026-12-13/00-01-00.mp4", "", 0); /* opening: nothing in it yet */
	rmr_catalog_t *c = open_cat();
	c->fresh_s = 5;
	c->open_ns = 0; /* as written since rmr started */
	rmr_cat_status_t s = scanned(c);
	ASSERT_EQ(0, s.unindexed_files);
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(0, s.last.added);
	ASSERT_EQ(0, s.last.skipped);
	ASSERT_EQ(-1, size_of("index/skipped.lst"));

	/* a minute later */
	sh("touch -d '-1 min' '%s'/2026-12-13/*.mp4", root);
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, s.last.skipped);
	/* ahead of the clock, an hour or a second, is a clock that moved,
	 * not a file being written */
	record("2026-12-13/00-02-00.mp4", T0 + 120 * SEC, 10, 10, true);
	sh("touch -d '+1 hour' '%s'/2026-12-13/00-02-00.mp4", root);
	record("2026-12-13/00-03-00.mp4", T0 + 180 * SEC, 10, 10, true);
	sh("touch -d '+2 sec' '%s'/2026-12-13/00-03-00.mp4", root);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(2, s.last.added);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

static void set_mtime(const char *rel, int64_t ns)
{
	struct timespec t[2] = {{.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000},
				{.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000}};
	if (utimensat(AT_FDCWD, at(rel), t, 0) != 0)
		abort();
}

static int64_t wall_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* A file last written before rmr started is not one it is opening, however
 * new: a segment a kill left open, rmr restarted a second later. One
 * written since is passed over, and counted by one more count once it
 * is no longer fresh. */
TEST files_from_before_the_start_are_not_fresh(void)
{
	root_new();
	const char *killed = "2026-12-13/00-00-00.mp4", *since = "2026-12-13/00-01-00.mp4";
	record(killed, T0, 10, 10, false);
	rmr_catalog_t *c = open_cat();
	c->fresh_s = 3;
	/* the start as it is compared: even seconds, as FAT keeps times */
	c->open_ns -= c->open_ns % 2000000000;
	set_mtime(killed, c->open_ns - 500000000); /* within fresh_s */
	rmr_catalog_set_auto_index(c, true);
	record(since, T0 + 60 * SEC, 10, 10, true);
	set_mtime(since, wall_ns());
	ASSERT(wall_ns() >= c->open_ns);
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", killed));
	ASSERT_EQ(0, lines_of("index/2026-12-13.idx", since));
	ASSERT_EQ(0, s.unindexed_files);

	/* the count again, fresh_s + 1 s later, and its index */
	int64_t t0 = mono_us();
	while (!lines_of("index/2026-12-13.idx", since) && mono_us() - t0 < 10 * SEC)
		usleep(20000);
	rmr_catalog_job_wait(c);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", since));
	rmr_catalog_status(c, &s);
	ASSERT_EQ(0, s.unindexed_files);

	/* a clock stepped back an hour since rmr started: the next job
	 * takes the clock as the start */
	c->open_ns = wall_ns() + 3600 * 1000000000LL;
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_SCAN));
	rmr_catalog_job_wait(c);
	ASSERT(c->open_ns <= wall_ns());
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* rmr killed in the day's first file and started again at once: the
 * file is passed over, and the day's events are all its day file holds.
 * They stay until the file has its line, or is gone. */
TEST events_wait_for_a_file_passed_over(void)
{
	root_new();
	const char *killed = "2026-12-13/00-00-00.mp4", *day = "index/2026-12-13.idx";
	const char *ev = "1797120000500000 2000000 motion main 40\n";
	record(killed, T0, 10, 10, false);
	append(day, ev);
	rmr_catalog_t *c = open_cat();
	c->fresh_s = 60;
	c->open_ns = 0; /* as written since rmr started */
	rmr_catalog_set_auto_index(c, true);
	/* the count at the start: a day with a file in it has not lost its
	 * recordings, and no index follows to remove its day file */
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_STR_EQ(ev, slurp(day));
	ASSERT(!s.has_last);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_STR_EQ(ev, slurp(day));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_STR_EQ(ev, slurp(day));

	/* a minute later: the file's line beside them */
	c->fresh_s = 0;
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_EQ(1, lines_of(day, killed));
	ASSERT_EQ(1, lines_of(day, "motion main 40"));

	/* the file gone: nothing to keep them for */
	ASSERT_EQ(0, unlink(at(killed)));
	c->fresh_s = 60;
	run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(-1, size_of(day));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A zone where it is the middle of the day now, so that no test runs
 * across a midnight: now */
static time_t noon_zone(void)
{
	time_t now = time(NULL);
	char tz[32];
	int off = 12 * 3600 - (int)(now % 86400); /* east of UTC */
	snprintf(tz, sizeof(tz), "TST%c%d:%02d:%02d", off > 0 ? '-' : '+', abs(off) / 3600,
		 abs(off) / 60 % 60, abs(off) % 60);
	zone(tz);
	return now;
}

/* The day dd days from the one of now */
static const char *day_from(time_t now, int dd)
{
	static char key[4][16];
	static int k;
	time_t t = now + dd * 86400;
	struct tm tm;
	localtime_r(&t, &tm);
	k = (k + 1) % 4;
	strftime(key[k], sizeof(key[k]), "%Y-%m-%d", &tm);
	return key[k];
}

/* A recording goes to the day its file was opened, an event to the day of
 * its start: a day that has events and no recording yet is not one that
 * lost them. Its events stay while the day is not over, whichever job
 * runs. */
TEST events_wait_for_the_days_first_recording(void)
{
	root_new();
	char day[40], later[40], past[40], rec[40];
	time_t now = noon_zone();
	const char *ev = "1797120000500000 2000000 motion main 40\n";
	snprintf(day, sizeof(day), "index/%s.idx", day_from(now, 0));
	snprintf(later, sizeof(later), "index/%s.idx", day_from(now, 1));
	snprintf(past, sizeof(past), "index/%s.idx", day_from(now, -1));
	append(day, ev);
	append(later, ev); /* written before the clock was set back */
	append(past, ev);
	rmr_catalog_t *c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(-1, size_of(past)); /* over, and no recording near it */
	ASSERT_STR_EQ(ev, slurp(day));
	ASSERT_STR_EQ(ev, slurp(later));
	run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_STR_EQ(ev, slurp(day));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_STR_EQ(ev, slurp(day));
	ASSERT_STR_EQ(ev, slurp(later));

	/* the day's first recording: its line beside them */
	snprintf(rec, sizeof(rec), "%s/11-00-00.mp4", day_from(now, 0));
	record(rec, 0, 10, 10, true);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, lines_of(day, rec));
	ASSERT_EQ(1, lines_of(day, "motion main 40"));
	rmr_catalog_close(c);

	/* the recording gone: its line goes, once, and the events stay */
	ASSERT_EQ(0, unlink(at(rec)));
	c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	s = scanned(c);
	ASSERT(s.has_last);
	ASSERT_EQ(1, s.last.removed);
	ASSERT_STR_EQ(ev, slurp(day));
	rmr_catalog_close(c);
	c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	s = scanned(c);
	ASSERT(s.scanned && !s.has_last);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A clock not set, west of UTC: the day it is now is before 1970 */
static time_t fixed_time; /* time()'s answer, unless 0 */
time_t __real_time(time_t *t);

time_t __wrap_time(time_t *t)
{
	if (!fixed_time)
		return __real_time(t);
	if (t)
		*t = fixed_time;
	return fixed_time;
}

TEST events_wait_with_a_clock_not_set(void)
{
	root_new();
	const char *ev = "600000000 2000000 motion main 40\n";
	append("index/1969-12-30.idx", ev);
	append("index/1969-12-31.idx", ev);
	zone("EST5");
	fixed_time = 600;
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	rmr_catalog_close(c);
	fixed_time = 0;
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(-1, size_of("index/1969-12-30.idx"));
	ASSERT_STR_EQ(ev, slurp("index/1969-12-31.idx"));
	root_free();
	PASS();
}

/* The last recording of a day runs past midnight: what it shows then is
 * in the next day's file, which may never get a recording of its own. Its
 * events stay as long as the day before has one. */
TEST events_stay_with_the_day_before(void)
{
	root_new();
	const char *last = "2026-12-13/23-58-00.mp4";
	const char *next = "index/2026-12-14.idx", *after = "index/2026-12-15.idx";
	const char *ev = "1797206402000000 2000000 motion main 40\n";
	record(last, T0 + 86280 * SEC, 1800, 10, false);
	append(next, ev);
	append(after, "1797292802000000 2000000 motion main 40\n");
	append("index/1970-01-02.idx", "86402000000 2000000 motion main 40\n");
	rmr_catalog_t *c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", last));
	ASSERT_STR_EQ(ev, slurp(next));
	ASSERT_EQ(-1, size_of(after));			/* events alone carry no day */
	ASSERT_EQ(-1, size_of("index/1970-01-02.idx")); /* nor does no day at all */
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_STR_EQ(ev, slurp(next));

	/* rmr has the day before's file open, with no line yet */
	ASSERT_EQ(0, unlink(at("index/2026-12-13.idx")));
	rmr_catalog_hold(c, at(last));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_STR_EQ(ev, slurp(next));

	/* its line is there again */
	char l[512];
	append("index/2026-12-13.idx",
	       line(l, sizeof(l), T0 + 86280 * SEC, 180 * SEC, last, "segment", "main", "-"));

	/* retention takes it: one index removes both day files */
	ASSERT_EQ(0, unlink(at(last)));
	rmr_catalog_forget(c, at(last));
	int64_t t0 = mono_us();
	while (size_of(next) >= 0 && mono_us() - t0 < 5 * SEC)
		usleep(5000);
	rmr_catalog_job_wait(c);
	ASSERT_EQ(-1, size_of("index/2026-12-13.idx"));
	ASSERT_EQ(-1, size_of(next));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A file that cannot be read is there all the same, and may be read the
 * next time: the day keeps its events for it */
TEST events_wait_for_a_file_that_cannot_be_read(void)
{
	if (geteuid() == 0)
		SKIPm("root reads everything");
	root_new();
	const char *f = "2026-12-13/00-00-00.mp4", *day = "index/2026-12-13.idx";
	const char *ev = "1797120000500000 2000000 motion main 40\n";
	record(f, T0, 10, 10, true);
	append(day, ev);
	ASSERT_EQ(0, chmod(at(f), 0));
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.errors);
	ASSERT_STR_EQ(ev, slurp(day));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(1, s.last.errors);
	ASSERT_EQ(0, s.last.removed);
	ASSERT_STR_EQ(ev, slurp(day));
	ASSERT_EQ(0, chmod(at(f), 0644));
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(1, lines_of(day, f));
	ASSERT_EQ(1, lines_of(day, "motion main 40"));

	/* nor can its folder: the day after may have events of a file in it */
	const char *next = "index/2026-12-14.idx";
	append(next, "1797206402000000 2000000 motion main 40\n");
	ASSERT_EQ(0, chmod(at("2026-12-13"), 0));
	s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(RMR_CAT_FAILED, s.last.result);
	ASSERT_EQ(1, lines_of(next, "motion main 40"));
	ASSERT_EQ(0, chmod(at("2026-12-13"), 0755));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* The day's only file is open when the job lists the day, and its close
 * fails before the job puts the day together: no line, and not held */
static struct {
	rmr_catalog_t *c;
	rmr_io_t *io;
	const char *rel;
} failing;

static void fail_close(void)
{
	int fd = open("/dev/full", O_WRONLY);
	if (fd < 0 || rmr_io_write(failing.io, fd, "x", 1) != 0)
		abort();
	settle(failing.rel, failing.c, failing.io, fd, T0);
}

TEST events_wait_for_a_file_whose_close_failed(void)
{
	root_new();
	const char *f = "2026-12-13/00-00-00.mp4", *day = "index/2026-12-13.idx";
	const char *ev = "1797120000500000 2000000 motion main 40\n";
	record(f, T0, 10, 10, false);
	append(day, ev);
	rmr_io_t *io = rmr_io_create(256 * 1024);
	rmr_catalog_t *c = open_cat();
	rmr_catalog_hold(c, at(f));
	failing.c = c;
	failing.io = io;
	failing.rel = f;
	on_open = fail_close;
	on_open_name = "/index/2026-12-13.idx";
	__atomic_store_n(&on_open_armed, 1, __ATOMIC_RELEASE);
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, __atomic_load_n(&on_open_armed, __ATOMIC_ACQUIRE));
	ASSERT_EQ(1, s.unindexed_files);
	ASSERT_STR_EQ(ev, slurp(day));
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, lines_of(day, f));
	ASSERT_EQ(1, lines_of(day, "motion main 40"));
	rmr_catalog_close(c);
	rmr_io_destroy(io);
	root_free();
	PASS();
}

/* The day's only file is locked before the job reads it, its line not
 * among the last ones rmr wrote: gone from the listing, and no line yet */
static void lock_it(void)
{
	const char *f = "2026-12-13/00-00-00.mp4", *l = "locked/2026-12-13/00-00-00.mp4";
	parent_of(at(l));
	if (rename(at(f), at(l)) != 0)
		abort();
	rmr_catalog_moved(failing.c, at(f), at(l));
}

TEST events_wait_for_a_file_locked_during_the_job(void)
{
	root_new();
	const char *f = "2026-12-13/00-00-00.mp4", *day = "index/2026-12-13.idx";
	const char *ev = "1797120000500000 2000000 motion main 40\n";
	record(f, T0, 10, 10, true);
	append(day, ev);
	rmr_catalog_t *c = open_cat();
	failing.c = c;
	on_open = lock_it;
	on_open_name = "/index/2026-12-13.idx";
	__atomic_store_n(&on_open_armed, 1, __ATOMIC_RELEASE);
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, __atomic_load_n(&on_open_armed, __ATOMIC_ACQUIRE));
	ASSERT_EQ(1, s.unindexed_files);
	ASSERT_STR_EQ(ev, slurp(day));
	run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, lines_of(day, "locked/2026-12-13/00-00-00.mp4"));
	ASSERT_EQ(1, lines_of(day, "motion main 40"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* The same with a line rmr knows: the lock writes it at the new path, and
 * that write waits until the job has put the day together */
static pthread_t lock_thr;
static int lock_writes, lock_wait; /* atomic */
ssize_t __real_write(int fd, const void *buf, size_t n);

ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
	if (__atomic_load_n(&lock_wait, __ATOMIC_ACQUIRE) && fd_named(fd, "/2026-12-13.idx")) {
		__atomic_store_n(&lock_writes, 1, __ATOMIC_RELEASE);
		/* a job that drops the day writes no file: not for ever */
		for (int i = 0; i < 2000 && __atomic_load_n(&lock_wait, __ATOMIC_ACQUIRE); i++)
			usleep(1000);
		__atomic_store_n(&lock_wait, 0, __ATOMIC_RELEASE);
	}
	return __real_write(fd, buf, n);
}

static void day_written(int fd)
{
	if (fd_named(fd, "/2026-12-13.idx.new"))
		__atomic_store_n(&lock_wait, 0, __ATOMIC_RELEASE);
}

static void *lock_thread(void *arg)
{
	lock_it();
	return arg;
}

static void lock_beside(void)
{
	__atomic_store_n(&lock_wait, 1, __ATOMIC_RELEASE);
	if (pthread_create(&lock_thr, NULL, lock_thread, NULL) != 0)
		abort();
	while (!__atomic_load_n(&lock_writes, __ATOMIC_ACQUIRE))
		usleep(500);
}

TEST events_wait_for_the_line_of_a_lock(void)
{
	root_new();
	const char *f = "2026-12-13/00-00-00.mp4", *day = "index/2026-12-13.idx";
	record(f, T0, 10, 10, true);
	append(day, "1797120000500000 2000000 motion main 40\n");
	rmr_catalog_t *c = open_cat();
	rmr_cat_row_t r = {RMR_CAT_SEGMENT, "main", "", at(f), T0, SEC, (uint64_t)size_of(f)};
	ASSERT_EQ(0, rmr_catalog_write(c, &r));
	failing.c = c;
	on_open = lock_beside;
	on_open_name = "/index/2026-12-13.idx";
	lock_writes = 0;
	test_fsync_hook = day_written;
	__atomic_store_n(&on_open_armed, 1, __ATOMIC_RELEASE);
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_REBUILD);
	pthread_join(lock_thr, NULL);
	test_fsync_hook = NULL;
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	rmr_catalog_status(c, &s);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(1, lines_of(day, "motion main 40"));
	ASSERT_EQ(1, lines_of(day, "locked/2026-12-13/00-00-00.mp4"));
	ASSERT_EQ(2, line_total(day));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* The file is renamed, and the catalog is told only after the job */
static void rename_it(void)
{
	const char *f = "2026-12-13/00-00-00.mp4", *l = "locked/2026-12-13/00-00-00.mp4";
	parent_of(at(l));
	if (rename(at(f), at(l)) != 0)
		abort();
}

TEST events_wait_for_a_file_that_left_unsaid(void)
{
	root_new();
	const char *f = "2026-12-13/00-00-00.mp4", *l = "locked/2026-12-13/00-00-00.mp4";
	const char *day = "index/2026-12-13.idx";
	const char *ev = "1797120000500000 2000000 motion main 40\n";
	record(f, T0, 10, 10, true);
	append(day, ev);
	rmr_catalog_t *c = open_cat();
	on_open = rename_it;
	on_open_name = "/index/2026-12-13.idx";
	__atomic_store_n(&on_open_armed, 1, __ATOMIC_RELEASE);
	run_job(c, RMR_CAT_JOB_REBUILD);
	ASSERT_EQ(0, __atomic_load_n(&on_open_armed, __ATOMIC_ACQUIRE));
	ASSERT_STR_EQ(ev, slurp(day));
	rmr_catalog_moved(c, at(f), at(l));
	run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(1, lines_of(day, l));
	ASSERT_EQ(1, lines_of(day, "motion main 40"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* FAT keeps file times to 2 s, down: a file rmr made just after its
 * start can read as before it. The start is compared down to even
 * seconds, so such a file is still passed over. */
TEST fat_times_round_the_start_down(void)
{
	root_new();
	const char *made = "2026-12-13/00-00-00.mp4";
	record(made, T0, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	c->fresh_s = 5;
	int64_t even = wall_ns() - 1000000000;
	even -= even % 2000000000;
	c->open_ns = even + 1000000000; /* the start, an odd second */
	set_mtime(made, even);		/* made after it, as FAT records it */
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(0, s.unindexed_files);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A line naming a link to nothing is a file that is gone, to the jobs as
 * to a reader (which follows links): an index that rewrites the day drops
 * it */
TEST a_line_naming_a_dangling_link_is_dropped(void)
{
	root_new();
	const char *a = "2026-12-13/00-00-00.mp4", *ln = "2026-12-12/00-05-00.mp4";
	record(a, T0, 10, 10, true); /* no line: the index rewrites the day */
	parent_of(at(ln));
	ASSERT_EQ(0, symlink(at("nowhere.mp4"), at(ln)));
	/* by hand: the link has no size to give */
	append("index/2026-12-13.idx", "1797120300000000 1000000 10 segment main - "
				       "2026-12-12/00-05-00.mp4\n");
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", a));
	ASSERT_EQ(0, lines_of("index/2026-12-13.idx", ln));
	ASSERT_EQ(1, s.last.removed);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* Retention deletes a day's last recording: rmr notes the day without a
 * count, and the automatic index removes its day file. A delete that
 * leaves a recording of the day, in any tree, leaves its day file. */
TEST retention_emptying_a_day_removes_its_day_file(void)
{
	root_new();
	const char *a = "2026-12-12/00-00-00.mp4", *b = "2026-12-13/00-00-00.mp4",
		   *c13 = "2026-12-13/01/00-01-00.mp4", *l13 = "locked/2026-12-13/00-02-00.mp4";
	record(a, T0 - 86400 * SEC, 10, 10, true);
	record(b, T0, 10, 10, true);
	record(c13, T0 + 60 * SEC, 10, 10, true);
	record(l13, T0 + 120 * SEC, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	run_job(c, RMR_CAT_JOB_INDEX);
	rmr_catalog_set_auto_index(c, true);
	ASSERT(size_of("index/2026-12-12.idx") > 0);

	/* the 13th keeps a file in an hour folder and one in locked/ */
	unlink(at(b));
	rmr_catalog_forget(c, at(b));
	unlink(at(c13));
	rmr_catalog_forget(c, at(c13));
	unlink(at(a));
	rmr_catalog_forget(c, at(a));
	int64_t t0 = mono_us();
	while (size_of("index/2026-12-12.idx") >= 0 && mono_us() - t0 < 5 * SEC)
		usleep(5000);
	rmr_catalog_job_wait(c);
	ASSERT_EQ(-1, size_of("index/2026-12-12.idx"));
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", l13));
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);

	/* and the 13th once locked/ loses its file too */
	unlink(at(l13));
	rmr_catalog_forget(c, at(l13));
	t0 = mono_us();
	while (size_of("index/2026-12-13.idx") >= 0 && mono_us() - t0 < 5 * SEC)
		usleep(5000);
	rmr_catalog_job_wait(c);
	ASSERT_EQ(-1, size_of("index/2026-12-13.idx"));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A delete queued while the card is gone: the job thread cannot look,
 * so it notes no day gone and starts no index (one would fail) */
TEST a_delete_with_the_card_gone_notes_nothing(void)
{
	root_new();
	char gone[96];
	snprintf(gone, sizeof(gone), "%s.gone", root);
	const char *a = "2026-12-12/00-00-00.mp4";
	record(a, T0 - 86400 * SEC, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	rmr_catalog_set_auto_index(c, true);
	ASSERT_EQ(0, rename(root, gone));
	rmr_catalog_forget(c, at(a));
	int64_t t0 = mono_us();
	for (;;) {
		pthread_mutex_lock(&c->lock);
		/* queued, or taken and being looked at: the check is over
		 * only when neither */
		bool queued = c->check.n > 0 || c->checking;
		pthread_mutex_unlock(&c->lock);
		if (!queued || mono_us() - t0 > 5 * SEC)
			break;
		usleep(2000);
	}
	rmr_catalog_job_wait(c);
	pthread_mutex_lock(&c->lock);
	ASSERT_EQ(0, c->gone.n);
	pthread_mutex_unlock(&c->lock);
	rmr_catalog_status(c, &s);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(RMR_CAT_OK, s.last.result); /* the first index's */
	rmr_catalog_close(c);
	ASSERT_EQ(0, rename(gone, root));
	root_free();
	PASS();
}

/* Retention emptied a day: its day file names no file left, in no tree.
 * The count notes it and the index removes the day file; a day file with
 * a line for a file that exists stays, and a day with a file rmr holds is
 * not noted. */
TEST a_day_with_no_recording_left_loses_its_day_file(void)
{
	root_new();
	char l[512];
	const char *kept = "2026-12-13/00-00-00.mp4";
	record(kept, T0, 10, 10, true);
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, SEC, kept, "segment", "main", "-"));
	append("index/2026-12-12.idx",
	       "1797033600000000 1000000 10 segment main - 2026-12-12/00-00-00.mp4\n"
	       "1797033660000000 1000000 10 segment main - locked/2026-12-12/00-01-00.mp4\n");
	/* a line naming a file of another day that exists */
	append("index/2026-12-11.idx", line(l, sizeof(l), T0, SEC, kept, "segment", "main", "-"));
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = scanned(c);
	ASSERT(s.scanned);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT(!s.has_last); /* no automatic index here */
	ASSERT(size_of("index/2026-12-12.idx") > 0);
	s = run_job(c, RMR_CAT_JOB_INDEX);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(-1, size_of("index/2026-12-12.idx"));
	ASSERT_EQ(2, s.last.removed);
	ASSERT_EQ(1, lines_of("index/2026-12-11.idx", kept));
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", kept));
	rmr_catalog_close(c);

	/* the automatic index removes it too, unless rmr holds a file of
	 * the day */
	append("index/2026-12-09.idx",
	       "1796860800000000 1000000 10 segment main - 2026-12-09/00-00-00.mp4\n");
	c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	rmr_catalog_hold(c, at("2026-12-09/00-01-00.mp4")); /* being recorded */
	s = scanned(c);
	ASSERT(s.scanned && !s.has_last);
	ASSERT(size_of("index/2026-12-09.idx") > 0);
	rmr_catalog_close(c);
	c = open_cat(); /* the next start, nothing held */
	rmr_catalog_set_auto_index(c, true);
	s = scanned(c);
	ASSERT(s.has_last);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(-1, size_of("index/2026-12-09.idx"));
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", kept));
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A lock whose line waits for another append while the count reads its
 * day: the count finds the file with no line, and the line, once
 * written, takes it off */
static struct {
	rmr_catalog_t *c;
	const char *from, *to;
} mv;

static void *move_it(void *arg)
{
	(void)arg;
	rmr_catalog_moved(mv.c, mv.from, mv.to);
	return NULL;
}

TEST a_lock_written_after_its_count_is_not_counted(void)
{
	root_new();
	const char *rel = "2026-12-13/00-00-00.mp4", *lrel = "locked/2026-12-13/00-00-00.mp4";
	record(rel, T0, 10, 10, true);
	rmr_catalog_t *c = open_cat();
	rmr_cat_row_t r = {RMR_CAT_SEGMENT, "main", "", at(rel), T0, SEC, (uint64_t)size_of(rel)};
	ASSERT_EQ(0, rmr_catalog_write(c, &r));
	parent_of(at(lrel));
	ASSERT_EQ(0, rename(at(rel), at(lrel)));
	mv.c = c;
	mv.from = at(rel);
	mv.to = at(lrel);
	pthread_mutex_lock(&c->append); /* another close's append */
	pthread_t t;
	ASSERT_EQ(0, pthread_create(&t, NULL, move_it, NULL));
	ASSERT_EQ(0, rmr_catalog_job_start(c, RMR_CAT_JOB_SCAN));
	rmr_catalog_job_wait(c);
	rmr_cat_status_t s;
	rmr_catalog_status(c, &s);
	ASSERT(s.scanned);
	ASSERT_EQ(1, s.unindexed_files);
	pthread_mutex_unlock(&c->append);
	pthread_join(t, NULL);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", lrel));
	rmr_catalog_status(c, &s);
	ASSERT_EQ(0, s.unindexed_files);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* A file rmr did not close (a crash, a power cut) has no line: the count
 * at start-up finds it and indexes it without being asked, and the status
 * names the days with files that have no line */
TEST a_count_that_finds_files_indexes_them(void)
{
	root_new();
	char l[512];
	const char *a = "2026-12-13/00-00-00.mp4", *b = "2026-12-13/00-01-00.mp4";
	record(a, T0, 10, 10, true);
	record(b, T0 + 60 * SEC, 10, 10, false); /* cut off: never closed */
	append("index/2026-12-13.idx", line(l, sizeof(l), T0, SEC, a, "segment", "main", "-"));
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = scanned(c);
	ASSERT_EQ(1, s.unindexed_files);
	ASSERT_EQ(1, s.nkeys);
	ASSERT_STR_EQ("2026-12-13", s.unindexed_keys[0]);
	ASSERT(!s.keys_cut);
	ASSERT(!s.has_last); /* off by default: the count only counts */
	rmr_catalog_close(c);

	c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	s = scanned(c);
	ASSERT(s.scanned);
	ASSERT(s.has_last);
	ASSERT_EQ(RMR_CAT_JOB_INDEX, s.last.job);
	ASSERT_EQ(RMR_CAT_OK, s.last.result);
	ASSERT_EQ(1, s.last.added);
	ASSERT_EQ(0, s.unindexed_files);
	ASSERT_EQ(0, s.nkeys);
	ASSERT_EQ(1, lines_of("index/2026-12-13.idx", b));
	rmr_catalog_close(c);

	/* nothing to add: no index follows the count */
	c = open_cat();
	rmr_catalog_set_auto_index(c, true);
	s = scanned(c);
	ASSERT(s.scanned && !s.has_last);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

/* The status lists the latest days with files that have no line, oldest
 * first, and says when the list is cut */
TEST status_names_the_unindexed_days(void)
{
	root_new();
	int n = RMR_CAT_DAYS_LISTED + 2;
	for (int i = 0; i < n; i++) {
		char rel[64];
		/* not in order of the days */
		snprintf(rel, sizeof(rel), "2026-%02d-%02d/00-00-00.mp4", 1 + (i * 7) % n / 28,
			 1 + (i * 7) % n % 28);
		put(rel, "", 0);
	}
	rmr_catalog_t *c = open_cat();
	rmr_cat_status_t s = scanned(c);
	ASSERT_EQ(n, s.unindexed_days);
	ASSERT_EQ(RMR_CAT_DAYS_LISTED, s.nkeys);
	ASSERT(s.keys_cut);
	ASSERT_STR_EQ("2026-01-03", s.unindexed_keys[0]); /* the two oldest are cut */
	ASSERT_STR_EQ("2026-02-06", s.unindexed_keys[RMR_CAT_DAYS_LISTED - 1]);
	for (int i = 1; i < s.nkeys; i++)
		ASSERT(strcmp(s.unindexed_keys[i - 1], s.unindexed_keys[i]) < 0);
	rmr_catalog_close(c);
	root_free();
	PASS();
}

SUITE(reindex_suite)
{
	RUN_TEST(probe_reads_rmr_files);
	RUN_TEST(probe_takes_damaged_files);
	RUN_TEST(index_adds_the_missing_lines);
	RUN_TEST(lost_time_is_in_the_length);
	RUN_TEST(index_without_capture_times_reads_the_name);
	RUN_TEST(rebuild_repairs_a_damaged_catalog);
	RUN_TEST(rebuild_keeps_event_lines);
	RUN_TEST(events_of_a_later_rmr_are_kept);
	RUN_TEST(too_many_events_never_fail_a_day);
	RUN_TEST(events_past_their_size_are_dropped);
	RUN_TEST(a_day_cut_while_it_is_read_keeps_the_first);
	RUN_TEST(duplicate_events_take_no_room);
	RUN_TEST(unplayable_files_are_skipped_and_remembered);
	RUN_TEST(open_files_are_left_alone);
	RUN_TEST(lock_of_a_file_not_yet_written);
	RUN_TEST(counts_follow_failed_closes_and_deletes);
	RUN_TEST(changes_during_a_job_are_kept);
	RUN_TEST(closes_during_rebuilds_lose_nothing);
	RUN_TEST(lines_written_during_the_flush_are_kept);
	RUN_TEST(hostile_lines_are_dropped);
	RUN_TEST(one_job_at_a_time_and_stop_leaves_the_old_file);
	RUN_TEST(index_takes_over_from_a_scan);
	RUN_TEST(killed_rebuild_leaves_whole_day_files);
	RUN_TEST(unreadable_day_is_left_as_it_is);
	RUN_TEST(jobs_never_follow_a_link);
	RUN_TEST(a_hold_does_not_wait_for_the_skip_list);
	RUN_TEST(a_file_deleted_while_its_day_is_counted);
	RUN_TEST(a_folder_in_the_way_of_a_day_file);
	RUN_TEST(another_card_at_the_root);
	RUN_TEST(a_card_is_counted_at_the_next_status);
	RUN_TEST(one_line_per_file);
	RUN_TEST(files_just_modified_are_passed_over);
	RUN_TEST(files_from_before_the_start_are_not_fresh);
	RUN_TEST(events_wait_for_a_file_passed_over);
	RUN_TEST(events_wait_for_the_days_first_recording);
	RUN_TEST(events_wait_with_a_clock_not_set);
	RUN_TEST(events_stay_with_the_day_before);
	RUN_TEST(events_wait_for_a_file_that_cannot_be_read);
	RUN_TEST(events_wait_for_a_file_whose_close_failed);
	RUN_TEST(events_wait_for_a_file_locked_during_the_job);
	RUN_TEST(events_wait_for_the_line_of_a_lock);
	RUN_TEST(events_wait_for_a_file_that_left_unsaid);
	RUN_TEST(a_day_with_no_recording_left_loses_its_day_file);
	RUN_TEST(a_delete_with_the_card_gone_notes_nothing);
	RUN_TEST(fat_times_round_the_start_down);
	RUN_TEST(a_line_naming_a_dangling_link_is_dropped);
	RUN_TEST(retention_emptying_a_day_removes_its_day_file);
	RUN_TEST(a_lock_written_after_its_count_is_not_counted);
	RUN_TEST(a_count_that_finds_files_indexes_them);
	RUN_TEST(status_names_the_unindexed_days);
}
