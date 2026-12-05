/*
 * ringfeed.c -- replay framed media files into rings at their real rate.
 *
 * Usage: ringfeed SECONDS NAME:CODEC:WIDTH:HEIGHT:FPS:SLOTS:RING_KB:FILE ...
 *
 * FILE holds frames as [u32 le length][u8 key][i64 le pts_us][data]
 * (tests/ringfeed-prep.sh makes them from an mp4). The files loop for SECONDS;
 * all rings share one timeline. RINGFEED_SLOW=N stretches the pacing N times
 * (timestamps stay nominal) for runs under valgrind. A producer for profiling
 * rmr on real streams.
 */
#include <rss_common.h>
#include <rss_ipc.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
	rss_ring_t *ring;
	uint8_t *data;
	size_t size;
	size_t pos;
	int64_t period;	  /* duration of one pass, us */
	int64_t loop_off; /* added to pts per pass */
	int64_t due;	  /* next frame's time, us from start */
	int64_t first_pts;
	bool key;
	uint32_t len;
	int64_t pts;
	const uint8_t *frame;
	char name[24];
} feed_t;

static volatile sig_atomic_t stop;
static void on_sig(int s)
{
	(void)s;
	stop = 1;
}

static bool next_frame(feed_t *f)
{
	if (f->pos + 13 > f->size)
		return false;
	memcpy(&f->len, f->data + f->pos, 4);
	f->key = f->data[f->pos + 4];
	memcpy(&f->pts, f->data + f->pos + 5, 8);
	f->frame = f->data + f->pos + 13;
	f->pos += 13 + f->len;
	return f->pos <= f->size;
}

int main(int argc, char **argv)
{
	if (argc < 3)
		return 2;
	int64_t secs = atoll(argv[1]);
	feed_t feeds[4] = {0};
	int n = 0;
	for (int i = 2; i < argc && n < 4; i++, n++) {
		feed_t *f = &feeds[n];
		char file[512];
		unsigned codec, w, h, fps, slots, kb;
		if (sscanf(argv[i], "%23[^:]:%u:%u:%u:%u:%u:%u:%511s", f->name, &codec, &w, &h,
			   &fps, &slots, &kb, file) != 8)
			return 2;
		FILE *fp = fopen(file, "rb");
		if (!fp)
			return perror(file), 1;
		fseek(fp, 0, SEEK_END);
		f->size = (size_t)ftell(fp);
		rewind(fp);
		f->data = malloc(f->size);
		if (fread(f->data, 1, f->size, fp) != f->size)
			return 1;
		fclose(fp);
		f->ring = rss_ring_create(f->name, slots, kb * 1024);
		if (!f->ring)
			return fprintf(stderr, "ring %s\n", f->name), 1;
		rss_ring_set_stream_info(f->ring, (uint32_t)n, codec, w, h, fps, 1, 1, 1);
		/* pass length: last pts + one frame step */
		feed_t t = *f;
		int64_t last = 0, prev = 0;
		while (next_frame(&t)) {
			prev = last;
			last = t.pts;
		}
		f->period = last + (last - prev);
		next_frame(f);
		f->first_pts = f->pts;
	}
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	int64_t t0 = rss_timestamp_us();
	int64_t slow = getenv("RINGFEED_SLOW") ? atoll(getenv("RINGFEED_SLOW")) : 1;
	if (slow < 1)
		slow = 1;
	/* capture UTC (SEI timecodes) depends on the stream position only,
	 * so two runs over the same file write the same bytes */
	for (int i = 0; i < n; i++)
		rss_ring_set_utc(feeds[i].ring, 1700000000000000LL - t0, 1);
	printf("ringfeed: %d rings, %lld s\n", n, (long long)secs);
	fflush(stdout);
	while (!stop) {
		feed_t *best = NULL;
		for (int i = 0; i < n; i++) {
			feed_t *f = &feeds[i];
			f->due = f->loop_off + f->pts - f->first_pts;
			if (!best || f->due < best->due)
				best = f;
		}
		if (best->due > secs * 1000000LL)
			break;
		int64_t wait = t0 + best->due * slow - rss_timestamp_us();
		if (wait > 0) {
			struct timespec ts = {wait / 1000000, (wait % 1000000) * 1000};
			nanosleep(&ts, NULL);
		}
		rss_ring_publish(best->ring, best->frame, best->len, t0 + best->due, 0, best->key,
				 RSS_SRC_SEQ_NONE);
		if (!next_frame(best)) {
			best->loop_off += best->period;
			best->pos = 0;
			next_frame(best);
		}
	}
	return 0;
}
