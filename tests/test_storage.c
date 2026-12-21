#include "greatest.h"
#include "../rmr/rmr_storage.h"

#include <rss_common.h>

#include <fcntl.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <utime.h>
#include <unistd.h>

static bool same_dev_as_root(const char *path)
{
	struct stat a, b;
	if (stat("/", &a) != 0 || stat(path, &b) != 0)
		return true;
	return a.st_dev == b.st_dev;
}

/* Wall-clock-aligned rotation: pure time math, times injected. */

TEST storage_boundary_from_mid_period(void)
{
	/* 12:03:37 UTC with 1-minute segments -> 12:04:00 */
	int64_t now = ((int64_t)12 * 3600 + 3 * 60 + 37) * 1000000LL;
	ASSERT_EQ_FMT((long long)(((int64_t)12 * 3600 + 4 * 60) * 1000000LL),
		      (long long)rmr_storage_next_boundary(now, 60), "%lld");
	/* Same instant with 5-minute segments -> 12:05:00 */
	ASSERT_EQ_FMT((long long)(((int64_t)12 * 3600 + 5 * 60) * 1000000LL),
		      (long long)rmr_storage_next_boundary(now, 300), "%lld");
	PASS();
}

TEST storage_boundary_on_the_boundary(void)
{
	/* Exactly on a boundary the next one is a full period away. */
	int64_t now = ((int64_t)12 * 3600 + 4 * 60) * 1000000LL;
	ASSERT_EQ_FMT((long long)(((int64_t)12 * 3600 + 5 * 60) * 1000000LL),
		      (long long)rmr_storage_next_boundary(now, 60), "%lld");
	PASS();
}

TEST storage_rotate_at_wall_boundary(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	int64_t start = ((int64_t)12 * 3600 + 3 * 60 + 37) * 1000000LL;
	/* Before the boundary: no rotation. */
	ASSERT_EQ(false, rmr_storage_should_rotate_at(st, start, start + 10 * 1000000LL));
	/* Past 12:04:00: rotate. */
	ASSERT_EQ(true, rmr_storage_should_rotate_at(st, start, start + 24 * 1000000LL));
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_rotate_minimum_floor(void)
{
	/* A segment opened just before the boundary (or a backward NTP
	 * step) must not produce micro-clips: floor of 5s. */
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	int64_t start = ((int64_t)12 * 3600 + 3 * 60 + 59) * 1000000LL;
	/* 2s in, boundary crossed, but under the floor: hold. */
	ASSERT_EQ(false, rmr_storage_should_rotate_at(st, start, start + 2 * 1000000LL));
	/* 6s in: rotate (boundary long crossed, floor satisfied). */
	ASSERT_EQ(true, rmr_storage_should_rotate_at(st, start, start + 6 * 1000000LL));
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_rotate_ntp_forward_step(void)
{
	/* A forward wall-clock step mid-segment lands past the boundary:
	 * rotate on the next check, do not wedge. */
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	int64_t start = ((int64_t)12 * 3600 + 3 * 60 + 10) * 1000000LL;
	int64_t stepped = start + 300 * 1000000LL; /* +5min jump */
	ASSERT_EQ(true, rmr_storage_should_rotate_at(st, start, stepped));
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_segment_seconds_override(void)
{
	/* segment_seconds (testing/debug knob) overrides minutes. */
	int64_t now = ((int64_t)12 * 3600 + 3 * 60 + 37) * 1000000LL;
	ASSERT_EQ_FMT((long long)(((int64_t)12 * 3600 + 3 * 60 + 40) * 1000000LL),
		      (long long)rmr_storage_next_boundary(now, 10), "%lld");
	PASS();
}

TEST storage_available_existing_dir(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));

	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 5};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	ASSERT(rmr_storage_available(st));

	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_autocreate_on_mounted_fs(void)
{
	/* /dev/shm is tmpfs on Linux — a different filesystem than "/",
	 * so auto-creation must kick in for the missing directory. */
	if (same_dev_as_root("/dev/shm"))
		SKIP();

	char base[64];
	snprintf(base, sizeof(base), "/dev/shm/rmr_st_%d/sub", getpid());

	rmr_storage_config_t cfg = {.base_path = base, .segment_minutes = 5};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	ASSERT(rmr_storage_available(st));
	ASSERT_EQ(0, access(base, W_OK));

	rmr_storage_destroy(st);
	rmdir(base);
	*strrchr(base, '/') = '\0';
	rmdir(base);
	PASS();
}

TEST storage_refuses_rootfs_autocreate(void)
{
	/* /var/tmp sits on the root filesystem on typical hosts; skip
	 * when it does not so the test stays environment-independent. */
	if (!same_dev_as_root("/var/tmp"))
		SKIP();

	char base[64];
	snprintf(base, sizeof(base), "/var/tmp/rmr_st_refuse_%d", getpid());

	rmr_storage_config_t cfg = {.base_path = base, .segment_minutes = 5};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	ASSERT_FALSE(rmr_storage_available(st));
	ASSERT(access(base, F_OK) != 0); /* nothing was created */

	rmr_storage_destroy(st);
	PASS();
}

/* 2026-11-22 16:59:00 local time, as the daemon would stamp it */
static int64_t local_rt_us(int h, int m, int sec, int day)
{
	struct tm tm = {.tm_year = 126,
			.tm_mon = 10,
			.tm_mday = day,
			.tm_hour = h,
			.tm_min = m,
			.tm_sec = sec,
			.tm_isdst = -1};
	return (int64_t)mktime(&tm) * 1000000LL;
}

TEST storage_open_file_suffix(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	int64_t rt = local_rt_us(16, 59, 0, 22);
	char front[256], rear[256], want[300];
	int fd = rmr_storage_open_file(st, rt, NULL, front, sizeof(front));
	ASSERT(fd >= 0);
	close(fd);
	fd = rmr_storage_open_file(st, rt, "R", rear, sizeof(rear));
	ASSERT(fd >= 0);
	close(fd);
	snprintf(want, sizeof(want), "%s/2026-11-22/16-59-00.mp4", dir);
	ASSERT_STR_EQ(want, front);
	snprintf(want, sizeof(want), "%s/2026-11-22/16-59-00_R.mp4", dir);
	ASSERT_STR_EQ(want, rear);
	ASSERT_EQ(0, access(front, F_OK));
	ASSERT_EQ(0, access(rear, F_OK));

	unlink(front);
	unlink(rear);
	*strrchr(front, '/') = '\0';
	rmdir(front);
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

/* A resume in the same second must not truncate the file it follows */
TEST storage_open_file_never_truncates(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	int64_t rt = local_rt_us(16, 59, 0, 22);
	char first[256], second[256], want[300];
	int fd1 = rmr_storage_open_file(st, rt, NULL, first, sizeof(first));
	ASSERT(fd1 >= 0);
	ASSERT_EQ(4, write(fd1, "moov", 4));
	int fd2 = rmr_storage_open_file(st, rt, NULL, second, sizeof(second));
	ASSERT(fd2 >= 0);
	snprintf(want, sizeof(want), "%s/2026-11-22/16-59-00.1.mp4", dir);
	ASSERT_STR_EQ(want, second);
	struct stat sb;
	ASSERT_EQ(0, stat(first, &sb));
	ASSERT_EQ(4, (int)sb.st_size);

	close(fd1);
	close(fd2);
	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0)
		FAIL();
	rmr_storage_destroy(st);
	PASS();
}

TEST storage_name_stamp_pairs_tracks(void)
{
	rmr_name_stamp_t s = {0};
	uint32_t front = 0, rear = 0;
	/* front opens at :00.1 for the period ending 17:00, rear a frame later */
	ASSERT_EQ(100, rmr_name_stamp_take(&s, &front, 1000, 100, 5000));
	ASSERT_EQ(100, rmr_name_stamp_take(&s, &rear, 1040, 140, 5000));
	/* the next period: whichever track rotates first names the pair */
	ASSERT_EQ(5010, rmr_name_stamp_take(&s, &rear, 5010, 5010, 9000));
	ASSERT_EQ(5010, rmr_name_stamp_take(&s, &front, 5300, 5300, 9000));
	PASS();
}

TEST storage_name_stamp_never_reuses_own(void)
{
	rmr_name_stamp_t s = {0};
	uint32_t front = 0, rear = 0;
	ASSERT_EQ(100, rmr_name_stamp_take(&s, &front, 100, 100, 5000));
	/* pause/resume in the same period: a fresh name, never the file
	 * just closed (that open truncates) */
	ASSERT_EQ(900, rmr_name_stamp_take(&s, &front, 900, 900, 5000));
	/* the rear, never opened under the first stamp, pairs the new one */
	ASSERT_EQ(900, rmr_name_stamp_take(&s, &rear, 950, 950, 5000));
	/* past its period a stamp is not shared */
	uint32_t late = 0;
	ASSERT_EQ(6000, rmr_name_stamp_take(&s, &late, 6000, 6000, 9000));
	PASS();
}

/* age_s: how long ago it was last written */
static void make_file_aged(const char *dir, const char *day, const char *name, off_t size,
			   int age_s)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", dir, day);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/%s/%s", dir, day, name);
	FILE *f = fopen(path, "w");
	if (f) {
		if (ftruncate(fileno(f), size) != 0)
			fputc(0, f);
		fclose(f);
	}
	struct utimbuf ut = {.actime = time(NULL) - age_s, .modtime = time(NULL) - age_s};
	utime(path, &ut);
}

static void make_file(const char *dir, const char *day, const char *name, off_t size)
{
	make_file_aged(dir, day, name, size, 3600);
}

static bool file_exists(const char *dir, const char *day, const char *name)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s/%s", dir, day, name);
	return access(path, F_OK) == 0;
}

/* A card that is full until a file is deleted: mkdir() under full_root
 * fails with ENOSPC while full_file exists (linked with --wrap=mkdir). */
static char full_root[64];
static char full_file[512];
static int full_errno = ENOSPC;

int __real_mkdir(const char *path, mode_t mode);
int __wrap_mkdir(const char *path, mode_t mode)
{
	size_t n = strlen(full_root);
	if (n && strncmp(path, full_root, n) == 0 && access(full_file, F_OK) == 0 &&
	    access(path, F_OK) != 0) {
		errno = full_errno;
		return -1;
	}
	return __real_mkdir(path, mode);
}

/* With full_rename set, rename() fails with ENOSPC while full_file exists:
 * a full card with no room for the locked folder's new entry. */
static bool full_rename;
int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to)
{
	if (full_rename && access(full_file, F_OK) == 0) {
		errno = ENOSPC;
		return -1;
	}
	return __real_rename(from, to);
}

/* The free space a fake full card reports to min_free_mb: 1 MB */
static int full_statvfs(const char *path, struct statvfs *v)
{
	if (statvfs(path, v) != 0)
		return -1;
	v->f_frsize = 4096;
	v->f_bavail = v->f_bfree = 256;
	return 0;
}

static void rm_tree(const char *dir); /* below, with the lock tests */

/* A card that arrives full: the new day's folder cannot be made until
 * retention frees space, and the segment opens once it has. */
TEST storage_full_card_frees_for_a_new_folder(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);

	char path[512];
	int64_t rt = (int64_t)1797600000 * 1000000LL; /* 2026-12-18 */
	int fd = rmr_storage_open_file(st, rt, NULL, path, sizeof(path));
	full_root[0] = '\0';
	ASSERT(fd >= 0);
	close(fd);
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));
	ASSERT_EQ(0, access(path, F_OK));

	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* Only a full card frees space: a folder that fails for another reason
 * (a read-only card) deletes nothing. */
TEST storage_read_only_card_deletes_nothing(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);
	full_errno = EROFS;

	char path[512];
	int64_t rt = (int64_t)1797600000 * 1000000LL;
	int fd = rmr_storage_open_file(st, rt, NULL, path, sizeof(path));
	full_root[0] = '\0';
	full_errno = ENOSPC;
	if (fd >= 0)
		close(fd);
	ASSERT(fd < 0);
	ASSERT(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* A full card that the limit keeps (here under max_storage_mb) frees
 * nothing, and is not sized again on the next try: a file that puts it
 * over the limit right after waits for the retry interval. */
TEST storage_full_card_under_limit_is_not_walked_each_try(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 4};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	make_file(dir, "2026-11-21", "23-58-00.mp4", 2 * 1024 * 1024);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-58-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);

	char path[512];
	int64_t rt = (int64_t)1797600000 * 1000000LL;
	int fd = rmr_storage_open_file(st, rt, NULL, path, sizeof(path));
	int fd_under = fd, err_under = errno; /* the folder's error, not ENOENT */
	make_file(dir, "2026-11-21", "23-59-00.mp4", 3 * 1024 * 1024);
	fd = rmr_storage_open_file(st, rt, NULL, path, sizeof(path));
	full_root[0] = '\0';
	if (fd_under >= 0)
		close(fd_under);
	if (fd >= 0)
		close(fd);
	ASSERT(fd_under < 0);
	ASSERT_EQ(ENOSPC, err_under);
	ASSERT(fd < 0);
	ASSERT(file_exists(dir, "2026-11-21", "23-58-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* min_free_mb frees a full card too: the card reports 1 MB free against
 * a 2 MB minimum. */
TEST storage_full_card_frees_by_min_free(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_set_pick_source(NULL, NULL, full_statvfs, NULL);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .min_free_mb = 2};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);

	char path[512];
	int64_t rt = (int64_t)1797600000 * 1000000LL;
	int fd = rmr_storage_open_file(st, rt, NULL, path, sizeof(path));
	full_root[0] = '\0';
	rmr_storage_set_pick_source(NULL, NULL, NULL, NULL);
	if (fd >= 0)
		close(fd);
	ASSERT(fd >= 0);
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

TEST storage_enforce_deletes_pairs_together(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 3};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-59-00.mp4", mb);
	make_file(dir, "2026-11-21", "23-59-00_R.mp4", mb);
	make_file(dir, "2026-11-22", "00-00-00.mp4", mb);
	make_file(dir, "2026-11-22", "00-00-00_R.mp4", mb / 2);

	ASSERT_EQ(2, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00_R.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "00-00-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "00-00-00_R.mp4"));
	/* under the quota now: nothing more goes */
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));

	char path[512];
	snprintf(path, sizeof(path), "%s/2026-11-22/00-00-00.mp4", dir);
	unlink(path);
	snprintf(path, sizeof(path), "%s/2026-11-22/00-00-00_R.mp4", dir);
	unlink(path);
	snprintf(path, sizeof(path), "%s/2026-11-22", dir);
	rmdir(path);
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

static void rm_day(const char *dir, const char *day)
{
	char path[512];
	snprintf(path, sizeof(path), "rm -rf '%s/%s'", dir, day);
	if (system(path) != 0)
		return;
}

TEST storage_enforce_keeps_open_segments(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	/* the clock stepped back: the open pair's name sorts before an old
	 * one, and the old pair carries a future time */
	make_file(dir, "2026-11-22", "09-00-00.mp4", mb);
	make_file(dir, "2026-11-22", "09-00-00_R.mp4", mb);
	make_file_aged(dir, "2026-11-22", "21-00-00.mp4", mb, -7200);
	make_file_aged(dir, "2026-11-22", "21-00-00_R.mp4", mb, -7200);
	make_file(dir, "clips", "keep.mp4", mb);
	char path[512];
	snprintf(path, sizeof(path), "%s/2026-11-22/09-00-00.mp4", dir);
	int fd1 = open(path, O_RDONLY);
	snprintf(path, sizeof(path), "%s/2026-11-22/09-00-00_R.mp4", dir);
	int fd2 = open(path, O_RDONLY);
	ASSERT(fd1 >= 0 && fd2 >= 0);

	/* 3 MB over a 1 MB quota: the future-dated pair goes, the open one
	 * and the clips stay */
	ASSERT_EQ(2, rmr_storage_enforce_limit(st));
	ASSERT(file_exists(dir, "2026-11-22", "09-00-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "09-00-00_R.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "21-00-00.mp4"));
	ASSERT(file_exists(dir, "clips", "keep.mp4"));
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));

	close(fd1);
	close(fd2);
	rm_day(dir, "2026-11-22");
	rm_day(dir, "clips");
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_enforce_min_free_oldest_first(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	/* more free space than any medium has: everything old must go,
	 * oldest day first, and the recent file still stays */
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .min_free_mb = 1 << 30};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 4096);
	make_file(dir, "2026-11-22", "00-00-00.mp4", 4096);
	make_file(dir, "2026-11-22", "00-00-00_R.mp4", 4096);
	make_file(dir, "2026-11-22", "00-01-00.mp4", 4096);
	char held[512];
	snprintf(held, sizeof(held), "%s/2026-11-22/00-01-00.mp4", dir);
	int fd = open(held, O_RDONLY);
	ASSERT(fd >= 0);

	ASSERT_EQ(3, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "00-00-00_R.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "00-01-00.mp4"));
	char path[512];
	snprintf(path, sizeof(path), "%s/2026-11-21", dir);
	ASSERT_EQ(-1, access(path, F_OK)); /* emptied day removed */
	close(fd);

	rm_day(dir, "2026-11-22");
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_enforce_touches_only_our_names(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	/* a floor no medium can give: everything of ours goes, nothing else */
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .min_free_mb = 1 << 30};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-22", "10-00-00.mp4", mb);
	make_file(dir, "2026-11-22", "10-00-00_R.mp4", mb);
	make_file(dir, "2026-11-22", "10-01-00.1.mp4", mb);
	/* a tag rmr_streams_parse() gives a third track when "s1" is taken */
	make_file(dir, "2026-11-22", "10-01-00_s1_sub.mp4", mb);
	make_file(dir, "2026-11-22", "holiday.mp4", mb);      /* not a name of ours */
	make_file(dir, "2026-11-22", "10-02-00 (1).mp4", mb); /* nor this */
	make_file(dir, "2026-11-22", "10-00-00.jpg", 40000);  /* nor this, beside a clip */
	make_file(dir, "Movies-2026", "10-00-00.mp4", mb);    /* not a day folder */
	make_file(dir, "2026-1x-22", "10-00-00.mp4", mb);     /* nor this */

	ASSERT_EQ(4, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "10-00-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "10-00-00_R.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "10-01-00.1.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "10-01-00_s1_sub.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "holiday.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "10-02-00 (1).mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "10-00-00.jpg"));
	ASSERT(file_exists(dir, "Movies-2026", "10-00-00.mp4"));
	ASSERT(file_exists(dir, "2026-1x-22", "10-00-00.mp4"));
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));

	rm_day(dir, "2026-11-22");
	rm_day(dir, "Movies-2026");
	rm_day(dir, "2026-1x-22");
	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

TEST storage_auto_root_without_card(void)
{
	/* no card partition under /mnt here: the old default, plus subdir */
	rmr_storage_config_t cfg = {.base_path = "", .subdir = "/clips", .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	char root[256];
	if (rmr_storage_pick_root(root, sizeof(root)) == 0)
		SKIPm("a card is mounted on this host");
	ASSERT_STR_EQ(RMR_STORAGE_DEFAULT_ROOT, root);
	ASSERT_STR_EQ(RMR_STORAGE_DEFAULT_ROOT "/clips", rmr_storage_path(st));
	rmr_storage_destroy(st);
	PASS();
}

/* A fake card: mount points under a temp dir, sized by name (p1 64 MB,
 * p2 1 GB, p3 4 GB) through the pick source hook. */
static char fake_root[64];
/* free space the fake card reports, in MB; -1 = all of it */
static int64_t fake_avail_mb = -1;

static int fake_statvfs(const char *path, struct statvfs *v)
{
	size_t n = strlen(fake_root);
	if (strncmp(path, fake_root, n) != 0)
		return statvfs(path, v);
	uint64_t mb = strstr(path + n, "/p1") == path + n   ? 64
		      : strstr(path + n, "/p2") == path + n ? 1024
		      : strstr(path + n, "/p3") == path + n ? 4096
							    : 0;
	if (!mb)
		return statvfs(path, v);
	memset(v, 0, sizeof(*v));
	v->f_frsize = v->f_bsize = 4096;
	v->f_blocks = v->f_bfree = v->f_bavail = mb * 256;
	if (fake_avail_mb >= 0)
		v->f_bfree = v->f_bavail = (uint64_t)fake_avail_mb * 256;
	return 0;
}

/* Mount table listing the given partitions ("p1", "p2", ...), each with
 * its raptor directory present. */
static void fake_mounts_mk(const char *const *parts, int n, bool raptor_dirs)
{
	char path[128], dir[128];
	snprintf(path, sizeof(path), "%s/mounts", fake_root);
	FILE *f = fopen(path, "w");
	for (int i = 0; i < n; i++) {
		snprintf(dir, sizeof(dir), "%s/%s", fake_root, parts[i]);
		mkdir(dir, 0755);
		snprintf(dir, sizeof(dir), "%s/%s/raptor", fake_root, parts[i]);
		if (raptor_dirs)
			mkdir(dir, 0755);
		fprintf(f, "/dev/mmcblk0%s %s/%s f2fs rw 0 0\n", parts[i], fake_root, parts[i]);
	}
	fclose(f);
}

static void fake_mounts(const char *const *parts, int n)
{
	fake_mounts_mk(parts, n, true);
}

static void fake_card_setup(void)
{
	fake_avail_mb = -1;
	snprintf(fake_root, sizeof(fake_root), "/tmp/rmr_pick_test_XXXXXX");
	mkdtemp(fake_root);
	char mounts[128], fallback[128];
	snprintf(mounts, sizeof(mounts), "%s/mounts", fake_root);
	snprintf(fallback, sizeof(fallback), "%s/p1/raptor", fake_root);
	static char prefix[80], fb[128], mt[128];
	snprintf(prefix, sizeof(prefix), "%s/", fake_root);
	snprintf(fb, sizeof(fb), "%s", fallback);
	snprintf(mt, sizeof(mt), "%s", mounts);
	rmr_storage_set_pick_source(mt, prefix, fake_statvfs, fb);
}

static void fake_card_teardown(void)
{
	rmr_storage_set_pick_source(NULL, NULL, NULL, NULL);
	fake_avail_mb = -1;
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", fake_root);
	if (system(cmd) != 0) {
	}
}

/* max_storage_pct caps the folder at a share of its medium (p1 = 64 MB) */
TEST storage_enforce_pct_of_medium(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_pct = 10};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-58-00.mp4", 3 * mb);
	make_file(dir, "2026-11-21", "23-59-00.mp4", 3 * mb);
	make_file(dir, "2026-11-22", "00-00-00.mp4", 3 * mb);

	/* 9 MB against a 6.4 MB cap: the oldest one goes */
	ASSERT_EQ(1, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-58-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-21", "23-59-00.mp4"));
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));

	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* with both caps set, the smaller one holds */
TEST storage_enforce_smaller_cap_holds(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .max_storage_mb = 4, .max_storage_pct = 50};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-58-00.mp4", 3 * mb);
	make_file(dir, "2026-11-21", "23-59-00.mp4", 3 * mb);

	/* 6 MB is under 50% of 64 MB but over 4 MB */
	ASSERT_EQ(1, rmr_storage_enforce_limit(st));
	ASSERT(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* min_free_pct keeps a share of the medium free (p1 = 64 MB, 4 MB free) */
TEST storage_enforce_min_free_pct(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .min_free_pct = 10};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	ASSERT(rmr_storage_loops(st));

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-58-00.mp4", 2 * mb);
	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * mb);
	make_file(dir, "2026-11-22", "00-00-00.mp4", 2 * mb);

	/* 4 MB free against a 6.4 MB floor: 2.4 MB short, the two oldest go */
	fake_avail_mb = 4;
	ASSERT_EQ(2, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-58-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "00-00-00.mp4"));

	/* over the floor: nothing goes */
	fake_avail_mb = 7;
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));
	ASSERT(file_exists(dir, "2026-11-22", "00-00-00.mp4"));

	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* with min_free_mb as well, the larger floor holds */
TEST storage_enforce_larger_floor_holds(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-58-00.mp4", 2 * mb);
	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * mb);
	make_file(dir, "2026-11-22", "00-00-00.mp4", 2 * mb);
	fake_avail_mb = 5;

	/* 10% of 64 MB (6.4 MB) over 1 MB: 1.4 MB short, one file */
	rmr_storage_config_t a = {
		.base_path = dir, .segment_minutes = 1, .min_free_mb = 1, .min_free_pct = 10};
	rmr_storage_t *st = rmr_storage_create(&a);
	ASSERT(st);
	ASSERT_EQ(1, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-58-00.mp4"));
	rmr_storage_destroy(st);

	/* 9 MB over 10% (6.4 MB): 4 MB short, both left go */
	rmr_storage_config_t b = {
		.base_path = dir, .segment_minutes = 1, .min_free_mb = 9, .min_free_pct = 10};
	st = rmr_storage_create(&b);
	ASSERT(st);
	ASSERT_EQ(2, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "00-00-00.mp4"));
	rmr_storage_destroy(st);

	fake_card_teardown();
	PASS();
}

/* min_free_pct as rmr reads it: 10 only with nothing else set */
TEST storage_floor_pct_default(void)
{
	bool def, clamped;
	ASSERT_EQ(10, rmr_storage_floor_pct(NULL, 0, 0, "", &def, &clamped));
	ASSERT(def);
	ASSERT_FALSE(clamped);
	ASSERT_EQ(10, rmr_storage_floor_pct("", 0, 0, NULL, &def, &clamped));
	ASSERT(def);
	/* an explicit limit or path is kept as set: no default floor */
	ASSERT_EQ(0, rmr_storage_floor_pct("", 500, 0, "", &def, &clamped));
	ASSERT_FALSE(def);
	ASSERT_EQ(0, rmr_storage_floor_pct("", 0, 2048, "", &def, &clamped));
	ASSERT_FALSE(def);
	ASSERT_EQ(0, rmr_storage_floor_pct("", 0, 0, "/mnt/nfs/cam", &def, &clamped));
	ASSERT_FALSE(def);
	/* a key holds as written, alongside the other limits */
	ASSERT_EQ(35, rmr_storage_floor_pct("35", 500, 0, "/mnt/nfs/cam", &def, &clamped));
	ASSERT_FALSE(def);
	ASSERT_FALSE(clamped);
	ASSERT_EQ(0, rmr_storage_floor_pct("0", 0, 0, "", &def, &clamped));
	ASSERT_FALSE(def);
	/* out of range: clamped */
	ASSERT_EQ(0, rmr_storage_floor_pct("-5", 0, 0, "", &def, &clamped));
	ASSERT(clamped);
	ASSERT_EQ(90, rmr_storage_floor_pct("95", 0, 0, "", &def, &clamped));
	ASSERT(clamped);
	/* not a number: as unset, with the warning */
	ASSERT_EQ(10, rmr_storage_floor_pct("abc", 0, 0, "", &def, &clamped));
	ASSERT(clamped);
	ASSERT(def);
	ASSERT_EQ(0, rmr_storage_floor_pct("1x", 500, 0, "", &def, &clamped));
	ASSERT(clamped);
	ASSERT_FALSE(def);
	ASSERT_EQ(15, rmr_storage_floor_pct("15%", 0, 0, "", &def, &clamped));
	ASSERT_FALSE(clamped);
	ASSERT_EQ(20, rmr_storage_floor_pct(" 20 ", 0, 0, "", &def, &clamped));
	ASSERT_FALSE(clamped);
	ASSERT_EQ(10, rmr_storage_floor_pct("%", 0, 0, "", &def, &clamped));
	ASSERT(clamped);
	ASSERT(def);
	/* past long's range: clamped by its sign, on 32-bit long as on 64 */
	ASSERT_EQ(90, rmr_storage_floor_pct("99999999999999999999", 0, 0, "", &def, &clamped));
	ASSERT(clamped);
	ASSERT_FALSE(def);
	ASSERT_EQ(0, rmr_storage_floor_pct("-99999999999999999999", 0, 0, "", &def, &clamped));
	ASSERT(clamped);
	PASS();
}

/* after a write's ENOSPC and the record loop's make_room */
TEST storage_full_stops(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	const off_t mb = 1024 * 1024;

	/* no limit: stops, as before */
	rmr_storage_config_t none = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&none);
	ASSERT(st);
	ASSERT(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	/* the default floor, a card full of what is not rmr's: nothing to
	 * free and short of the floor, so it stops */
	rmr_storage_config_t def = {
		.base_path = dir, .segment_minutes = 1, .min_free_pct = 10, .floor_default = true};
	st = rmr_storage_create(&def);
	ASSERT(st);
	ASSERT_FALSE(rmr_storage_full_stops(st)); /* no enforce tried yet */
	fake_avail_mb = 4;
	ASSERT_EQ(0, rmr_storage_make_room(st));
	ASSERT(rmr_storage_full_stops(st));
	/* over the floor: goes on */
	fake_avail_mb = 7;
	ASSERT_FALSE(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	/* only an empty segment of rmr's to free: no bytes, still stops */
	st = rmr_storage_create(&def);
	ASSERT(st);
	make_file(dir, "2026-11-22", "00-00-00.mp4", 0);
	fake_avail_mb = 0;
	ASSERT_EQ(1, rmr_storage_make_room(st));
	ASSERT(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	/* bytes freed and the floor met: goes on */
	st = rmr_storage_create(&def);
	ASSERT(st);
	make_file(dir, "2026-11-22", "00-01-00.mp4", 4 * mb);
	make_file(dir, "2026-11-22", "00-02-00.mp4", 4 * mb);
	ASSERT_EQ(2, rmr_storage_make_room(st));
	ASSERT_FALSE(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	/* bytes freed though still short: goes on; the next write that
	 * fails finds nothing of rmr's to free, and stops */
	st = rmr_storage_create(&def);
	ASSERT(st);
	make_file(dir, "2026-11-22", "00-03-00.mp4", 2 * mb);
	ASSERT_EQ(1, rmr_storage_make_room(st));
	ASSERT_FALSE(rmr_storage_full_stops(st));
	ASSERT_EQ(0, rmr_storage_make_room(st));
	ASSERT(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	/* the verdict is the call's own: a call held back by the 30 s bound
	 * gives none, and an earlier one does not stop the recording */
	st = rmr_storage_create(&def);
	ASSERT(st);
	ASSERT_EQ(0, rmr_storage_make_room(st)); /* nothing to free */
	ASSERT(rmr_storage_full_stops(st));
	ASSERT_EQ(0, rmr_storage_make_room(st)); /* within the bound */
	ASSERT_FALSE(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	/* a key: keeps retrying */
	rmr_storage_config_t key = {.base_path = dir, .segment_minutes = 1, .min_free_pct = 10};
	st = rmr_storage_create(&key);
	ASSERT(st);
	ASSERT_EQ(0, rmr_storage_make_room(st));
	ASSERT_FALSE(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);

	fake_card_teardown();
	PASS();
}

/* A cleanup under way is freeing: the record loop neither waits for it
 * nor stops the recording */
TEST storage_full_stops_not_while_a_pass_runs(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {.base_path = dir,
				    .segment_minutes = 1,
				    .min_free_pct = 10,
				    .floor_default = true,
				    .cleanup_delay_ms = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	/* an earlier verdict that would stop: an empty segment, no bytes */
	fake_avail_mb = 0;
	make_file(dir, "2026-11-20", "23-00-00.mp4", 0);
	ASSERT_EQ(1, rmr_storage_make_room(st));
	ASSERT(rmr_storage_full_stops(st));
	/* recording again: a segment opens, which lifts the stop's hold */
	char seg[512];
	int fd = rmr_storage_open_file(st, local_rt_us(0, 5, 0, 22), NULL, seg, sizeof(seg));
	ASSERT(fd >= 0);
	close(fd);
	for (int i = 0; i < 6; i++) {
		char name[32];
		snprintf(name, sizeof(name), "23-5%d-00.mp4", i);
		make_file_aged(dir, "2026-11-21", name, 1024 * 1024, 3600 - i);
	}
	rmr_storage_request_cleanup(st);
	/* the pass has started and is pacing: the first file is gone */
	for (int i = 0; i < 100 && file_exists(dir, "2026-11-21", "23-50-00.mp4"); i++)
		usleep(20000);
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-50-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-21", "23-55-00.mp4"));
	ASSERT_EQ(-1, rmr_storage_make_room(st));
	ASSERT_FALSE(rmr_storage_full_stops(st));
	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* Other files hold the card past the default floor: each cleanup takes
 * every closed recording and says the floor cannot be met */
TEST storage_floor_unmet_is_reported(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .min_free_pct = 10, .floor_default = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-58-00.mp4", 2 * mb);
	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * mb);
	fake_avail_mb = 1; /* 1 MB free of 64: 5.4 MB short, 4 MB to delete */
	ASSERT_FALSE(rmr_storage_short_of_limit(st));
	ASSERT_EQ(2, rmr_storage_enforce_limit(st));
	ASSERT(rmr_storage_short_of_limit(st));
	/* room again: the next cleanup that meets the floor clears it */
	fake_avail_mb = 7;
	make_file(dir, "2026-11-22", "00-00-00.mp4", 2 * mb);
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(rmr_storage_short_of_limit(st));
	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* Stopped at a full card under the default floor: the segment the
 * failed write was in is the newest recording, and no cleanup takes it
 * while recording is off; a segment that opens again lifts the hold */
TEST storage_default_stop_keeps_the_newest(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .min_free_pct = 10, .floor_default = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-22", "00-00-00.mp4", 2 * mb);
	char seg[512];
	snprintf(seg, sizeof(seg), "%s/2026-11-22/00-00-00.mp4", dir);
	int hold = open(seg, O_RDONLY); /* the segment being written */
	ASSERT(hold >= 0);
	fake_avail_mb = 0;
	ASSERT_EQ(0, rmr_storage_make_room(st));
	ASSERT(rmr_storage_full_stops(st));
	close(hold); /* the failed segment closed */
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));
	ASSERT(file_exists(dir, "2026-11-22", "00-00-00.mp4"));
	/* recording again: the floor holds as before */
	char path[512];
	int fd = rmr_storage_open_file(st, local_rt_us(0, 5, 0, 22), NULL, path, sizeof(path));
	ASSERT(fd >= 0);
	ASSERT_EQ(1, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "00-00-00.mp4"));
	close(fd);
	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* no limit of any kind: no loop, nothing deleted however full the card */
TEST storage_no_floor_does_not_loop(void)
{
	fake_card_setup();
	const char *parts[] = {"p1"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	ASSERT_FALSE(rmr_storage_loops(st));
	make_file(dir, "2026-11-21", "23-58-00.mp4", 1024 * 1024);
	fake_avail_mb = 0;
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));
	ASSERT(file_exists(dir, "2026-11-21", "23-58-00.mp4"));
	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* the background (paced) cleanup deletes a large file */
TEST storage_cleanup_paced_deletes_large_file(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir,
				    .segment_minutes = 1,
				    .max_storage_mb = 1,
				    .cleanup_delay_ms = 10};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 40 * 1024 * 1024);
	rmr_storage_request_cleanup(st);
	for (int i = 0; i < 300 && file_exists(dir, "2026-11-21", "23-59-00.mp4"); i++)
		usleep(10000);
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(st);
	rmdir(dir);
	PASS();
}

/* (a) a small partition listed first must not win over a larger one */
TEST storage_pick_root_prefers_largest(void)
{
	fake_card_setup();
	const char *parts[] = {"p1", "p3"};
	fake_mounts(parts, 2);
	char root[256], want[256];
	int r = rmr_storage_pick_root(root, sizeof(root));
	snprintf(want, sizeof(want), "%s/p3/raptor", fake_root);
	fake_card_teardown();
	ASSERT_EQ(0, r);
	ASSERT_STR_EQ(want, root);
	PASS();
}

/* (d) a larger partition mounting while the current root stays writable
 * is picked within a repick period */
TEST storage_auto_root_follows_larger_partition(void)
{
	fake_card_setup();
	const char *one[] = {"p2"};
	fake_mounts(one, 1);
	rmr_storage_config_t cfg = {.base_path = "", .segment_minutes = 1, .repick_ms = 50};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	char p2[256], p3[256];
	snprintf(p2, sizeof(p2), "%s/p2/raptor", fake_root);
	snprintf(p3, sizeof(p3), "%s/p3/raptor", fake_root);
	bool first_ok = st && strcmp(rmr_storage_path(st), p2) == 0;

	const char *two[] = {"p2", "p3"};
	fake_mounts(two, 2);
	bool moved = false;
	for (int i = 0; i < 100 && st && !moved; i++) {
		usleep(10000);
		moved = rmr_storage_available(st) && strcmp(rmr_storage_path(st), p3) == 0;
	}
	rmr_storage_destroy(st);
	fake_card_teardown();
	ASSERT(first_ok);
	ASSERTm("root did not move to the larger partition", moved);
	PASS();
}

/* (b) only the 64 MB partition mounted: nothing qualifies, and the
 * picker keeps the current root rather than moving to the fallback */
TEST storage_auto_root_keeps_root_without_large_card(void)
{
	fake_card_setup();
	const char *big[] = {"p2"};
	fake_mounts(big, 1);
	rmr_storage_config_t cfg = {.base_path = "", .segment_minutes = 1, .repick_ms = 20};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	char p2[256], root[256];
	snprintf(p2, sizeof(p2), "%s/p2/raptor", fake_root);

	const char *small[] = {"p1"};
	fake_mounts(small, 1);
	int r = rmr_storage_pick_root(root, sizeof(root));
	for (int i = 0; i < 20 && st; i++) {
		usleep(10000);
		rmr_storage_available(st);
	}
	char now[256];
	snprintf(now, sizeof(now), "%s", st ? rmr_storage_path(st) : "");
	rmr_storage_destroy(st);
	fake_card_teardown();
	ASSERT_EQ(-1, r);
	ASSERT_STR_EQ(p2, now);
	PASS();
}

static int count_in_file(const char *path, const char *needle)
{
	char line[512];
	int n = 0;
	FILE *f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f))
		n += strstr(line, needle) != NULL;
	if (f)
		fclose(f);
	return n;
}

/* (c) a writable fallback root on the small partition: stand by, and say
 * so once per mount, not once per frame */
TEST storage_auto_root_small_fallback_stands_by(void)
{
	fake_card_setup();
	const char *small[] = {"p1"};
	fake_mounts(small, 1);
	char log[128];
	snprintf(log, sizeof(log), "%s/log", fake_root);
	rss_log_init("test", RSS_LOG_WARN, RSS_LOG_TARGET_FILE, log);
	rmr_storage_config_t cfg = {.base_path = "", .segment_minutes = 1, .repick_ms = 10000};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	int avail = 0;
	for (int i = 0; i < 5 && st; i++)
		avail += rmr_storage_available(st);
	int warns = count_in_file(log, "not recording there");
	rmr_storage_destroy(st);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);
	fake_card_teardown();
	ASSERT(st);
	ASSERT_EQ(0, avail);
	ASSERT_EQ(1, warns);
	PASS();
}

/* (e) the small fallback root is checked before auto-create: nothing,
 * not even the raptor directory, is made on the small partition */
TEST storage_auto_root_small_not_created(void)
{
	fake_card_setup();
	const char *small[] = {"p1"};
	fake_mounts_mk(small, 1, false);
	char log[128];
	snprintf(log, sizeof(log), "%s/log", fake_root);
	rss_log_init("test", RSS_LOG_WARN, RSS_LOG_TARGET_FILE, log);
	rmr_storage_config_t cfg = {.base_path = "", .segment_minutes = 1, .repick_ms = 10000};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	int avail = 0;
	for (int i = 0; i < 3 && st; i++)
		avail += rmr_storage_available(st);
	char dir[256];
	snprintf(dir, sizeof(dir), "%s/p1/raptor", fake_root);
	struct stat sb;
	bool created = stat(dir, &sb) == 0;
	int warns = count_in_file(log, "not recording there");
	rmr_storage_destroy(st);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);
	fake_card_teardown();
	ASSERT(st);
	ASSERT_EQ(0, avail);
	ASSERT_FALSEm("raptor directory created on the small partition", created);
	ASSERT_EQ(1, warns);
	PASS();
}

/* (f) no card mounted at all: stand by, but say nothing about a small
 * partition: the root's directories are on the rootfs */
TEST storage_auto_root_no_card_no_small_warning(void)
{
	fake_card_setup();
	fake_mounts_mk(NULL, 0, false);
	char dir[256], log[128];
	snprintf(dir, sizeof(dir), "%s/p1", fake_root);
	mkdir(dir, 0755);
	snprintf(log, sizeof(log), "%s/log", fake_root);
	rss_log_init("test", RSS_LOG_WARN, RSS_LOG_TARGET_FILE, log);
	rmr_storage_config_t cfg = {.base_path = "", .segment_minutes = 1, .repick_ms = 10000};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	for (int i = 0; i < 3 && st; i++)
		rmr_storage_available(st);
	int warns = count_in_file(log, "not recording there");
	rmr_storage_destroy(st);
	rss_log_init("test", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);
	fake_card_teardown();
	ASSERT(st);
	ASSERT_EQ(0, warns);
	PASS();
}

/* Write a segment through the storage manager, as rmr does, size bytes */
static void open_written(rmr_storage_t *st, int64_t rt, const char *suffix, off_t size, char *path,
			 int path_size)
{
	int fd = rmr_storage_open_file(st, rt, suffix, path, path_size);
	if (fd >= 0) {
		if (ftruncate(fd, size) != 0) {
		}
		close(fd);
	}
}

static bool path_exists(const char *p)
{
	struct stat sb;
	return stat(p, &sb) == 0;
}

/* (g) After a timezone change (or a clock stepped back) this run's files
 * are named before files from earlier runs. They are the newest
 * recordings: everything older goes first. */
TEST storage_cleanup_keeps_this_runs_files_after_tz_change(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 3};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	const off_t mb = 1024 * 1024;
	/* an earlier run, UTC names: 2026-11-22 12:40 */
	make_file(dir, "2026-11-22", "12-40-00.mp4", mb);
	make_file(dir, "2026-11-22", "12-40-00_R.mp4", mb);
	/* this run, local names four hours back: 08:46, 08:47 */
	char a[256], ar[256], b[256], br[256];
	open_written(st, local_rt_us(8, 46, 0, 22), NULL, mb / 2, a, sizeof(a));
	open_written(st, local_rt_us(8, 46, 0, 22), "R", mb / 2, ar, sizeof(ar));
	open_written(st, local_rt_us(8, 47, 0, 22), NULL, mb / 2, b, sizeof(b));
	open_written(st, local_rt_us(8, 47, 0, 22), "R", mb / 2, br, sizeof(br));

	int deleted = rmr_storage_enforce_limit(st);
	bool old_gone = !file_exists(dir, "2026-11-22", "12-40-00.mp4") &&
			!file_exists(dir, "2026-11-22", "12-40-00_R.mp4");
	bool new_kept = path_exists(a) && path_exists(ar) && path_exists(b) && path_exists(br);
	unlink(a);
	unlink(ar);
	unlink(b);
	unlink(br);
	rm_day(dir, "2026-11-22");
	rmr_storage_destroy(st);
	rmdir(dir);
	ASSERT_EQ(2, deleted);
	ASSERTm("an earlier run's files go first", old_gone);
	ASSERTm("this run's newer recordings are kept", new_kept);
	PASS();
}

/* (h) Within one run the clock steps back (a GPS fix, NTP): this run's
 * files go in the order they were written, not by name. */
TEST storage_cleanup_this_run_in_write_order(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	const off_t mb = 1024 * 1024;
	char first[256], second[256];
	open_written(st, local_rt_us(12, 0, 0, 22), NULL, mb, first, sizeof(first));
	open_written(st, local_rt_us(11, 0, 0, 22), NULL, mb / 2, second, sizeof(second));

	int deleted = rmr_storage_enforce_limit(st);
	bool first_gone = !path_exists(first), second_kept = path_exists(second);
	unlink(first);
	unlink(second);
	rm_day(dir, "2026-11-22");
	rmr_storage_destroy(st);
	rmdir(dir);
	ASSERT_EQ(1, deleted);
	ASSERTm("the first written goes first, though named later", first_gone);
	ASSERTm("the last written is kept, though named earlier", second_kept);
	PASS();
}

/* (i) Earlier runs left files named in two timezones: the older file
 * (named 12-40, UTC) goes before the newer one (named 04-46, local), by
 * the time each was written, not by name. */
TEST storage_cleanup_earlier_runs_by_age_not_name(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	const off_t mb = 1024 * 1024;
	make_file_aged(dir, "2026-11-22", "12-40-00.mp4", mb, 3600);
	make_file_aged(dir, "2026-11-22", "04-46-00.mp4", mb / 2, 60);

	int deleted = rmr_storage_enforce_limit(st);
	bool older_gone = !file_exists(dir, "2026-11-22", "12-40-00.mp4");
	bool newer_kept = file_exists(dir, "2026-11-22", "04-46-00.mp4");
	rm_day(dir, "2026-11-22");
	rmr_storage_destroy(st);
	rmdir(dir);
	ASSERT_EQ(1, deleted);
	ASSERTm("the older file goes first, though named later", older_gone);
	ASSERTm("the newer file is kept, though named earlier", newer_kept);
	PASS();
}

TEST storage_cleanup_runs_in_background(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-22", "10-00-00.mp4", mb);
	make_file(dir, "2026-11-22", "10-01-00.mp4", mb);

	rmr_storage_request_cleanup(st);
	for (int i = 0; i < 200 && file_exists(dir, "2026-11-22", "10-00-00.mp4"); i++)
		usleep(10000);
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "10-00-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-22", "10-01-00.mp4"));

	rmr_storage_destroy(st); /* joins the thread */
	rm_day(dir, "2026-11-22");
	rmdir(dir);
	PASS();
}

TEST storage_hour_dirs_layout_and_cleanup(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1, .hour_dirs = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	/* a new file lands in YYYY-MM-DD/HH/ */
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char path[512], want[512];
	int fd = rmr_storage_open_file(st, (int64_t)now * 1000000, "R", path, sizeof(path));
	ASSERT(fd >= 0);
	close(fd);
	snprintf(want, sizeof(want), "%s/%04d-%02d-%02d/%02d/%02d-%02d-%02d_R.mp4", dir,
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_hour, tm.tm_min,
		 tm.tm_sec);
	ASSERT_STR_EQ(want, path);
	unlink(path);

	/* an old flat file and two hour dirs: oldest name goes first across
	 * both layouts; an emptied hour dir is removed; the open file stays */
	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-22", "09-59-00.mp4", mb);
	make_file(dir, "2026-11-22/10", "10-00-00.mp4", mb);
	make_file(dir, "2026-11-22/10", "10-00-00_R.mp4", mb);
	make_file(dir, "2026-11-22/11", "11-00-00.mp4", mb);
	snprintf(path, sizeof(path), "%s/2026-11-22/11/11-00-00.mp4", dir);
	int held = open(path, O_RDONLY);
	ASSERT(held >= 0);

	ASSERT_EQ(3, rmr_storage_enforce_limit(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-22", "09-59-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-22/10", "10-00-00_R.mp4"));
	ASSERT(file_exists(dir, "2026-11-22/11", "11-00-00.mp4"));
	snprintf(path, sizeof(path), "%s/2026-11-22/10", dir);
	ASSERT_EQ(-1, access(path, F_OK));

	close(held);
	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0)
		FAIL();
	rmr_storage_destroy(st);
	PASS();
}

/* Over 64 files grow the list, and a flat file among hour dirs is out of
 * order until sorted: cleanup must still go oldest name first */
TEST storage_cleanup_order_many_mixed(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1, .hour_dirs = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	char names[101][16];
	int n = 0;
	for (int m = 0; m < 50; m++)
		for (int s = 0; s < 60; s += 30)
			snprintf(names[n++], sizeof(names[0]), "10-%02d-%02d.mp4", m, s);
	const off_t kb = 1024;
	make_file(dir, "2026-11-22", "10-30-15.mp4", 32 * kb); /* creates the day */
	for (int i = 0; i < n; i++)
		make_file(dir, "2026-11-22/10", names[i], 32 * kb);

	ASSERT(rmr_storage_enforce_limit(st) > 0);
	/* in name order, every deleted file is older than every kept one */
	bool kept_seen = false;
	for (int i = 0; i < n; i++) {
		bool kept = file_exists(dir, "2026-11-22/10", names[i]);
		if (strcmp(names[i], "10-30-30.mp4") == 0) {
			bool flat = file_exists(dir, "2026-11-22", "10-30-15.mp4");
			if (flat)
				kept_seen = true;
			else
				ASSERT_FALSE(kept_seen);
		}
		if (kept)
			kept_seen = true;
		else
			ASSERT_FALSE(kept_seen);
	}
	ASSERT(kept_seen);

	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0)
		FAIL();
	rmr_storage_destroy(st);
	PASS();
}

/* storage_path spelled with a trailing slash still recognises the open
 * file (the kernel's fd path never has the double slash) */
TEST storage_cleanup_keeps_open_with_trailing_slash(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char base[64];
	snprintf(base, sizeof(base), "%s/", dir);
	rmr_storage_config_t cfg = {.base_path = base, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-22", "10-00-00.mp4", 2 * mb);
	char path[512];
	snprintf(path, sizeof(path), "%s/2026-11-22/10-00-00.mp4", dir);
	int held = open(path, O_RDONLY);
	ASSERT(held >= 0);
	ASSERT_EQ(0, rmr_storage_enforce_limit(st));
	ASSERT(file_exists(dir, "2026-11-22", "10-00-00.mp4"));

	close(held);
	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0)
		FAIL();
	rmr_storage_destroy(st);
	PASS();
}

static void rm_tree(const char *dir)
{
	char cmd[300];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	if (system(cmd) != 0) {
	}
}

/* A lock moves the file into the locked tree under the same date/hour path;
 * a second lock is a no-op and a vanished file reports ENOENT. */
TEST storage_lock_file_moves_and_is_idempotent(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .hour_dirs = true};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1, .hour_dirs = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	char path[256], moved[256], want[320];
	int fd = rmr_storage_open_file_at(st, 1796389320LL * 1000000, 0, "R", path, sizeof(path));
	ASSERT(fd >= 0);
	ASSERT_EQ(5, write(fd, "video", 5));

	ASSERT_EQ(0, rmr_storage_lock_file(lk, NULL, path, moved, sizeof(moved)));
	snprintf(want, sizeof(want), "%s/2026-12-04/13/13-02-00_R.mp4", lockdir);
	ASSERT_STR_EQ(want, moved);
	ASSERT_EQ(-1, access(path, F_OK));
	ASSERT_EQ(0, access(moved, F_OK));
	/* the descriptor still writes to the moved file */
	ASSERT_EQ(3, write(fd, "end", 3));
	close(fd);
	struct stat sb;
	ASSERT_EQ(0, stat(moved, &sb));
	ASSERT_EQ(8, (int)sb.st_size);

	char again[256];
	ASSERT_EQ(1, rmr_storage_lock_file(lk, NULL, moved, again, sizeof(again)));
	ASSERT_STR_EQ(moved, again);
	ASSERT_EQ(-1, rmr_storage_lock_file(lk, NULL, path, again, sizeof(again)));
	ASSERT_EQ(ENOENT, errno);

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* A lock on a full card: the locked tree's folder cannot be made until the
 * recordings' limit frees space; then the file moves. With no storage to
 * free from, the lock fails with ENOSPC and the file stays where it was. */
static int lock_on_full_card(bool with_room, char *moved, size_t moved_size, int *err)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	if (!mkdtemp(dir))
		return -2;
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .hour_dirs = true, .max_storage_mb = 1};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1, .hour_dirs = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	char path[256];
	int fd = rmr_storage_open_file_at(st, 1796389320LL * 1000000, 0, "R", path, sizeof(path));
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);
	errno = 0;
	int r = rmr_storage_lock_file(lk, with_room ? st : NULL, path, moved, (int)moved_size);
	*err = errno;
	full_root[0] = '\0';
	if (fd >= 0)
		close(fd);
	/* -3: the file left its place without a lock; 1 when the old one went */
	if (r < 0 && access(path, F_OK) != 0)
		r = -3;
	if (r == 0 && access(full_file, F_OK) != 0)
		r = 1;
	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	return r;
}

TEST storage_lock_on_full_card_frees_by_limit(void)
{
	char moved[256];
	int err;
	ASSERT_EQ(1, lock_on_full_card(true, moved, sizeof(moved), &err));
	ASSERT(strstr(moved, "/locked/2026-12-04/13/13-02-00_R.mp4") != NULL);
	PASS();
}

TEST storage_lock_on_full_card_reports_enospc(void)
{
	char moved[256];
	int err;
	ASSERT_EQ(-1, lock_on_full_card(false, moved, sizeof(moved), &err));
	ASSERT_EQ(ENOSPC, err);
	PASS();
}

/* A lock on a card that min_free_mb keeps short (filled by other files):
 * freeing room deletes every recording it can, and must not take the one
 * being locked, which is closed. */
TEST storage_lock_on_full_card_keeps_the_file(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_set_pick_source(NULL, NULL, full_statvfs, NULL);
	/* 63 MB short: more than every recording here */
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .min_free_mb = 64};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	make_file(dir, "2026-12-04", "13-01-00.mp4", 1024 * 1024);
	char path[300], moved[400], want[400];
	snprintf(path, sizeof(path), "%s/2026-12-04/13-01-00.mp4", dir);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);
	int r = rmr_storage_lock_file(lk, st, path, moved, sizeof(moved));
	full_root[0] = '\0';
	rmr_storage_set_pick_source(NULL, NULL, NULL, NULL);
	ASSERT_EQ(0, r);
	snprintf(want, sizeof(want), "%s/2026-12-04/13-01-00.mp4", lockdir);
	ASSERT_STR_EQ(want, moved);
	ASSERT_EQ(0, access(moved, F_OK));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* A full card the limit keeps: the lock frees nothing and reports the card
 * full, not what the cleanup it ran left in errno (a day folder it cannot
 * read fails its opendir() with EACCES). */
/* A recording gone before its lock (deleted by hand) reports ENOENT, even
 * on a full card: the lock does not wait for room for a file that is not
 * there. */
TEST storage_lock_of_a_gone_file_on_full_card_reports_enoent(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 64};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	char path[300], moved[400];
	snprintf(path, sizeof(path), "%s/2026-12-04/13-01-00.mp4", dir);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);
	errno = 0;
	int r = rmr_storage_lock_file(lk, st, path, moved, sizeof(moved));
	int err = errno;
	full_root[0] = '\0';
	ASSERT_EQ(-1, r);
	ASSERT_EQ(ENOENT, err);

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

TEST storage_lock_on_full_card_under_limit_reports_enospc(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 64};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	make_file(dir, "2026-12-04", "13-01-00.mp4", 1024);
	char path[300], moved[400], shut[320];
	snprintf(shut, sizeof(shut), "%s/2026-11-20", dir);
	ASSERT_EQ(0, mkdir(shut, 0));
	snprintf(path, sizeof(path), "%s/2026-12-04/13-01-00.mp4", dir);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);
	errno = 0;
	int r = rmr_storage_lock_file(lk, st, path, moved, sizeof(moved));
	int err = errno;
	full_root[0] = '\0';
	chmod(shut, 0755);
	ASSERT_EQ(-1, r);
	ASSERT_EQ(ENOSPC, err);
	ASSERT_EQ(0, access(path, F_OK));
	ASSERT(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* A lock on a read-only card frees nothing, even over its limit: only a
 * full card is freed, as for the open. */
TEST storage_lock_on_read_only_card_deletes_nothing(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	make_file(dir, "2026-12-04", "13-01-00.mp4", 1024);
	char path[300], moved[400];
	snprintf(path, sizeof(path), "%s/2026-12-04/13-01-00.mp4", dir);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	snprintf(full_root, sizeof(full_root), "%s/", dir);
	full_errno = EROFS;
	int r = rmr_storage_lock_file(lk, st, path, moved, sizeof(moved));
	int err = errno;
	full_root[0] = '\0';
	full_errno = ENOSPC;
	ASSERT_EQ(-1, r);
	ASSERT_EQ(EROFS, err);
	ASSERT(file_exists(dir, "2026-11-21", "23-59-00.mp4"));
	ASSERT_EQ(0, access(path, F_OK));

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* The folder exists but the rename has no room: freed by the limit, it moves */
TEST storage_lock_rename_on_full_card_frees_by_limit(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300], lockday[320];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_config_t lcfg = {.base_path = lockdir, .segment_minutes = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	make_file(dir, "2026-11-21", "23-59-00.mp4", 2 * 1024 * 1024);
	make_file(dir, "2026-12-04", "13-01-00.mp4", 1024);
	snprintf(lockday, sizeof(lockday), "%s/2026-12-04", lockdir);
	ASSERT_EQ(0, rss_mkdir_p(lockday));
	char path[300], moved[300];
	snprintf(path, sizeof(path), "%s/2026-12-04/13-01-00.mp4", dir);
	snprintf(full_file, sizeof(full_file), "%s/2026-11-21/23-59-00.mp4", dir);
	full_rename = true;
	int r = rmr_storage_lock_file(lk, st, path, moved, sizeof(moved));
	full_rename = false;
	ASSERT_EQ(0, r);
	ASSERT_EQ(0, access(moved, F_OK));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* A card found full while the background cleanup is in a paced pass (it
 * holds the cleanup lock, deleting a file each 500 ms): the open does not
 * wait for that pass, which is already making room. */
TEST storage_full_card_does_not_wait_on_paced_cleanup(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1, .cleanup_delay_ms = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	for (int i = 0; i < 8; i++) {
		char name[32];
		snprintf(name, sizeof(name), "23-5%d-00.mp4", i);
		make_file_aged(dir, "2026-11-21", name, 1024 * 1024, 3600 - i);
	}
	/* full while a file that is no recording exists: the pass never ends it */
	snprintf(full_file, sizeof(full_file), "%s/other.bin", dir);
	FILE *f = fopen(full_file, "w");
	ASSERT(f);
	fclose(f);
	rmr_storage_request_cleanup(st);
	usleep(200000); /* the pass has started and holds the lock */
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-50-00.mp4"));

	snprintf(full_root, sizeof(full_root), "%s/", dir);
	char path[512];
	int64_t t0 = rss_timestamp_us();
	int fd = rmr_storage_open_file(st, (int64_t)1797600000 * 1000000LL, NULL, path,
				       sizeof(path));
	int64_t took = rss_timestamp_us() - t0;
	full_root[0] = '\0';
	if (fd >= 0)
		close(fd);
	rmr_storage_destroy(st);
	rm_tree(dir);
	ASSERT(took < 300000);
	PASS();
}

/* A floor raised on a full card: the record loop frees RMR_SYNC_FREE_MB,
 * whole files, and the clean thread takes the rest */
TEST storage_make_room_is_bounded(void)
{
	fake_card_setup();
	const char *parts[] = {"p3"};
	fake_mounts(parts, 1);
	char dir[160];
	snprintf(dir, sizeof(dir), "%s/p3/raptor", fake_root);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .min_free_mb = 410};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	const off_t mb = 1024 * 1024;
	make_file(dir, "2026-11-21", "23-56-00.mp4", 40 * mb);
	make_file(dir, "2026-11-21", "23-57-00.mp4", 40 * mb);
	make_file(dir, "2026-11-21", "23-58-00.mp4", 40 * mb);
	make_file(dir, "2026-11-21", "23-59-00.mp4", 40 * mb);

	/* a full card 410 MB short of its floor: the record loop frees
	 * RMR_SYNC_FREE_MB (two 40 MB files), not all four */
	fake_avail_mb = 0;
	ASSERT_EQ(2, rmr_storage_make_room(st));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-56-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-57-00.mp4"));
	/* the cap cut it short: the clean thread takes the rest */
	for (int i = 0; i < 100 && file_exists(dir, "2026-11-21", "23-59-00.mp4"); i++)
		usleep(20000);
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-58-00.mp4"));
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-59-00.mp4"));

	rmr_storage_destroy(st);
	fake_card_teardown();
	PASS();
}

/* A cleanup under way: make_room neither waits for it nor reads as
 * "nothing to free" (-1, not 0) */
TEST storage_make_room_while_a_pass_runs(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1, .cleanup_delay_ms = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	for (int i = 0; i < 6; i++) {
		char name[32];
		snprintf(name, sizeof(name), "23-5%d-00.mp4", i);
		make_file_aged(dir, "2026-11-21", name, 1024 * 1024, 3600 - i);
	}
	rmr_storage_request_cleanup(st);
	/* the pass has started and is pacing: the first file is gone */
	for (int i = 0; i < 100 && file_exists(dir, "2026-11-21", "23-50-00.mp4"); i++)
		usleep(20000);
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-50-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-21", "23-54-00.mp4")); /* still pacing */
	ASSERT_EQ(-1, rmr_storage_make_room(st));
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* Right after a free, an enforce that finds nothing over budget (another
 * track's failed write) holds the next one back 1 s, not 30 s. */
TEST storage_make_room_after_a_free_is_not_held_back(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 2};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	make_file_aged(dir, "2026-11-21", "23-50-00.mp4", 2 * 1024 * 1024, 3600);
	make_file_aged(dir, "2026-11-21", "23-51-00.mp4", 1024 * 1024, 3500);
	int first = rmr_storage_make_room(st);	/* 3 MB over a 2 MB cap */
	int second = rmr_storage_make_room(st); /* nothing over now */
	make_file_aged(dir, "2026-11-21", "23-52-00.mp4", 2 * 1024 * 1024, 3400);
	int held = rmr_storage_make_room(st); /* over again, within the floor */
	usleep(1100000);
	int third = rmr_storage_make_room(st); /* after the floor */
	rmr_storage_destroy(st);
	rm_tree(dir);
	ASSERT(first > 0);
	ASSERT_EQ(0, second);
	ASSERT_EQ(0, held);
	ASSERT(third > 0);
	PASS();
}

/* A paced pass reads the open files once, then deletes over seconds: a
 * file opened after that (a lock holds the one it moves) is kept. */
TEST storage_paced_cleanup_keeps_a_file_opened_since(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {
		.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1, .cleanup_delay_ms = 1};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);
	for (int i = 0; i < 6; i++) {
		char name[32];
		snprintf(name, sizeof(name), "23-5%d-00.mp4", i);
		make_file_aged(dir, "2026-11-21", name, 1024 * 1024, 3600 - i);
	}
	char third[512];
	snprintf(third, sizeof(third), "%s/2026-11-21/23-52-00.mp4", dir);
	rmr_storage_request_cleanup(st);
	usleep(200000); /* the first file is gone, the pass is pacing */
	ASSERT_FALSE(file_exists(dir, "2026-11-21", "23-50-00.mp4"));
	ASSERT(file_exists(dir, "2026-11-21", "23-52-00.mp4"));
	int hold = open(third, O_RDONLY);
	ASSERT(hold >= 0);
	/* the pass frees 5 of the 6: wait until one is left */
	int left = 6;
	for (int i = 0; i < 100 && left > 1; i++) {
		usleep(100000);
		left = 0;
		for (int k = 0; k < 6; k++) {
			char name[32];
			snprintf(name, sizeof(name), "23-5%d-00.mp4", k);
			left += file_exists(dir, "2026-11-21", name);
		}
	}
	bool kept = access(third, F_OK) == 0;
	close(hold);
	rmr_storage_destroy(st);
	rm_tree(dir);
	ASSERT_EQ(1, left);
	ASSERT(kept);
	PASS();
}

/* The main tree's loop deletion never reaches the locked tree under it */
TEST storage_enforce_leaves_locked_tree(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	char lockdir[300];
	snprintf(lockdir, sizeof(lockdir), "%s/locked", dir);
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .max_storage_mb = 1};
	rmr_storage_config_t lcfg = {
		.base_path = lockdir, .segment_minutes = 1, .max_storage_mb = 50};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	rmr_storage_t *lk = rmr_storage_create(&lcfg);
	ASSERT(st && lk);

	char locked[256], moved[256], a[256], b[256];
	open_written(st, local_rt_us(10, 0, 0, 22), NULL, 2 << 20, locked, sizeof(locked));
	ASSERT_EQ(0, rmr_storage_lock_file(lk, NULL, locked, moved, sizeof(moved)));
	open_written(st, local_rt_us(10, 1, 0, 22), NULL, 2 << 20, a, sizeof(a));
	open_written(st, local_rt_us(10, 2, 0, 22), NULL, 2 << 20, b, sizeof(b));

	rmr_storage_enforce_limit(st);
	ASSERT(path_exists(moved));
	ASSERT(!path_exists(a));

	rmr_storage_destroy(lk);
	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* File names are the local time at the offset given, date and hour dirs too */
TEST storage_open_file_at_names_local_time(void)
{
	char dir[] = "/tmp/rmr_storage_test_XXXXXX";
	ASSERT(mkdtemp(dir));
	rmr_storage_config_t cfg = {.base_path = dir, .segment_minutes = 1, .hour_dirs = true};
	rmr_storage_t *st = rmr_storage_create(&cfg);
	ASSERT(st);

	/* 2026-12-04 13:02:00 UTC, UTC-8: the drive's flip from 13/13-02-00 */
	char path[256], want[320];
	int fd = rmr_storage_open_file_at(st, 1796389320LL * 1000000, -8 * 3600, NULL, path,
					  sizeof(path));
	ASSERT(fd >= 0);
	close(fd);
	snprintf(want, sizeof(want), "%s/2026-12-04/05/05-02-00.mp4", dir);
	ASSERT_STR_EQ(want, path);
	/* across local midnight: UTC 02:00 on the 5th is the 4th at 18:00 */
	fd = rmr_storage_open_file_at(st, 1796436000LL * 1000000, -8 * 3600, "R", path,
				      sizeof(path));
	ASSERT(fd >= 0);
	close(fd);
	snprintf(want, sizeof(want), "%s/2026-12-04/18/18-00-00_R.mp4", dir);
	ASSERT_STR_EQ(want, path);

	rmr_storage_destroy(st);
	rm_tree(dir);
	PASS();
}

/* One stamp keeps its zone offset: front and rear of a period are named
 * alike even when the zone changes between their opens */
TEST storage_name_stamp_holds_zone(void)
{
	char *old = getenv("TZ");
	char saved[64] = "";
	if (old)
		snprintf(saved, sizeof(saved), "%s", old);

	rmr_name_stamp_t s = {0};
	uint32_t front = 0, rear = 0;
	setenv("TZ", "UTC0", 1);
	ASSERT_EQ(0, rmr_tz_offset(1796389320LL * 1000000));
	rmr_name_stamp_take(&s, &front, 1000, 1796389320LL * 1000000, 5000);
	ASSERT_EQ(0, s.utc_off_s);
	setenv("TZ", "PST8", 1);
	ASSERT_EQ(-8 * 3600, rmr_tz_offset(1796389320LL * 1000000));
	rmr_name_stamp_take(&s, &rear, 1040, 1796389320LL * 1000000 + 40, 5000);
	ASSERT_EQ(0, s.utc_off_s);
	/* the next period takes the zone now in force */
	rmr_name_stamp_take(&s, &front, 6000, 1796389380LL * 1000000, 9000);
	ASSERT_EQ(-8 * 3600, s.utc_off_s);

	if (old)
		setenv("TZ", saved, 1);
	else
		unsetenv("TZ");
	tzset();
	PASS();
}

SUITE(storage_suite)
{
	RUN_TEST(storage_boundary_from_mid_period);
	RUN_TEST(storage_boundary_on_the_boundary);
	RUN_TEST(storage_rotate_at_wall_boundary);
	RUN_TEST(storage_rotate_minimum_floor);
	RUN_TEST(storage_rotate_ntp_forward_step);
	RUN_TEST(storage_segment_seconds_override);
	RUN_TEST(storage_available_existing_dir);
	RUN_TEST(storage_autocreate_on_mounted_fs);
	RUN_TEST(storage_refuses_rootfs_autocreate);
	RUN_TEST(storage_open_file_suffix);
	RUN_TEST(storage_open_file_never_truncates);
	RUN_TEST(storage_name_stamp_pairs_tracks);
	RUN_TEST(storage_name_stamp_never_reuses_own);
	RUN_TEST(storage_name_stamp_holds_zone);
	RUN_TEST(storage_open_file_at_names_local_time);
	RUN_TEST(storage_lock_file_moves_and_is_idempotent);
	RUN_TEST(storage_lock_on_full_card_frees_by_limit);
	RUN_TEST(storage_lock_on_full_card_reports_enospc);
	RUN_TEST(storage_lock_on_full_card_keeps_the_file);
	RUN_TEST(storage_lock_on_full_card_under_limit_reports_enospc);
	RUN_TEST(storage_lock_of_a_gone_file_on_full_card_reports_enoent);
	RUN_TEST(storage_lock_on_read_only_card_deletes_nothing);
	RUN_TEST(storage_full_card_does_not_wait_on_paced_cleanup);
	RUN_TEST(storage_paced_cleanup_keeps_a_file_opened_since);
	RUN_TEST(storage_make_room_after_a_free_is_not_held_back);
	RUN_TEST(storage_make_room_is_bounded);
	RUN_TEST(storage_make_room_while_a_pass_runs);
	RUN_TEST(storage_lock_rename_on_full_card_frees_by_limit);
	RUN_TEST(storage_enforce_leaves_locked_tree);
	RUN_TEST(storage_enforce_deletes_pairs_together);
	RUN_TEST(storage_enforce_keeps_open_segments);
	RUN_TEST(storage_cleanup_runs_in_background);
	RUN_TEST(storage_hour_dirs_layout_and_cleanup);
	RUN_TEST(storage_cleanup_order_many_mixed);
	RUN_TEST(storage_cleanup_keeps_open_with_trailing_slash);
	RUN_TEST(storage_cleanup_keeps_this_runs_files_after_tz_change);
	RUN_TEST(storage_cleanup_this_run_in_write_order);
	RUN_TEST(storage_cleanup_earlier_runs_by_age_not_name);
	RUN_TEST(storage_enforce_min_free_oldest_first);
	RUN_TEST(storage_enforce_min_free_pct);
	RUN_TEST(storage_enforce_larger_floor_holds);
	RUN_TEST(storage_no_floor_does_not_loop);
	RUN_TEST(storage_floor_pct_default);
	RUN_TEST(storage_full_stops);
	RUN_TEST(storage_full_stops_not_while_a_pass_runs);
	RUN_TEST(storage_floor_unmet_is_reported);
	RUN_TEST(storage_default_stop_keeps_the_newest);
	RUN_TEST(storage_enforce_pct_of_medium);
	RUN_TEST(storage_enforce_smaller_cap_holds);
	RUN_TEST(storage_cleanup_paced_deletes_large_file);
	RUN_TEST(storage_auto_root_without_card);
	RUN_TEST(storage_pick_root_prefers_largest);
	RUN_TEST(storage_auto_root_follows_larger_partition);
	RUN_TEST(storage_auto_root_keeps_root_without_large_card);
	RUN_TEST(storage_auto_root_small_fallback_stands_by);
	RUN_TEST(storage_auto_root_small_not_created);
	RUN_TEST(storage_auto_root_no_card_no_small_warning);
	RUN_TEST(storage_enforce_touches_only_our_names);
	RUN_TEST(storage_full_card_frees_for_a_new_folder);
	RUN_TEST(storage_read_only_card_deletes_nothing);
	RUN_TEST(storage_full_card_under_limit_is_not_walked_each_try);
	RUN_TEST(storage_full_card_frees_by_min_free);
}
