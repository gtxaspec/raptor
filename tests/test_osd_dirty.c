/*
 * rod publishes the last picture of the detection overlay, the blank one, once.
 * rvd has to show it also when it comes while the one before is being handed
 * over. And it has to show one that rod gave the memory of back, without taking
 * it again. The real rvd_osd.c on a HAL that publishes during the first push.
 */
#define rvd_osd_find_region   dirty_osd_find_region
#define rvd_osd_init_stream   dirty_osd_init_stream
#define rvd_osd_check	      dirty_osd_check
#define rvd_osd_set_privacy   dirty_osd_set_privacy
#define rvd_osd_thread	      dirty_osd_thread
#define rvd_osd_deinit_stream dirty_osd_deinit_stream
/* not there yet: raptor#177 and #205 add them */
#define rvd_osd_privacy	   dirty_osd_privacy
#define rvd_osd_fs_enabled dirty_osd_fs_enabled
#define rvd_osd_masked	   dirty_osd_masked
#include <fcntl.h>
#include "greatest.h"
#include "../rvd/rvd_osd.c"

#define W 64
#define H 32 /* each picture is whole pages */

static rss_osd_shm_t *shm;
static bool publish_during_push;
static uint32_t on_screen;

static void publish(uint32_t pixel)
{
	uint32_t *px = (uint32_t *)rss_osd_get_draw_buffer(shm);

	for (int i = 0; i < W * H; i++)
		px[i] = pixel;
	rss_osd_publish(shm);
}

static int push(void *ctx, int handle, const uint8_t *data)
{
	(void)ctx;
	(void)handle;
	on_screen = *(const uint32_t *)data;
	if (publish_during_push) {
		publish_during_push = false;
		publish(0);
	}
	return RSS_OK;
}

static const rss_hal_ops_t ops = {.osd_update_region_data = push};

static void set_up(rvd_state_t *st, rvd_osd_region_t *reg)
{
	char file[64];

	memset(st, 0, sizeof(*st));
	pthread_mutex_init(&st->osd_lock, NULL);
	st->ops = &ops;
	st->cfg = rss_config_load("/dev/null");
	st->osd_enabled = true;
	st->stream_count = 1;
	st->streams[0].enc_cfg.width = 2 * W;
	st->streams[0].enc_cfg.height = 2 * H;
	st->osd_region_count[0] = 1;
	snprintf(reg->name, sizeof(reg->name), "dirty%d", (int)getpid());
	snprintf(file, sizeof(file), "osd_0_%s", reg->name);
	reg->width = W;
	reg->height = H;
	reg->local_buf = calloc(W * H, 4);
	reg->active = true;
	shm = rss_osd_create(file, W, H);
	on_screen = 0;
}

static void tear_down(rvd_state_t *st, rvd_osd_region_t *reg)
{
	rss_osd_close(reg->shm);
	free(reg->local_buf);
	rss_osd_destroy(shm);
	rss_config_free(st->cfg);
	pthread_mutex_destroy(&st->osd_lock);
}

TEST a_picture_published_during_a_push_is_shown_next(bool on_open)
{
	static rvd_state_t st;
	rvd_osd_region_t *reg = &st.osd_regions[0][0];

	set_up(&st, reg);
	publish(0xFF00FF00);
	publish_during_push = on_open;
	try_open_shm(&st, 0, reg);
	uint32_t opened = on_screen;
	if (!on_open) {
		publish(0xFF00FF00);
		publish_during_push = true;
		st.osd_retry_counter = 1; /* neither a rescan nor the staleness check */
		rvd_osd_check(&st);
	}
	uint32_t box = on_screen;
	st.osd_retry_counter = 1;
	rvd_osd_check(&st);

	tear_down(&st, reg);
	ASSERT_EQ(0xFF00FF00u, opened);
	ASSERT_EQ(0xFF00FF00u, box);
	ASSERT_EQ(0u, on_screen);
	PASS();
}

static long held(void)
{
	struct stat sb;

	return fstat(rss_osd_get_fd(shm), &sb) == 0 ? (long)sb.st_blocks : -1;
}

/* In /dev/shm a read would take the memory, or be a SIGBUS when it is full */
TEST a_picture_without_memory_is_blank_and_stays_without(void)
{
	static rvd_state_t st;
	rvd_osd_region_t *reg = &st.osd_regions[0][0];
	size_t size = W * H * 4 * 2;

	set_up(&st, reg);
	publish(0xFF00FF00);
	try_open_shm(&st, 0, reg);
	uint32_t box = on_screen;
	int fd = rss_osd_get_fd(shm);
	bool punched = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				 lseek(fd, 0, SEEK_END) - size, size) == 0;
	long before = held();
	rss_osd_publish(shm);
	st.osd_retry_counter = 1;
	rvd_osd_check(&st);
	long after = held();
	uint32_t released = on_screen;
	publish(0xFF0000FF);
	st.osd_retry_counter = 1;
	rvd_osd_check(&st);

	tear_down(&st, reg);
	if (!punched)
		SKIPm("/dev/shm cannot give memory back");
	ASSERT_EQ(0xFF00FF00u, box);
	ASSERT_EQ(0u, released);
	ASSERT_EQ_FMT(before, after, "%ld");
	ASSERT_EQ(0xFF0000FFu, on_screen);
	PASS();
}

/* Either of the two: one that has its memory is shown, whatever the other has */
TEST a_picture_is_shown_when_only_the_other_has_no_memory(void)
{
	static rvd_state_t st;
	rvd_osd_region_t *reg = &st.osd_regions[0][0];
	off_t size = W * H * 4;
	uint32_t seen[2] = {0, 0};
	bool punched = true;

	set_up(&st, reg);
	try_open_shm(&st, 0, reg);
	for (int i = 0; i < 2; i++) {
		publish(0xFF00FF00);
		const uint8_t *other = rss_osd_get_draw_buffer(shm);
		const uint8_t *active = rss_osd_get_active_buffer(shm, NULL, NULL);
		int fd = rss_osd_get_fd(shm);
		off_t at = lseek(fd, 0, SEEK_END) - (other > active ? size : 2 * size);
		punched &= fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, at, size) == 0;
		on_screen = 0;
		st.osd_retry_counter = 1;
		rvd_osd_check(&st);
		seen[i] = on_screen;
	}
	tear_down(&st, reg);
	if (!punched)
		SKIPm("/dev/shm cannot give memory back");
	ASSERT_EQ(0xFF00FF00u, seen[0]);
	ASSERT_EQ(0xFF00FF00u, seen[1]);
	PASS();
}

/* Whichever of the two checks is the first to notice */
TEST the_picture_goes_with_its_producer(void)
{
	static rvd_state_t st;
	rvd_osd_region_t *reg = &st.osd_regions[0][0];
	int left = 0;

	for (int tick = 0; tick < RVD_OSD_RETRY_INTERVAL; tick++) {
		set_up(&st, reg);
		publish(0xFF00FF00);
		try_open_shm(&st, 0, reg);
		rss_osd_destroy(shm);
		shm = NULL;
		st.osd_retry_counter = tick;
		for (int i = 0; i < 10; i++)
			rvd_osd_check(&st);
		left += on_screen != 0;
		tear_down(&st, reg);
	}
	ASSERT_EQ(0, left);
	PASS();
}

/* The old file goes: its memory is freed only when nobody has it open */
TEST a_new_file_takes_the_place_of_the_old(void)
{
	static rvd_state_t st;
	rvd_osd_region_t *reg = &st.osd_regions[0][0];
	char file[64];

	set_up(&st, reg);
	snprintf(file, sizeof(file), "osd_0_%s", reg->name);
	publish(0xFF00FF00);
	try_open_shm(&st, 0, reg);
	int old = rss_osd_get_fd(reg->shm);
	struct stat was, now;
	fstat(old, &was);
	rss_osd_destroy(shm);
	shm = rss_osd_create(file, W, H);
	publish(0xFF0000FF);
	try_open_shm(&st, 0, reg);
	bool open = fstat(old, &now) == 0 && now.st_ino == was.st_ino;

	tear_down(&st, reg);
	ASSERT_EQ(0xFF0000FFu, on_screen);
	ASSERT_FALSE(open);
	PASS();
}

TEST zeros_are_as_many_as_asked_for(void)
{
	static const size_t sizes[] = {4096, 64 << 20, 4096, 65 << 20};

	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		const uint8_t *p = zeros(sizes[i]);
		ASSERT(p);
		ASSERT_EQ(0, p[0]);
		ASSERT_EQ(0, p[sizes[i] - 1]);
	}
	PASS();
}

SUITE(osd_dirty_suite)
{
	RUN_TESTp(a_picture_published_during_a_push_is_shown_next, true);
	RUN_TESTp(a_picture_published_during_a_push_is_shown_next, false);
	RUN_TEST(a_picture_without_memory_is_blank_and_stays_without);
	RUN_TEST(a_picture_is_shown_when_only_the_other_has_no_memory);
	RUN_TEST(the_picture_goes_with_its_producer);
	RUN_TEST(a_new_file_takes_the_place_of_the_old);
	RUN_TEST(zeros_are_as_many_as_asked_for);
}
