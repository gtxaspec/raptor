/*
 * rmd_detect.h -- detected objects as events for the recordings' timeline:
 * which object or class was in view, from when to when, in which zones, and
 * whether it is one to alert to
 */

#ifndef RMD_DETECT_H
#define RMD_DETECT_H

#include <rss_common.h>

#include <stdbool.h>
#include <stdint.h>

#define RMD_DETECT_PIECE_US 300000000 /* a longer presence is cut into pieces */
#define RMD_DETECT_GAP_US   10000000  /* polls this far apart are not one presence */
#define RMD_DETECT_JOIN_US  10000000  /* one seen again within this never left */
#define RMD_DETECT_REST_US  60000000  /* still for this long ends an object's event */
#define RMD_DETECT_KEEP_US  40000000  /* one at rest and unseen for longer is forgotten */
#define RMD_DETECT_PIECES   32	      /* at once: 20 boxes at most, who just left, who rests */
#define RMD_DETECT_QUEUE    32	      /* events that are over and not taken yet */
#define RMD_DETECT_LABEL    128
#define RMD_DETECT_ZONES    16
#define RMD_DETECT_POINTS   16

/* A polygon on the picture, in fractions of its width and height */
typedef struct {
	char name[32];
	bool alert; /* an object in it is one to alert to */
	int npoints;
	float x[RMD_DETECT_POINTS], y[RMD_DETECT_POINTS];
} rmd_zone_t;

/* An object in view, or a class where the detector does not number the objects,
 * or a piece of that. Times are rss_timestamp_us(). */
typedef struct {
	int64_t start_us;
	int64_t length_us;
	uint32_t id; /* the object's number, 0 for a class */
	char label[RMD_DETECT_LABEL];
	bool alert; /* it was one at some moment of the piece */
	bool still; /* ended as the object came to rest, not as it left */
	int score;  /* the best, percent */
	int most;   /* at once */
	int nzones;
	uint8_t zone[RMD_DETECT_ZONES]; /* into the zones, first entered first */
} rmd_detect_event_t;

typedef struct {
	/* settings */
	bool on;		 /* the algorithm finds objects */
	bool persons;		 /* it finds persons only, and gives no names */
	char classes[256];	 /* to write, separated by commas; empty = all */
	char alert_classes[256]; /* to alert to; empty = none */
	int nzones;
	rmd_zone_t zones[RMD_DETECT_ZONES];
	/* state */
	bool seeded;	 /* a poll has given seen_us */
	int64_t seen_us; /* the newest result of any poll */
	int64_t poll_us;
	struct {
		bool open;
		int64_t last_us;  /* the newest result with it */
		int64_t still_us; /* since when it is still, 0 while it moves */
		bool resting;	  /* its event is over; the next begins as it moves */
		rmd_detect_event_t ev;
	} piece[RMD_DETECT_PIECES];
	int first, queued;
	rmd_detect_event_t queue[RMD_DETECT_QUEUE];
} rmd_detect_t;

/* The settings, from [motion]. A zone that is not one is left out, with a
 * warning. */
void rmd_detect_load(rmd_detect_t *d, rss_config_t *cfg);

/* One poll: the detector's reply to ivs-detections, or NULL without one,
 * which ends what is open. A result is new when its timestamp is, so boxes
 * the detector holds over a gap do not make a presence longer. */
void rmd_detect_poll(rmd_detect_t *d, int64_t now_us, const char *reply);

/* The end of what is open */
void rmd_detect_end(rmd_detect_t *d);

/* The oldest event that is over, taken off the queue. False when none is.
 * One that finds the queue full is lost. */
bool rmd_detect_next(rmd_detect_t *d, rmd_detect_event_t *ev);

/* The command that has rmr write the event, into buf. Its length, or -1. */
int rmd_detect_command(const rmd_detect_t *d, const rmd_detect_event_t *ev, char *buf, int size);

#endif /* RMD_DETECT_H */
