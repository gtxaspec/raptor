/*
 * rmr_event.c -- the control socket's "event" command, read into a
 * catalog event
 */

#include "rmr_event.h"

#include <rss_common.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define MAX_ZONES    16
#define MAX_STRENGTH 60		      /* values in s */
#define MAX_STEP_MS  60000	      /* between two of them */
#define MAX_AHEAD_US 1000000	      /* an event's end past now: the clocks are one, a rounding */
#define MAX_JSON_INT 9007199254740992 /* past 2^53 a JSON number is not exact */

/* A whole number in [min, max] */
static bool get_int(const cJSON *v, int64_t min, int64_t max, int64_t *out)
{
	if (!cJSON_IsNumber(v) || !(v->valuedouble >= (double)min) ||
	    !(v->valuedouble <= (double)max) || v->valuedouble != (double)(int64_t)v->valuedouble)
		return false;
	*out = (int64_t)v->valuedouble;
	return true;
}

/* Appends to the extras; false when they are full */
__attribute__((format(printf, 2, 3))) static bool add(rmr_event_t *e, const char *fmt, ...)
{
	size_t n = strlen(e->extras);
	va_list ap;
	va_start(ap, fmt);
	int l = vsnprintf(e->extras + n, sizeof(e->extras) - n, fmt, ap);
	va_end(ap);
	return l >= 0 && (size_t)l < sizeof(e->extras) - n;
}

/* A name, with what a line cannot hold as %XX */
static bool add_name(rmr_event_t *e, const char *s)
{
	for (; *s; s++) {
		unsigned char ch = (unsigned char)*s;
		bool plain = ch > ' ' && ch != 0x7f && ch != '%' && ch != ',' && ch != ';';
		if (!add(e, plain ? "%c" : "%%%02X", ch))
			return false;
	}
	return true;
}

static const char *read_object(const cJSON *j, rmr_event_t *out)
{
	const cJSON *class = cJSON_GetObjectItemCaseSensitive(j, "class");
	if (!cJSON_IsString(class) || !class->valuestring[0])
		return "missing class";
	if (!add(out, "class=") || !add_name(out, class->valuestring))
		return "too long";

	const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "id");
	int64_t number;
	if (id && !get_int(id, 1, UINT32_MAX, &number))
		return "bad id";
	if (id && !add(out, " id=%u", (unsigned)number))
		return "too long";

	const cJSON *zone = cJSON_GetObjectItemCaseSensitive(j, "zone");
	if (zone && !cJSON_IsArray(zone))
		return "bad zone";
	int zones = cJSON_GetArraySize(zone);
	if (zones > MAX_ZONES)
		return "too many zones";
	for (int i = 0; i < zones; i++) {
		const cJSON *z = cJSON_GetArrayItem(zone, i);
		if (!cJSON_IsString(z) || !z->valuestring[0])
			return "bad zone";
		if (!add(out, i ? "," : " zone=") || !add_name(out, z->valuestring))
			return "too long";
	}

	const cJSON *n = cJSON_GetObjectItemCaseSensitive(j, "n");
	int64_t count = 1;
	if (n && !get_int(n, 1, 1000, &count))
		return "bad n";
	if (count > 1 && !add(out, " n=%d", (int)count))
		return "too long";

	const cJSON *end = cJSON_GetObjectItemCaseSensitive(j, "end");
	if (end && !(cJSON_IsString(end) && strcmp(end->valuestring, "still") == 0))
		return "bad end";
	if (end && !add(out, " end=still"))
		return "too long";
	return NULL;
}

static const char *read_strength(const cJSON *j, rmr_event_t *out)
{
	const cJSON *step = cJSON_GetObjectItemCaseSensitive(j, "step");
	const cJSON *s = cJSON_GetObjectItemCaseSensitive(j, "s");
	int64_t ms;
	if (!step && !s)
		return NULL;
	int count = cJSON_IsArray(s) ? cJSON_GetArraySize(s) : 0;
	if (!get_int(step, 1, MAX_STEP_MS, &ms) || count < 1 || count > MAX_STRENGTH ||
	    (count - 1) * ms * 1000 > out->ev.length_us) /* one begins past the end */
		return "bad step or s";
	if (!add(out, "step=%d s=", (int)ms))
		return "too long";
	const cJSON *v;
	bool first = true;
	cJSON_ArrayForEach(v, s)
	{
		int64_t strength;
		if (!get_int(v, 0, 100, &strength))
			return "bad step or s";
		if (!add(out, first ? "%d" : ",%d", (int)strength))
			return "too long";
		first = false;
	}
	return NULL;
}

static const char *read_event(const cJSON *j, int64_t mono_us, int64_t rt_us, rmr_event_t *out)
{
	const cJSON *event = cJSON_GetObjectItemCaseSensitive(j, "event");
	const cJSON *stream = cJSON_GetObjectItemCaseSensitive(j, "stream");
	int kind = cJSON_IsString(event) ? rmr_cat_event_kind(event->valuestring) : -1;
	if (kind < 0)
		return "unknown event";
	if (!cJSON_IsString(stream) || !stream->valuestring[0] ||
	    strlen(stream->valuestring) >= sizeof(out->stream))
		return "bad stream";
	snprintf(out->stream, sizeof(out->stream), "%s", stream->valuestring);

	int64_t start, length, value;
	if (!get_int(cJSON_GetObjectItemCaseSensitive(j, "start_us"), 0, MAX_JSON_INT, &start) ||
	    !get_int(cJSON_GetObjectItemCaseSensitive(j, "length_us"), 0, MAX_JSON_INT, &length) ||
	    start + length > mono_us + MAX_AHEAD_US)
		return "bad start_us or length_us";
	if (!get_int(cJSON_GetObjectItemCaseSensitive(j, "value"), INT32_MIN, INT32_MAX, &value))
		return "bad value";

	out->ev = (rmr_cat_event_t){
		.kind = (rmr_cat_ev_kind_t)kind,
		.stream = out->stream,
		.start_us = rt_us - (mono_us - start),
		.length_us = length,
		.value = (int)value,
		.extras = out->extras,
	};
	switch (out->ev.kind) {
	case RMR_CAT_EV_DETECT:
	case RMR_CAT_EV_ALERT:
		return read_object(j, out);
	case RMR_CAT_EV_MOTION:
		return read_strength(j, out);
	case RMR_CAT_EV_SOUND:
		break;
	}
	return NULL;
}

const char *rmr_event_parse(const char *cmd_json, int64_t mono_us, int64_t rt_us, rmr_event_t *out)
{
	memset(out, 0, sizeof(*out));
	cJSON *j = cJSON_Parse(cmd_json);
	const char *why = j ? read_event(j, mono_us, rt_us, out) : "bad JSON";
	cJSON_Delete(j);
	return why;
}
