/*
 * rai_state.h -- rai's detection state and its control replies
 *
 * The same results and the same JSON as rvd's in-process detector
 * (ivs-status, ivs-detections), so a poller can read either daemon. A
 * detection holds for RAI_HOLD_US after the last run that saw something,
 * as rvd does; it also ends when the runs stop, for a run that fails or hangs
 * and frames that no longer come. No HAL or ring here: host-tested (tests/test_rai.c).
 */

#ifndef RAI_STATE_H
#define RAI_STATE_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include <cJSON.h>
#include <raptor_hal.h>
#include <rss_common.h>

#define RAI_HOLD_US 2000000 /* rvd's: detections clear 2 s after the last positive run */

typedef struct {
	pthread_mutex_t lock;
	bool active;		     /* model loaded and frames arriving from the ring */
	int width, height;	     /* frame size the boxes are in */
	bool motion;		     /* something detected within RAI_HOLD_US */
	int64_t motion_ts;	     /* last run that detected something, us */
	rss_ivs_detect_result_t det; /* the last positive run's detections */
	uint32_t runs;		     /* inferences so far */
	const char *const *label;    /* per class id (RSS_IVS_MAX_CLASSES), NULL = none: the
					"label" of a box, as rvd gives it; set before the first run */
	double last_ms, sum_ms;	     /* inference time: last, total */
	int64_t run_ts, gap_us;	     /* last run that ended, and its time after the one before */
} rai_state_t;

void rai_state_init(rai_state_t *s);
void rai_state_destroy(rai_state_t *s);
void rai_state_set_active(rai_state_t *s, bool active, int width, int height);

/* One run's result at now_us, as rvd's JZDL thread records it: a positive
 * run replaces the detections; an empty one clears them only once
 * RAI_HOLD_US has passed since the last positive run. */
void rai_state_update(rai_state_t *s, const rss_ivs_detect_result_t *r, int64_t now_us,
		      double run_ms);

/* rvd's ivs-status / ivs-detections replies at now_us (NULL from detections when not
 * active, for the caller's "ivs not active" error). */
cJSON *rai_state_status_json(rai_state_t *s, int64_t now_us);
cJSON *rai_state_detections_json(rai_state_t *s, int64_t now_us);

#endif /* RAI_STATE_H */
