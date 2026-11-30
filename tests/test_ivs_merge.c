/*
 * test_ivs_merge.c -- [motion] merge_classes: one object boxed in pieces becomes one box
 */

#include "greatest.h"
#include "../rvd/rvd_ivs_merge.h"

#define VEH	 2
#define PERSON	 0
#define VEH_ONLY (1u << VEH)

/* A Wyze Cam v3's parked car behind a tree trunk (2026-11-30, 640x360 sub
 * stream): front half, rear half, and the weaker whole-car box. */
static const rss_rect_t front = {123, 47, 187, 109};
static const rss_rect_t rear = {184, 39, 246, 98};
static const rss_rect_t whole = {127, 37, 236, 106};

static rss_ivs_detect_result_t res;

static void add(rss_rect_t b, int cls, float conf)
{
	res.detections[res.count++] = (rss_ivs_detection_t){b, conf, cls};
}

static void reset(void)
{
	res = (rss_ivs_detect_result_t){0};
}

static bool box_is(int i, rss_rect_t b)
{
	const rss_rect_t *a = &res.detections[i].box;
	return a->p0_x == b.p0_x && a->p0_y == b.p0_y && a->p1_x == b.p1_x && a->p1_y == b.p1_y;
}

TEST merge_trunk_split_car(void)
{
	reset();
	add(rear, VEH, 0.64f);
	add(front, VEH, 0.52f);
	ASSERT_EQ(1, rvd_ivs_merge(&res, VEH_ONLY, 25));
	ASSERT_EQ(1, res.count);
	ASSERT(box_is(0, (rss_rect_t){123, 39, 246, 109}));
	ASSERT_IN_RANGE(0.64f, res.detections[0].confidence, 0.0001f);
	ASSERT_EQ(VEH, res.detections[0].class_id);
	PASS();
}

TEST merge_halves_and_whole(void)
{
	reset();
	add(rear, VEH, 0.55f);
	add(front, VEH, 0.55f);
	add(whole, VEH, 0.44f);
	ASSERT_EQ(1, rvd_ivs_merge(&res, VEH_ONLY, 25));
	ASSERT(box_is(0, (rss_rect_t){123, 37, 246, 109}));
	PASS();
}

TEST merge_off_without_class(void)
{
	reset();
	add(rear, VEH, 0.6f);
	add(front, VEH, 0.5f);
	ASSERT_EQ(2, rvd_ivs_merge(&res, 1u << PERSON, 25));
	ASSERT_EQ(2, rvd_ivs_merge(&res, 0, 25));
	PASS();
}

TEST merge_needs_same_class(void)
{
	reset();
	add(rear, VEH, 0.6f);
	add(front, PERSON, 0.5f);
	ASSERT_EQ(2, rvd_ivs_merge(&res, VEH_ONLY | (1u << PERSON), 25));
	PASS();
}

TEST merge_keeps_far_cars_apart(void)
{
	/* two cars a car's length apart on the same row */
	reset();
	add((rss_rect_t){100, 50, 180, 100}, VEH, 0.6f);
	add((rss_rect_t){260, 50, 340, 100}, VEH, 0.5f);
	ASSERT_EQ(2, rvd_ivs_merge(&res, VEH_ONLY, 25));
	PASS();
}

TEST merge_gap_limit(void)
{
	/* 10 px gap between 60 px wide boxes: 17 % */
	reset();
	add((rss_rect_t){100, 50, 159, 100}, VEH, 0.6f);
	add((rss_rect_t){170, 52, 229, 102}, VEH, 0.5f);
	ASSERT_EQ(2, rvd_ivs_merge(&res, VEH_ONLY, 10));
	ASSERT_EQ(1, rvd_ivs_merge(&res, VEH_ONLY, 25));
	ASSERT(box_is(0, (rss_rect_t){100, 50, 229, 102}));
	PASS();
}

TEST merge_not_misaligned(void)
{
	/* touching, but one sits far lower: a car on the road beside one in a drive */
	reset();
	add((rss_rect_t){100, 50, 160, 100}, VEH, 0.6f);
	add((rss_rect_t){160, 90, 220, 140}, VEH, 0.5f);
	ASSERT_EQ(2, rvd_ivs_merge(&res, VEH_ONLY, 25));
	PASS();
}

TEST merge_not_size_mismatch(void)
{
	/* a small box touching a big one, lined up at the bottom */
	reset();
	add((rss_rect_t){100, 20, 200, 120}, VEH, 0.6f);
	add((rss_rect_t){200, 90, 230, 120}, VEH, 0.5f);
	ASSERT_EQ(2, rvd_ivs_merge(&res, VEH_ONLY, 25));
	PASS();
}

TEST merge_stacked(void)
{
	/* split by a horizontal bar (a fence rail): one above the other */
	reset();
	add((rss_rect_t){100, 40, 200, 80}, VEH, 0.6f);
	add((rss_rect_t){102, 84, 198, 120}, VEH, 0.5f);
	ASSERT_EQ(1, rvd_ivs_merge(&res, VEH_ONLY, 25));
	ASSERT(box_is(0, (rss_rect_t){100, 40, 200, 120}));
	PASS();
}

TEST merge_packs_survivors(void)
{
	reset();
	add((rss_rect_t){10, 10, 30, 50}, PERSON, 0.9f);
	add(rear, VEH, 0.6f);
	add((rss_rect_t){400, 200, 420, 250}, PERSON, 0.8f);
	add(front, VEH, 0.7f);
	ASSERT_EQ(3, rvd_ivs_merge(&res, VEH_ONLY, 25));
	ASSERT_EQ(PERSON, res.detections[0].class_id);
	ASSERT_EQ(VEH, res.detections[1].class_id);
	ASSERT_EQ(PERSON, res.detections[2].class_id);
	ASSERT(box_is(1, (rss_rect_t){123, 39, 246, 109}));
	ASSERT_IN_RANGE(0.7f, res.detections[1].confidence, 0.0001f);
	ASSERT_IN_RANGE(0.8f, res.detections[2].confidence, 0.0001f);
	PASS();
}

TEST merge_count_clamped(void)
{
	/* a count past the array is clamped, never read beyond it */
	reset();
	res.count = RSS_IVS_MAX_DETECTIONS + 5;
	ASSERT_EQ(RSS_IVS_MAX_DETECTIONS, rvd_ivs_merge(&res, 0, 25));
	PASS();
}

SUITE(ivs_merge_suite)
{
	RUN_TEST(merge_trunk_split_car);
	RUN_TEST(merge_halves_and_whole);
	RUN_TEST(merge_off_without_class);
	RUN_TEST(merge_needs_same_class);
	RUN_TEST(merge_keeps_far_cars_apart);
	RUN_TEST(merge_gap_limit);
	RUN_TEST(merge_not_misaligned);
	RUN_TEST(merge_not_size_mismatch);
	RUN_TEST(merge_stacked);
	RUN_TEST(merge_packs_survivors);
	RUN_TEST(merge_count_clamped);
}
