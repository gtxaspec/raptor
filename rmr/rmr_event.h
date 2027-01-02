/*
 * rmr_event.h -- the control socket's "event" command, read into a
 * catalog event
 *
 *   {"cmd":"event","event":"alert","stream":"sub","start_us":N,
 *    "length_us":N,"value":91,"class":"person",
 *    "zone":["gate 1","drive"],"n":2}
 *
 * start_us is on the monotonic clock (rss_timestamp_us), which the
 * daemons share. CATALOG.md has the line each event becomes.
 */

#ifndef RMR_EVENT_H
#define RMR_EVENT_H

#include "rmr_catalog.h"

#include <stdint.h>

#define RMR_EVENT_EXTRAS 900 /* the extras of a line, NUL included */

/* The command's event; ev points into the two strings */
typedef struct {
	rmr_cat_event_t ev;
	char stream[64];
	char extras[RMR_EVENT_EXTRAS];
} rmr_event_t;

/* Read cmd_json. mono_us and rt_us are the monotonic and the wall clock
 * now: they turn start_us into UTC, so a clock step since the event began
 * does no harm. utc_off_s is left 0, for the caller to set. NULL, or why
 * the command is refused. */
const char *rmr_event_parse(const char *cmd_json, int64_t mono_us, int64_t rt_us, rmr_event_t *out);

#endif /* RMR_EVENT_H */
