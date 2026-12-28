/*
 * The privacy cover of a stream that is torn down and set up again, which is what
 * set-resolution, set-codec, stream-restart and osd-restart do. The real rvd_osd.c,
 * included under other names because test_ctrl.c stands in for some of its functions.
 */
#include "greatest.h"

#define rvd_osd_find_region   priv_find_region
#define rvd_osd_init_stream   priv_init_stream
#define rvd_osd_deinit_stream priv_deinit_stream
#define rvd_osd_set_privacy   priv_set_privacy
#define rvd_osd_privacy	      priv_privacy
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
	/* the region's size, once its attributes made it a cover */
	int cover_w, cover_h;
	uint32_t cover_color;
	bool no_cover; /* refuses a cover region */
	bool no_grp;   /* has no group to register it to */
	int free;      /* regions left to create, 0 for no limit, -1 for none */
} drv;

static int t_create(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	if (drv.free < 0)
		return RSS_ERR_NOMEM;
	if (drv.free && --drv.free == 0)
		drv.free = -1;
	if (attr->type == RSS_OSD_COVER) {
		if (drv.no_cover)
			return RSS_ERR_NOTSUP;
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
	if (drv.no_grp)
		return RSS_ERR;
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
	if (attr->type == RSS_OSD_COVER) {
		drv.cover_w = attr->width;
		drv.cover_h = attr->height;
		drv.cover_color = attr->cover_color;
	}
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
#define S   2
#define CHN 5 /* its encoder channel and OSD group, not its number */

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
	st.streams[S].chn = CHN;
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
	ASSERT_EQ(1920, drv.cover_w);
	ASSERT_EQ(1080, drv.cover_h);
	ASSERT_EQm("the cover is not opaque black", 0xFF000000, drv.cover_color);
	ASSERT_EQm("the cover is in another stream's group", CHN, drv.cover_grp);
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

/* osd_enabled = false drops the overlays, not the cover: the stream still has its
 * OSD group, and rvd says privacy is on. */
TEST the_cover_needs_no_osd(void)
{
	rvd_state_t *st = stream(false);

	rss_config_set_str(st->cfg, st->streams[S].cfg_sect, "osd_enabled", "false");
	priv_init_stream(st, S);
	ASSERT_EQm("osd_enabled = false lost the cover", 1, drv.covers);
	ASSERT_EQ(0, drv.cover_show);
	priv_set_privacy(st, true, -1);
	ASSERT(st->privacy[S]);
	ASSERT_EQ(1, drv.cover_show);

	priv_deinit_stream(st, S);
	ASSERT_EQ(0, drv.covers);
	priv_init_stream(st, S);
	ASSERT_EQm("a restart lost the cover", 1, drv.cover_show);
	priv_set_privacy(st, false, -1);
	ASSERT_EQ(0, drv.cover_show);
	priv_deinit_stream(st, S);
	PASS();
}

TEST osd_enabled_false_still_drops_the_overlays(void)
{
	rss_osd_shm_t *shm = rss_osd_create("osd_2_note", 16, 16);
	ASSERT(shm);

	rvd_state_t *st = stream(false);
	priv_init_stream(st, S);
	bool with = priv_find_region(st, S, "note") != NULL;
	priv_deinit_stream(st, S);

	st = stream(false);
	rss_config_set_str(st->cfg, st->streams[S].cfg_sect, "osd_enabled", "false");
	priv_init_stream(st, S);
	for (int i = 0; i <= RVD_OSD_RETRY_INTERVAL; i++)
		priv_check(st); /* the rescan must not bring it back */
	bool without = priv_find_region(st, S, "note") != NULL;
	int covers = drv.covers;
	priv_deinit_stream(st, S);
	rss_osd_destroy(shm);

	ASSERT(with);
	ASSERT_FALSEm("osd_enabled = false draws the overlay", without);
	ASSERT_EQ(1, covers);
	PASS();
}

/* An extra stream without a group: privacy is on because its encoder stops. */
TEST a_stream_without_a_group_gets_no_cover(void)
{
	rvd_state_t *st = stream(false);

	st->streams[S].no_osd = true;
	priv_init_stream(st, S);
	ASSERT_EQ(0, drv.covers);
	priv_set_privacy(st, true, -1);
	ASSERT(st->privacy[S]);
	PASS();
}

/* Nothing hides the stream, so rvd must not say that privacy is on. */
TEST privacy_stays_off_without_a_cover(void)
{
	for (int i = 0; i < 2; i++) {
		rvd_state_t *st = stream(false);

		drv.no_cover = i == 0;
		drv.no_grp = i == 1;
		priv_init_stream(st, S);
		ASSERT_EQm("a cover that is in no group is kept", 0, drv.covers);
		ASSERT_EQ(-1, st->privacy_handles[S]);
		priv_set_privacy(st, true, -1);
		ASSERT_FALSEm("privacy is on and nothing is covered", st->privacy[S]);
		priv_deinit_stream(st, S);
	}
	PASS();
}

TEST a_restart_that_loses_the_cover_is_not_on(void)
{
	rvd_state_t *st = stream(false);

	priv_init_stream(st, S);
	priv_set_privacy(st, true, -1);
	ASSERT(st->privacy[S]);
	ASSERT(priv_privacy(st, S));
	priv_deinit_stream(st, S);
	drv.no_cover = true;
	priv_init_stream(st, S);
	ASSERT_FALSEm("the cover is gone and rvd says on", priv_privacy(st, S));

	priv_deinit_stream(st, S);
	drv.no_cover = false;
	priv_init_stream(st, S);
	ASSERTm("the next restart forgot privacy", priv_privacy(st, S));
	ASSERT_EQ(1, drv.cover_show);
	priv_deinit_stream(st, S);

	/* asked for again while there is no cover: refused, and not forgotten */
	drv.no_cover = true;
	priv_init_stream(st, S);
	priv_set_privacy(st, true, -1);
	ASSERT_FALSE(priv_privacy(st, S));
	ASSERT(st->privacy[S]);

	/* off is never refused: it is what lets the microphone open again */
	priv_set_privacy(st, false, -1);
	ASSERT_FALSEm("privacy cannot be switched off", st->privacy[S]);
	priv_deinit_stream(st, S);
	PASS();
}

/* ROD's regions exist when a stream restarts. They must not take the cover's. */
TEST the_cover_comes_before_the_overlays(void)
{
	rss_osd_shm_t *shm = rss_osd_create("osd_2_note", 16, 16);
	ASSERT(shm);

	rvd_state_t *st = stream(false);
	st->privacy[S] = true;
	drv.free = 1;
	priv_init_stream(st, S);
	bool overlay = priv_find_region(st, S, "note") != NULL;
	bool hidden = priv_privacy(st, S);
	int show = drv.cover_show;
	priv_deinit_stream(st, S);
	rss_osd_destroy(shm);

	ASSERT_FALSE(overlay);
	ASSERTm("the overlay took the cover's region", hidden);
	ASSERT_EQ(1, show);
	PASS();
}

SUITE(osd_privacy_suite)
{
	RUN_TEST(the_cover_starts_hidden);
	RUN_TEST(a_restart_under_privacy_keeps_the_cover);
	RUN_TEST(a_restart_under_privacy_keeps_the_isp_mask);
	RUN_TEST(the_isp_mask_needs_no_osd);
	RUN_TEST(the_cover_needs_no_osd);
	RUN_TEST(osd_enabled_false_still_drops_the_overlays);
	RUN_TEST(a_stream_without_a_group_gets_no_cover);
	RUN_TEST(privacy_stays_off_without_a_cover);
	RUN_TEST(a_restart_that_loses_the_cover_is_not_on);
	RUN_TEST(the_cover_comes_before_the_overlays);
}
