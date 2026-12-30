/*
 * ROD's detection boxes and the privacy cover. Every overlay is drawn over the cover,
 * so rvd hides the boxes while it is on. The real rvd_osd.c, included under other
 * names because test_ctrl.c stands in for some of its functions.
 */
#include "greatest.h"

#define rvd_osd_find_region   det_find_region
#define rvd_osd_init_stream   det_init_stream
#define rvd_osd_deinit_stream det_deinit_stream
#define rvd_osd_set_privacy   det_set_privacy
#define rvd_osd_privacy	      det_privacy
#define rvd_osd_check	      det_check
#define rvd_osd_thread	      det_thread
#include "../rvd/rvd_osd.c"

#define N_RGN 16
#define ISP   N_RGN /* the ISP's regions have handles of their own, from here on */

/* The driver's side: what each region shows, and the first pixel it was last given. */
static struct {
	int next;
	bool shown[2 * N_RGN];
	uint32_t pixel[2 * N_RGN];
	uint32_t pixel_at_show[2 * N_RGN];
	int updates[2 * N_RGN];
	int group[2 * N_RGN], layer[2 * N_RGN]; /* of the last show; the ISP's: the sensor */
	int wrong_side;				/* calls for a region of the other kind */
} drv;

static bool side(int handle, bool isp)
{
	if ((handle >= ISP) == isp)
		return true;
	drv.wrong_side++;
	return false;
}

static int t_create(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)attr;
	*handle = drv.next++ % N_RGN;
	drv.shown[*handle] = false;
	return RSS_OK;
}

static int t_ok(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)handle;
	(void)grp;
	return RSS_OK;
}

static int t_destroy(void *ctx, int handle)
{
	(void)ctx;
	drv.shown[handle] = false;
	return RSS_OK;
}

static int t_attr(void *ctx, int handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)handle;
	(void)attr;
	return RSS_OK;
}

static int update(int handle, const uint8_t *data)
{
	memcpy(&drv.pixel[handle], data, 4);
	drv.updates[handle]++;
	return RSS_OK;
}

static int t_update(void *ctx, int handle, const uint8_t *data)
{
	(void)ctx;
	return side(handle, false) ? update(handle, data) : -1;
}

static int show_it(int handle, int grp, int show, int layer)
{
	drv.shown[handle] = show;
	drv.pixel_at_show[handle] = drv.pixel[handle];
	drv.group[handle] = grp;
	drv.layer[handle] = layer;
	return RSS_OK;
}

static int t_show(void *ctx, int handle, int grp, int show, int layer)
{
	(void)ctx;
	return side(handle, false) ? show_it(handle, grp, show, layer) : -1;
}

static int t_isp_create(void *ctx, int sensornum, int *handle)
{
	(void)sensornum;
	int ret = t_create(ctx, handle, NULL);
	*handle += ISP;
	return ret;
}

static int t_isp_attr(void *ctx, int sensornum, int handle, int chx, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)sensornum;
	(void)chx;
	return side(handle, true) ? update(handle, attr->bitmap_data) : -1;
}

static int t_isp_show(void *ctx, int sensornum, int handle, int show)
{
	(void)ctx;
	return side(handle, true) ? show_it(handle, sensornum, show, 0) : -1;
}

static int t_isp_destroy(void *ctx, int sensornum, int handle)
{
	(void)sensornum;
	return t_destroy(ctx, handle);
}

static rss_hal_ops_t t_ops = {
	.osd_create_region = t_create,
	.osd_destroy_region = t_destroy,
	.osd_register_region = t_ok,
	.osd_unregister_region = t_ok,
	.osd_set_region_attr = t_attr,
	.osd_update_region_data = t_update,
	.osd_show_region = t_show,
	.isp_osd_create_region = t_isp_create,
	.isp_osd_destroy_region = t_isp_destroy,
	.isp_osd_set_region_attr = t_isp_attr,
	.isp_osd_show_region = t_isp_show,
};

/* The stream under test, one no ROD in the run renders for, and another that is
 * not under privacy when the test asks for one stream only. */
#define S     3
#define OTHER 4

static rvd_state_t st;
static rss_osd_shm_t *boxes, *note, *text;

static void draw(rss_osd_shm_t *shm, uint32_t pixel)
{
	memcpy(rss_osd_get_draw_buffer(shm), &pixel, 4);
	rss_osd_publish(shm);
}

/* What the OSD thread does in two rescans, about 10 seconds */
static void ticks(void)
{
	for (int i = 0; i < 2 * RVD_OSD_RETRY_INTERVAL; i++)
		det_check(&st);
}

static rvd_osd_region_t *region(int s, const char *name)
{
	return det_find_region(&st, s, name);
}

static bool shown(int s, const char *name)
{
	rvd_osd_region_t *r = region(s, name);
	return r && drv.shown[r->hal_handle];
}

static uint32_t pixel(void)
{
	return drv.pixel[region(S, "detect")->hal_handle];
}

static void up(bool isp)
{
	memset(&st, 0, sizeof(st));
	memset(&drv, 0, sizeof(drv));
	st.ops = &t_ops;
	st.cfg = rss_config_load("/dev/null");
	st.osd_enabled = true;
	st.use_isp_osd = isp;
	st.stream_count = OTHER + 1;
	for (int s = 0; s <= OTHER; s++) {
		st.streams[s].is_jpeg = s < S;
		st.streams[s].chn = s;
		st.streams[s].fs_chn = s == S ? RVD_FS_PER_SENSOR : RVD_FS_PER_SENSOR + 1;
		st.streams[s].sensor_idx = s < S ? 0 : 1;
		st.streams[s].enc_cfg.width = 640;
		st.streams[s].enc_cfg.height = 360;
		snprintf(st.streams[s].cfg_sect, sizeof(st.streams[s].cfg_sect), "stream%d", s);
		st.privacy_handles[s] = -1;
	}
	pthread_mutex_init(&st.osd_lock, NULL);
	boxes = rss_osd_create("osd_3_detect", 64, 32);
	note = rss_osd_create("osd_3_note", 16, 16);
	text = rss_osd_create("osd_3_privacy", 32, 16);
	draw(boxes, 1);
	draw(note, 1);
	draw(text, 1);
	det_init_stream(&st, S);
	det_init_stream(&st, OTHER);
	ticks();
}

static void down(void)
{
	det_deinit_stream(&st, S);
	det_deinit_stream(&st, OTHER);
	rss_osd_destroy(boxes);
	rss_osd_destroy(note);
	rss_osd_destroy(text);
	rss_config_free(st.cfg);
	pthread_mutex_destroy(&st.osd_lock);
}

static enum greatest_test_res hidden_and_back(bool isp)
{
	up(isp);
	ASSERT_EQ(isp, STREAM_ISP_OSD(&st, S));
	ASSERT(shown(S, "detect"));
	ASSERT(shown(S, "note"));

	det_set_privacy(&st, true, -1);
	ASSERT_FALSEm("the boxes are over the cover", shown(S, "detect"));
	ASSERTm("privacy hides another overlay", shown(S, "note"));
	ASSERTm("Privacy Mode is not shown", shown(S, "privacy"));

	/* ROD goes on drawing */
	int before = drv.updates[region(S, "detect")->hal_handle];
	draw(boxes, 2);
	draw(note, 2);
	ticks();
	ASSERT_FALSEm("new boxes brought the overlay back", shown(S, "detect"));
	ASSERT_EQm("the driver got the boxes", before,
		   drv.updates[region(S, "detect")->hal_handle]);
	ASSERT_EQ(2u, drv.pixel[region(S, "note")->hal_handle]);

	det_set_privacy(&st, false, -1);
	ASSERT_FALSE(shown(S, "privacy"));
	ASSERTm("the boxes are gone for good", shown(S, "detect"));
	rvd_osd_region_t *r = region(S, "detect");
	ASSERT_EQm("old boxes are shown", 2u, drv.pixel_at_show[r->hal_handle]);
	ASSERT_EQ(isp ? st.streams[S].sensor_idx : S, drv.group[r->hal_handle]);
	ASSERT_EQ(isp ? 0 : r->layer + 1, drv.layer[r->hal_handle]);
	draw(boxes, 3);
	ticks();
	ASSERT_EQ(3u, pixel());
	ASSERT_EQm("a call for the other OSD's region", 0, drv.wrong_side);
	down();
	PASS();
}

TEST privacy_hides_the_boxes(void)
{
	return hidden_and_back(false);
}

TEST privacy_hides_the_boxes_of_an_isp_osd(void)
{
	return hidden_and_back(true);
}

TEST a_new_producer_does_not_show_them(void)
{
	up(false);
	det_set_privacy(&st, true, -1);
	rss_osd_destroy(boxes); /* ROD restarts */
	ticks();
	boxes = rss_osd_create("osd_3_detect", 64, 32);
	draw(boxes, 4);
	ticks();
	ASSERT_FALSE(shown(S, "detect"));
	det_set_privacy(&st, false, -1);
	ticks();
	ASSERT(shown(S, "detect"));
	ASSERT_EQ(4u, pixel());
	down();
	PASS();
}

/* ... and its overlay may have another size */
TEST an_overlay_of_a_new_size_is_shown_after_privacy(void)
{
	up(false);
	det_set_privacy(&st, true, -1);
	rss_osd_destroy(boxes);
	ticks();
	boxes = rss_osd_create("osd_3_detect", 96, 48);
	draw(boxes, 10);
	ticks();
	ASSERT_FALSE(shown(S, "detect"));
	det_set_privacy(&st, false, -1);
	ASSERT(shown(S, "detect"));
	ASSERT_EQ(10u, pixel());
	ASSERT_EQ(96u, region(S, "detect")->width);
	ASSERT_EQ(48u, region(S, "detect")->height);
	down();
	PASS();
}

/* Off and on again before the OSD thread looks */
TEST privacy_off_and_on_at_once_hides_them(void)
{
	up(false);
	det_set_privacy(&st, true, -1);
	det_set_privacy(&st, false, -1);
	ASSERT(shown(S, "detect"));
	det_set_privacy(&st, true, -1);
	ASSERT_FALSE(shown(S, "detect"));
	down();
	PASS();
}

/* RVD starts with a "privacy on" waiting on its socket, which can be served before the
 * OSD thread shows the first regions */
TEST privacy_before_the_osd_thread_runs(void)
{
	static volatile sig_atomic_t stopped = 0;

	up(false);
	det_deinit_stream(&st, S);
	det_init_stream(&st, S);
	det_set_privacy(&st, true, -1);
	st.running = &stopped; /* the thread shows its regions and returns */
	det_thread(&st);
	ASSERT(shown(S, "note"));
	ASSERT_FALSEm("the thread shows the boxes", shown(S, "detect"));
	det_set_privacy(&st, false, -1);
	ticks();
	ASSERT(shown(S, "detect"));
	ASSERT_EQ(1u, pixel());
	down();
	PASS();
}

/* ROD dies under privacy and is still gone when it ends */
TEST a_dead_producers_boxes_do_not_come_back(void)
{
	up(false);
	det_set_privacy(&st, true, -1);
	rss_osd_destroy(boxes);
	ticks();
	det_set_privacy(&st, false, -1);
	ASSERT_FALSE(shown(S, "detect"));
	boxes = rss_osd_create("osd_3_detect", 64, 32);
	draw(boxes, 9);
	ticks();
	ASSERT(shown(S, "detect"));
	ASSERT_EQ(9u, pixel());
	down();
	PASS();
}

/* stream-restart, set-resolution, osd-restart */
TEST a_restart_under_privacy_does_not_show_them(void)
{
	up(false);
	det_set_privacy(&st, true, -1);
	det_deinit_stream(&st, S);
	det_init_stream(&st, S);
	draw(boxes, 5);
	ticks();
	ASSERT_FALSE(shown(S, "detect"));
	ASSERT(shown(S, "note"));
	det_set_privacy(&st, false, -1);
	ASSERT(shown(S, "detect"));
	ASSERT_EQ(5u, pixel());
	down();
	PASS();
}

/* The overlay's buffers come up while privacy is on */
TEST boxes_that_start_under_privacy_wait(void)
{
	up(false);
	det_deinit_stream(&st, S);
	rss_osd_destroy(boxes);
	det_init_stream(&st, S);
	det_set_privacy(&st, true, -1);
	boxes = rss_osd_create("osd_3_detect", 64, 32);
	draw(boxes, 6);
	ticks();
	ASSERT(region(S, "detect"));
	ASSERT_FALSE(shown(S, "detect"));
	det_set_privacy(&st, false, -1);
	ticks();
	ASSERT(shown(S, "detect"));
	down();
	PASS();
}

/* raptorctl rod hide-element detect: privacy going off is not a request to show it */
TEST boxes_hidden_by_hand_stay_hidden(void)
{
	up(false);
	rvd_osd_region_t *r = region(S, "detect");
	drv.shown[r->hal_handle] = false; /* what osd-show does */
	r->shown = false;
	r->want_hidden = true;
	det_set_privacy(&st, true, -1);
	det_set_privacy(&st, false, -1);
	draw(boxes, 7);
	ticks();
	ASSERT_FALSE(shown(S, "detect"));
	down();
	PASS();
}

TEST privacy_of_another_stream_leaves_them(void)
{
	up(false);
	det_set_privacy(&st, true, OTHER);
	draw(boxes, 8);
	ticks();
	ASSERT(shown(S, "detect"));
	ASSERT_EQ(8u, pixel());
	det_set_privacy(&st, true, S);
	ASSERT_FALSE(shown(S, "detect"));
	down();
	PASS();
}

SUITE(osd_detect_suite)
{
	RUN_TEST(privacy_hides_the_boxes);
	RUN_TEST(privacy_hides_the_boxes_of_an_isp_osd);
	RUN_TEST(a_new_producer_does_not_show_them);
	RUN_TEST(an_overlay_of_a_new_size_is_shown_after_privacy);
	RUN_TEST(privacy_off_and_on_at_once_hides_them);
	RUN_TEST(privacy_before_the_osd_thread_runs);
	RUN_TEST(a_dead_producers_boxes_do_not_come_back);
	RUN_TEST(a_restart_under_privacy_does_not_show_them);
	RUN_TEST(boxes_that_start_under_privacy_wait);
	RUN_TEST(boxes_hidden_by_hand_stay_hidden);
	RUN_TEST(privacy_of_another_stream_leaves_them);
}
