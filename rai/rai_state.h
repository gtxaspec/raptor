/*
 * rai_state.h -- rai's detection state and its control replies
 *
 * The same results and the same JSON as rvd's in-process detector
 * (ivs-status, ivs-detections), so a poller can read either daemon. A
 * detection holds for RAI_HOLD_US after the last run that saw something,
 * as rvd does. No HAL or ring here: host-tested (tests/test_rai.c).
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
	double last_ms, sum_ms;	     /* inference time: last, total */
} rai_state_t;

void rai_state_init(rai_state_t *s);
void rai_state_destroy(rai_state_t *s);
void rai_state_set_active(rai_state_t *s, bool active, int width, int height);

/* One run's result at now_us, as rvd's JZDL thread records it: a positive
 * run replaces the detections; an empty one clears them only once
 * RAI_HOLD_US has passed since the last positive run. */
void rai_state_update(rai_state_t *s, const rss_ivs_detect_result_t *r, int64_t now_us,
		      double run_ms);

/* rvd's ivs-status / ivs-detections replies (NULL from detections when not
 * active, for the caller's "ivs not active" error). */
cJSON *rai_state_status_json(rai_state_t *s);
cJSON *rai_state_detections_json(rai_state_t *s);

/* A [motion] key: raptor.conf's value, else the model's own conf's (model, may
 * be NULL), else def. An empty value counts as unset (the web UI writes empty
 * fields), so a model's facts reach rai unless the camera sets them. */
const char *rai_motion_key(rss_config_t *cfg, rss_config_t *model, const char *key,
			   const char *def);

/* "a,b,c" into out[0..max-1]; returns how many numbers were read, or -1 if
 * the text is not a plain comma-separated list of numbers. */
int rai_parse_floats(const char *text, float *out, int max);

#endif /* RAI_STATE_H */
