/*
 * test_rai.c -- rai's detection state: rvd's replies and hold
 */

#include <stdio.h>
#include <stdlib.h>

#include "greatest.h"
#include "../rai/rai_state.h"

static rss_ivs_detect_result_t one_box(int cls, float conf)
{
	rss_ivs_detect_result_t r = {0};

	r.count = 1;
	r.detections[0].box = (rss_rect_t){10, 20, 110, 220};
	r.detections[0].confidence = conf;
	r.detections[0].class_id = cls;
	return r;
}

static double num(cJSON *o, const char *k)
{
	cJSON *v = cJSON_GetObjectItem(o, k);
	return cJSON_IsNumber(v) ? v->valuedouble : -12345.0;
}

TEST rai_not_active_reports_nothing(void)
{
	rai_state_t s;
	rai_state_init(&s);

	cJSON *st = rai_state_status_json(&s);
	ASSERT(cJSON_IsFalse(cJSON_GetObjectItem(st, "active")));
	ASSERT(cJSON_IsFalse(cJSON_GetObjectItem(st, "motion")));
	ASSERT_EQ(0, (int)num(st, "persons"));
	cJSON_Delete(st);
	/* the caller answers "ivs not active", as rvd does */
	ASSERT_EQ(NULL, rai_state_detections_json(&s));
	rai_state_destroy(&s);
	PASS();
}

/* the fields and values of rvd's ivs-detections reply */
TEST rai_detections_as_rvd(void)
{
	rai_state_t s;
	rss_ivs_detect_result_t r = one_box(2, 0.75f);
	rai_state_init(&s);
	rai_state_set_active(&s, true, 640, 360);
	rai_state_update(&s, &r, 5000000, 50.0);

	cJSON *d = rai_state_detections_json(&s);
	ASSERT(d != NULL);
	ASSERT_STR_EQ("ok", cJSON_GetObjectItem(d, "status")->valuestring);
	ASSERT_EQ(1, (int)num(d, "count"));
	ASSERT_EQ(640, (int)num(d, "width"));
	ASSERT_EQ(360, (int)num(d, "height"));
	ASSERT_EQ(5000000, (long)num(d, "timestamp"));
	cJSON *box = cJSON_GetArrayItem(cJSON_GetObjectItem(d, "detections"), 0);
	ASSERT(box != NULL);
	ASSERT_EQ(10, (int)num(box, "x0"));
	ASSERT_EQ(20, (int)num(box, "y0"));
	ASSERT_EQ(110, (int)num(box, "x1"));
	ASSERT_EQ(220, (int)num(box, "y1"));
	ASSERT_IN_RANGE(0.75, num(box, "confidence"), 1e-6);
	ASSERT_EQ(2, (int)num(box, "class"));
	cJSON_Delete(d);

	cJSON *st = rai_state_status_json(&s);
	ASSERT(cJSON_IsTrue(cJSON_GetObjectItem(st, "active")));
	ASSERT(cJSON_IsTrue(cJSON_GetObjectItem(st, "motion")));
	ASSERT(cJSON_IsTrue(cJSON_GetObjectItem(st, "persondet")));
	ASSERT_EQ(1, (int)num(st, "persons"));
	ASSERT_EQ(5000000, (long)num(st, "timestamp"));
	cJSON_Delete(st);
	rai_state_destroy(&s);
	PASS();
}

/* rvd's hold: an empty run clears the detections only 2 s after the last positive one */
TEST rai_holds_detections_for_two_seconds(void)
{
	rai_state_t s;
	rss_ivs_detect_result_t pos = one_box(0, 0.9f), none = {0};
	rai_state_init(&s);
	rai_state_set_active(&s, true, 640, 360);

	rai_state_update(&s, &pos, 1000000, 10.0);
	rai_state_update(&s, &none, 2500000, 10.0);
	rai_state_update(&s, &none, 3000000, 10.0); /* exactly 2 s: still held */
	ASSERT(s.motion);
	ASSERT_EQ(1, s.det.count);
	rai_state_update(&s, &none, 3000001, 10.0);
	ASSERT_FALSE(s.motion);
	ASSERT_EQ(0, s.det.count);
	ASSERT_EQ(4, (int)s.runs);
	ASSERT_IN_RANGE(40.0, s.sum_ms, 1e-9);
	rai_state_destroy(&s);
	PASS();
}

/* the ring going away (rvd restarted): inactive, nothing held */
TEST rai_inactive_drops_detections(void)
{
	rai_state_t s;
	rss_ivs_detect_result_t pos = one_box(0, 0.9f);
	rai_state_init(&s);
	rai_state_set_active(&s, true, 640, 360);
	rai_state_update(&s, &pos, 1000000, 10.0);
	rai_state_set_active(&s, false, 0, 0);
	ASSERT_FALSE(s.motion);
	ASSERT_EQ(0, s.det.count);
	ASSERT_EQ(NULL, rai_state_detections_json(&s));
	rai_state_destroy(&s);
	PASS();
}

/* class labels as rvd gives them ([motion] class_names): only for a named class */
TEST rai_detections_carry_labels(void)
{
	static const char *const label[RSS_IVS_MAX_CLASSES] = {"person", NULL, "vehicle"};
	rai_state_t s;
	rss_ivs_detect_result_t r = {0};

	rai_state_init(&s);
	s.label = label;
	rai_state_set_active(&s, true, 640, 360);
	r.count = 3;
	r.detections[0].class_id = 0;
	r.detections[1].class_id = 1;
	r.detections[2].class_id = 2;
	rai_state_update(&s, &r, 1000000, 10.0);
	cJSON *j = rai_state_detections_json(&s);
	cJSON *arr = cJSON_GetObjectItem(j, "detections");
	ASSERT_EQ(3, cJSON_GetArraySize(arr));
	ASSERT_STR_EQ("person", cJSON_GetStringValue(
					cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 0), "label")));
	ASSERT_EQ(NULL, cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 1), "label"));
	ASSERT_STR_EQ("vehicle", cJSON_GetStringValue(
					 cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 2), "label")));
	cJSON_Delete(j);
	rai_state_destroy(&s);
	PASS();
}

SUITE(rai_suite)
{
	RUN_TEST(rai_not_active_reports_nothing);
	RUN_TEST(rai_detections_as_rvd);
	RUN_TEST(rai_holds_detections_for_two_seconds);
	RUN_TEST(rai_inactive_drops_detections);
	RUN_TEST(rai_detections_carry_labels);
}
