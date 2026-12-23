/*
 * rmd_event.h -- motion as events for the recordings' timeline: when it
 * began, how long it lasted, how strong it was
 */

#ifndef RMD_EVENT_H
#define RMD_EVENT_H

#include <rss_common.h>

#include <stdbool.h>
#include <stdint.h>

#define RMD_EVENT_PIECE_US 60000000 /* a longer motion is cut into pieces */
#define RMD_EVENT_STEP_US  2000000  /* one strength for each */
#define RMD_EVENT_STEPS	   (RMD_EVENT_PIECE_US / RMD_EVENT_STEP_US)
#define RMD_EVENT_GAP_US   10000000 /* polls this far apart are not one motion */
#define RMD_EVENT_JOIN_US  10000000 /* motion again within this is the same event */

/* A motion, or a piece of one. Times are rss_timestamp_us(). */
typedef struct {
	int64_t start_us;
	int64_t length_us;
	int peak;			   /* percent */
	int nsteps;			   /* used in strength */
	uint8_t strength[RMD_EVENT_STEPS]; /* the highest seen in each step */
} rmd_event_t;

typedef void (*rmd_event_fn)(void *user, const rmd_event_t *ev);

typedef struct {
	bool open;
	int64_t last_us; /* the newest motion in ev */
	bool seeded;	 /* a poll has given seen_us */
	int64_t seen_us; /* the newest motion of any poll */
	int64_t poll_us;
	rmd_event_t ev;
	rmd_event_fn emit;
	void *user;
} rmd_motion_t;

/* One poll: the time of the last motion rvd saw, and its strength in
 * percent, or -1 when the detector does not measure it (then there is no
 * motion event). A time later than the last poll's is motion, held by rvd
 * or not, and the event ends at the last of them.
 * Someone who stands still and moves on is one event, with 0 in the steps
 * between. A piece is emitted when it is over, and the next one starts
 * where it ended. */
void rmd_motion_poll(rmd_motion_t *m, int64_t now_us, int strength, int64_t motion_us);

/* The end: what is open is emitted */
void rmd_motion_end(rmd_motion_t *m);

/* What every event command begins with. The caller's to delete, or NULL. */
cJSON *rmd_event_json(const char *event, int64_t start_us, int64_t length_us, int value);

/* The command that has rmr write the event, into buf. Its length, or -1. */
int rmd_event_command(const rmd_event_t *ev, char *buf, int size);

#endif /* RMD_EVENT_H */
