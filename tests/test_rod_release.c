/*
 * The detection overlay's pictures take memory only while they hold boxes.
 * The reader keeps its mapping and has to see a blank picture, not a stale or
 * a broken one.
 */
#include "greatest.h"

#include <rss_ipc.h>

#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "../rod/rod_release.h"

static long held_kb(rss_osd_shm_t *shm)
{
	struct stat sb;
	return fstat(rss_osd_get_fd(shm), &sb) == 0 ? (long)(sb.st_blocks / 2) : -1;
}

static bool all_bytes(const uint8_t *p, size_t n, uint8_t v)
{
	for (size_t i = 0; i < n; i++)
		if (p[i] != v)
			return false;
	return true;
}

static void draw(rss_osd_shm_t *shm, size_t n, uint8_t v)
{
	memset(rss_osd_get_draw_buffer(shm), v, n);
	rss_osd_publish(shm);
}

TEST released_pictures_read_blank_and_can_be_drawn_again(uint32_t w, uint32_t h)
{
	size_t n = (size_t)w * h * 4;
	uint32_t rw = 0, rh = 0;
	rss_osd_shm_t *shm = rss_osd_create("test_release", w, h);
	ASSERT(shm);
	rss_osd_shm_t *reader = rss_osd_open("test_release");
	ASSERT(reader);

	draw(shm, n, 0xff);
	draw(shm, n, 0xff);
	ASSERT(held_kb(shm) >= (long)(2 * n / 1024));

	rod_release_pictures(shm, w, h);
	/* only the header's page is left: rvd asks the file if there is a picture */
	ASSERT(held_kb(shm) <= 4);
	ASSERT(all_bytes(rss_osd_get_active_buffer(reader, &rw, &rh), n, 0));
	ASSERT_EQ(w, rw);
	ASSERT_EQ(h, rh);

	/* an rvd that starts now finds the overlay, and blank */
	rss_osd_shm_t *late = rss_osd_open("test_release");
	ASSERT(late);
	ASSERT(all_bytes(rss_osd_get_active_buffer(late, &rw, &rh), n, 0));
	ASSERT_EQ(w, rw);
	ASSERT_EQ(h, rh);
	rss_osd_close(late);

	/* reading took memory; it is given back each time */
	rod_release_pictures(shm, w, h);
	ASSERT(held_kb(shm) <= 4);

	ASSERT(rod_take_pictures(shm, w, h));
	ASSERT(held_kb(shm) >= (long)(2 * n / 1024));
	ASSERT(all_bytes(rss_osd_get_active_buffer(reader, &rw, &rh), n, 0));
	draw(shm, n, 0x5a);
	ASSERT(rss_osd_check_dirty(reader));
	ASSERT(all_bytes(rss_osd_get_active_buffer(reader, &rw, &rh), n, 0x5a));

	rss_osd_close(reader);
	rss_osd_destroy(shm);
	PASS();
}

TEST an_overlay_is_created_where_there_is_room(void)
{
	const char *path = "/dev/shm/rss_osd_test_release";
	struct statvfs fs;
	struct stat sb, again;

	if (statvfs("/dev/shm", &fs) < 0 || fs.f_blocks == 0)
		SKIPm("/dev/shm has no size");
	rss_osd_shm_t *shm = rss_osd_create("test_release", 64, 64);
	ASSERT(shm);
	ASSERT_EQ(0, stat(path, &sb));

	/* looking changes nothing, for its own size or another */
	ASSERT(rod_overlay_has_room("test_release", 64, 64));
	ASSERT(rod_overlay_has_room("test_release", 32, 32));
	ASSERT_EQ(0, stat(path, &again));
	ASSERT_EQ(sb.st_ino, again.st_ino);
	ASSERT_EQ(sb.st_blocks, again.st_blocks);

	/* more than any /dev/shm here has: no file is left */
	ASSERT_FALSE(rod_overlay_has_room("test_release", 1u << 30, 1u << 10));
	ASSERT_EQ(-1, access(path, F_OK));
	rss_osd_destroy(shm);
	PASS();
}

TEST a_file_smaller_than_the_pictures_is_left_alone(void)
{
	size_t n = (size_t)64 * 64 * 4;
	uint32_t rw, rh;
	rss_osd_shm_t *shm = rss_osd_create("test_release", 64, 64);
	ASSERT(shm);
	draw(shm, n, 0xff);
	rod_release_pictures(shm, 1920, 1080);
	ASSERT(all_bytes(rss_osd_get_active_buffer(shm, &rw, &rh), n, 0xff));
	rss_osd_destroy(shm);
	PASS();
}

SUITE(rod_release_suite)
{
	RUN_TESTp(released_pictures_read_blank_and_can_be_drawn_again, 640, 360);
	RUN_TESTp(released_pictures_read_blank_and_can_be_drawn_again, 800, 448);
	RUN_TESTp(released_pictures_read_blank_and_can_be_drawn_again, 642, 362);
	RUN_TEST(an_overlay_is_created_where_there_is_room);
	RUN_TEST(a_file_smaller_than_the_pictures_is_left_alone);
}
