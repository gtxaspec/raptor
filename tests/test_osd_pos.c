#include "greatest.h"
#include "rvd_osd_pos.h"
#include "../rod/rod_canvas.h"

static const char *const named[] = {
	"top_left",	"top_center",  "top_right",    "bottom_left", "bottom_center",
	"bottom_right", "left_center", "right_center", "center",      "nowhere",
};

#define N_NAMED (int)(sizeof(named) / sizeof(named[0]))

TEST rod_ignores_disabled_sub_rotation_on_the_next_sensor(void)
{
	rss_config_t *cfg = rss_config_load("/dev/null");
	ASSERT(cfg != NULL);
	rss_config_set_int(cfg, "stream1", "rotation", 90);

	uint32_t sub_w = 0, sub_h = 0, main_w = 0, main_h = 0;
	rod_region_size(640, 360, rod_canvas_rotation(cfg, 1), true, &sub_w, &sub_h);
	/* Disable the sub stream but leave its rotation key in place. Now
	 * sensor1_stream0 occupies the same slot in ROD's packed list. */
	rss_config_set_bool(cfg, "stream1", "enabled", false);
	rod_region_size(1280, 720, rod_canvas_rotation(cfg, 1), true, &main_w, &main_h);
	rss_config_free(cfg);

	ASSERT_EQ(360u, sub_w);
	ASSERT_EQ(640u, sub_h);
	ASSERT_EQ(1280u, main_w);
	ASSERT_EQ(720u, main_h);
	PASS();
}

TEST rod_sizes_regions_on_the_rotated_canvas(void)
{
	uint32_t w = 0, h = 0;
	rod_region_size(640, 360, "90", true, &w, &h);
	ASSERT_EQ(360u, w);
	ASSERT_EQ(640u, h);

	/* A wide text bitmap clips against the output width, not the source. */
	w = 1400;
	h = 48;
	rod_region_size(1920, 1080, "270", false, &w, &h);
	ASSERT_EQ(1080u, w);
	ASSERT_EQ(48u, h);

	rod_region_size(640, 360, "0", true, &w, &h);
	ASSERT_EQ(640u, w);
	ASSERT_EQ(360u, h);
	PASS();
}

TEST a_full_frame_overlay_sits_at_the_origin(void)
{
	/* ROD's detection overlay: 640x360 on a 640x360 sub stream, "0,0".
	 * Held to the margin it would start at (10,10) and end 10 pixels
	 * past the right and bottom edges. */
	int x = -1, y = -1;

	rvd_osd_calc_position(640, 360, 640, 360, "0,0", &x, &y);
	ASSERT_EQ(0, x);
	ASSERT_EQ(0, y);
	PASS();
}

TEST a_region_that_fits_keeps_the_margin(void)
{
	int x = -1, y = -1;

	rvd_osd_calc_position(1920, 1080, 200, 36, "top_left", &x, &y);
	ASSERT_EQ(OSD_MARGIN, x);
	ASSERT_EQ(OSD_MARGIN, y);
	rvd_osd_calc_position(1920, 1080, 200, 36, "bottom_right", &x, &y);
	ASSERT_EQ(1920 - 200 - OSD_MARGIN, x);
	ASSERT_EQ(1080 - 36 - OSD_MARGIN, y);
	rvd_osd_calc_position(1920, 1080, 200, 36, "-50,5000", &x, &y);
	ASSERT_EQ(OSD_MARGIN, x);
	ASSERT_EQ(1080 - 36 - OSD_MARGIN, y);
	PASS();
}

TEST the_margin_is_dropped_only_on_the_axis_that_cannot_hold_it(void)
{
	/* Full height, a third of the width: x keeps its margin. */
	int x = -1, y = -1;

	rvd_osd_calc_position(640, 360, 200, 360, "bottom_right", &x, &y);
	ASSERT_EQ(640 - 200 - OSD_MARGIN, x);
	ASSERT_EQ(0, y);
	PASS();
}

TEST every_region_that_fits_the_frame_lies_inside_it(void)
{
	/* Every named position, every size up to the frame on both axes,
	 * including the widths within 2 * OSD_MARGIN of the frame's. */
	static const int sizes[] = {2, 36, 100, 619, 620, 621, 630, 638, 639, 640};
	const int sw = 640, sh = 360;

	for (int p = 0; p < N_NAMED; p++) {
		for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			for (unsigned j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++) {
				int rw = sizes[i], rh = sizes[j] * sh / sw;
				int x = -1, y = -1;

				rvd_osd_calc_position(sw, sh, rw, rh, named[p], &x, &y);
				ASSERT_GTEm(named[p], x, 0);
				ASSERT_GTEm(named[p], y, 0);
				ASSERT_LTEm(named[p], x + rw, sw);
				ASSERT_LTEm(named[p], y + rh, sh);
				ASSERT_EQm("x is even", 0, x & 1);
				ASSERT_EQm("y is even", 0, y & 1);
			}
		}
	}
	PASS();
}

SUITE(osd_pos_suite)
{
	RUN_TEST(rod_ignores_disabled_sub_rotation_on_the_next_sensor);
	RUN_TEST(rod_sizes_regions_on_the_rotated_canvas);
	RUN_TEST(a_full_frame_overlay_sits_at_the_origin);
	RUN_TEST(a_region_that_fits_keeps_the_margin);
	RUN_TEST(the_margin_is_dropped_only_on_the_axis_that_cannot_hold_it);
	RUN_TEST(every_region_that_fits_the_frame_lies_inside_it);
}
