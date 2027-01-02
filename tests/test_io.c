#include "greatest.h"
#include "rmr_io.h"

#include <rss_common.h>

#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <fcntl.h>
#include <sys/uio.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int tmp_fd(char *path, size_t cap)
{
	snprintf(path, cap, "/tmp/rmr_io_test_XXXXXX");
	return mkstemp(path);
}

static size_t slurp(const char *path, uint8_t *buf, size_t cap)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return 0;
	size_t n = fread(buf, 1, cap, f);
	fclose(f);
	return n;
}

/* Link-time wraps (tests/Makefile): an SD card's slow flushes, on demand,
 * and a filesystem that refuses O_DIRECT writes */
ssize_t __real_pwritev(int fd, const struct iovec *iov, int cnt, off_t off);
static bool refuse_direct;
ssize_t __wrap_pwritev(int fd, const struct iovec *iov, int cnt, off_t off)
{
	if (refuse_direct && (fcntl(fd, F_GETFL) & O_DIRECT)) {
		errno = EINVAL;
		return -1;
	}
	return __real_pwritev(fd, iov, cnt, off);
}

int __real_fdatasync(int fd);
int __real_fsync(int fd);
static int sync_delay_ms;
static int sync_fail_fd = -1;
static int sync_count;
static int sync_started; /* flushes begun, before their delay */
static int sync_log_n;
static struct {
	char kind;
	int fd;
} sync_log[64];
static pthread_mutex_t sync_log_lock = PTHREAD_MUTEX_INITIALIZER;

static void log_sync(char kind, int fd)
{
	pthread_mutex_lock(&sync_log_lock);
	if (sync_log_n < 64)
		sync_log[sync_log_n++] = (typeof(sync_log[0])){kind, fd};
	sync_count++;
	pthread_mutex_unlock(&sync_log_lock);
}

int __wrap_fdatasync(int fd)
{
	__atomic_add_fetch(&sync_started, 1, __ATOMIC_SEQ_CST);
	if (sync_delay_ms)
		usleep((useconds_t)sync_delay_ms * 1000);
	log_sync('d', fd);
	if (fd == sync_fail_fd) {
		errno = EIO;
		return -1;
	}
	return __real_fdatasync(fd);
}

/* Another suite's way into a flush (test_reindex.c) */
void (*test_fsync_hook)(int fd);

int __wrap_fsync(int fd)
{
	if (test_fsync_hook)
		test_fsync_hook(fd);
	if (sync_delay_ms)
		usleep((useconds_t)sync_delay_ms * 1000);
	log_sync('f', fd);
	if (fd == sync_fail_fd) {
		errno = EIO;
		return -1;
	}
	return __real_fsync(fd);
}

static void sync_reset(int delay_ms)
{
	sync_delay_ms = delay_ms;
	sync_fail_fd = -1;
	sync_count = 0;
	__atomic_store_n(&sync_started, 0, __ATOMIC_SEQ_CST);
	sync_log_n = 0;
}

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int count_in_file(const char *path, const char *needle)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	char line[512];
	int n = 0;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, needle) != NULL;
	fclose(f);
	return n;
}

/* Close fd through the writer with the log in a file; the number of
 * close-time fsync warnings it logged */
static int close_and_count_warnings(int fd, const char *path, bool fail)
{
	char log[96];
	snprintf(log, sizeof(log), "%s.log", path);
	rss_log_init("test", RSS_LOG_WARN, RSS_LOG_TARGET_FILE, log);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	if (!io)
		return -1;
	sync_reset(0);
	if (fail)
		sync_fail_fd = fd;
	rmr_io_write(io, fd, "x", 1);
	rmr_io_close(io, fd);
	rmr_io_drain(io);
	rmr_io_destroy(io);
	sync_reset(0);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);
	int n = count_in_file(log, "fsync at close failed");
	unlink(log);
	return n;
}

/* A file in a directory that takes O_DIRECT where it can (tmpfs may not:
 * the content checks hold either way, io_direct_engaged tells which) */
static int dio_tmp_fd(char *path, size_t cap)
{
	const char *dir = getenv("RMR_TEST_DIR");
	snprintf(path, cap, "%s/rmr_io_dio_XXXXXX", dir ? dir : "/var/tmp");
	return mkstemp(path);
}

static void fill_pattern(uint8_t *p, size_t n, uint32_t seed)
{
	for (size_t i = 0; i < n; i++) {
		seed = seed * 1664525u + 1013904223u;
		p[i] = (uint8_t)(seed >> 24);
	}
}

TEST io_direct_matches_buffered(void)
{
	enum { TOTAL = 3 * 1024 * 1024 + 777 };
	static uint8_t want[TOTAL + 64], got[TOTAL + 64], src[TOTAL];
	fill_pattern(src, sizeof(src), 7);
	char path[256];
	int fd = dio_tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(256 * 1024);
	ASSERT(io);
	rmr_io_set_direct(io, fd);
	/* odd sizes, a few larger than the stage, a patch early on and one
	 * inside the last partial block, syncs between */
	size_t pos = 0, k = 0;
	static const uint32_t sizes[] = {600,	164,	1,  4095,    4096, 4097,
					 70000, 700000, 33, 1500000, 8191};
	while (pos < TOTAL) {
		uint32_t n = sizes[k++ % (sizeof(sizes) / sizeof(sizes[0]))];
		if (n > TOTAL - pos)
			n = (uint32_t)(TOTAL - pos);
		ASSERT_EQ(0, rmr_io_write(io, fd, src + pos, n));
		pos += n;
		if (k == 5) {
			ASSERT_EQ(0, rmr_io_pwrite(io, fd, "PATCH", 5, 100));
			memcpy(src + 100, "PATCH", 5);
			rmr_io_sync(io, fd);
		}
	}
	ASSERT_EQ(0, rmr_io_pwrite(io, fd, "TAILPATCH", 9, TOTAL - 20));
	memcpy(src + TOTAL - 20, "TAILPATCH", 9);
	rmr_io_drain(io);
	/* staged bytes are visible once the writer is idle */
	ASSERT_EQ((size_t)TOTAL, slurp(path, got, sizeof(got)));
	ASSERT_MEM_EQ(src, got, TOTAL);
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	ASSERT_EQ((size_t)TOTAL, slurp(path, got, sizeof(got)));
	ASSERT_MEM_EQ(src, got, TOTAL);
	(void)want;
	unlink(path);
	PASS();
}

TEST io_direct_refused_falls_back(void)
{
	enum { TOTAL = 1200000 };
	static uint8_t src[TOTAL], got[TOTAL];
	fill_pattern(src, sizeof(src), 11);
	char path[256];
	int fd = dio_tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(256 * 1024);
	refuse_direct = true;
	rmr_io_set_direct(io, fd);
	for (size_t pos = 0; pos < TOTAL;) {
		uint32_t n = pos % 3 ? 100000 : 777;
		if (n > TOTAL - pos)
			n = (uint32_t)(TOTAL - pos);
		ASSERT_EQ(0, rmr_io_write(io, fd, src + pos, n));
		pos += n;
	}
	ASSERT_EQ(0, rmr_io_pwrite(io, fd, "FB", 2, 50));
	memcpy(src + 50, "FB", 2);
	rmr_io_drain(io);
	refuse_direct = false;
	ASSERT_EQ(0, rmr_io_error(io, fd));
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	ASSERT_EQ((size_t)TOTAL, slurp(path, got, sizeof(got)));
	ASSERT_MEM_EQ(src, got, TOTAL);
	unlink(path);
	PASS();
}

TEST io_direct_engaged(void)
{
	char path[256];
	int fd = dio_tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	rmr_io_set_direct(io, fd);
	rmr_io_write(io, fd, "x", 1);
	rmr_io_drain(io);
	int n = rmr_io_direct_files(io);
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	/* a directory on tmpfs or FAT may refuse; report instead of failing */
	printf("(direct mode %s in %s) ", n ? "on" : "refused", path);
	unlink(path);
	PASS();
}

TEST io_direct_off_is_untouched(void)
{
	char path[64];
	int fd = tmp_fd(path, sizeof(path));
	rmr_io_t *io = rmr_io_create(64 * 1024);
	rmr_io_write(io, fd, "abc", 3);
	rmr_io_drain(io);
	ASSERT_EQ(0, rmr_io_direct_files(io));
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	unlink(path);
	PASS();
}

TEST io_order_across_wraps(void)
{
	/* A 64 KB ring takes 1 MB in 3001-byte pieces: every byte in order */
	char path[64];
	int fd = tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	uint8_t chunk[3001];
	uint32_t total = 0;
	for (int i = 0; total < 1024 * 1024; i++) {
		for (size_t k = 0; k < sizeof(chunk); k++)
			chunk[k] = (uint8_t)((total + k) * 7);
		ASSERT_EQ(0, rmr_io_write(io, fd, chunk, sizeof(chunk)));
		total += sizeof(chunk);
	}
	rmr_io_close(io, fd);
	rmr_io_drain(io);
	ASSERT(rmr_io_peak(io) <= 64 * 1024);
	rmr_io_destroy(io);

	uint8_t *back = malloc(total);
	ASSERT(back);
	ASSERT_EQ(total, (uint32_t)slurp(path, back, total));
	for (uint32_t k = 0; k < total; k++)
		if (back[k] != (uint8_t)(k * 7))
			FAILm("byte out of order");
	free(back);
	unlink(path);
	PASS();
}

TEST io_pwrite_after_appends(void)
{
	char path[64];
	int fd = tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	ASSERT_EQ(0, rmr_io_write(io, fd, "AAAAAAAAAA", 10));
	ASSERT_EQ(0, rmr_io_pwrite(io, fd, "bb", 2, 3));
	ASSERT_EQ(0, rmr_io_write(io, fd, "CC", 2));
	rmr_io_sync(io, fd);
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	uint8_t back[32];
	ASSERT_EQ(12u, (uint32_t)slurp(path, back, sizeof(back)));
	ASSERT_MEM_EQ("AAAbbAAAAACC", back, 12);
	unlink(path);
	PASS();
}

TEST io_write_larger_than_ring(void)
{
	char path[64];
	int fd = tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	uint32_t n = 200 * 1024;
	uint8_t *big = malloc(n);
	ASSERT(big);
	for (uint32_t k = 0; k < n; k++)
		big[k] = (uint8_t)(k ^ (k >> 8));
	ASSERT_EQ(0, rmr_io_write(io, fd, big, n));
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	uint8_t *back = malloc(n);
	ASSERT(back);
	ASSERT_EQ(n, (uint32_t)slurp(path, back, n));
	ASSERT_MEM_EQ(big, back, n);
	free(big);
	free(back);
	unlink(path);
	PASS();
}

TEST io_error_reported(void)
{
	/* A read-only descriptor fails its write; later writes refuse */
	char path[64];
	int fd = tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	close(fd);
	fd = open(path, O_RDONLY);
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	ASSERT_EQ(0, rmr_io_write(io, fd, "x", 1));
	rmr_io_drain(io);
	ASSERT_EQ(EBADF, rmr_io_error(io, fd));
	ASSERT_EQ(-1, rmr_io_write(io, fd, "y", 1));
	rmr_io_close(io, fd);
	rmr_io_drain(io);
	ASSERT_EQ(0, rmr_io_error(io, fd));
	rmr_io_destroy(io);
	unlink(path);
	PASS();
}

TEST io_room_reports_free_space(void)
{
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	ASSERT_EQ(64 * 1024, (int)rmr_io_room(io));
	rmr_io_destroy(io);
	PASS();
}

/* A 300 ms flush must not hold up the writes queued behind it: on a
 * card the writer would otherwise sit out every sync, and the segments
 * drop fragments while it does. */
TEST io_slow_sync_does_not_block_writes(void)
{
	char a[64], b[64];
	int fa = tmp_fd(a, sizeof(a)), fb = tmp_fd(b, sizeof(b));
	ASSERT(fa >= 0 && fb >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	sync_reset(300);
	static uint8_t chunk[16 * 1024];
	ASSERT_EQ(0, rmr_io_write(io, fa, chunk, sizeof(chunk)));
	rmr_io_sync(io, fa);
	int64_t t0 = now_ms();
	/* 512 KB through a 64 KB ring: the writer has to keep going */
	for (int i = 0; i < 32; i++)
		ASSERT_EQ(0, rmr_io_write(io, fb, chunk, sizeof(chunk)));
	int64_t queued = now_ms() - t0;
	rmr_io_drain(io);
	int64_t drained = now_ms() - t0;
	int syncs = sync_count;
	sync_reset(0);
	rmr_io_close(io, fa);
	rmr_io_close(io, fb);
	rmr_io_destroy(io);
	unlink(a);
	unlink(b);
	ASSERTm("writes waited on the flush", queued < 150);
	ASSERTm("drain waits for the flush too", drained >= 250);
	ASSERT_EQ(1, syncs);
	PASS();
}

/* Syncs and the close of one file run in the order queued: the file is
 * flushed twice, then fsync'd and closed, never closed under a flush */
TEST io_close_after_its_syncs(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	sync_reset(50);
	ASSERT_EQ(0, rmr_io_write(io, fd, "a", 1));
	rmr_io_sync(io, fd);
	rmr_io_drain(io); /* the first flush runs before the second is queued */
	ASSERT_EQ(0, rmr_io_write(io, fd, "b", 1));
	rmr_io_sync(io, fd);
	rmr_io_close(io, fd);
	rmr_io_drain(io);
	char seq[8] = "";
	for (int i = 0; i < sync_log_n && i < 7; i++)
		seq[i] = sync_log[i].kind;
	int still_open = fcntl(fd, F_GETFD) != -1;
	sync_reset(0);
	rmr_io_destroy(io);
	uint8_t buf[4];
	size_t n = slurp(a, buf, sizeof(buf));
	unlink(a);
	ASSERT_STR_EQ("ddf", seq);
	ASSERTm("closed after its syncs", !still_open);
	ASSERT_EQ(2, (int)n);
	PASS();
}

/* Syncs piling up behind a slow one coalesce: one flush covers them */
TEST io_syncs_coalesce(void)
{
	char a[64], b[64];
	int fa = tmp_fd(a, sizeof(a)), fb = tmp_fd(b, sizeof(b));
	ASSERT(fa >= 0 && fb >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	sync_reset(200);
	rmr_io_sync(io, fa); /* occupies the sync thread */
	usleep(20000);
	for (int i = 0; i < 5; i++) {
		ASSERT_EQ(0, rmr_io_write(io, fb, "x", 1));
		rmr_io_sync(io, fb);
	}
	rmr_io_drain(io);
	int nb = 0;
	for (int i = 0; i < sync_log_n; i++)
		nb += sync_log[i].fd == fb;
	sync_reset(0);
	rmr_io_close(io, fa);
	rmr_io_close(io, fb);
	rmr_io_destroy(io);
	unlink(a);
	unlink(b);
	ASSERT_EQ(1, nb);
	PASS();
}

/* A failed flush fails the file, like a failed write */
TEST io_sync_error_reported(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	sync_reset(0);
	sync_fail_fd = fd;
	ASSERT_EQ(0, rmr_io_write(io, fd, "x", 1));
	rmr_io_sync(io, fd);
	rmr_io_drain(io);
	int err = rmr_io_error(io, fd);
	int later = rmr_io_write(io, fd, "y", 1);
	sync_reset(0);
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	unlink(a);
	ASSERT_EQ(EIO, err);
	ASSERT_EQ(-1, later);
	PASS();
}

/* A failed fsync at close is logged once, and the file still closes */
TEST io_close_fsync_failure_still_closes(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	int warns = close_and_count_warnings(fd, a, true);
	int still_open = fcntl(fd, F_GETFD) != -1;
	unlink(a);
	ASSERT_EQ(1, warns);
	ASSERTm("closed despite the failed fsync", !still_open);
	PASS();
}

/* A clean close logs nothing */
TEST io_close_clean_is_quiet(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	int warns = close_and_count_warnings(fd, a, false);
	unlink(a);
	ASSERT_EQ(0, warns);
	PASS();
}

/* A sync queued while the same file's flush runs is run in turn: the
 * running flush may have started before the writes it is to cover */
TEST io_sync_during_flush_runs_again(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	sync_reset(200);
	ASSERT_EQ(0, rmr_io_write(io, fd, "a", 1));
	rmr_io_sync(io, fd);
	for (int i = 0; i < 200 && !__atomic_load_n(&sync_started, __ATOMIC_SEQ_CST); i++)
		usleep(1000);
	ASSERTm("the flush did not start", __atomic_load_n(&sync_started, __ATOMIC_SEQ_CST));
	ASSERT_EQ(0, rmr_io_write(io, fd, "b", 1));
	rmr_io_sync(io, fd);
	rmr_io_drain(io);
	int n = 0;
	for (int i = 0; i < sync_log_n; i++)
		n += sync_log[i].fd == fd && sync_log[i].kind == 'd';
	sync_reset(0);
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	unlink(a);
	ASSERT_EQ(2, n);
	PASS();
}

/* A failed flush is still seen once its file has closed, and cleared by
 * a clean flush of the next file */
TEST io_watch_outlives_the_close(void)
{
	char a[64], b[64];
	int fa = tmp_fd(a, sizeof(a)), fb = tmp_fd(b, sizeof(b));
	ASSERT(fa >= 0 && fb >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	rmr_io_watch_t w = {0};
	sync_reset(0);
	sync_fail_fd = fa;
	ASSERT_EQ(0, rmr_io_watch(io, fa, &w));
	ASSERT_EQ(0, rmr_io_write(io, fa, "x", 1));
	rmr_io_sync(io, fa);
	rmr_io_close(io, fa);
	rmr_io_drain(io);
	int err_after_close = rmr_io_error(io, fa);
	bool failing_after_close = rmr_io_watch_failing(&w);
	sync_fail_fd = -1;
	ASSERT_EQ(0, rmr_io_watch(io, fb, &w));
	ASSERT_EQ(0, rmr_io_write(io, fb, "y", 1));
	bool failing_before_sync = rmr_io_watch_failing(&w);
	rmr_io_sync(io, fb);
	rmr_io_drain(io);
	bool failing_after_sync = rmr_io_watch_failing(&w);
	rmr_io_close(io, fb);
	rmr_io_destroy(io);
	unlink(a);
	unlink(b);
	ASSERT_EQ(0, err_after_close);
	ASSERTm("the failure is gone with its file", failing_after_close);
	ASSERTm("cleared before a sync ran", failing_before_sync);
	ASSERTm("a clean sync of the next file clears it", !failing_after_sync);
	PASS();
}

/* An fsync that fails only at close counts */
TEST io_watch_close_failure(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	rss_log_init("test", RSS_LOG_ERROR, RSS_LOG_TARGET_STDERR, NULL);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	rmr_io_watch_t w = {0};
	sync_reset(0);
	sync_fail_fd = fd;
	ASSERT_EQ(0, rmr_io_watch(io, fd, &w));
	ASSERT_EQ(0, rmr_io_write(io, fd, "x", 1));
	rmr_io_close(io, fd);
	rmr_io_drain(io);
	sync_reset(0);
	rmr_io_destroy(io);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);
	unlink(a);
	ASSERT(rmr_io_watch_failing(&w));
	ASSERT_EQ(1, (int)w.failed);
	PASS();
}

/* A failure the caller saw (a failed open) waits for a sync queued after
 * it: one queued before, running clean, does not clear it */
TEST io_watch_needs_a_later_sync(void)
{
	char a[64];
	int fd = tmp_fd(a, sizeof(a));
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	rmr_io_watch_t w = {0};
	sync_reset(100);
	ASSERT_EQ(0, rmr_io_watch(io, fd, &w));
	ASSERT_EQ(0, rmr_io_write(io, fd, "x", 1));
	rmr_io_sync(io, fd);
	rmr_io_watch_fail(&w); /* while that sync is queued or running */
	rmr_io_drain(io);
	bool after_earlier = rmr_io_watch_failing(&w);
	rmr_io_sync(io, fd);
	rmr_io_drain(io);
	bool after_later = rmr_io_watch_failing(&w);
	sync_reset(0);
	rmr_io_close(io, fd);
	rmr_io_destroy(io);
	unlink(a);
	ASSERTm("cleared by a sync queued before the failure", after_earlier);
	ASSERTm("a later clean sync clears it", !after_later);
	PASS();
}

/* A sync refused on a failed file counts as failed */
TEST io_watch_refused_sync(void)
{
	char path[64];
	int fd = tmp_fd(path, sizeof(path));
	ASSERT(fd >= 0);
	close(fd);
	fd = open(path, O_RDONLY);
	ASSERT(fd >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	rmr_io_watch_t w = {0};
	ASSERT_EQ(0, rmr_io_watch(io, fd, &w));
	ASSERT_EQ(0, rmr_io_write(io, fd, "x", 1));
	rmr_io_drain(io);
	rmr_io_sync(io, fd);
	bool failing = rmr_io_watch_failing(&w);
	uint32_t failed = w.failed;
	rmr_io_close(io, fd);
	rmr_io_drain(io);
	rmr_io_destroy(io);
	unlink(path);
	ASSERT(failing);
	ASSERT_EQ(1, (int)failed);
	PASS();
}

/* Syncs that coalesce take the one flush's outcome, under the last
 * number queued */
TEST io_watch_coalesced(void)
{
	char a[64], b[64];
	int fa = tmp_fd(a, sizeof(a)), fb = tmp_fd(b, sizeof(b));
	ASSERT(fa >= 0 && fb >= 0);
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	rmr_io_watch_t w = {0};
	sync_reset(200);
	rmr_io_sync(io, fa); /* occupies the sync thread */
	usleep(20000);
	ASSERT_EQ(0, rmr_io_watch(io, fb, &w));
	for (int i = 0; i < 3; i++) {
		ASSERT_EQ(0, rmr_io_write(io, fb, "x", 1));
		rmr_io_sync(io, fb);
	}
	rmr_io_drain(io);
	int nb = 0;
	for (int i = 0; i < sync_log_n; i++)
		nb += sync_log[i].fd == fb;
	sync_reset(0);
	uint32_t clean = w.clean;
	rmr_io_close(io, fa);
	rmr_io_close(io, fb);
	rmr_io_destroy(io);
	unlink(a);
	unlink(b);
	ASSERT_EQ(1, nb);
	ASSERT_EQ(3, (int)clean);
	PASS();
}

/* Eight open files at once report to watches; a closed file's slot is
 * free for the next, and a number reused reports to its new watch */
TEST io_watch_slots(void)
{
	char p[9][64];
	int fd[9];
	for (int i = 0; i < 9; i++) {
		fd[i] = tmp_fd(p[i], sizeof(p[i]));
		ASSERT(fd[i] >= 0);
	}
	rmr_io_t *io = rmr_io_create(64 * 1024);
	ASSERT(io);
	rmr_io_watch_t w[9] = {0}, again = {0};
	sync_reset(0);
	for (int i = 0; i < 8; i++)
		ASSERT_EQ(0, rmr_io_watch(io, fd[i], &w[i]));
	int ninth = rmr_io_watch(io, fd[8], &w[8]);
	rmr_io_close(io, fd[0]);
	rmr_io_drain(io);
	int after_close = rmr_io_watch(io, fd[8], &w[8]);
	/* the number fd[0] had, open again: its syncs go to the new watch */
	int re = open(p[0], O_WRONLY);
	ASSERT_EQ(fd[0], re);
	ASSERT_EQ(-1, rmr_io_watch(io, re, &again)); /* full again */
	rmr_io_close(io, fd[1]);
	rmr_io_drain(io);
	ASSERT_EQ(0, rmr_io_watch(io, re, &again));
	rmr_io_sync(io, re);
	rmr_io_drain(io);
	uint32_t w0 = w[0].queued, w0_clean = w[0].clean, again_clean = again.clean;
	rmr_io_close(io, re);
	for (int i = 2; i < 9; i++)
		rmr_io_close(io, fd[i]);
	rmr_io_destroy(io);
	for (int i = 0; i < 9; i++)
		unlink(p[i]);
	ASSERT_EQ(-1, ninth);
	ASSERT_EQ(0, after_close);
	ASSERT_EQ(1, (int)w0); /* its close only */
	ASSERT_EQ(1, (int)w0_clean);
	ASSERT_EQ(1, (int)again_clean);
	PASS();
}

SUITE(io_suite)
{
	RUN_TEST(io_room_reports_free_space);
	RUN_TEST(io_direct_matches_buffered);
	RUN_TEST(io_direct_refused_falls_back);
	RUN_TEST(io_direct_engaged);
	RUN_TEST(io_direct_off_is_untouched);
	RUN_TEST(io_order_across_wraps);
	RUN_TEST(io_pwrite_after_appends);
	RUN_TEST(io_write_larger_than_ring);
	RUN_TEST(io_error_reported);
	RUN_TEST(io_slow_sync_does_not_block_writes);
	RUN_TEST(io_close_after_its_syncs);
	RUN_TEST(io_syncs_coalesce);
	RUN_TEST(io_sync_error_reported);
	RUN_TEST(io_close_fsync_failure_still_closes);
	RUN_TEST(io_close_clean_is_quiet);
	RUN_TEST(io_sync_during_flush_runs_again);
	RUN_TEST(io_watch_outlives_the_close);
	RUN_TEST(io_watch_close_failure);
	RUN_TEST(io_watch_needs_a_later_sync);
	RUN_TEST(io_watch_refused_sync);
	RUN_TEST(io_watch_coalesced);
	RUN_TEST(io_watch_slots);
}
