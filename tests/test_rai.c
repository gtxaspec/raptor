/*
 * test_rai.c -- rai's detection state: rvd's replies and hold, and the config lists
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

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

TEST rai_parse_floats_lists(void)
{
	float v[6];

	ASSERT_EQ(3, rai_parse_floats("40,30,40", v, 6));
	ASSERT_IN_RANGE(30.0f, v[1], 1e-6f);
	ASSERT_EQ(6, rai_parse_floats(" 10, 13 ,16,30, 33,23 ", v, 6));
	ASSERT_IN_RANGE(23.0f, v[5], 1e-6f);
	ASSERT_EQ(0, rai_parse_floats("", v, 6));
	ASSERT_EQ(0, rai_parse_floats("   ", v, 6));
	ASSERT_EQ(-1, rai_parse_floats("a,b", v, 6));
	ASSERT_EQ(-1, rai_parse_floats("1,,2", v, 6));
	ASSERT_EQ(-1, rai_parse_floats("1,2,", v, 6));
	ASSERT_EQ(-1, rai_parse_floats("1e999", v, 6));
	ASSERT_EQ(-1, rai_parse_floats(NULL, v, 6));
	/* more numbers than room: the first max are kept */
	ASSERT_EQ(2, rai_parse_floats("1,2,3", v, 2));
	ASSERT_IN_RANGE(2.0f, v[1], 1e-6f);
	PASS();
}

static rss_config_t *conf_of(const char *text)
{
	char path[] = "/tmp/rai_conf_XXXXXX";
	int fd = mkstemp(path);
	rss_config_t *c;

	if (fd < 0)
		return NULL;
	if (write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
		close(fd);
		unlink(path);
		return NULL;
	}
	close(fd);
	c = rss_config_load(path);
	unlink(path);
	return c;
}

/* raptor.conf wins; an empty value there falls through to the model's conf;
 * then the default. (The camera's web UI writes empty fields.) */
TEST rai_motion_key_raptor_then_model_then_default(void)
{
	rss_config_t *cfg = conf_of("[motion]\nnum_classes =\nconf_threshold = 55\n");
	rss_config_t *mc = conf_of("[motion]\nnum_classes = 3\nconf_threshold = 40\n"
				   "class_thresholds = 40,30,40\n");

	ASSERT(cfg && mc);
	ASSERT_STR_EQ("3", rai_motion_key(cfg, mc, "num_classes", "4"));
	ASSERT_STR_EQ("55", rai_motion_key(cfg, mc, "conf_threshold", "40"));
	ASSERT_STR_EQ("40,30,40", rai_motion_key(cfg, mc, "class_thresholds", ""));
	ASSERT_STR_EQ("50", rai_motion_key(cfg, mc, "nms_threshold", "50"));
	/* no model conf: raptor.conf, else the default */
	ASSERT_STR_EQ("4", rai_motion_key(cfg, NULL, "num_classes", "4"));
	ASSERT_STR_EQ("55", rai_motion_key(cfg, NULL, "conf_threshold", "40"));
	rss_config_free(mc);
	rss_config_free(cfg);
	PASS();
}

SUITE(rai_suite)
{
	RUN_TEST(rai_not_active_reports_nothing);
	RUN_TEST(rai_detections_as_rvd);
	RUN_TEST(rai_holds_detections_for_two_seconds);
	RUN_TEST(rai_inactive_drops_detections);
	RUN_TEST(rai_parse_floats_lists);
	RUN_TEST(rai_motion_key_raptor_then_model_then_default);
}
