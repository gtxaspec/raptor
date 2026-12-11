/*
 * test_image.c -- what an [image] knob starts at (rvd/rvd_image.h)
 */

#include "greatest.h"
#include "../rvd/rvd_image.h"

TEST image_parse_number_auto_and_absent(void)
{
	int v = 7;

	ASSERT(rvd_image_parse("140", &v));
	ASSERT_EQ(140, v);
	ASSERT(rvd_image_parse("-3", &v));
	ASSERT_EQ(-3, v);
	ASSERT(rvd_image_parse("0x80", &v));
	ASSERT_EQ(128, v);
	ASSERT(rvd_image_parse("auto", &v));
	ASSERT_EQ(RSS_ISP_AUTO, v);
	ASSERT(rvd_image_parse("AUTO", &v));
	ASSERT_EQ(RSS_ISP_AUTO, v);

	v = 7;
	ASSERT_FALSE(rvd_image_parse(NULL, &v));
	ASSERT_FALSE(rvd_image_parse("", &v));
	ASSERT_FALSE(rvd_image_parse("bright", &v));
	ASSERT_FALSE(rvd_image_parse("12abc", &v));
	ASSERT_EQ(7, v);
	PASS();
}

/* A number that is not an int, or INT_MIN itself, is no value: INT_MIN is
 * RSS_ISP_AUTO, and a number past it must not become auto */
TEST image_parse_refuses_numbers_outside_int(void)
{
	int v = 7;

	ASSERT_FALSE(rvd_image_parse("-2147483648", &v));
	ASSERT_FALSE(rvd_image_parse("-99999999999", &v));
	ASSERT_FALSE(rvd_image_parse("99999999999", &v));
	ASSERT_EQ(7, v);
	ASSERT(rvd_image_parse("2147483647", &v));
	ASSERT_EQ(2147483647, v);
	ASSERT(rvd_image_parse("-2147483647", &v));
	ASSERT_EQ(-2147483647, v);
	PASS();
}

/* A HAL that publishes no caps (Novatek, or Ingenic's ae_comp): an unnamed
 * knob gets what rvd always wrote, so such a camera starts as it did */
TEST image_no_caps_keeps_the_old_default(void)
{
	int v = 0;

	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(false, 0, NULL, 128, &v));
	ASSERT_EQ(128, v);
	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(false, 0, NULL, 0, &v));
	ASSERT_EQ(0, v);
	PASS();
}

/* Ingenic publishes 0..255 around 128 with no auto mode: an unnamed knob is
 * set to the neutral, which is the 128 (or 0) rvd always wrote */
TEST image_caps_without_auto_sets_the_neutral(void)
{
	rss_isp_knob_t caps = {.min = 0, .max = 255, .neutral = 128, .has_auto = false};
	rss_isp_knob_t hld = {.min = 0, .max = 255, .neutral = 0, .has_auto = false};
	int v = 0;

	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(false, 0, &caps, 128, &v));
	ASSERT_EQ(128, v);
	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(false, 0, &hld, 0, &v));
	ASSERT_EQ(0, v);
	PASS();
}

/* A knob the tuning can run itself: unnamed, it is left with the tuning --
 * the old 128 would be out of range on a 0..100 knob */
TEST image_caps_with_auto_leaves_it(void)
{
	rss_isp_knob_t caps = {.min = 0, .max = 100, .neutral = 50, .has_auto = true};
	int v = -1;

	ASSERT_EQ(RVD_IMAGE_LEAVE, rvd_image_start_value(false, 0, &caps, 128, &v));
	ASSERT_EQ(-1, v);
	PASS();
}

/* What the config names is set, auto included where the knob has it */
TEST image_named_value_is_set(void)
{
	rss_isp_knob_t caps = {.min = 0, .max = 100, .neutral = 50, .has_auto = true};
	int v = 0;

	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(true, 61, &caps, 128, &v));
	ASSERT_EQ(61, v);
	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(true, RSS_ISP_AUTO, &caps, 128, &v));
	ASSERT_EQ(RSS_ISP_AUTO, v);
	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(true, 200, NULL, 128, &v));
	ASSERT_EQ(200, v);
	PASS();
}

/* A number outside the caps is clamped to them, and said so: a setter may
 * clamp silently, or (IMP's backlight_comp) not at all. With no caps it goes
 * to the HAL as it is, as it always did */
TEST image_named_number_outside_caps_is_clamped(void)
{
	rss_isp_knob_t caps = {.min = 0, .max = 10, .neutral = 0, .has_auto = false};
	int v = -1;

	ASSERT_EQ(RVD_IMAGE_CLAMPED, rvd_image_start_value(true, 50, &caps, 0, &v));
	ASSERT_EQ(10, v);
	ASSERT_EQ(RVD_IMAGE_CLAMPED, rvd_image_start_value(true, -5, &caps, 0, &v));
	ASSERT_EQ(0, v);
	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(true, 10, &caps, 0, &v));
	ASSERT_EQ(10, v);
	ASSERT_EQ(RVD_IMAGE_SET, rvd_image_start_value(true, 300, NULL, 128, &v));
	ASSERT_EQ(300, v);
	PASS();
}

/* auto where the knob has no auto mode, or the HAL says nothing, never
 * reaches the HAL */
TEST image_named_auto_without_auto_mode(void)
{
	rss_isp_knob_t caps = {.min = 0, .max = 255, .neutral = 128, .has_auto = false};
	int v = -1;

	ASSERT_EQ(RVD_IMAGE_NO_AUTO, rvd_image_start_value(true, RSS_ISP_AUTO, &caps, 128, &v));
	ASSERT_EQ(RVD_IMAGE_NO_AUTO, rvd_image_start_value(true, RSS_ISP_AUTO, NULL, 128, &v));
	ASSERT_EQ(-1, v);
	PASS();
}

SUITE(image_suite)
{
	RUN_TEST(image_parse_number_auto_and_absent);
	RUN_TEST(image_parse_refuses_numbers_outside_int);
	RUN_TEST(image_no_caps_keeps_the_old_default);
	RUN_TEST(image_caps_without_auto_sets_the_neutral);
	RUN_TEST(image_caps_with_auto_leaves_it);
	RUN_TEST(image_named_value_is_set);
	RUN_TEST(image_named_number_outside_caps_is_clamped);
	RUN_TEST(image_named_auto_without_auto_mode);
}
