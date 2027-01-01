/*
 * rod publishes the last picture of the detection overlay, the blank one, once.
 * rvd has to show it also when it comes while the one before is being handed
 * over. The real rvd_osd.c on a HAL that publishes during the first push.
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
#include "greatest.h"
#include "../rvd/rvd_osd.c"

#define W 64
#define H 36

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

TEST a_picture_published_during_a_push_is_shown_next(bool on_open)
{
	static rvd_state_t st;
	rvd_osd_region_t *reg = &st.osd_regions[0][0];
	char file[64];

	memset(&st, 0, sizeof(st));
	pthread_mutex_init(&st.osd_lock, NULL);
	st.ops = &ops;
	st.cfg = rss_config_load("/dev/null");
	st.osd_enabled = true;
	st.stream_count = 1;
	st.streams[0].enc_cfg.width = W;
	st.streams[0].enc_cfg.height = H;
	st.osd_region_count[0] = 1;
	snprintf(reg->name, sizeof(reg->name), "dirty%d", (int)getpid());
	snprintf(file, sizeof(file), "osd_0_%s", reg->name);
	reg->width = W;
	reg->height = H;
	reg->local_buf = calloc(W * H, 4);
	reg->active = true;
	shm = rss_osd_create(file, W, H);
	on_screen = 0;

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

	rss_osd_close(reg->shm);
	free(reg->local_buf);
	rss_osd_destroy(shm);
	rss_config_free(st.cfg);
	pthread_mutex_destroy(&st.osd_lock);
	ASSERT_EQ(0xFF00FF00u, opened);
	ASSERT_EQ(0xFF00FF00u, box);
	ASSERT_EQ(0u, on_screen);
	PASS();
}

SUITE(osd_dirty_suite)
{
	RUN_TESTp(a_picture_published_during_a_push_is_shown_next, true);
	RUN_TESTp(a_picture_published_during_a_push_is_shown_next, false);
}
