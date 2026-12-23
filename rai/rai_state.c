/*
 * rai_state.c -- rai's detection state and its control replies
 */

#include "rai_state.h"

#include <string.h>

void rai_state_init(rai_state_t *s)
{
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
}

void rai_state_destroy(rai_state_t *s)
{
	pthread_mutex_destroy(&s->lock);
}

/* The longest gap between two runs a detection is held over */
#define RAI_GAP_MAX_US 10000000

/* Nothing detected for the hold and one more run: the runs have stopped. A slow
 * model, or a long detect_interval_ms, has its own time between runs. Locked. */
static void expire(rai_state_t *s, int64_t now_us)
{
	if (s->motion && now_us - s->motion_ts > RAI_HOLD_US + s->gap_us) {
		s->motion = false;
		s->det.count = 0;
	}
}

void rai_state_set_active(rai_state_t *s, bool active, int width, int height)
{
	pthread_mutex_lock(&s->lock);
	s->active = active;
	s->width = width;
	s->height = height;
	if (!active) {
		s->motion = false;
		s->det.count = 0;
		s->run_ts = 0;
	}
	pthread_mutex_unlock(&s->lock);
}

void rai_state_update(rai_state_t *s, const rss_ivs_detect_result_t *r, int64_t now_us,
		      double run_ms)
{
	pthread_mutex_lock(&s->lock);
	s->runs++;
	s->last_ms = run_ms;
	s->sum_ms += run_ms;
	s->gap_us = s->run_ts ? now_us - s->run_ts : (int64_t)(run_ms * 1000);
	if (s->gap_us > RAI_GAP_MAX_US)
		s->gap_us = RAI_GAP_MAX_US;
	s->run_ts = now_us;
	if (r->count > 0) {
		s->motion = true;
		s->motion_ts = now_us;
		s->det = *r;
		s->det.timestamp = now_us;
	} else if (s->motion && now_us - s->motion_ts > RAI_HOLD_US) {
		s->motion = false;
		s->det.count = 0;
	}
	pthread_mutex_unlock(&s->lock);
}

cJSON *rai_state_status_json(rai_state_t *s, int64_t now_us)
{
	cJSON *r = cJSON_CreateObject();

	pthread_mutex_lock(&s->lock);
	expire(s, now_us);
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddBoolToObject(r, "active", s->active);
	cJSON_AddBoolToObject(r, "motion", s->motion);
	cJSON_AddBoolToObject(r, "persondet", true);
	cJSON_AddNumberToObject(r, "persons", s->motion ? (double)s->det.count : 0.0);
	cJSON_AddNumberToObject(r, "timestamp", (double)s->motion_ts);
	pthread_mutex_unlock(&s->lock);
	return r;
}

cJSON *rai_state_detections_json(rai_state_t *s, int64_t now_us)
{
	rss_ivs_detect_result_t snap;
	int w, h;

	pthread_mutex_lock(&s->lock);
	if (!s->active) {
		pthread_mutex_unlock(&s->lock);
		return NULL;
	}
	expire(s, now_us);
	snap = s->det;
	w = s->width;
	h = s->height;
	pthread_mutex_unlock(&s->lock);

	cJSON *r = cJSON_CreateObject();
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddNumberToObject(r, "count", (double)snap.count);
	cJSON_AddNumberToObject(r, "width", (double)w);
	cJSON_AddNumberToObject(r, "height", (double)h);
	cJSON_AddNumberToObject(r, "timestamp", (double)snap.timestamp);
	cJSON *arr = cJSON_AddArrayToObject(r, "detections");
	for (int i = 0; i < snap.count && i < RSS_IVS_MAX_DETECTIONS; i++) {
		const rss_ivs_detection_t *d = &snap.detections[i];
		cJSON *item = cJSON_CreateObject();

		cJSON_AddNumberToObject(item, "x0", (double)d->box.p0_x);
		cJSON_AddNumberToObject(item, "y0", (double)d->box.p0_y);
		cJSON_AddNumberToObject(item, "x1", (double)d->box.p1_x);
		cJSON_AddNumberToObject(item, "y1", (double)d->box.p1_y);
		cJSON_AddNumberToObject(item, "confidence", (double)d->confidence);
		cJSON_AddNumberToObject(item, "class", (double)d->class_id);
		if (s->label && d->class_id >= 0 && d->class_id < RSS_IVS_MAX_CLASSES &&
		    s->label[d->class_id])
			cJSON_AddStringToObject(item, "label", s->label[d->class_id]);
		cJSON_AddItemToArray(arr, item);
	}
	return r;
}
