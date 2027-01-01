/*
 * How long a region lives: until ROD removes its element, and through a ROD that
 * restarts. The real rvd_osd.c, included under other names because test_ctrl.c
 * stands in for some of its functions.
 */
#include "greatest.h"

#define rvd_osd_find_region   rgn_find_region
#define rvd_osd_init_stream   rgn_init_stream
#define rvd_osd_deinit_stream rgn_deinit_stream
#define rvd_osd_set_privacy   rgn_set_privacy
#define rvd_osd_privacy	      rgn_privacy /* not there yet: raptor#177 adds it */
#define rvd_osd_check	      rgn_check
#define rvd_osd_thread	      rgn_thread
#include "../rvd/rvd_osd.c"

/* The driver's side. Like the real ones it has only so many regions. */
#define DRV_REGIONS 8
static struct {
	bool used[DRV_REGIONS];
	bool shown[DRV_REGIONS];
	bool grouped[DRV_REGIONS];
	bool stored[DRV_REGIONS]; /* the ISP OSD's own note of what is on */
	int layer[DRV_REGIONS];	  /* of the last show */
	int w[DRV_REGIONS], h[DRV_REGIONS];
	bool drawn[DRV_REGIONS]; /* the bitmap has something in it */
	int refused;		 /* creations with every region in use */
	int destroyed;
	int bad; /* calls for a region that is not there */
} drv;

static int known(int handle)
{
	if (handle >= 0 && handle < DRV_REGIONS && drv.used[handle])
		return RSS_OK;
	drv.bad++;
	return -1;
}

static int t_create(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	for (int i = 0; i < DRV_REGIONS; i++) {
		if (drv.used[i])
			continue;
		drv.used[i] = true;
		drv.shown[i] = drv.stored[i] = drv.grouped[i] = false;
		drv.w[i] = attr ? attr->width : 0;
		drv.h[i] = attr ? attr->height : 0;
		*handle = i;
		return RSS_OK;
	}
	drv.refused++;
	return RSS_ERR_NOMEM;
}

static int t_destroy(void *ctx, int handle)
{
	(void)ctx;
	if (known(handle) != RSS_OK)
		return -1;
	if (drv.shown[handle] || drv.grouped[handle])
		drv.bad++;
	drv.used[handle] = false;
	drv.destroyed++;
	return RSS_OK;
}

static int t_register(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)grp;
	if (known(handle) == RSS_OK)
		drv.grouped[handle] = true;
	return RSS_OK;
}

static int t_unregister(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)grp;
	if (known(handle) == RSS_OK)
		drv.grouped[handle] = false;
	return RSS_OK;
}

static int t_attr(void *ctx, int handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	if (known(handle) != RSS_OK)
		return -1;
	drv.w[handle] = attr->width;
	drv.h[handle] = attr->height;
	drv.drawn[handle] = attr->bitmap_data && attr->bitmap_data[0];
	return RSS_OK;
}

static int t_update(void *ctx, int handle, const uint8_t *data)
{
	(void)ctx;
	if (known(handle) != RSS_OK)
		return -1;
	drv.drawn[handle] = data[0];
	return RSS_OK;
}

static int t_show(void *ctx, int handle, int grp, int show, int layer)
{
	(void)ctx;
	(void)grp;
	if (known(handle) != RSS_OK)
		return -1;
	drv.shown[handle] = show;
	drv.layer[handle] = layer;
	return RSS_OK;
}

static int t_isp_create(void *ctx, int sensornum, int *handle)
{
	(void)sensornum;
	return t_create(ctx, handle, NULL);
}

/* As the T32's libimp does it: a region cannot change its size, setting its attributes
 * takes it off the list of what is on, unnoticed until the next call for any region,
 * which has the ISP follow the list. The first bitmap of a region can need the others
 * moved in libimp's memory, and then the ISP follows at once. */
static int t_isp_attr(void *ctx, int sensornum, int handle, int chx, const rss_osd_region_t *attr)
{
	(void)sensornum;
	(void)chx;
	if (known(handle) != RSS_OK)
		return -1;
	if (drv.w[handle] && (drv.w[handle] != attr->width || drv.h[handle] != attr->height))
		return -1;
	drv.stored[handle] = false;
	if (!drv.w[handle])
		memcpy(drv.shown, drv.stored, sizeof(drv.shown));
	return t_attr(ctx, handle, attr);
}

static int t_isp_show(void *ctx, int sensornum, int handle, int show)
{
	(void)ctx;
	(void)sensornum;
	if (known(handle) != RSS_OK)
		return -1;
	drv.stored[handle] = show;
	memcpy(drv.shown, drv.stored, sizeof(drv.shown));
	return RSS_OK;
}

static int t_isp_destroy(void *ctx, int sensornum, int handle)
{
	if (t_isp_show(ctx, sensornum, handle, 0) != RSS_OK)
		return -1;
	return t_destroy(ctx, handle);
}

static rss_hal_ops_t t_ops = {
	.osd_create_region = t_create,
	.osd_destroy_region = t_destroy,
	.osd_register_region = t_register,
	.osd_unregister_region = t_unregister,
	.osd_set_region_attr = t_attr,
	.osd_update_region_data = t_update,
	.osd_show_region = t_show,
	.isp_osd_create_region = t_isp_create,
	.isp_osd_destroy_region = t_isp_destroy,
	.isp_osd_set_region_attr = t_isp_attr,
	.isp_osd_show_region = t_isp_show,
};

/* The stream under test, one no ROD in the run renders for */
#define S 3

static rvd_state_t st;

/* ROD's elements on the stream */
static struct {
	const char *name;
	rss_osd_shm_t *shm;
} rod[] = {{"note", NULL}, {"other", NULL}, {"privacy", NULL}, {"time", NULL}, {"uptime", NULL}};
enum { NOTE, OTHER, PRIVACY, TIME, UPTIME, N_ELEM };

static rss_osd_shm_t *render(const char *name)
{
	char shm_name[64];
	snprintf(shm_name, sizeof(shm_name), "osd_%d_%s", S, name);
	rss_osd_shm_t *shm = rss_osd_create(shm_name, 32, 16);
	if (shm) {
		memset(rss_osd_get_draw_buffer(shm), 0xff, 32 * 16 * 4);
		rss_osd_publish(shm);
	}
	return shm;
}

static void add(int e)
{
	rod[e].shm = render(rod[e].name);
}

static void drop(int e)
{
	if (rod[e].shm)
		rss_osd_destroy(rod[e].shm);
	rod[e].shm = NULL;
}

/* ROD draws its texts anew every second */
static void seconds(int n)
{
	for (int i = 0; i < n * 10; i++) {
		for (int e = 0; e < N_ELEM; e++)
			if (i % 10 == 0 && rod[e].shm)
				rss_osd_publish(rod[e].shm);
		rgn_check(&st);
	}
}

/* What the osd-show command does */
static void osd_show(const char *name, bool show)
{
	rvd_osd_region_t *r = rgn_find_region(&st, S, name);
	if (STREAM_ISP_OSD(&st, S))
		t_isp_show(NULL, 1, r->hal_handle, show);
	else
		t_show(NULL, r->hal_handle, S, show, r->layer + 1);
	r->shown = show;
	r->want_hidden = !show;
	rvd_osd_show_isp(&st, S);
}

/* Long enough for a rescan and for a removed element's region to go */
#define SETTLE 12

static rvd_osd_region_t *region(const char *name)
{
	return rgn_find_region(&st, S, name);
}

static bool shown(const char *name)
{
	rvd_osd_region_t *r = region(name);
	return r && r->hal_handle >= 0 && drv.shown[r->hal_handle];
}

static int in_use(void)
{
	int n = 0;
	for (int i = 0; i < DRV_REGIONS; i++)
		n += drv.used[i];
	return n;
}

static void up(bool isp)
{
	memset(&st, 0, sizeof(st));
	memset(&drv, 0, sizeof(drv));
	st.ops = &t_ops;
	st.cfg = rss_config_load("/dev/null");
	st.osd_enabled = true;
	st.use_isp_osd = isp;
	st.stream_count = S + 1;
	for (int s = 0; s <= S; s++) {
		st.streams[s].is_jpeg = s < S;
		st.streams[s].chn = s;
		st.streams[s].enc_cfg.width = 640;
		st.streams[s].enc_cfg.height = 360;
		snprintf(st.streams[s].cfg_sect, sizeof(st.streams[s].cfg_sect), "stream%d", s);
		st.privacy_handles[s] = -1;
	}
	st.streams[S].fs_chn = RVD_FS_PER_SENSOR;
	st.streams[S].sensor_idx = 1;
	pthread_mutex_init(&st.osd_lock, NULL);
	add(PRIVACY);
	add(NOTE); /* the newest is found first */
	rgn_init_stream(&st, S);
	seconds(SETTLE);
}

static enum greatest_test_res down(void)
{
	rgn_deinit_stream(&st, S);
	ASSERT_EQm("a region outlived its stream", 0, in_use());
	ASSERT_EQm("a call for a region that is not there", 0, drv.bad);
	PASS();
}

/* After every test, a failed one too: SHM left behind would fail the next run */
static void clean_up(void *arg)
{
	(void)arg;
	rgn_deinit_stream(&st, S);
	for (int e = 0; e < N_ELEM; e++)
		drop(e);
	rss_config_free(st.cfg);
	pthread_mutex_destroy(&st.osd_lock);
}

/* More names than the driver has regions, one at a time */
static enum greatest_test_res one_after_another(bool isp)
{
	up(isp);
	ASSERT_EQ(isp, STREAM_ISP_OSD(&st, S));
	int before = in_use();
	for (int i = 0; i < 3 * RVD_OSD_MAX_REGIONS; i++) {
		char name[16];
		snprintf(name, sizeof(name), "n%d", i);
		rss_osd_shm_t *shm = render(name);
		seconds(SETTLE);
		bool drawn = shown(name);
		rss_osd_destroy(shm);
		ASSERTm("a new element is not drawn", drawn);
		seconds(SETTLE);
		ASSERT_EQm("a removed element keeps its region", NULL, region(name));
		ASSERT_EQ(before, in_use());
	}
	ASSERT_EQ(0, drv.refused);
	ASSERTm("an element that stayed is gone", shown("note"));
	return down();
}

TEST a_removed_element_gives_its_region_back(void)
{
	return one_after_another(false);
}

TEST a_removed_element_gives_its_isp_region_back(void)
{
	return one_after_another(true);
}

/* A ROD that exits takes every element along. The next one finds its regions as they
 * were, however long that takes. */
TEST a_restarted_rod_finds_its_regions(void)
{
	up(false);
	add(OTHER);
	seconds(SETTLE);
	rvd_osd_region_t note = *region("note"), other = *region("other");
	osd_show("other", false);

	drop(NOTE);
	drop(OTHER);
	drop(PRIVACY);
	seconds(60);
	ASSERT_EQm("a region went with ROD", 0, drv.destroyed);

	add(NOTE);
	add(OTHER);
	add(PRIVACY);
	seconds(SETTLE);
	ASSERT_EQ(0, drv.destroyed);
	ASSERT_EQ(note.hal_handle, region("note")->hal_handle);
	ASSERT_EQ(note.layer, region("note")->layer);
	ASSERT_EQ(other.hal_handle, region("other")->hal_handle);
	ASSERT_EQ(other.layer, region("other")->layer);
	ASSERT(shown("note"));
	ASSERT_FALSEm("a hidden element came back shown", shown("other"));
	ASSERT_FALSE(shown("privacy"));
	return down();
}

/* ... unless it no longer has the element */
TEST an_element_the_next_rod_lacks_goes(void)
{
	up(false);
	drop(NOTE);
	drop(PRIVACY);
	seconds(60);
	add(PRIVACY);
	seconds(SETTLE);
	ASSERT_EQ(NULL, region("note"));
	ASSERT(region("privacy"));
	return down();
}

/* A new font size takes an element's SHM away and makes another. The pauses put it at
 * every point of rvd's 5 seconds, and no absence may count towards the next. */
TEST a_short_absence_is_no_removal(void)
{
	up(false);
	int handle = region("note")->hal_handle;
	for (int i = 0; i < 100; i++) {
		drop(NOTE);
		seconds(RVD_OSD_GONE_CHECKS - 1);
		add(NOTE);
		seconds(1 + i % 13);
	}
	seconds(SETTLE);
	ASSERT_EQ(0, drv.destroyed);
	ASSERT_EQ(handle, region("note")->hal_handle);
	ASSERT(shown("note"));
	return down();
}

/* A new element, shown, whatever became of the old one, but in its layer */
TEST an_element_added_again_is_a_new_one(void)
{
	up(false);
	add(OTHER);
	seconds(SETTLE);
	int layer = region("note")->layer, above = region("other")->layer;
	osd_show("note", false);
	drop(NOTE);
	seconds(SETTLE);
	ASSERT_EQ(NULL, region("note"));
	add(NOTE);
	seconds(SETTLE);
	ASSERT(shown("note"));
	ASSERT_EQ(layer, region("note")->layer);
	ASSERT_EQ(layer + 1, drv.layer[region("note")->hal_handle]);
	ASSERT_EQ(above, region("other")->layer);
	return down();
}

/* Privacy's text, removed and added while privacy is on */
TEST the_privacy_text_can_go_and_come_back(void)
{
	up(false);
	rgn_set_privacy(&st, true, -1);
	ASSERT(shown("privacy"));
	drop(PRIVACY);
	seconds(SETTLE);
	ASSERT_EQ(NULL, region("privacy"));
	ASSERTm("the cover went with its text", drv.shown[st.privacy_handles[S]]);
	add(PRIVACY);
	seconds(SETTLE);
	ASSERT(shown("privacy"));
	rgn_set_privacy(&st, false, -1);
	ASSERT_FALSE(shown("privacy"));
	ASSERT_FALSE(drv.shown[st.privacy_handles[S]]);
	return down();
}

/* The ISP OSD forgets what else is on with every region that comes, goes or is hidden */
TEST the_other_isp_regions_stay_on(void)
{
	up(true);
	for (int i = 0; i < 2; i++) {
		add(OTHER);
		seconds(SETTLE);
		ASSERT(shown("other"));
		ASSERTm("one more took another out", shown("note"));
		drop(OTHER);
		seconds(SETTLE);
		ASSERT_EQ(NULL, region("other"));
		ASSERTm("one less took another out", shown("note"));
	}
	return down();
}

/* Privacy's text is not shown when it comes, so no show brings the others back */
TEST the_other_isp_regions_survive_a_new_privacy_text(void)
{
	up(true);
	drop(PRIVACY);
	seconds(SETTLE);
	ASSERT_EQ(NULL, region("privacy"));
	add(PRIVACY);
	seconds(SETTLE);
	ASSERT(region("privacy"));
	ASSERTm("one more took another out", shown("note"));
	ASSERT_FALSE(shown("privacy"));
	return down();
}

TEST the_other_isp_regions_survive_a_hidden_one(void)
{
	up(true);
	add(OTHER);
	add(TIME);
	seconds(SETTLE);
	osd_show("other", false);
	ASSERTm("out until the next check", shown("note"));
	seconds(1);
	ASSERT(shown("note"));
	ASSERT_FALSE(shown("other"));
	drop(TIME);
	seconds(SETTLE);
	ASSERT_EQ(NULL, region("time"));
	ASSERT_FALSEm("a hidden element came back shown", shown("other"));
	osd_show("other", true);
	ASSERTm("out until the next check", shown("note"));
	seconds(1);
	ASSERT(shown("note"));
	ASSERT(shown("other"));
	return down();
}

TEST the_other_isp_regions_survive_privacy(void)
{
	up(true);
	for (int i = 0; i < 2; i++) {
		int which = i ? S : -1; /* all streams, then this one */
		rgn_set_privacy(&st, true, which);
		ASSERTm("out until the next check", shown("note"));
		ASSERT(shown("privacy"));
		rgn_check(&st); /* before its text is drawn anew */
		seconds(1);
		ASSERT(shown("note"));
		ASSERT(shown("privacy"));
		add(OTHER);
		seconds(SETTLE);
		drop(OTHER);
		seconds(SETTLE);
		ASSERT(shown("note"));
		ASSERTm("privacy's text is out of the picture", shown("privacy"));
		rgn_set_privacy(&st, false, which);
		ASSERTm("out until the next check", shown("note"));
		ASSERT_FALSE(shown("privacy"));
		seconds(1);
		ASSERT(shown("note"));
		ASSERT_FALSEm("privacy's text without privacy", shown("privacy"));
		add(OTHER);
		seconds(SETTLE);
		drop(OTHER);
		seconds(SETTLE);
		ASSERT_FALSEm("privacy's text without privacy", shown("privacy"));
	}
	return down();
}

/* The driver has to know how wide the time is when uptime moves in */
TEST the_time_grows_for_uptime(void)
{
	up(false);
	add(TIME);
	seconds(SETTLE);
	rvd_osd_region_t *r = region("time");
	int narrow = drv.w[r->hal_handle];
	add(UPTIME);
	/* no new time meanwhile, as with update = change */
	for (int i = 0; i < SETTLE * 10 && !region("uptime"); i++)
		rgn_check(&st);
	ASSERT(drv.w[r->hal_handle] > narrow);
	ASSERTm("the time went blank", drv.drawn[r->hal_handle]);
	seconds(SETTLE);
	ASSERT_EQ(-1, region("uptime")->hal_handle);
	ASSERT_EQ((int)r->width, drv.w[r->hal_handle]);
	ASSERT_EQ((int)r->height, drv.h[r->hal_handle]);
	ASSERT(shown("time"));
	return down();
}

/* ... and one that cannot grow leaves uptime a region of its own */
TEST an_isp_time_does_not_grow(void)
{
	up(true);
	add(TIME);
	seconds(SETTLE);
	uint32_t w = region("time")->width;
	add(UPTIME);
	seconds(SETTLE);
	ASSERT_EQ(w, region("time")->width);
	ASSERT(region("uptime")->hal_handle >= 0);
	ASSERT(shown("uptime"));
	ASSERT(shown("time"));
	return down();
}

/* An uptime that was there before the time has its own region, and its own place.
 * Either can go and come back without the two becoming one. */
static enum greatest_test_res uptime_on_its_own(bool isp)
{
	up(isp);
	add(UPTIME);
	seconds(SETTLE);
	add(TIME);
	seconds(SETTLE);
	ASSERT(shown("uptime"));
	uint32_t w = region("time")->width;
	ASSERT_EQ(32, w);
	for (int i = 0; i < 2; i++) {
		drop(UPTIME);
		seconds(SETTLE);
		ASSERT_EQ(NULL, region("uptime"));
		add(UPTIME);
		seconds(SETTLE);
		ASSERT(shown("uptime"));
		ASSERT_EQ(w, region("time")->width);
		drop(TIME);
		seconds(SETTLE);
		ASSERT_EQ(NULL, region("time"));
		add(TIME);
		seconds(SETTLE);
		ASSERT(shown("uptime"));
		ASSERT(shown("time"));
		ASSERT_EQ(w, region("time")->width);
	}
	return down();
}

TEST an_uptime_with_its_own_region_keeps_it(void)
{
	return uptime_on_its_own(false);
}

TEST an_isp_uptime_with_its_own_region_keeps_it(void)
{
	return uptime_on_its_own(true);
}

/* An uptime drawn in the time's region has none of its own to give back. */
TEST a_merged_uptime_leaves_the_time_alone(void)
{
	up(false);
	add(TIME);
	seconds(SETTLE);
	add(UPTIME);
	seconds(SETTLE);
	ASSERT_EQ(-1, region("uptime")->hal_handle);
	int before = in_use(), handle = region("time")->hal_handle;
	drop(UPTIME);
	seconds(SETTLE);
	ASSERT_EQ(NULL, region("uptime"));
	ASSERT_EQ(before, in_use());
	ASSERT_EQ(handle, region("time")->hal_handle);
	ASSERT(shown("time"));
	add(UPTIME);
	seconds(SETTLE);
	ASSERT_EQ(-1, region("uptime")->hal_handle);
	return down();
}

SUITE(osd_regions_suite)
{
	SET_TEARDOWN(clean_up, NULL);
	RUN_TEST(a_removed_element_gives_its_region_back);
	RUN_TEST(a_removed_element_gives_its_isp_region_back);
	RUN_TEST(a_restarted_rod_finds_its_regions);
	RUN_TEST(an_element_the_next_rod_lacks_goes);
	RUN_TEST(a_short_absence_is_no_removal);
	RUN_TEST(an_element_added_again_is_a_new_one);
	RUN_TEST(the_privacy_text_can_go_and_come_back);
	RUN_TEST(the_other_isp_regions_stay_on);
	RUN_TEST(the_other_isp_regions_survive_a_new_privacy_text);
	RUN_TEST(the_other_isp_regions_survive_a_hidden_one);
	RUN_TEST(the_other_isp_regions_survive_privacy);
	RUN_TEST(the_time_grows_for_uptime);
	RUN_TEST(an_isp_time_does_not_grow);
	RUN_TEST(an_uptime_with_its_own_region_keeps_it);
	RUN_TEST(an_isp_uptime_with_its_own_region_keeps_it);
	RUN_TEST(a_merged_uptime_leaves_the_time_alone);
	SET_TEARDOWN(NULL, NULL);
}
