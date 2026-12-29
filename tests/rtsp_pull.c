/*
 * rtsp_pull.c -- pull one RTSP stream with rcd's client and report it
 *
 *   rtsp_pull URL SECONDS [-v]
 *
 * Prints the stream (codec, size, frame rate), then frames, keyframes,
 * bytes and the client's counters. -v prints every unit. A tool for the
 * NVR input evaluation and for debugging a camera, not a test by itself.
 */

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rcd_rtp.h"
#include "rcd_rtsp_conn.h"

static int verbose;
static unsigned long frames, keys, drops;
static unsigned long long bytes;
static uint64_t first_us, last_us;

static int64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int on_start(void *ud, int codec, int w, int h, int fps)
{
	(void)ud;
	printf("stream: %s %dx%d %d fps\n", codec == RTP_CODEC_H265 ? "h265" : "h264", w, h, fps);
	return w > 0 && h > 0 ? 0 : -1;
}

static void on_frame(void *ud, const uint8_t *d, size_t len, uint64_t cam_us, bool key)
{
	(void)ud;
	(void)d;
	if (!frames)
		first_us = cam_us;
	last_us = cam_us;
	frames++;
	keys += key;
	bytes += len;
	if (verbose)
		printf("frame %lu %s %zu bytes cam %llu us\n", frames, key ? "key" : "   ", len,
		       (unsigned long long)cam_us);
}

static void on_drop(void *ud, uint64_t cam_us)
{
	(void)ud;
	drops++;
	if (verbose)
		printf("drop cam %llu us\n", (unsigned long long)cam_us);
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: rtsp_pull URL SECONDS [-v]\n");
		return 2;
	}
	verbose = argc > 3 && !strcmp(argv[3], "-v");
	rtsp_conn_cb_t cb = {.on_start = on_start, .on_frame = on_frame, .on_drop = on_drop};
	rtsp_conn_t *c = rtsp_conn_new(argv[1], 1 << 20, &cb, NULL);
	if (!c) {
		fprintf(stderr, "bad url\n");
		return 2;
	}
	printf("url: %s\n", rtsp_conn_url(c));
	if (rtsp_conn_start(c, 5000) < 0) {
		printf("start failed: %s\n", rtsp_conn_error(c));
		rtsp_conn_free(c);
		return 1;
	}
	int64_t end = now_us() + (int64_t)atoi(argv[2]) * 1000000;
	int ret = 0;
	while (now_us() < end) {
		struct pollfd p = {.fd = rtsp_conn_fd(c), .events = POLLIN};
		if (poll(&p, 1, 200) > 0 && rtsp_conn_read(c) < 0) {
			printf("read: %s\n", rtsp_conn_error(c));
			ret = 1;
			break;
		}
		if (rtsp_conn_housekeep(c, now_us()) < 0) {
			printf("housekeep: %s\n", rtsp_conn_error(c));
			ret = 1;
			break;
		}
	}
	rtsp_conn_stats_t st;
	rtsp_conn_stats(c, &st);
	double span = frames > 1 ? (double)(last_us - first_us) / 1e6 : 0;
	printf("frames %lu keyframes %lu bytes %llu drops %lu span %.2f s\n", frames, keys, bytes,
	       drops, span);
	printf("client: lost %u malformed %u overflow %u resyncs %u dropped %u\n", st.lost,
	       st.malformed, st.overflow, st.resyncs, st.dropped);
	rtsp_conn_free(c);
	return ret;
}
