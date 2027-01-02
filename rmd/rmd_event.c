/*
 * rmd_event.c -- motion as events for the recordings' timeline
 */

#include "rmd_event.h"

#include <string.h>

static void open_piece(rmd_motion_t *m, int64_t start_us)
{
	m->open = true;
	m->last_us = start_us;
	m->ev = (rmd_event_t){.start_us = start_us};
}

static void emit(rmd_motion_t *m, int64_t length_us)
{
	rmd_event_t *ev = &m->ev;
	ev->length_us = length_us;
	/* up to the step the last motion is in */
	ev->nsteps = (int)(length_us / RMD_EVENT_STEP_US) + 1;
	if (ev->nsteps > RMD_EVENT_STEPS)
		ev->nsteps = RMD_EVENT_STEPS;
	m->emit(m->user, ev);
}

static void mark(rmd_motion_t *m, int64_t at_us, int strength)
{
	int64_t i = (at_us - m->ev.start_us) / RMD_EVENT_STEP_US;
	if (i >= 0 && i < RMD_EVENT_STEPS && strength > m->ev.strength[i])
		m->ev.strength[i] = (uint8_t)strength;
	if (strength > m->ev.peak)
		m->ev.peak = strength;
}

void rmd_motion_end(rmd_motion_t *m)
{
	/* With no zone seen to move there is nothing to say */
	if (m->open && m->ev.peak > 0)
		emit(m, m->last_us - m->ev.start_us);
	m->open = false;
}

void rmd_motion_poll(rmd_motion_t *m, int64_t now_us, int strength, int64_t motion_us)
{
	if (motion_us > now_us)
		motion_us = now_us;
	if (m->open && now_us - m->poll_us > RMD_EVENT_GAP_US)
		rmd_motion_end(m); /* what happened meanwhile is not known */
	m->poll_us = now_us;
	if (strength < 0) { /* no answer, or nothing measured */
		rmd_motion_end(m);
		return;
	}
	/* motion from before the first answer is not this rmd's */
	bool moved = m->seeded && motion_us > m->seen_us;
	m->seeded = true;
	if (motion_us > m->seen_us)
		m->seen_us = motion_us;
	if (!moved) {
		if (now_us - m->last_us > RMD_EVENT_JOIN_US)
			rmd_motion_end(m);
		return;
	}
	if (m->open && motion_us - m->last_us > RMD_EVENT_JOIN_US)
		rmd_motion_end(m); /* no poll fell between the two */
	if (strength > 100)
		strength = 100;
	if (!m->open)
		open_piece(m, motion_us);
	/* Cut before the new motion is added: it belongs to the next piece */
	while (motion_us - m->ev.start_us >= RMD_EVENT_PIECE_US) {
		int64_t next = m->ev.start_us + RMD_EVENT_PIECE_US;
		emit(m, RMD_EVENT_PIECE_US);
		open_piece(m, next);
	}
	m->last_us = motion_us;
	mark(m, motion_us, strength);
}

cJSON *rmd_event_json(const char *event, int64_t start_us, int64_t length_us, int value)
{
	cJSON *j = cJSON_CreateObject();
	if (!j)
		return NULL;
	cJSON_AddStringToObject(j, "cmd", "event");
	cJSON_AddStringToObject(j, "event", event);
	cJSON_AddStringToObject(j, "stream", "sub"); /* the stream the detectors watch */
	cJSON_AddNumberToObject(j, "start_us", (double)start_us);
	cJSON_AddNumberToObject(j, "length_us", (double)length_us);
	cJSON_AddNumberToObject(j, "value", value);
	return j;
}

int rmd_event_command(const rmd_event_t *ev, char *buf, int size)
{
	cJSON *j = rmd_event_json("motion", ev->start_us, ev->length_us, ev->peak);
	if (!j)
		return -1;
	cJSON_AddNumberToObject(j, "step", RMD_EVENT_STEP_US / 1000);
	cJSON *s = cJSON_AddArrayToObject(j, "s");
	for (int i = 0; i < ev->nsteps; i++)
		cJSON_AddItemToArray(s, cJSON_CreateNumber(ev->strength[i]));
	int ok = cJSON_PrintPreallocated(j, buf, size, 0);
	cJSON_Delete(j);
	return ok ? (int)strlen(buf) : -1;
}
