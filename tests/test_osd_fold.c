/*
 * The detection boxes' overlay: as large as the stream, and blank most of the
 * time. rvd and the vendor library keep a copy of it each only while it holds
 * something. The real rvd_osd.c on a HAL that notes what it is given.
 */
#define rvd_osd_find_region   fold_osd_find_region
#define rvd_osd_init_stream   fold_osd_init_stream
#define rvd_osd_check	      fold_osd_check
#define rvd_osd_set_privacy   fold_osd_set_privacy
#define rvd_osd_thread	      fold_osd_thread
#define rvd_osd_deinit_stream fold_osd_deinit_stream
/* not there yet: raptor#177 and #205 add them */
#define rvd_osd_privacy	   fold_osd_privacy
#define rvd_osd_fs_enabled fold_osd_fs_enabled
#define rvd_osd_masked	   fold_osd_masked
#include "greatest.h"
#include <rss_common.h>

static int warnings;
#undef RSS_WARN
#define RSS_WARN(...) (warnings++)
#include "../rvd/rvd_osd.c"

#define W 640
#define H 360

static struct {
	int w, h;	       /* the region's size */
	int resizes;	       /* set_region_attr */
	int pushes;	       /* update_region_data */
	int x, y;	       /* and its place */
	int shown;	       /* -1: never said */
	uint32_t last;	       /* the last pixel of the last picture */
	int grp, layer, alpha; /* what the region was last given */
	bool refuse;
	bool refuse_picture;
	bool lost;	  /* its region is gone since it refused, as on Infinity6C */
	bool bare_resize; /* resized while shown */
	bool attr_only;	  /* takes no picture with the size, as Infinity6C's */
	bool bare;	  /* shown at a size it has had no picture for */
	bool stale;	  /* shown while its size is refused */
	bool has_picture;
} hal;

static int note_create(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)attr;
	*handle = 3;
	return RSS_OK;
}

static int note_attr(void *ctx, int handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	(void)handle;
	if (attr->type != RSS_OSD_PIC)
		return RSS_OK;
	if (hal.shown == 1)
		hal.bare_resize = true;
	if (hal.refuse) {
		hal.lost = hal.attr_only;
		return RSS_ERR;
	}
	hal.lost = false;
	hal.resizes++;
	hal.alpha = attr->global_alpha_en ? attr->fg_alpha : -1;
	hal.w = attr->width;
	hal.h = attr->height;
	hal.x = attr->x;
	hal.y = attr->y;
	hal.has_picture = !hal.attr_only;
	if (hal.attr_only)
		return RSS_OK;
	hal.last = ((const uint32_t *)attr->bitmap_data)[attr->width * attr->height - 1];
	return RSS_OK;
}

static int note_push(void *ctx, int handle, const uint8_t *data)
{
	(void)ctx;
	(void)handle;
	if (hal.lost || hal.refuse_picture || hal.w == 0)
		return RSS_ERR;
	hal.pushes++;
	hal.has_picture = true;
	hal.last = ((const uint32_t *)data)[hal.w * hal.h - 1];
	return RSS_OK;
}

static int ok_handle_grp(void *ctx, int handle, int grp)
{
	(void)ctx;
	(void)handle;
	(void)grp;
	return RSS_OK;
}

static int note_show(void *ctx, int handle, int grp, int show, int layer)
{
	(void)ctx;
	(void)handle;
	hal.grp = grp;
	hal.layer = layer;
	hal.shown = show;
	if (show && !hal.has_picture)
		hal.bare = true;
	if (show && hal.refuse)
		hal.stale = true;
	return RSS_OK;
}

static const rss_hal_ops_t ops = {
	.osd_create_region = note_create,
	.osd_register_region = ok_handle_grp,
	.osd_set_region_attr = note_attr,
	.osd_update_region_data = note_push,
	.osd_show_region = note_show,
};

static rvd_state_t st;
static rss_osd_shm_t *shm;
static rvd_osd_region_t *reg;
static bool refuse_at_start;

static void start_on(uint32_t w, uint32_t h, bool attr_only)
{
	char name[32], file[64];

	memset(&hal, 0, sizeof(hal));
	warnings = 0;
	hal.shown = -1;
	hal.attr_only = attr_only;
	hal.refuse = refuse_at_start;
	refuse_at_start = false;
	memset(&st, 0, sizeof(st));
	pthread_mutex_init(&st.osd_lock, NULL);
	st.ops = &ops;
	st.cfg = rss_config_load("/dev/null");
	st.osd_enabled = true;
	st.stream_count = 1;
	st.streams[0].enc_cfg.width = W;
	st.streams[0].enc_cfg.height = H;
	snprintf(name, sizeof(name), "fold%d", (int)getpid());
	snprintf(file, sizeof(file), "osd_0_%s", name);
	rss_osd_destroy(shm); /* a test that failed left it */
	shm = rss_osd_create(file, w, h);

	/* Not rvd_osd_init_stream(): it would pick up whatever else is in /dev/shm */
	reg = &st.osd_regions[0][0];
	st.osd_region_count[0] = 1;
	rss_strlcpy(reg->name, name, sizeof(reg->name));
	reg->width = w;
	reg->height = h;
	create_region(&st, 0, reg);
	try_open_shm(&st, 0, reg);
}

static void start(uint32_t w, uint32_t h)
{
	start_on(w, h, false);
}

static void stop(void)
{
	rss_osd_close(reg->shm);
	free(reg->local_buf);
	rss_osd_destroy(shm);
	shm = NULL;
	rss_config_free(st.cfg);
	pthread_mutex_destroy(&st.osd_lock);
}

/* A picture with one pixel that is not blank, or none */
static void draw_at(uint32_t pixel, uint32_t w, uint32_t h, uint32_t at)
{
	uint32_t *px = (uint32_t *)rss_osd_get_draw_buffer(shm);

	memset(px, 0, (size_t)w * h * 4);
	px[at] = pixel;
	rss_osd_publish(shm);
	st.osd_retry_counter = 1; /* neither a rescan nor the staleness check */
	rvd_osd_check(&st);
}

static void draw(uint32_t pixel, uint32_t w, uint32_t h)
{
	draw_at(pixel, w, h, w * h - 1);
}

TEST a_blank_full_frame_overlay_takes_no_memory(void)
{
	start(W, H);
	ASSERT(shm);
	ASSERT(reg->shm);
	ASSERT(reg->folded);
	ASSERT_EQ(NULL, reg->local_buf);
	ASSERT_EQ(OSD_FOLDED_SIZE, hal.w);
	ASSERT_EQ(OSD_FOLDED_SIZE, hal.h);
	/* The size it has when there is something to draw */
	ASSERT_EQ(W, (int)reg->width);
	ASSERT_EQ(H, (int)reg->height);

	int resizes = hal.resizes;
	draw(0, W, H);
	int pushes = hal.pushes;
	draw(0, W, H);
	ASSERT_EQ(resizes, hal.resizes);
	ASSERT_EQ(pushes, hal.pushes);
	stop();
	PASS();
}

TEST boxes_come_and_go(void)
{
	start(W, H);
	for (int i = 0; i < 3; i++) {
		draw(0xFF00FF00, W, H);
		ASSERT_FALSE(reg->folded);
		ASSERT(reg->local_buf);
		ASSERT_EQ(W, hal.w);
		ASSERT_EQ(H, hal.h);
		ASSERT_EQ(0xFF00FF00u, hal.last);

		int resizes = hal.resizes;
		draw(0xFF0000FF, W, H);
		ASSERT_EQ(resizes, hal.resizes);
		ASSERT_EQ(0xFF0000FFu, hal.last);

		draw(0, W, H);
		ASSERT(reg->folded);
		ASSERT_EQ(NULL, reg->local_buf);
		ASSERT_EQ(0u, hal.last);
	}
	stop();
	PASS();
}

TEST one_pixel_anywhere_is_something_to_draw(void)
{
	static const uint32_t at[] = {0, W - 1, W, W * (H / 2) + 7, W * (H - 1), W * H - 1};

	start(W, H);
	for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		draw_at(0x01000000, W, H, at[i]);
		ASSERT_FALSE(reg->folded);
		draw(0, W, H);
		ASSERT(reg->folded);
	}
	stop();
	PASS();
}

TEST the_region_stays_in_its_place(void)
{
	start(W, H);
	st.streams[0].chn = 1;
	reg->layer = 4;
	draw(0xFF00FF00, W, H);
	for (int i = 0; i < 2; i++) {
		ASSERT_EQ(1, hal.grp);
		ASSERT_EQ(5, hal.layer); /* as try_open_shm() shows it */
		ASSERT_EQ(255, hal.alpha);
		ASSERT_EQ(1, hal.shown);
		ASSERT_FALSE(hal.bare_resize);
		draw(0, W, H);
	}
	stop();
	PASS();
}

TEST a_smaller_overlay_keeps_its_copy(void)
{
	start(200, 36);
	draw(0, 200, 36);
	ASSERT_FALSE(reg->folded);
	ASSERT(reg->local_buf);
	ASSERT_EQ(200, hal.w);
	draw(0xFFFFFFFF, 200, 36);
	ASSERT_EQ(0xFFFFFFFFu, hal.last);
	stop();
	PASS();
}

TEST a_library_that_refuses_the_size_gets_the_blank_picture(void)
{
	start(W, H);
	draw(0xFF00FF00, W, H);
	hal.refuse = true;
	draw(0, W, H);
	ASSERT_FALSE(reg->folded);
	ASSERT(reg->local_buf);
	ASSERT_EQ(0u, hal.last); /* no box left behind */
	hal.refuse = false;
	draw(0, W, H);
	ASSERT(reg->folded);

	/* And the other way: nothing drawn, and tried again with the next picture */
	hal.refuse = true;
	draw(0xFF00FF00, W, H);
	ASSERT(reg->folded);
	ASSERT_EQ(NULL, reg->local_buf);
	hal.refuse = false;
	draw(0xFF00FF00, W, H);
	ASSERT_FALSE(reg->folded);
	ASSERT_EQ(0xFF00FF00u, hal.last);
	stop();
	PASS();
}

/* Where a refusal costs the library's region, as on Infinity6C */
TEST a_refused_fold_does_not_cost_the_next_box(void)
{
	start_on(W, H, true);
	draw(0xFF00FF00, W, H);
	hal.refuse = true;
	draw(0, W, H);
	ASSERT(hal.lost);
	ASSERT_FALSE(reg->folded);
	hal.refuse = false;
	draw(0xFF0000FF, W, H);
	ASSERT_EQ(W, hal.w);
	ASSERT_EQ(H, hal.h);
	ASSERT_EQ(0xFF0000FFu, hal.last);

	/* Once is enough */
	int resizes = hal.resizes;
	draw(0xFF00FF00, W, H);
	ASSERT_EQ(resizes, hal.resizes);
	ASSERT_EQ(0xFF00FF00u, hal.last);
	ASSERT_EQ(0, warnings);
	draw(0, W, H);
	ASSERT(reg->folded);
	stop();
	PASS();
}

TEST a_box_that_cannot_be_drawn_is_logged_once(bool picture)
{
	bool *refuse = picture ? &hal.refuse_picture : &hal.refuse;

	start(W, H);
	for (int i = 1; i <= 2; i++) {
		*refuse = true;
		for (int n = 0; n < 4; n++)
			draw(0xFF00FF00, W, H);
		ASSERT_EQ(i, warnings);
		ASSERT(reg->folded);
		*refuse = false;
		draw(0xFF00FF00, W, H);
		ASSERT_EQ(0xFF00FF00u, hal.last);
		draw(0, W, H);
	}
	stop();
	PASS();
}

/* The box goes before it could be drawn: no large region is left behind */
TEST a_refused_box_that_goes_is_folded_back(void)
{
	start_on(W, H, true);
	hal.refuse_picture = true;
	draw(0xFF00FF00, W, H);
	ASSERT_EQ(W, hal.w);
	draw(0, W, H); /* refused as well */
	ASSERT(reg->folded);
	ASSERT_EQ(NULL, reg->local_buf);
	draw(0xFF00FF00, W, H);
	hal.refuse_picture = false;
	draw(0, W, H);
	ASSERT_EQ(OSD_FOLDED_SIZE, hal.w);
	ASSERT(reg->folded);
	int resizes = hal.resizes;
	draw(0, W, H);
	ASSERT_EQ(resizes, hal.resizes);
	draw(0xFF00FF00, W, H);
	ASSERT_EQ(W, hal.w);
	ASSERT_EQ(0xFF00FF00u, hal.last);
	stop();
	PASS();
}

TEST hidden_stays_hidden_and_shown_stays_shown(void)
{
	/* On a HAL that takes the picture with the size, and on one that does not */
	for (int attr_only = 0; attr_only < 2; attr_only++) {
		start_on(W, H, attr_only);
		ASSERT_EQ(1, hal.shown);
		draw(0xFF00FF00, W, H);
		ASSERT_EQ(1, hal.shown);
		draw(0, W, H);
		ASSERT_EQ(1, hal.shown);
		ASSERT_EQ(0u, hal.last);
		ASSERT_FALSE(hal.bare);

		/* osd-show 0 */
		reg->shown = false;
		reg->want_hidden = true;
		hal.shown = 0;
		draw(0xFF00FF00, W, H);
		ASSERT_EQ(W, hal.w);
		ASSERT_EQ(0, hal.shown);
		draw(0, W, H);
		ASSERT_EQ(OSD_FOLDED_SIZE, hal.w);
		ASSERT_EQ(0, hal.shown);
		stop();
	}
	PASS();
}

TEST only_a_full_frame_overlay_outside_the_isp(void)
{
	/* A text bar over the whole width */
	start(W, 36);
	draw(0, W, 36);
	ASSERT_FALSE(reg->folded);
	ASSERT(reg->local_buf);
	stop();

	/* The ISP's OSD reads rvd's copy itself */
	start(W, H);
	ASSERT(can_fold(&st, 0, reg));
	st.use_isp_osd = true;
	ASSERT_FALSE(can_fold(&st, 0, reg));
	st.use_isp_osd = false;
	stop();
	PASS();
}

TEST the_position_goes_with_the_size(void)
{
	char key[64];

	start(W, H);
	snprintf(key, sizeof(key), "stream0_%s_pos", reg->name);
	rss_config_set_str(st.cfg, "osd", key, "bottom_right");
	draw(0xFF00FF00, W, H);
	int x = hal.x, y = hal.y;
	draw(0, W, H);
	ASSERT(hal.x > x && hal.x <= W - OSD_FOLDED_SIZE);
	ASSERT(hal.y > y && hal.y <= H - OSD_FOLDED_SIZE);
	stop();
	PASS();
}

static void producer(uint32_t w, uint32_t h)
{
	char file[64];

	snprintf(file, sizeof(file), "osd_0_%s", reg->name);
	shm = rss_osd_create(file, w, h);
}

TEST the_producer_goes_and_comes_back(void)
{
	start(W, H);
	draw(0xFF00FF00, W, H);
	ASSERT(reg->local_buf);

	/* Gone with a box on the screen */
	rss_osd_destroy(shm);
	shm = NULL;
	st.osd_retry_counter = 9; /* the staleness check */
	rvd_osd_check(&st);
	ASSERT_EQ(NULL, reg->shm);
	ASSERT(reg->folded);
	ASSERT_EQ(NULL, reg->local_buf);
	ASSERT_EQ(0u, hal.last);

	/* Back with another size, blank and then not */
	producer(800, 448);
	ASSERT(shm);
	try_open_shm(&st, 0, reg);
	ASSERT(reg->folded);
	ASSERT_EQ(NULL, reg->local_buf);
	ASSERT_EQ(OSD_FOLDED_SIZE, hal.w);
	draw(0xFF00FF00, 800, 448);
	ASSERT_FALSE(reg->folded);
	ASSERT_EQ(800, hal.w);
	ASSERT_EQ(448, hal.h);
	ASSERT_EQ(0xFF00FF00u, hal.last);
	stop();
	PASS();
}

/* With a box that was refused: no large region is left behind */
TEST the_producer_goes_after_a_refused_box(void)
{
	start(W, H);
	hal.refuse_picture = true;
	draw(0xFF00FF00, W, H);
	ASSERT_EQ(W, hal.w);
	hal.refuse_picture = false;
	rss_osd_destroy(shm);
	shm = NULL;
	st.osd_retry_counter = 9;
	rvd_osd_check(&st);
	ASSERT_EQ(NULL, reg->shm);
	ASSERT_EQ(OSD_FOLDED_SIZE, hal.w);
	stop();
	PASS();
}

/*
 * The library keeps a region of the old size, so a picture of the new one must
 * not go into it: it would read past its end. Blank, or with a box.
 */
TEST back_with_a_smaller_size_that_is_refused(bool box)
{
	uint32_t pixel = box ? 0xFF0000FF : 0;
	uint32_t w = box ? 200 : W, h = box ? 120 : H;

	start(800, 448);
	draw(0xFF00FF00, 800, 448);
	rss_osd_destroy(shm);
	producer(w, h);
	ASSERT(shm);
	hal.refuse = true;
	int pushes = hal.pushes;
	draw(pixel, w, h);
	try_open_shm(&st, 0, reg);
	draw(pixel, w, h);
	ASSERT_EQ(w, reg->width);
	ASSERT_EQ(pushes, hal.pushes);

	hal.refuse = false;
	draw(pixel, w, h);
	ASSERT_EQ(box ? 200 : OSD_FOLDED_SIZE, hal.w);
	ASSERT_EQ(pixel, hal.last);
	stop();
	PASS();
}

/* The old picture is not left standing where the new size is refused */
TEST a_refused_size_hides_the_old_picture(uint32_t w, uint32_t h, uint32_t new_w, uint32_t new_h)
{
	start(w, h);
	draw(0xFFFFFFFF, w, h);
	ASSERT_EQ(1, hal.shown);
	rss_osd_destroy(shm);
	producer(new_w, new_h);
	ASSERT(shm);
	hal.refuse = true;
	try_open_shm(&st, 0, reg);
	ASSERT_EQ(0, hal.shown);
	draw(0xFF0000FF, new_w, new_h);
	ASSERT_EQ(0, hal.shown);
	ASSERT_FALSE(hal.stale); /* not for a moment either */

	hal.refuse = false;
	draw(0xFF0000FF, new_w, new_h);
	ASSERT_EQ(1, hal.shown);
	ASSERT_EQ((int)new_w, hal.w);
	ASSERT_EQ(0xFF0000FFu, hal.last);
	stop();
	PASS();
}

TEST each_refusal_is_logged(void)
{
	start(200, 36);
	for (int i = 1; i <= 2; i++) {
		rss_osd_destroy(shm);
		producer(200 + 20 * i, 36);
		ASSERT(shm);
		hal.refuse = true;
		try_open_shm(&st, 0, reg);
		draw(0xFF0000FF, 200 + 20 * i, 36);
		ASSERT_EQ(i, warnings);

		/* its producer is back once more, and this size is taken */
		rss_osd_destroy(shm);
		producer(200, 36);
		ASSERT(shm);
		hal.refuse = false;
		try_open_shm(&st, 0, reg);
		ASSERT_EQ(200, hal.w);
	}
	stop();
	PASS();
}

/* rod draws an image once: the rescan tries its size again */
TEST an_image_comes_back_without_a_new_picture(void)
{
	start(200, 36);
	draw(0xFFFFFFFF, 200, 36);
	rss_osd_destroy(shm);
	producer(240, 40);
	ASSERT(shm);
	hal.refuse = true;
	try_open_shm(&st, 0, reg);
	draw(0xFF0000FF, 240, 40);
	try_open_shm(&st, 0, reg);
	ASSERT_EQ(0, hal.shown);

	hal.refuse = false;
	try_open_shm(&st, 0, reg);
	ASSERT_EQ(1, hal.shown);
	ASSERT_EQ(240, hal.w);
	ASSERT_EQ(0xFF0000FFu, hal.last);

	/* and a picture that fits is not pushed again */
	int pushes = hal.pushes;
	try_open_shm(&st, 0, reg);
	ASSERT_EQ(pushes, hal.pushes);
	stop();
	PASS();
}

/* Its label is shown with privacy on, whatever becomes of its size */
TEST the_privacy_label_goes_with_privacy(void)
{
	char own[sizeof(reg->name)];

	start(200, 36);
	rss_strlcpy(own, reg->name, sizeof(own));
	rss_strlcpy(reg->name, "privacy", sizeof(reg->name));
	st.privacy_handles[0] = 4; /* the stream has a cover */
	rvd_osd_set_privacy(&st, true, 0);
	ASSERT_EQ(1, hal.shown);
	reg->misfit = reg->resized = true; /* as a refused size leaves it */
	rvd_osd_set_privacy(&st, true, 0);
	ASSERT_EQ(0, hal.shown);
	rss_strlcpy(reg->name, own, sizeof(reg->name)); /* its file is called so */
	try_open_shm(&st, 0, reg);
	rss_strlcpy(reg->name, "privacy", sizeof(reg->name));
	ASSERT_FALSE(reg->resized);
	ASSERT_EQ(1, hal.shown);

	reg->misfit = reg->resized = true;
	rvd_osd_set_privacy(&st, false, 0);
	draw(0xFFFFFFFF, 200, 36);
	ASSERT_FALSE(reg->resized);
	ASSERT_EQ(0, hal.shown);
	rvd_osd_set_privacy(&st, true, 0);
	ASSERT_EQ(1, hal.shown);
	stop();
	PASS();
}

TEST a_size_refused_at_the_start_is_tried_again(void)
{
	refuse_at_start = true;
	start(200, 36);
	ASSERT_EQ(0, hal.pushes);
	hal.refuse = false;
	draw(0xFFFFFFFF, 200, 36);
	ASSERT_EQ(200, hal.w);
	ASSERT_EQ(0xFFFFFFFFu, hal.last);
	ASSERT_EQ(1, hal.shown);
	stop();
	PASS();
}

TEST a_small_overlay_is_not_folded_when_its_producer_goes(void)
{
	start(200, 36);
	draw(0xFFFFFFFF, 200, 36);
	rss_osd_destroy(shm);
	shm = NULL;
	st.osd_retry_counter = 9;
	rvd_osd_check(&st);
	ASSERT_EQ(NULL, reg->shm);
	ASSERT_FALSE(reg->folded);
	ASSERT(reg->local_buf);
	ASSERT_EQ(200, hal.w);
	ASSERT_EQ(0u, hal.last);
	stop();
	PASS();
}

SUITE(osd_fold_suite)
{
	RUN_TEST(a_blank_full_frame_overlay_takes_no_memory);
	RUN_TEST(boxes_come_and_go);
	RUN_TEST(one_pixel_anywhere_is_something_to_draw);
	RUN_TEST(the_region_stays_in_its_place);
	RUN_TEST(a_smaller_overlay_keeps_its_copy);
	RUN_TEST(a_library_that_refuses_the_size_gets_the_blank_picture);
	RUN_TEST(a_refused_fold_does_not_cost_the_next_box);
	RUN_TESTp(a_box_that_cannot_be_drawn_is_logged_once, false);
	RUN_TESTp(a_box_that_cannot_be_drawn_is_logged_once, true);
	RUN_TEST(a_refused_box_that_goes_is_folded_back);
	RUN_TEST(hidden_stays_hidden_and_shown_stays_shown);
	RUN_TEST(only_a_full_frame_overlay_outside_the_isp);
	RUN_TEST(the_position_goes_with_the_size);
	RUN_TEST(the_producer_goes_and_comes_back);
	RUN_TEST(the_producer_goes_after_a_refused_box);
	RUN_TESTp(back_with_a_smaller_size_that_is_refused, false);
	RUN_TESTp(back_with_a_smaller_size_that_is_refused, true);
	RUN_TESTp(a_refused_size_hides_the_old_picture, 200, 36, 240, 36);
	RUN_TESTp(a_refused_size_hides_the_old_picture, W, H, 800, 448);
	RUN_TEST(each_refusal_is_logged);
	RUN_TEST(an_image_comes_back_without_a_new_picture);
	RUN_TEST(the_privacy_label_goes_with_privacy);
	RUN_TEST(a_size_refused_at_the_start_is_tried_again);
	RUN_TEST(a_small_overlay_is_not_folded_when_its_producer_goes);
	rss_osd_destroy(shm);
	shm = NULL;
}
