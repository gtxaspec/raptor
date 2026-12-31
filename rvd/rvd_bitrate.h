/*
 * rvd_bitrate.h -- the bitrate a stream publishes, over about the last ten seconds
 *
 * No encoder library reports one on every chip, so it is counted: the encoder
 * thread adds up the bytes it publishes, and the main thread, which also
 * answers the control socket, samples that count once a second.
 */

#ifndef RVD_BITRATE_H
#define RVD_BITRATE_H

#include <stdint.h>

#define RVD_BITRATE_STEP_US 1000000 /* least time between two samples */
#define RVD_BITRATE_SAMPLES 11	    /* ten steps from the oldest to the newest */

typedef struct {
	uint32_t bytes[RVD_BITRATE_SAMPLES]; /* the running count, which wraps */
	int64_t at_us[RVD_BITRATE_SAMPLES];
	int oldest;
	int count;
} rvd_bitrate_t;

static inline void rvd_bitrate_reset(rvd_bitrate_t *r, uint32_t bytes, int64_t now_us)
{
	r->bytes[0] = bytes;
	r->at_us[0] = now_us;
	r->oldest = 0;
	r->count = 1;
}

/* Call at least once a second; a call that comes too early does nothing. */
static inline void rvd_bitrate_sample(rvd_bitrate_t *r, uint32_t bytes, int64_t now_us)
{
	if (r->count == 0) {
		rvd_bitrate_reset(r, bytes, now_us);
		return;
	}

	int newest = (r->oldest + r->count - 1) % RVD_BITRATE_SAMPLES;
	if (now_us - r->at_us[newest] < RVD_BITRATE_STEP_US)
		return;

	int next = (newest + 1) % RVD_BITRATE_SAMPLES;
	r->bytes[next] = bytes;
	r->at_us[next] = now_us;
	if (r->count < RVD_BITRATE_SAMPLES)
		r->count++;
	else
		r->oldest = (r->oldest + 1) % RVD_BITRATE_SAMPLES;
}

/* Bits per second from the oldest sample to now, 0 in a stream's first second. */
static inline uint32_t rvd_bitrate_get(const rvd_bitrate_t *r, uint32_t bytes, int64_t now_us)
{
	if (r->count == 0)
		return 0;

	int64_t elapsed = now_us - r->at_us[r->oldest];
	if (elapsed < RVD_BITRATE_STEP_US)
		return 0;

	uint32_t sent = bytes - r->bytes[r->oldest];
	uint64_t bps = (uint64_t)sent * 8 * 1000000 / (uint64_t)elapsed;
	return bps > UINT32_MAX ? UINT32_MAX : (uint32_t)bps;
}

#endif /* RVD_BITRATE_H */
