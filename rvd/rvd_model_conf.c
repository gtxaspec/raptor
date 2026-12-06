/*
 * rvd_model_conf.c -- [motion] keys of the yolo detector (see the header)
 */

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rvd_model_conf.h"

#define ANCHOR_MAX 4096.0f /* hal_yolo_init() refuses a larger one */

static const char *const anchor_key[3] = {"anchors_8", "anchors_16", "anchors_32"};

void rvd_model_conf_open(rvd_model_conf_t *mc, rss_config_t *own, const char *model)
{
	size_t len = strlen(model);

	memset(mc, 0, sizeof(*mc));
	mc->own = own;
	if (len > 4 && strcmp(model + len - 4, ".bin") == 0) {
		snprintf(mc->path, sizeof(mc->path), "%.*s.conf", (int)(len - 4), model);
		mc->side = rss_config_load(mc->path);
	}
	if (!mc->side) {
		snprintf(mc->path, sizeof(mc->path), "%s.conf", model);
		mc->side = rss_config_load(mc->path);
	}
	if (!mc->side)
		mc->path[0] = 0;
}

void rvd_model_conf_close(rvd_model_conf_t *mc)
{
	if (!mc->side)
		return;
	RSS_INFO("model conf %s: %d key(s) used, %d overridden by raptor.conf", mc->path, mc->used,
		 mc->overridden);
	rss_config_free(mc->side);
	mc->side = NULL;
}

const char *rvd_model_key(rvd_model_conf_t *mc, const char *key)
{
	const char *own = rss_config_get_str(mc->own, "motion", key, NULL);
	const char *side = mc->side ? rss_config_get_str(mc->side, "motion", key, NULL) : NULL;

	if (own && *own) {
		if (side && *side)
			mc->overridden++;
		mc->from = "raptor.conf";
		return own;
	}
	if (side && *side) {
		mc->used++;
		mc->from = mc->path;
		return side;
	}
	return NULL;
}

int rvd_model_preprocess(const char *s, rss_ivs_preprocess_t *out)
{
	if (!s || !*s || strcmp(s, "stretch") == 0)
		*out = RSS_IVS_PREPROCESS_STRETCH;
	else if (strcmp(s, "letterbox") == 0)
		*out = RSS_IVS_PREPROCESS_LETTERBOX;
	else
		return RSS_ERR;
	return RSS_OK;
}

#define WARN(mc, key, v, fmt, ...)                                                                 \
	do {                                                                                       \
		(mc)->warnings++;                                                                  \
		RSS_WARN("IVS: [motion] %s = %s (%s): " fmt, key, v, (mc)->from, ##__VA_ARGS__);   \
	} while (0)

static bool is_sep(char c)
{
	return c == ',' || c == ' ' || c == '\t';
}

/* "a, b, c" -> the first n numbers into out. Returns how many there are
 * (all of them, also past n), -1 when one is not a finite number. */
static int parse_list(const char *s, float *out, int n)
{
	int k = 0;

	for (;;) {
		while (is_sep(*s))
			s++;
		if (!*s)
			return k;
		char *end;
		float v = strtof(s, &end);
		if (end == s || !isfinite(v) || (*end && !is_sep(*end)))
			return -1;
		if (k < n)
			out[k] = v;
		k++;
		s = end;
	}
}

/* One number of percent, 0..100; anything else is left out. */
static float percent(rvd_model_conf_t *mc, const char *key, int def)
{
	const char *v = rvd_model_key(mc, key);
	float p;

	if (!v)
		return def / 100.0f;
	if (parse_list(v, &p, 1) != 1 || p < 0.0f || p > 100.0f) {
		WARN(mc, key, v, "not a percent 0..100, using %d", def);
		return def / 100.0f;
	}
	return p / 100.0f;
}

static int num_classes(rvd_model_conf_t *mc, int def)
{
	const char *v = rvd_model_key(mc, "num_classes");
	char *end;
	long n;

	if (!v)
		return def;
	n = strtol(v, &end, 10);
	if (end == v || *end || n < 1 || n > 255) {
		WARN(mc, "num_classes", v, "not a number 1..255, using %d", def);
		return def;
	}
	return (int)n;
}

/* per class, percent, in class order; missing or 0 = conf_threshold */
static void class_thresholds(rvd_model_conf_t *mc, rss_ivs_jzdl_param_t *jp)
{
	const char *key = "class_thresholds";
	const char *v = rvd_model_key(mc, key);
	float t[RSS_IVS_MAX_CLASSES];
	int k;

	if (!v)
		return;
	k = parse_list(v, t, RSS_IVS_MAX_CLASSES);
	if (k < 0) {
		WARN(mc, key, v, "not a list of numbers, left out");
		return;
	}
	if (k > RSS_IVS_MAX_CLASSES) {
		WARN(mc, key, v, "%d values, only the first %d are used", k, RSS_IVS_MAX_CLASSES);
		k = RSS_IVS_MAX_CLASSES;
	}
	for (int i = 0; i < k; i++) {
		if (t[i] < 0.0f || t[i] > 100.0f) {
			WARN(mc, key, v, "class %d: %g is not a percent 0..100, left out", i,
			     (double)t[i]);
			continue;
		}
		jp->class_threshold[i] = t[i] / 100.0f;
	}
}

/* (w, h) x 3 in model input pixels; a stride left out keeps the backend's */
static void anchors(rvd_model_conf_t *mc, rss_ivs_jzdl_param_t *jp)
{
	for (int s = 0; s < 3; s++) {
		const char *v = rvd_model_key(mc, anchor_key[s]);
		float a[6];
		int k;
		bool ok;

		if (!v)
			continue;
		k = parse_list(v, a, 6);
		ok = k == 6;
		for (int i = 0; ok && i < 6; i++)
			ok = a[i] > 0.0f && a[i] <= ANCHOR_MAX;
		if (!ok) {
			WARN(mc, anchor_key[s], v,
			     "not 6 numbers > 0 and <= %g, the backend's anchors are used",
			     (double)ANCHOR_MAX);
			continue;
		}
		memcpy(jp->anchors[s], a, sizeof(a));
	}
}

/* class_names = person, pet -> name[0..] (strings in names) */
static void class_names(rvd_model_conf_t *mc, char *names, size_t size,
			const char *name[RSS_IVS_MAX_CLASSES])
{
	const char *key = "class_names";
	const char *v = rvd_model_key(mc, key);
	size_t len;
	int k = 0;
	char *p = names;

	memset(name, 0, sizeof(*name) * RSS_IVS_MAX_CLASSES);
	names[0] = 0;
	if (!v)
		return;
	len = strlen(v);
	if (len >= size) {
		WARN(mc, key, v, "longer than %zu bytes, the names past that are left out",
		     size - 1);
		len = size - 1; /* cut at the last comma that fits: no half names */
		while (len > 0 && v[len] != ',')
			len--;
	}
	memcpy(names, v, len);
	names[len] = 0;

	while (*p) {
		char *start = p + strspn(p, " \t");
		char *comma = start + strcspn(start, ",");
		char *e = comma;
		bool more = *comma != 0;

		while (e > start && (e[-1] == ' ' || e[-1] == '\t'))
			e--;
		*e = 0;
		if (k < RSS_IVS_MAX_CLASSES)
			name[k] = *start ? start : NULL;
		k++;
		if (!more)
			break;
		p = comma + 1;
	}
	if (k > RSS_IVS_MAX_CLASSES)
		WARN(mc, key, v, "%d names, only the first %d are used", k, RSS_IVS_MAX_CLASSES);
}

int rvd_model_keys(rvd_model_conf_t *mc, rss_ivs_jzdl_param_t *jp, char *names, size_t size,
		   const char *name[RSS_IVS_MAX_CLASSES])
{
	const char *pre;

	jp->num_classes = num_classes(mc, 4);
	jp->conf_threshold = percent(mc, "conf_threshold", 40);
	jp->nms_threshold = percent(mc, "nms_threshold", 50);
	memset(jp->class_threshold, 0, sizeof(jp->class_threshold));
	memset(jp->anchors, 0, sizeof(jp->anchors));
	class_thresholds(mc, jp);
	anchors(mc, jp);
	class_names(mc, names, size, name);

	pre = rvd_model_key(mc, "preprocess");
	if (rvd_model_preprocess(pre, &jp->preprocess) != RSS_OK) {
		RSS_ERROR("IVS: [motion] preprocess = %s (%s): not stretch or letterbox", pre,
			  mc->from);
		return RSS_ERR;
	}
	return RSS_OK;
}
