/*
 * ao_producer.c -- speaker-ring producer for the rad playback tests
 * (tests/test-rad.sh).
 *
 * Usage: ao_producer <once|finished|recreate> <frames>
 *
 * Creates "speaker", waits for rad to acquire it and publishes <frames>
 * frames of silence. "once" then leaves the ring alone. "recreate" creates
 * the ring again under the attached rad, as a second backchannel client
 * does, waits for a reader of the new ring and publishes <frames> more.
 * "finished" is "once" without the wait: the ring is complete before rad
 * starts. In every mode the ring is destroyed on SIGTERM ("recreate": on its own,
 * shortly after the last frame).
 *
 * A wait that times out is reported and the frames are published anyway,
 * so the test judges rad by what it played.
 */
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <rss_ipc.h>

#define FRAME_SAMPLES 320 /* 20 ms at 16 kHz */
#define FRAME_US      20000

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static rss_ring_t *create_speaker(void)
{
	rss_ring_t *ring = rss_ring_create("speaker", 32, 128 * 1024);
	if (!ring) {
		fprintf(stderr, "speaker ring: create failed\n");
		exit(1);
	}
	rss_ring_set_stream_info(ring, 0x11, 11, 0, 0, 16000, 1, 0, 0);
	return ring;
}

static void wait_reader(rss_ring_t *ring, const char *which)
{
	for (int i = 0; i < 100 && !stop && rss_ring_reader_count(ring) == 0; i++)
		usleep(50000);
	printf("%s ring: %s\n", which, rss_ring_reader_count(ring) ? "reader" : "no reader");
	/* rad acquires the ring just before it picks where to start reading */
	usleep(100000);
}

static void publish(rss_ring_t *ring, int frames, const char *which)
{
	static const uint8_t silence[FRAME_SAMPLES * 2];
	int i;

	for (i = 0; i < frames && !stop; i++) {
		rss_ring_publish(ring, silence, sizeof(silence), (int64_t)i * FRAME_US, 11, 0,
				 RSS_SRC_SEQ_NONE);
		usleep(FRAME_US);
	}
	printf("%s ring: published %d\n", which, i);
}

int main(int argc, char **argv)
{
	if (argc != 3)
		return 2;
	bool once = strcmp(argv[1], "once") == 0;
	bool finished = strcmp(argv[1], "finished") == 0;
	if (!once && !finished && strcmp(argv[1], "recreate") != 0)
		return 2;
	int frames = atoi(argv[2]);

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	rss_ring_t *ring = create_speaker();
	if (!finished)
		wait_reader(ring, "first");
	publish(ring, frames, "first");

	if (once || finished) {
		while (!stop)
			usleep(50000);
		rss_ring_destroy(ring);
		return 0;
	}

	/* Let rad drain the ring, then recreate it under the attached rad */
	usleep(100000);
	rss_ring_t *again = create_speaker();
	wait_reader(again, "recreated");
	publish(again, frames, "recreated");
	usleep(200000);
	rss_ring_close(ring);
	rss_ring_destroy(again);
	return 0;
}
