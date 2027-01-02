/*
 * rmd_detect.c -- detected objects as events for the recordings' timeline
 */

#include "rmd_detect.h"
#include "rmd_event.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ── settings ── */

/* "x,y x,y ...", percent of the picture. False when it is not a polygon. */
static bool read_points(const char *s, rmd_zone_t *z)
{
	z->npoints = 0;
	for (;;) {
		s += strspn(s, " \t");
		if (!*s)
			return z->npoints >= 3;
		float v[2];
		for (int i = 0; i < 2; i++) {
			char *end;
			v[i] = strtof(s, &end);
			if (end == s || !(v[i] >= 0 && v[i] <= 100) || (i == 0 && *end != ','))
				return false;
			s = end + (i == 0);
		}
		if ((*s && *s != ' ' && *s != '\t') || z->npoints == RMD_DETECT_POINTS)
			return false;
		z->x[z->npoints] = v[0] / 100;
		z->y[z->npoints++] = v[1] / 100;
	}
}

/* A name or a list of names. The parser gives "key =   # comment" the
 * comment as its value: that is empty. */
static void read_names(rss_config_t *cfg, const char *key, char *buf, size_t size)
{
	const char *s = rss_config_get_str(cfg, "motion", key, "");
	if (rss_strlcpy(buf, s[0] == '#' ? "" : s, size) < size)
		return;
	/* not in the middle of a UTF-8 character */
	for (size_t n = size - 1; n && (s[n] & 0xC0) == 0x80; n--)
		buf[n - 1] = '\0';
	RSS_WARN("%s is cut to %s", key, buf);
}

static void load_zones(rmd_detect_t *d, rss_config_t *cfg)
{
	d->nzones = 0;
	for (int i = 0; i < RMD_DETECT_ZONES; i++) {
		char key[24];
		snprintf(key, sizeof(key), "zone%d", i);
		const char *points = rss_config_get_str(cfg, "motion", key, "");
		if (!points[0])
			continue;
		rmd_zone_t *z = &d->zones[d->nzones];
		if (!read_points(points, z)) {
			RSS_WARN("%s left out: it takes 3 to %d points x,y in percent", key,
				 RMD_DETECT_POINTS);
			continue;
		}
		snprintf(key, sizeof(key), "zone%d_name", i);
		read_names(cfg, key, z->name, sizeof(z->name));
		if (!z->name[0])
			snprintf(z->name, sizeof(z->name), "zone%d", i);
		snprintf(key, sizeof(key), "zone%d_alert", i);
		z->alert = rss_config_get_bool(cfg, "motion", key, false);
		d->nzones++;
	}
}

void rmd_detect_load(rmd_detect_t *d, rss_config_t *cfg)
{
	const char *algo = rss_config_get_str(cfg, "motion", "algorithm", "move");
	d->persons = strcmp(algo, "persondet") == 0;
	d->on = d->persons || strcmp(algo, "yolo") == 0 || strcmp(algo, "ring") == 0;
	if (!d->on)
		return;
	read_names(cfg, "event_classes", d->classes, sizeof(d->classes));
	read_names(cfg, "alert_classes", d->alert_classes, sizeof(d->alert_classes));
	load_zones(d, cfg);
	RSS_INFO("events: classes %s, alert to %s, %d zone(s)", d->classes[0] ? d->classes : "all",
		 d->alert_classes[0] ? d->alert_classes : "none", d->nzones);
	if (d->nzones && rss_config_get_bool(cfg, "track", "enabled", false))
		RSS_WARN("zones are places on the picture: they move with the head [track] turns");
}

/* Is the name in a list separated by commas? */
static bool listed(const char *list, const char *name)
{
	size_t len = strlen(name);
	while (*list) {
		list += strspn(list, ", \t");
		size_t n = strcspn(list, ",");
		size_t end = n;
		while (end && (list[end - 1] == ' ' || list[end - 1] == '\t'))
			end--;
		if (end == len && strncasecmp(list, name, len) == 0 && len)
			return true;
		list += n;
	}
	return false;
}

/* ── one result ── */

static bool inside(const rmd_zone_t *z, float x, float y)
{
	bool in = false;
	for (int i = 0, j = z->npoints - 1; i < z->npoints; j = i++) {
		if ((z->y[i] > y) != (z->y[j] > y) &&
		    x < (z->x[j] - z->x[i]) * (y - z->y[i]) / (z->y[j] - z->y[i]) + z->x[i])
			in = !in;
	}
	return in;
}

static double number(const cJSON *obj, const char *key)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
	return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

/* A place on the picture, as a fraction. Held off the far edge, which a
 * zone that reaches it does not contain. */
static float fraction(double v, double size)
{
	double f = v / size;
	return f > 0 ? (f < 0.9999 ? (float)f : 0.9999f) : 0;
}

/* The object's number: 0 from a detector that does not number them, and -1
 * for a box that has no number yet, as one look alone can be a false find */
static int64_t read_id(const cJSON *box)
{
	const cJSON *id = cJSON_GetObjectItemCaseSensitive(box, "id");
	if (!id)
		return 0;
	return cJSON_IsNumber(id) && id->valuedouble >= 1 && id->valuedouble <= UINT32_MAX
		       ? (int64_t)id->valuedouble
		       : -1;
}

/* The box's class, by name if it has one. A detector that numbers its objects
 * gives the object's `class` and `label` here, not those of one look: the last
 * one is the event's. False for a box that is not an object: the move
 * algorithm gives the moving part of the picture as class -1. */
static bool read_label(const rmd_detect_t *d, const cJSON *box, char *label, int size)
{
	const cJSON *class = cJSON_GetObjectItemCaseSensitive(box, "class");
	const cJSON *name = cJSON_GetObjectItemCaseSensitive(box, "label");
	if (!cJSON_IsNumber(class) || class->valueint < 0)
		return false;
	if (cJSON_IsString(name) && name->valuestring[0])
		rss_strlcpy(label, name->valuestring, size);
	else if (d->persons)
		rss_strlcpy(label, "person", size);
	else
		snprintf(label, size, "class%d", class->valueint);
	return true;
}

static bool wanted(const rmd_detect_t *d, const char *label)
{
	return d->classes[0] == '\0' || listed(d->classes, label);
}

/* ── pieces ── */

/* The class is looked at here, as an object's can change until its end */
static void push(rmd_detect_t *d, rmd_detect_event_t *ev)
{
	if (!wanted(d, ev->label))
		return;
	if (listed(d->alert_classes, ev->label))
		ev->alert = true;
	if (d->queued == RMD_DETECT_QUEUE) {
		RSS_WARN("%s event lost: %d wait for rmr", ev->label, d->queued);
		return;
	}
	d->queue[(d->first + d->queued++) % RMD_DETECT_QUEUE] = *ev;
}

bool rmd_detect_next(rmd_detect_t *d, rmd_detect_event_t *ev)
{
	if (!d->queued)
		return false;
	*ev = d->queue[d->first];
	d->first = (d->first + 1) % RMD_DETECT_QUEUE;
	d->queued--;
	return true;
}

static void close_piece(rmd_detect_t *d, int i)
{
	if (!d->piece[i].open)
		return;
	rmd_detect_event_t *ev = &d->piece[i].ev;
	ev->length_us = d->piece[i].last_us - ev->start_us;
	d->piece[i].open = false;
	if (!d->piece[i].resting)
		push(d, ev);
}

void rmd_detect_end(rmd_detect_t *d)
{
	for (int i = 0; i < RMD_DETECT_PIECES; i++)
		close_piece(d, i);
}

static void open_piece(rmd_detect_t *d, int i, uint32_t id, const char *label, int64_t start_us)
{
	d->piece[i].open = true;
	d->piece[i].resting = false;
	d->piece[i].last_us = start_us;
	d->piece[i].ev = (rmd_detect_event_t){.start_us = start_us, .id = id};
	rss_strlcpy(d->piece[i].ev.label, label, sizeof(d->piece[i].ev.label));
}

/* The piece of an object, or of a class without a number, for a result at
 * at_us, or -1 with no room */
static int piece_for(rmd_detect_t *d, uint32_t id, const char *label, int64_t at_us)
{
	int spare = -1, rest = -1;
	for (int i = 0; i < RMD_DETECT_PIECES; i++) {
		if (!d->piece[i].open) {
			if (spare < 0)
				spare = i;
			continue;
		}
		if (d->piece[i].resting &&
		    (rest < 0 || d->piece[i].last_us < d->piece[rest].last_us))
			rest = i;
		rmd_detect_event_t *ev = &d->piece[i].ev;
		if (ev->id != id || (!id && strcmp(ev->label, label) != 0))
			continue;
		/* Cut before the result is added: it belongs to the next piece */
		if (!d->piece[i].resting && at_us - ev->start_us >= RMD_DETECT_PIECE_US) {
			int64_t next = ev->start_us + RMD_DETECT_PIECE_US;
			char name[RMD_DETECT_LABEL];
			rss_strlcpy(name, ev->label, sizeof(name));
			ev->length_us = RMD_DETECT_PIECE_US;
			push(d, ev);
			open_piece(d, i, id, name, next);
		}
		return i;
	}
	/* one at rest has sent its event: the one unseen the longest makes room */
	if (spare < 0)
		spare = rest;
	if (spare >= 0) {
		open_piece(d, spare, id, label, at_us);
		d->piece[spare].still_us = 0;
	}
	return spare;
}

/* An object that rests, a parked car, does nothing more: its event is over,
 * and the next begins when it moves. True while it is at rest. */
static bool at_rest(rmd_detect_t *d, int i, bool still, const char *label, int64_t at_us)
{
	if (still) {
		if (!d->piece[i].still_us)
			d->piece[i].still_us = at_us;
		return d->piece[i].resting;
	}
	d->piece[i].still_us = 0;
	if (d->piece[i].resting)
		open_piece(d, i, d->piece[i].ev.id, label, at_us);
	return false;
}

/* The end of the events of who was still for long enough, with this result in
 * them. Their places are kept, to know them by. */
static void end_at_rest(rmd_detect_t *d, int64_t at_us)
{
	for (int i = 0; i < RMD_DETECT_PIECES; i++) {
		rmd_detect_event_t *ev = &d->piece[i].ev;
		if (!d->piece[i].open || d->piece[i].resting || d->piece[i].last_us != at_us ||
		    !d->piece[i].still_us || at_us - d->piece[i].still_us < RMD_DETECT_REST_US)
			continue;
		ev->length_us = at_us - ev->start_us;
		ev->still = true;
		push(d, ev);
		d->piece[i].resting = true;
	}
}

static void enter_zone(rmd_detect_event_t *ev, int zone)
{
	for (int i = 0; i < ev->nzones; i++) {
		if (ev->zone[i] == zone)
			return;
	}
	ev->zone[ev->nzones++] = (uint8_t)zone;
}

static void add_result(rmd_detect_t *d, const cJSON *reply, int64_t at_us)
{
	int count[RMD_DETECT_PIECES] = {0};
	double w = number(reply, "width"), h = number(reply, "height");
	const cJSON *box;
	cJSON_ArrayForEach(box, cJSON_GetObjectItemCaseSensitive(reply, "detections"))
	{
		char label[RMD_DETECT_LABEL];
		int64_t id = read_id(box);
		if (id < 0 || !read_label(d, box, label, sizeof(label)))
			continue;
		/* an object's class can still become one to note */
		if (!id && !wanted(d, label))
			continue;
		int i = piece_for(d, (uint32_t)id, label, at_us);
		if (i < 0)
			continue;
		rmd_detect_event_t *ev = &d->piece[i].ev;
		d->piece[i].last_us = at_us;
		/* of a class, another object can move */
		bool still = id && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(box, "still"));
		if (at_rest(d, i, still, label, at_us))
			continue;
		rss_strlcpy(ev->label, label, sizeof(ev->label)); /* an object's can change */
		/* two boxes with one number are one object */
		if (id || ++count[i] > ev->most)
			ev->most = id ? 1 : count[i];

		double score = number(box, "confidence") * 100 + 0.5;
		int percent = score > 0 ? (score < 100 ? (int)score : 100) : 0;
		if (percent > ev->score)
			ev->score = percent;

		if (w <= 0 || h <= 0)
			continue;
		/* where it stands: the middle of the box's lower edge */
		float x = fraction((number(box, "x0") + number(box, "x1")) / 2, w);
		float y = fraction(number(box, "y1"), h);
		for (int z = 0; z < d->nzones; z++) {
			if (!inside(&d->zones[z], x, y))
				continue;
			enter_zone(ev, z);
			if (d->zones[z].alert)
				ev->alert = true;
		}
	}
	end_at_rest(d, at_us);
}

void rmd_detect_poll(rmd_detect_t *d, int64_t now_us, const char *reply)
{
	if (now_us - d->poll_us > RMD_DETECT_GAP_US)
		rmd_detect_end(d); /* what happened meanwhile is not known */
	d->poll_us = now_us;

	cJSON *j = reply ? cJSON_Parse(reply) : NULL;
	const cJSON *ts = cJSON_GetObjectItemCaseSensitive(j, "timestamp");
	if (!cJSON_IsNumber(ts)) { /* no answer, or no detection running */
		rmd_detect_end(d);
		cJSON_Delete(j);
		return;
	}
	int64_t at_us = 0;
	if (ts->valuedouble > 0)
		at_us = ts->valuedouble < (double)now_us ? (int64_t)ts->valuedouble : now_us;

	/* Who left does before the result is added, whichever poll shows it */
	bool fresh = d->seeded && at_us > d->seen_us;
	int64_t until = fresh ? at_us : now_us;
	for (int i = 0; i < RMD_DETECT_PIECES; i++) {
		int64_t keep = d->piece[i].resting ? RMD_DETECT_KEEP_US : RMD_DETECT_JOIN_US;
		if (until - d->piece[i].last_us > keep)
			close_piece(d, i);
	}
	/* a result from before the first answer is not this rmd's */
	d->seeded = true;
	if (at_us > d->seen_us)
		d->seen_us = at_us;
	if (fresh)
		add_result(d, j, at_us);
	cJSON_Delete(j);
}

int rmd_detect_command(const rmd_detect_t *d, const rmd_detect_event_t *ev, char *buf, int size)
{
	cJSON *j = rmd_event_json(ev->alert ? "alert" : "detect", ev->start_us, ev->length_us,
				  ev->score);
	if (!j)
		return -1;
	cJSON_AddStringToObject(j, "class", ev->label);
	if (ev->id)
		cJSON_AddNumberToObject(j, "id", ev->id);
	if (ev->nzones) {
		cJSON *zone = cJSON_AddArrayToObject(j, "zone");
		for (int i = 0; i < ev->nzones; i++)
			cJSON_AddItemToArray(zone, cJSON_CreateString(d->zones[ev->zone[i]].name));
	}
	if (ev->most > 1)
		cJSON_AddNumberToObject(j, "n", ev->most);
	if (ev->still)
		cJSON_AddStringToObject(j, "end", "still");
	int ok = cJSON_PrintPreallocated(j, buf, size, 0);
	cJSON_Delete(j);
	return ok ? (int)strlen(buf) : -1;
}
