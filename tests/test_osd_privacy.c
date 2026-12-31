/*
 * The privacy cover of a stream that is torn down and set up again, which is what
 * set-resolution, set-codec, stream-restart and osd-restart do. The real rvd_osd.c,
 * included under other names because test_ctrl.c stands in for three of its functions.
 */
#include "greatest.h"

#define rvd_osd_find_region   priv_find_region
#define rvd_osd_init_stream   priv_init_stream
#define rvd_osd_deinit_stream priv_deinit_stream
#define rvd_osd_set_privacy   priv_set_privacy
#define rvd_osd_check	      priv_check
#define rvd_osd_thread	      priv_thread
#include "../rvd/rvd_osd.c"

/* The driver's side: one cover region and one ISP mask. */
static struct {
	int covers;	/* cover regions that exist */
	int cover_grp;	/* the group it is registered to, -1 for none */
	int cover_show; /* what the last show call asked for */
	int mask;
	int mask_w, mask_h;
	int masks; /* calls that set it */
} drv;

static int t_create(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	if (attr->type == RSS_OSD_COVER) {
		drv.covers++;
		drv.cover_show = 0;
	}
	*handle = 7;
	return RSS_OK;
}

static int t_destroy(void *ctx, int handle)
{
	(void)ctx;
	(void)handle;
	drv.covers--;
	drv.cover_show = 0;
	return RSS_OK;
}

static int t_register(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)handle;
	drv.cover_grp = grp;
	return RSS_OK;
}

static int t_unregister(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)handle;
	(void)grp;
	drv.cover_grp = -1;
	return RSS_OK;
}

static int t_attr(void *ctx, int handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)handle;
	(void)attr;
	return RSS_OK;
}

static int t_show(void *ctx, int handle, int grp, int show, int layer)
{
	(void)ctx;
	(void)handle;
	(void)layer;
	if (grp == drv.cover_grp)
		drv.cover_show = show;
	return RSS_OK;
}

static int t_mask(void *ctx, int sensornum, int chx, int pinum, int enable, int x, int y, int w,
		  int h, uint32_t color)
{
	(void)ctx;
	(void)sensornum;
	(void)chx;
	(void)pinum;
	(void)x;
	(void)y;
	(void)color;
	drv.mask = enable;
	drv.mask_w = w;
	drv.mask_h = h;
	drv.masks++;
	return RSS_OK;
}

static rss_hal_ops_t t_ops = {
	.osd_create_region = t_create,
	.osd_destroy_region = t_destroy,
	.osd_register_region = t_register,
	.osd_unregister_region = t_unregister,
	.osd_set_region_attr = t_attr,
	.osd_show_region = t_show,
	.isp_osd_set_mask = t_mask,
};

/* One stream. Its number is one no ROD in the run renders for, so /dev/shm holds
 * no region of it and the cover is the only one. */
#define S 2

static rvd_state_t *stream(bool isp)
{
	static rvd_state_t st;

	if (st.cfg)
		rss_config_free(st.cfg);
	memset(&st, 0, sizeof(st));
	memset(&drv, 0, sizeof(drv));
	drv.cover_grp = -1;
	st.ops = &t_ops;
	st.cfg = rss_config_load("/dev/null");
	st.osd_enabled = true;
	st.use_isp_osd = isp;
	st.stream_count = S + 1;
	st.streams[0].is_jpeg = true;
	st.streams[1].is_jpeg = true;
	st.streams[S].chn = S;
	st.streams[S].sensor_idx = 1;
	st.streams[S].fs_chn = RVD_FS_PER_SENSOR;
	st.streams[S].enc_cfg.width = 1920;
	st.streams[S].enc_cfg.height = 1080;
	snprintf(st.streams[S].cfg_sect, sizeof(st.streams[S].cfg_sect), "stream%d", S);
	st.privacy_handles[S] = -1;
	pthread_mutex_init(&st.osd_lock, NULL);
	return &st;
}

TEST the_cover_starts_hidden(void)
{
	rvd_state_t *st = stream(false);

	priv_init_stream(st, S);
	ASSERT_EQ(1, drv.covers);
	ASSERT_EQ(0, drv.cover_show);
	priv_deinit_stream(st, S);
	ASSERT_EQ(0, drv.covers);
	PASS();
}

TEST a_restart_under_privacy_keeps_the_cover(void)
{
	rvd_state_t *st = stream(false);

	priv_init_stream(st, S);
	priv_set_privacy(st, true, -1);
	ASSERT_EQ(1, drv.cover_show);

	priv_deinit_stream(st, S);
	ASSERT_EQ(0, drv.covers);
	priv_init_stream(st, S);
	ASSERT(st->privacy[S]);
	ASSERT_EQm("privacy is on and the new cover is hidden", 1, drv.cover_show);

	priv_set_privacy(st, false, -1);
	ASSERT_EQ(0, drv.cover_show);
	priv_deinit_stream(st, S);
	priv_init_stream(st, S);
	ASSERT_EQm("privacy is off and the new cover shows", 0, drv.cover_show);
	priv_deinit_stream(st, S);
	PASS();
}

TEST a_restart_under_privacy_keeps_the_isp_mask(void)
{
	rvd_state_t *st = stream(true);

	priv_init_stream(st, S);
	ASSERT_EQ(0, drv.mask);
	priv_set_privacy(st, true, -1);
	ASSERT_EQ(1, drv.mask);

	priv_deinit_stream(st, S);
	ASSERT_EQ(0, drv.mask);
	st->streams[S].enc_cfg.width = 1280;
	st->streams[S].enc_cfg.height = 720;
	priv_init_stream(st, S);
	ASSERT_EQm("privacy is on and the mask is off", 1, drv.mask);
	ASSERT_EQ(1280, drv.mask_w);
	ASSERT_EQ(720, drv.mask_h);

	priv_set_privacy(st, false, -1);
	ASSERT_EQ(0, drv.mask);
	priv_deinit_stream(st, S);
	PASS();
}

/* The mask is no region: it is set for a stream that draws no OSD too. */
TEST the_isp_mask_needs_no_osd(void)
{
	rvd_state_t *st = stream(true);

	rss_config_set_str(st->cfg, st->streams[S].cfg_sect, "osd_enabled", "false");
	priv_init_stream(st, S);
	priv_set_privacy(st, true, -1);
	priv_deinit_stream(st, S);
	ASSERT_EQ(0, drv.mask);
	priv_init_stream(st, S);
	ASSERT_EQm("osd_enabled = false lost the mask", 1, drv.mask);
	priv_deinit_stream(st, S);
	PASS();
}

/* Between the framesource and the encoder the mask is set once more. The video and its
 * snapshots are the ones whose first frames come before it. */
TEST the_isp_mask_is_set_again_for_the_first_frames(void)
{
	rvd_state_t *st = stream(true);

	st->stream_count = S + 3;
	st->streams[S + 1].fs_chn = RVD_FS_PER_SENSOR + 1;
	st->streams[S + 2].fs_chn = RVD_FS_PER_SENSOR;
	st->streams[S + 2].is_jpeg = true;
	priv_init_stream(st, S);
	drv.masks = 0;
	rvd_osd_fs_enabled(st, S);
	ASSERT_EQ(0, drv.masks);
	ASSERT_EQ(NULL, rvd_osd_masked(st, S));
	ASSERT_EQ(NULL, rvd_osd_masked(st, S + 2));

	priv_set_privacy(st, true, S);
	drv.masks = 0;
	rvd_osd_fs_enabled(st, S);
	ASSERT_EQ(1, drv.masks);
	ASSERT_EQ(1, drv.mask);
	ASSERT_EQ(&st->streams[S], rvd_osd_masked(st, S));
	ASSERT_EQm("the sub has no mask", NULL, rvd_osd_masked(st, S + 1));
	ASSERT_EQm("the snapshots of main", &st->streams[S], rvd_osd_masked(st, S + 2));
	priv_deinit_stream(st, S);

	st = stream(false);
	priv_init_stream(st, S);
	priv_set_privacy(st, true, -1);
	drv.masks = 0;
	rvd_osd_fs_enabled(st, S);
	ASSERT_EQ(0, drv.masks);
	ASSERT_EQ(NULL, rvd_osd_masked(st, S));
	priv_deinit_stream(st, S);
	PASS();
}

SUITE(osd_privacy_suite)
{
	RUN_TEST(the_cover_starts_hidden);
	RUN_TEST(a_restart_under_privacy_keeps_the_cover);
	RUN_TEST(a_restart_under_privacy_keeps_the_isp_mask);
	RUN_TEST(the_isp_mask_needs_no_osd);
	RUN_TEST(the_isp_mask_is_set_again_for_the_first_frames);
}
