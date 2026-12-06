/*
 * rai_state.c -- rai's detection state and its control replies
 */

#include "rai_state.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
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

void rai_state_set_active(rai_state_t *s, bool active, int width, int height)
{
	pthread_mutex_lock(&s->lock);
	s->active = active;
	s->width = width;
	s->height = height;
	if (!active) {
		s->motion = false;
		s->det.count = 0;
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

cJSON *rai_state_status_json(rai_state_t *s)
{
	cJSON *r = cJSON_CreateObject();

	pthread_mutex_lock(&s->lock);
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddBoolToObject(r, "active", s->active);
	cJSON_AddBoolToObject(r, "motion", s->motion);
	cJSON_AddBoolToObject(r, "persondet", true);
	cJSON_AddNumberToObject(r, "persons", s->motion ? (double)s->det.count : 0.0);
	cJSON_AddNumberToObject(r, "timestamp", (double)s->motion_ts);
	pthread_mutex_unlock(&s->lock);
	return r;
}

cJSON *rai_state_detections_json(rai_state_t *s)
{
	rss_ivs_detect_result_t snap;
	int w, h;

	pthread_mutex_lock(&s->lock);
	if (!s->active) {
		pthread_mutex_unlock(&s->lock);
		return NULL;
	}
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
		cJSON_AddItemToArray(arr, item);
	}
	return r;
}

const char *rai_motion_key(rss_config_t *cfg, rss_config_t *model, const char *key, const char *def)
{
	const char *own = rss_config_get_str(cfg, "motion", key, NULL);
	const char *side = model ? rss_config_get_str(model, "motion", key, NULL) : NULL;

	if (own && *own)
		return own;
	if (side && *side)
		return side;
	return def;
}

int rai_parse_floats(const char *text, float *out, int max)
{
	const char *p = text;
	int n = 0;

	if (!text)
		return -1;
	while (*p == ' ')
		p++;
	if (!*p)
		return 0;
	for (;;) {
		char *end;
		float v;

		errno = 0;
		v = strtof(p, &end);
		if (end == p || errno || !isfinite(v))
			return -1;
		if (n < max)
			out[n] = v;
		n++;
		p = end;
		while (*p == ' ')
			p++;
		if (!*p)
			break;
		if (*p != ',')
			return -1;
		p++;
	}
	return n > max ? max : n;
}
