/*
 * The colour of the privacy cover: opaque whatever alpha [osd] privacy_color has, since
 * Ingenic's OSD blends a cover by it. The real rvd_osd.c, included under other names because
 * test_ctrl.c stands in for some of its functions.
 */
#include "greatest.h"

#define rvd_osd_find_region   cov_find_region
#define rvd_osd_init_stream   cov_init_stream
#define rvd_osd_deinit_stream cov_deinit_stream
#define rvd_osd_set_privacy   cov_set_privacy
#define rvd_osd_privacy	      cov_privacy
#define rvd_osd_check	      cov_check
#define rvd_osd_thread	      cov_thread
#include "../rvd/rvd_osd.c"

/* The cover as the driver is given it: Ingenic's takes the colour from the set call,
 * the others from either. */
static struct {
	int created, set;
	uint32_t created_color, set_color;
} drv;

static int t_create(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	if (attr->type == RSS_OSD_COVER) {
		drv.created++;
		drv.created_color = attr->cover_color;
	}
	*handle = 7;
	return RSS_OK;
}

static int t_set(void *ctx, int handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)handle;
	if (attr->type == RSS_OSD_COVER) {
		drv.set++;
		drv.set_color = attr->cover_color;
	}
	return RSS_OK;
}

static int t_group(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)handle;
	(void)grp;
	return RSS_OK;
}

static int t_destroy(void *ctx, int handle)
{
	(void)ctx;
	(void)handle;
	return RSS_OK;
}

static int t_show(void *ctx, int handle, int grp, int show, int layer)
{
	(void)ctx;
	(void)handle;
	(void)grp;
	(void)show;
	(void)layer;
	return RSS_OK;
}

static rss_hal_ops_t t_ops = {
	.osd_create_region = t_create,
	.osd_destroy_region = t_destroy,
	.osd_register_region = t_group,
	.osd_unregister_region = t_group,
	.osd_set_region_attr = t_set,
	.osd_show_region = t_show,
};

/* A stream no ROD in the run renders for, so the cover is its only region. */
#define S 5

/* Sets a stream up with that privacy_color, NULL for none, and leaves its cover in drv. */
static void cover(const char *color)
{
	static rvd_state_t st;

	memset(&st, 0, sizeof(st));
	memset(&drv, 0, sizeof(drv));
	st.ops = &t_ops;
	st.cfg = rss_config_load("/dev/null");
	if (color)
		rss_config_set_str(st.cfg, "osd", "privacy_color", color);
	st.osd_enabled = true;
	st.stream_count = S + 1;
	st.streams[S].chn = S;
	st.streams[S].enc_cfg.width = 1920;
	st.streams[S].enc_cfg.height = 1080;
	snprintf(st.streams[S].cfg_sect, sizeof(st.streams[S].cfg_sect), "stream%d", S);
	pthread_mutex_init(&st.osd_lock, NULL);
	cov_init_stream(&st, S);
	cov_deinit_stream(&st, S);
	pthread_mutex_destroy(&st.osd_lock);
	rss_config_free(st.cfg);
}

TEST the_cover_is_opaque_in_the_colour_asked_for(void)
{
	static const struct {
		const char *color;
		uint32_t cover;
	} t[] = {
		/* the default, black */
		{NULL, 0xFF000000},
		/* opaque, a quarter, transparent */
		{"0xFF2080C0", 0xFF2080C0},
		{"0x40C04020", 0xFFC04020},
		{"0x00C04020", 0xFFC04020},
		/* six digits: no alpha given */
		{"0x0000C0", 0xFF0000C0},
		/* no number */
		{"blue", 0xFF000000},
	};

	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		cover(t[i].color);
		ASSERT_EQ(1, drv.created);
		ASSERT_EQ(1, drv.set);
		ASSERT_EQ_FMTm(t[i].color, t[i].cover, drv.created_color, "%08X");
		ASSERT_EQ_FMTm(t[i].color, t[i].cover, drv.set_color, "%08X");
	}
	PASS();
}

SUITE(osd_cover_suite)
{
	RUN_TEST(the_cover_is_opaque_in_the_colour_asked_for);
}
