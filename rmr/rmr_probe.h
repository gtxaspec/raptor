/*
 * rmr_probe.h -- what a recording on the card says about itself
 *
 * Reads rmr's own fragmented MP4 (rmr_mux.c): box headers, moov, each
 * moof and the first and last video sample's timecode SEI. The file is
 * untrusted: every length is checked against the file and the box that
 * holds it, and every loop advances through the file.
 */

#ifndef RMR_PROBE_H
#define RMR_PROBE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	int64_t media_us;     /* video duration of the complete fragments */
	int64_t first_utc_us; /* capture time of the first video sample; 0 = none */
	int64_t last_utc_us;  /* of the last; 0 = none */
	uint32_t fragments;   /* complete video fragments */
	bool truncated;	      /* the file ends inside a box, or in bytes that are none */
} rmr_probe_t;

/* 0: *out is filled, at least one fragment plays. 1: not playable as a
 * recording of rmr's (empty, no moov, no complete fragment, not MP4).
 * -errno: it could not be read, or stop() returned true (-ECANCELED). */
int rmr_probe_file(int dirfd, const char *path, rmr_probe_t *out, bool (*stop)(void *ctx),
		   void *ctx);

#endif /* RMR_PROBE_H */
