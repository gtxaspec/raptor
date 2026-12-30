/*
 * ringdump.c -- SHM ring buffer inspection tool
 *
 * Usage:
 *   ringdump <ring>           Print ring header and exit
 *   ringdump <ring> -f        Follow mode: print per-frame metadata
 *   ringdump <ring> -d        Dump raw Annex B to stdout (pipe to ffprobe)
 *   ringdump <ring> -f -n 10  Follow mode, stop after 10 frames
 *   ringdump jpeg0 -d -n 1 -s > snap.jpg   Save one fresh JPEG
 *
 * Ring names: main, sub, audio, jpeg0, jpeg1, ...
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <inttypes.h>
#include <getopt.h>
#include <time.h>
#include <stdatomic.h>

#include <rss_ipc.h>
#include <rss_common.h>

static volatile sig_atomic_t g_running = 1;

static void sighandler(int sig)
{
	(void)sig;
	g_running = 0;
}

static const char *nal_type_str(uint16_t nal)
{
	switch (nal) {
	case 0x10:
		return "H264_SPS";
	case 0x11:
		return "H264_PPS";
	case 0x12:
		return "H264_SEI";
	case 0x13:
		return "H264_IDR";
	case 0x14:
		return "H264_SLICE";
	case 0x20:
		return "H265_VPS";
	case 0x21:
		return "H265_SPS";
	case 0x22:
		return "H265_PPS";
	case 0x23:
		return "H265_SEI";
	case 0x24:
		return "H265_IDR";
	case 0x25:
		return "H265_SLICE";
	case 0x30:
		return "JPEG";
	default:
		return "UNKNOWN";
	}
}

static const char *codec_str(uint32_t codec)
{
	switch (codec) {
	case 0:
		return "H.264";
	case 1:
		return "H.265";
	case 2:
		return "JPEG";
	case 3:
		return "MJPEG";
	case 4:
		return "NV12";
	default:
		return "unknown";
	}
}

static void print_header(const rss_ring_header_t *hdr, const char *name)
{
	fprintf(stderr,
		"Ring: %s\n"
		"  Magic:     0x%08x (%s)\n"
		"  Version:   %u\n"
		"  Stream:    %u\n"
		"  Codec:     %s (%u)\n"
		"  Size:      %ux%u\n"
		"  FPS:       %u/%u\n"
		"  Slots:     %u\n"
		"  Data:      %u bytes (%.1f MB)\n"
		"  Write seq: %" PRIu64 "\n"
		"  Readers:   %u\n"
		"  PIDs:      [%u, %u, %u, %u]\n",
		name, hdr->magic, (hdr->magic == RSS_RING_MAGIC) ? "OK" : "BAD", hdr->version,
		hdr->stream_id, codec_str(hdr->codec), hdr->codec, hdr->width, hdr->height,
		hdr->fps_num, hdr->fps_den, hdr->slot_count, hdr->data_size,
		(double)hdr->data_size / (1024.0 * 1024.0), atomic_load(&hdr->write_seq),
		atomic_load(&hdr->reader_count), atomic_load(&hdr->reader_pids[0]),
		atomic_load(&hdr->reader_pids[1]), atomic_load(&hdr->reader_pids[2]),
		atomic_load(&hdr->reader_pids[3]));
	uint32_t last = atomic_load((_Atomic uint32_t *)&hdr->src_seq_last);
	if (last != RSS_SRC_SEQ_NONE)
		fprintf(stderr, "  Src seq:   %u (drop_source=%u drop_publish=%u resets=%u)\n",
			last, atomic_load((_Atomic uint32_t *)&hdr->drop_source),
			atomic_load((_Atomic uint32_t *)&hdr->drop_publish),
			atomic_load((_Atomic uint32_t *)&hdr->src_seq_resets));
}

static int64_t clock_monotonic_raw_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s <ring_name> [options]\n"
		"  -f          Follow mode (print each frame)\n"
		"  -d          Dump raw frame data to stdout\n"
		"  -l          Latency mode (measure pipeline latency)\n"
		"  -s          Start at the newest frame (skip ring history)\n"
		"  -i          Raise the ring's IDR-request flag and exit\n"
		"  -n <count>  Stop after <count> frames\n"
		"  -h          Show this help\n"
		"\n"
		"Ring names: main, sub, audio, jpeg0, jpeg1, ...\n"
		"\n"
		"Examples:\n"
		"  %s main              Show ring header\n"
		"  %s main -f           Follow frames\n"
		"  %s main -l           Measure latency\n"
		"  %s main -d | ffprobe -i -   Analyze stream\n"
		"  %s jpeg0 -d -n 1 -s > snap.jpg   Save one fresh JPEG\n",
		prog, prog, prog, prog, prog, prog);
}

/*
 * The producer was restarted under us: rvd unlinks its rings on the way
 * down and its successor creates new ones (or reuses the file and bumps
 * the incarnation). The old mapping never produces again -- reads answer
 * EOVERFLOW for good on an incarnation change, EAGAIN for good on an
 * unlinked file -- so a follower that only retries spins or hangs.
 * Reopen by name and carry on from the newest frame.
 */
static bool ring_replaced(rss_ring_t *ring, uint32_t open_inc)
{
	const rss_ring_header_t *hdr = rss_ring_get_header(ring);
	uint32_t inc = atomic_load_explicit(&((rss_ring_header_t *)hdr)->incarnation,
					    memory_order_relaxed);
	return inc != open_inc || rss_ring_stale(ring);
}

static rss_ring_t *ring_reopen(rss_ring_t *ring, const char *name, uint32_t *open_inc,
			       uint64_t *read_seq)
{
	rss_ring_release(ring);
	rss_ring_close(ring);
	fprintf(stderr, "[REOPEN] ring '%s' was replaced by its producer\n", name);

	rss_ring_t *fresh = NULL;
	bool told = false;
	while (g_running && !(fresh = rss_ring_open(name))) {
		if (!told)
			fprintf(stderr, "[REOPEN] waiting for '%s' to come back\n", name);
		told = true;
		sleep(1);
	}
	if (!fresh)
		return NULL;
	rss_ring_acquire(fresh);
	rss_ring_header_t *hdr = (rss_ring_header_t *)rss_ring_get_header(fresh);
	*open_inc = atomic_load_explicit(&hdr->incarnation, memory_order_relaxed);
	*read_seq = atomic_load(&hdr->write_seq) + 1;
	return fresh;
}

/* A reopened ring may carry bigger frames than the one we sized for. */
static bool refit_buffer(rss_ring_t *ring, uint8_t **buf, uint32_t *size)
{
	uint32_t need = rss_ring_max_frame_size(ring);
	if (need <= *size)
		return true;
	uint8_t *nb = realloc(*buf, need);
	if (!nb) {
		fprintf(stderr, "Failed to grow read buffer to %u bytes\n", need);
		return false;
	}
	*buf = nb;
	*size = need;
	return true;
}

int main(int argc, char **argv)
{
	if (argc < 2 || strcmp(argv[1], "-h") == 0) {
		usage(argv[0]);
		return (argc < 2) ? 1 : 0;
	}

	if (strcmp(argv[1], "-v") == 0) {
		fprintf(stderr, "Raptor Streaming System — ringdump [%s] built %s\n",
			rss_build_hash, rss_build_time);
		return 0;
	}

	const char *ring_name = argv[1];
	bool follow = false;
	bool dump_raw = false;
	bool latency_mode = false;
	bool start_newest = false;
	bool request_idr = false;
	int max_frames = 0;

	int opt;
	optind = 2; /* skip ring name */
	while ((opt = getopt(argc, argv, "fdlsin:h")) != -1) {
		switch (opt) {
		case 'f':
			follow = true;
			break;
		case 'd':
			dump_raw = true;
			break;
		case 'l':
			latency_mode = true;
			follow = true;
			break;
		case 's':
			start_newest = true;
			break;
		case 'i':
			request_idr = true;
			break;
		case 'n':
			max_frames = (int)strtol(optarg, NULL, 10);
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	signal(SIGINT, sighandler);
	signal(SIGTERM, sighandler);
	signal(SIGPIPE, SIG_IGN);

	rss_ring_t *ring = rss_ring_open(ring_name);
	if (!ring) {
		fprintf(stderr, "Cannot open ring '%s' -- not created yet?\n", ring_name);
		return 1;
	}
	if (request_idr) {
		rss_ring_request_idr(ring);
		printf("IDR requested on '%s'\n", ring_name);
		rss_ring_close(ring);
		return 0;
	}
	{
		uint32_t ring_ver = 0;
		if (!rss_ring_version_ok(ring, &ring_ver))
			fprintf(stderr,
				"WARNING: ring version %u != expected %u (binary/producer "
				"mismatch)\n",
				ring_ver, RSS_RING_VERSION);
	}
	rss_ring_acquire(ring);

	const rss_ring_header_t *hdr = rss_ring_get_header(ring);
	uint32_t open_inc = atomic_load_explicit(&((rss_ring_header_t *)hdr)->incarnation,
						 memory_order_relaxed);
	print_header(hdr, ring_name);

	if (!follow && !dump_raw && !latency_mode) {
		rss_ring_release(ring);
		rss_ring_close(ring);
		return 0;
	}

	fprintf(stderr, "\n--- %s ---\n", follow ? "following frames" : "dumping raw data");

	uint64_t read_seq = 0;
	uint64_t frame_count = 0;

	/* Snapshot mode: skip history, wait for the next complete frame.
	 * Attaching at the oldest slot on small demand-throttled JPEG
	 * rings reads data the producer is about to reclaim, yielding a
	 * torn first frame (rhd guards its reads the same way). */
	if (start_newest) {
		const rss_ring_header_t *hdr = rss_ring_get_header(ring);
		/* +1: seq == write_seq is readable, so starting there would
		 * deliver the newest existing frame instead of the next one. */
		read_seq = atomic_load(&((rss_ring_header_t *)hdr)->write_seq) + 1;
	}
	int64_t first_ts = 0;
	int64_t last_ts = 0;
	int64_t dur_done = 0; /* duration of earlier producers' segments */
	bool new_seg = false; /* first frame after a reopen: new clock */
	uint64_t total_bytes = 0;

	/* Latency stats — calibrate against first frame to remove
	 * IMP epoch offset (IMP_System_Init vs CLOCK_MONOTONIC_RAW boot) */
	int64_t lat_epoch = 0; /* clock_now - meta.timestamp of first frame */
	int64_t lat_min = INT64_MAX, lat_max = 0, lat_sum = 0;
	uint64_t lat_count = 0;

	uint32_t ring_codec = rss_ring_get_header(ring)->codec;
	uint32_t buf_size = rss_ring_max_frame_size(ring);
	uint8_t *frame_buf = malloc(buf_size);
	if (!frame_buf) {
		fprintf(stderr, "Failed to allocate %u byte read buffer\n", buf_size);
		rss_ring_release(ring);
		rss_ring_close(ring);
		return 1;
	}

	while (g_running) {
		uint32_t length;
		rss_ring_slot_t meta;

		/* Read first, wait only on -EAGAIN (the rad pattern). Waiting
		 * first loses frames published before the wait's futex snapshot:
		 * once the producer goes quiet, the wait can only time out and
		 * the pending tail is never read. */
		int ret = rss_ring_read(ring, &read_seq, frame_buf, buf_size, &length, &meta);
		if (ret == -EAGAIN) {
			if (rss_ring_wait(ring, 1000) == -ETIMEDOUT &&
			    ring_replaced(ring, open_inc)) {
				ring = ring_reopen(ring, ring_name, &open_inc, &read_seq);
				if (!ring || !refit_buffer(ring, &frame_buf, &buf_size))
					break;
				ring_codec = rss_ring_get_header(ring)->codec;
				if (frame_count > 0 && !new_seg)
					dur_done += last_ts - first_ts;
				new_seg = true;
			}
			continue;
		}
		if (ret == RSS_EOVERFLOW) {
			if (ring_replaced(ring, open_inc)) {
				ring = ring_reopen(ring, ring_name, &open_inc, &read_seq);
				if (!ring || !refit_buffer(ring, &frame_buf, &buf_size))
					break;
				ring_codec = rss_ring_get_header(ring)->codec;
				if (frame_count > 0 && !new_seg)
					dur_done += last_ts - first_ts;
				new_seg = true;
				continue;
			}
			fprintf(stderr, "[OVERFLOW] consumer fell behind\n");
			continue;
		}
		if (ret == -ENOSPC) {
			/* Frame larger than the advertised max: read_seq already
			 * advanced past it. Say so — a silent skip once hid the
			 * shape of a keyframe-drop bug. */
			fprintf(stderr, "[SKIP] frame of %u bytes exceeds %u byte buffer\n", length,
				buf_size);
			continue;
		}
		if (ret != 0)
			continue;

		if (frame_count == 0) {
			first_ts = meta.timestamp;
		} else if (new_seg) {
			first_ts = meta.timestamp;
			last_ts = meta.timestamp;
		}
		new_seg = false;

		int64_t dt = meta.timestamp - last_ts;
		last_ts = meta.timestamp;
		total_bytes += length;

		if (latency_mode) {
			int64_t now = clock_monotonic_raw_us();
			int64_t raw_delta = now - meta.timestamp;
			if (lat_count == 0)
				lat_epoch = raw_delta; /* calibrate on first frame */
			int64_t lat = raw_delta - lat_epoch;
			if (lat < lat_min)
				lat_min = lat;
			if (lat > lat_max)
				lat_max = lat;
			lat_sum += lat;
			lat_count++;
			fprintf(stderr,
				"#%-6" PRIu64 " lat=%+" PRId64 "us (%+.1fms) len=%-8u key=%u\n",
				frame_count, lat, (double)lat / 1000.0, length, meta.is_key);
		} else if (dump_raw) {
			/* JPEG rings: drop torn frames instead of emitting them.
			 * The data region recycles ahead of the slot ring when
			 * frames are large relative to it, and the slot-seq
			 * recheck cannot see that (rhd guards the same way). */
			/* SOI only: torn frames lose their head, and gen3
			 * encoders emit no trailing EOI at all. */
			if (ring_codec == 2 /* rss_codec_t JPEG */ &&
			    (length < 4 || frame_buf[0] != 0xFF || frame_buf[1] != 0xD8)) {
				fprintf(stderr,
					"[TORN] skipped invalid JPEG frame (seq=%" PRIu64 ")\n",
					meta.seq);
				continue;
			}
			fwrite(frame_buf, 1, length, stdout);
			fflush(stdout);
		} else {
			fprintf(stderr,
				"#%-6" PRIu64 " seq=%-8" PRIu64 " len=%-8u dt=%-8" PRId64 "us "
				"nal=%-12s key=%u\n",
				frame_count, meta.seq, length, dt, nal_type_str(meta.nal_type),
				meta.is_key);
		}

		frame_count++;
		if (max_frames > 0 && (int)frame_count >= max_frames)
			break;
	}

	/* Summary */
	int64_t duration = dur_done + (last_ts - first_ts);
	double dur_sec = duration > 0 ? (double)duration / 1000000.0 : 0;
	double avg_fps = dur_sec > 0 ? (double)frame_count / dur_sec : 0;
	double avg_bps = dur_sec > 0 ? (double)total_bytes * 8.0 / dur_sec : 0;

	fprintf(stderr,
		"\n--- summary ---\n"
		"Frames:   %" PRIu64 "\n"
		"Duration: %.1f s\n"
		"Avg FPS:  %.1f\n"
		"Avg rate: %.0f bps (%.1f kbps)\n"
		"Total:    %" PRIu64 " bytes (%.1f MB)\n",
		frame_count, dur_sec, avg_fps, avg_bps, avg_bps / 1000.0, total_bytes,
		(double)total_bytes / (1024.0 * 1024.0));

	if (lat_count > 0)
		fprintf(stderr,
			"\n--- latency ---\n"
			"Min:  %.1f ms\n"
			"Avg:  %.1f ms\n"
			"Max:  %.1f ms\n"
			"Samples: %" PRIu64 "\n",
			(double)lat_min / 1000.0, (double)(lat_sum / (int64_t)lat_count) / 1000.0,
			(double)lat_max / 1000.0, lat_count);

	free(frame_buf);
	if (ring) {
		rss_ring_release(ring);
		rss_ring_close(ring);
	}
	return 0;
}
