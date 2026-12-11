/*
 * create_rings.c -- Create dummy SHM rings for host-side ASan testing.
 *
 * Publishes fake H.264 video, JPEG snapshots, and audio in a continuous
 * loop to exercise all consumer daemons (RSD, RHD, RMR, RWD).
 *
 * When RVD produces video frames (mock HAL), use --skip-video to only
 * create auxiliary rings (audio, JPEG, speaker) that RVD does not own.
 *
 * Usage:
 *   create_rings              # all rings, L16 audio (default)
 *   create_rings --skip-video # audio/JPEG/speaker only (RVD owns video)
 *   create_rings --hold-idr F # no SPS/PPS until file F exists and an IDR was requested
 *   create_rings --jpeg-kb N  # jpeg0 frames of N KB (COM padding after SOI)
 *   create_rings pcmu         # G.711 mu-law audio
 *   create_rings pcma         # G.711 A-law audio
 *   create_rings aac          # fake AAC frames
 *   create_rings opus         # fake Opus packets
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <stdbool.h>
#include <rss_ipc.h>
#include <rss_common.h>

static volatile sig_atomic_t g_running = 1;

static void sighandler(int sig)
{
	(void)sig;
	g_running = 0;
}

/* Audio codec IDs (match RAD/RSD) */
#define CODEC_PCMU 0
#define CODEC_PCMA 8
#define CODEC_L16  11
#define CODEC_AAC  97
#define CODEC_OPUS 111

/* Minimal valid JPEG: SOI + APP0 + EOI */
static const uint8_t fake_jpeg[] = {
	0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00,
	0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xD9,
};

/* A jpeg0 frame of about @kb KB: the fake JPEG with COM segments after SOI */
static uint8_t *make_big_jpeg(int kb, uint32_t *len)
{
	size_t segs = ((size_t)kb * 1024 + 65532) / 65533;
	size_t total = sizeof(fake_jpeg) + segs * (65533 + 4);
	uint8_t *buf = malloc(total);
	if (!buf)
		return NULL;
	size_t off = 0;
	buf[off++] = 0xFF;
	buf[off++] = 0xD8;
	for (size_t i = 0; i < segs; i++) {
		buf[off++] = 0xFF;
		buf[off++] = 0xFE;
		buf[off++] = 0xFF;
		buf[off++] = 0xFF;
		memset(buf + off, 'x', 65533);
		off += 65533;
	}
	memcpy(buf + off, fake_jpeg + 2, sizeof(fake_jpeg) - 2);
	off += sizeof(fake_jpeg) - 2;
	*len = (uint32_t)off;
	return buf;
}

/* H.264 NAL units */
static const uint8_t sps[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0,
			      0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xC8};
static const uint8_t pps[] = {0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80};

/* H.265 NAL units (RFC 7798, Annex B): VPS, PPS, and slice headers.
 * Parameter-set bytes are structurally valid; the payloads after the
 * headers are filler — rwd repacketizes NALs without parsing them, and
 * the point here is codec labeling and framing, not decodable video. */
static const uint8_t h265_vps[] = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0xC0, 0x01, 0xFF, 0xFF,
				   0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03,
				   0x00, 0x00, 0x03, 0x00, 0x3C, 0x95, 0x98, 0x09};
static const uint8_t h265_pps[] = {0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
				   0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
				   0x03, 0x00, 0x3C, 0x95, 0xA5, 0x81};

/* RSS codec ids for the video rings (match raptor_hal.h rss_codec_t) */
#define VIDEO_CODEC_H264 0
#define VIDEO_CODEC_H265 1

static int parse_codec(const char *name)
{
	if (!name || strcmp(name, "l16") == 0)
		return CODEC_L16;
	if (strcmp(name, "pcmu") == 0)
		return CODEC_PCMU;
	if (strcmp(name, "pcma") == 0)
		return CODEC_PCMA;
	if (strcmp(name, "aac") == 0)
		return CODEC_AAC;
	if (strcmp(name, "opus") == 0)
		return CODEC_OPUS;
	fprintf(stderr, "Unknown codec: %s (use: l16 pcmu pcma aac opus)\n", name);
	return -1;
}

static int audio_sample_rate(int codec)
{
	if (codec == CODEC_OPUS)
		return 48000;
	return 16000;
}

/* Generate a fake audio frame for the given codec.
 * Returns frame size in bytes. */
static int make_audio_frame(uint8_t *buf, int buf_size, int codec, uint32_t frame_num)
{
	(void)frame_num;

	switch (codec) {
	case CODEC_PCMU:
	case CODEC_PCMA:
		/* 20ms at 16kHz = 320 samples, 1 byte each for G.711 */
		if (buf_size < 320)
			return 0;
		memset(buf, 0x7F, 320); /* silence in mu-law/A-law */
		return 320;

	case CODEC_L16:
		/* 20ms at 16kHz = 320 samples, 2 bytes each (network byte order) */
		if (buf_size < 640)
			return 0;
		memset(buf, 0x00, 640); /* silence */
		return 640;

	case CODEC_AAC: {
		/* Fake raw AAC frame (no ADTS -- matches RAD's RAW_STREAM output).
		 * Real AAC frames start with various bit patterns; use recognizable
		 * but non-zero data so we can verify the ADTS wrapper works. */
		int frame_len = 128; /* typical AAC frame at low bitrate */
		if (buf_size < frame_len)
			return 0;
		memset(buf, 0xAA, frame_len);
		buf[0] = 0x01; /* fake AAC data (not silence) */
		return frame_len;
	}

	case CODEC_OPUS: {
		/* Fake Opus packet. Real Opus packets have a TOC byte:
		 * bits 7-3 = config, bit 2 = stereo, bits 1-0 = frame count.
		 * 0xFC = config 31 (48kHz, 20ms), mono, 1 frame */
		int pkt_len = 80; /* typical Opus packet */
		if (buf_size < pkt_len)
			return 0;
		memset(buf, 0x00, pkt_len);
		buf[0] = 0xFC; /* TOC: 20ms, mono, 1 frame */
		return pkt_len;
	}

	default:
		return 0;
	}
}

int main(int argc, char **argv)
{
	signal(SIGINT, sighandler);
	signal(SIGTERM, sighandler);

	rss_log_init("create_rings", RSS_LOG_INFO, RSS_LOG_TARGET_STDERR, NULL);

	bool no_audio = false;
	bool skip_video = false;
	const char *codec_arg = NULL;
	int jpeg_kb = 0;
	const char *hold_idr = NULL;
	const char *flip_codec_file = NULL;
	uint32_t video_codec = VIDEO_CODEC_H264;
	bool idr_asked = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--no-audio") == 0)
			no_audio = true;
		else if (strcmp(argv[i], "--jpeg-kb") == 0 && i + 1 < argc)
			jpeg_kb = atoi(argv[++i]);
		else if (strcmp(argv[i], "--hold-idr") == 0 && i + 1 < argc)
			hold_idr = argv[++i];
		else if (strcmp(argv[i], "--skip-video") == 0)
			skip_video = true;
		else if (strcmp(argv[i], "--video-codec") == 0 && i + 1 < argc) {
			if (strcmp(argv[++i], "h265") == 0)
				video_codec = VIDEO_CODEC_H265;
			else
				video_codec = VIDEO_CODEC_H264;
		} else if (strcmp(argv[i], "--flip-codec-file") == 0 && i + 1 < argc)
			flip_codec_file = argv[++i];
		else
			codec_arg = argv[i];
	}

	int audio_codec = parse_codec(codec_arg);
	if (audio_codec < 0)
		return 1;

	int sample_rate = audio_sample_rate(audio_codec);

	/* Create video rings (unless RVD owns them) */
	rss_ring_t *main_ring = NULL, *sub_ring = NULL;
	if (!skip_video) {
		main_ring = rss_ring_create("main", 16, 2 * 1024 * 1024);
		if (main_ring)
			rss_ring_set_stream_info(main_ring, 0, video_codec, 1920, 1080, 25, 1, 100,
						 40);

		sub_ring = rss_ring_create("sub", 16, 512 * 1024);
		if (sub_ring)
			rss_ring_set_stream_info(sub_ring, 1, video_codec, 640, 360, 25, 1, 66, 30);
	}

	/* Create JPEG rings */
	rss_ring_t *jpeg0 = rss_ring_create("jpeg0", 4, 512 * 1024);
	if (jpeg0)
		rss_ring_set_stream_info(jpeg0, 32, 2, 1920, 1080, 1, 1, 0, 0);

	rss_ring_t *jpeg1 = rss_ring_create("jpeg1", 4, 64 * 1024);
	if (jpeg1)
		rss_ring_set_stream_info(jpeg1, 33, 2, 640, 360, 1, 1, 0, 0);

	/* Create audio ring (skip if RAD handles audio) */
	rss_ring_t *audio = NULL;
	if (!no_audio) {
		audio = rss_ring_create("audio", 64, 256 * 1024);
		if (audio)
			rss_ring_set_stream_info(audio, 64, audio_codec, 0, 0, sample_rate, 1, 0,
						 0);
	}

	/* Create speaker ring (for RAD output / backchannel) */
	rss_ring_t *speaker = rss_ring_create("speaker", 32, 128 * 1024);
	if (speaker)
		rss_ring_set_stream_info(speaker, 65, CODEC_L16, 0, 0, 16000, 1, 0, 0);

	RSS_INFO("created rings: %s%sjpeg0 jpeg1 audio(codec=%d rate=%d) speaker",
		 skip_video ? "" : "main sub ", skip_video ? "" : "", audio_codec, sample_rate);

	/* Publish initial JPEG frames so RHD has data immediately */
	if (jpeg0)
		for (int i = 0; i < 4; i++)
			rss_ring_publish(jpeg0, fake_jpeg, sizeof(fake_jpeg), i * 40000, 0x30, 1,
					 RSS_SRC_SEQ_NONE);
	if (jpeg1)
		for (int i = 0; i < 4; i++)
			rss_ring_publish(jpeg1, fake_jpeg, sizeof(fake_jpeg), i * 40000, 0x30, 1,
					 RSS_SRC_SEQ_NONE);

	/* Build H265 IDR frame: [VPS][PPS][IDR_W_RADL] and P-frame:
	 * [TRAIL_R slice] — headers mirror the H264 layout so the
	 * Annex-B scan / start-code logic sees the same structure. */
	uint8_t h265_idr[4096];
	uint32_t h265_off = 0;
	memcpy(h265_idr + h265_off, h265_vps, sizeof(h265_vps));
	h265_off += (uint32_t)sizeof(h265_vps);
	memcpy(h265_idr + h265_off, h265_pps, sizeof(h265_pps));
	h265_off += (uint32_t)sizeof(h265_pps);
	h265_idr[h265_off++] = 0x00;
	h265_idr[h265_off++] = 0x00;
	h265_idr[h265_off++] = 0x00;
	h265_idr[h265_off++] = 0x01;
	h265_idr[h265_off++] = 0x26; /* IDR_W_RADL */
	h265_idr[h265_off++] = 0x01;
	h265_idr[h265_off++] = 0xAF;
	memset(h265_idr + h265_off, 0xAB, sizeof(h265_idr) - h265_off);

	uint8_t h265_p[512];
	h265_p[0] = 0x00;
	h265_p[1] = 0x00;
	h265_p[2] = 0x00;
	h265_p[3] = 0x01;
	h265_p[4] = 0x02; /* TRAIL_R */
	h265_p[5] = 0x01;
	memset(h265_p + 6, 0xCD, sizeof(h265_p) - 6);

	/* Build IDR frame: [SPS][PPS][IDR_slice] */
	uint8_t idr_frame[4096];
	uint32_t idr_off = 0;
	memcpy(idr_frame, sps, sizeof(sps));
	idr_off += sizeof(sps);
	memcpy(idr_frame + idr_off, pps, sizeof(pps));
	idr_off += sizeof(pps);
	idr_frame[idr_off++] = 0x00;
	idr_frame[idr_off++] = 0x00;
	idr_frame[idr_off++] = 0x00;
	idr_frame[idr_off++] = 0x01;
	idr_frame[idr_off++] = 0x65; /* IDR slice */
	memset(idr_frame + idr_off, 0xAB, sizeof(idr_frame) - idr_off);

	/* Build P-frame: [P_slice] */
	uint8_t p_frame[512];
	p_frame[0] = 0x00;
	p_frame[1] = 0x00;
	p_frame[2] = 0x00;
	p_frame[3] = 0x01;
	p_frame[4] = 0x41; /* P-slice */
	memset(p_frame + 5, 0xCD, sizeof(p_frame) - 5);

	/* Audio frame buffer */
	uint8_t audio_frame[4096];

	int64_t vts = 0; /* video timestamp (us) */
	int64_t ats = 0; /* audio timestamp (us) */
	uint32_t frame_num = 0;
	uint32_t big_len = 0;
	uint8_t *big_jpeg = jpeg_kb > 0 ? make_big_jpeg(jpeg_kb, &big_len) : NULL;

	RSS_INFO("publishing%s at 25fps (video codec=%s, audio codec=%d)...",
		 skip_video ? " auxiliary rings" : "main sub ",
		 video_codec == VIDEO_CODEC_H265 ? "H265" : "H264", audio_codec);

	while (g_running) {
		/* Live codec flip for the per-client enforcement test: when
		 * the gate file appears, the ring codec changes in place (the
		 * seqlock rewrite rvd does on an encoder restart), and the
		 * frame payloads switch with it. */
		if (flip_codec_file && access(flip_codec_file, F_OK) == 0) {
			uint32_t new_codec = (video_codec == VIDEO_CODEC_H265) ? VIDEO_CODEC_H264
									       : VIDEO_CODEC_H265;
			const rss_ring_header_t *mh =
				main_ring ? rss_ring_get_header(main_ring) : NULL;
			const rss_ring_header_t *sh =
				sub_ring ? rss_ring_get_header(sub_ring) : NULL;
			if (mh && sh && mh->codec != new_codec) {
				rss_ring_set_stream_info(main_ring, 0, new_codec, 1920, 1080, 25, 1,
							 100, 40);
				rss_ring_set_stream_info(sub_ring, 1, new_codec, 640, 360, 25, 1,
							 66, 30);
				video_codec = new_codec;
				RSS_INFO("video codec flipped to %s",
					 new_codec == VIDEO_CODEC_H265 ? "H265" : "H264");
			}
		}

		bool is_key = (frame_num % 50 == 0);
		if (hold_idr) {
			if (main_ring && rss_ring_check_idr(main_ring))
				idr_asked = true;
			if (idr_asked && access(hold_idr, F_OK) == 0) {
				is_key = true;
				hold_idr = NULL;
			} else {
				is_key = false;
			}
		}

		if (!skip_video) {
			const uint8_t *data;
			uint32_t len;
			uint16_t nal;
			if (video_codec == VIDEO_CODEC_H265) {
				data = is_key ? h265_idr : h265_p;
				len = is_key ? (uint32_t)sizeof(h265_idr)
					     : (uint32_t)sizeof(h265_p);
				nal = is_key ? 0x26 : 0x02;
			} else {
				data = is_key ? idr_frame : p_frame;
				len = is_key ? (uint32_t)sizeof(idr_frame)
					     : (uint32_t)sizeof(p_frame);
				nal = is_key ? 0x13 : 0x14;
			}

			rss_iov_t viov = {.data = data, .length = len};
			if (main_ring)
				rss_ring_publish_iov(main_ring, &viov, 1, vts, nal, is_key ? 1 : 0,
						     RSS_SRC_SEQ_NONE);
			if (sub_ring)
				rss_ring_publish_iov(sub_ring, &viov, 1, vts, nal, is_key ? 1 : 0,
						     RSS_SRC_SEQ_NONE);
		}

		/* Publish JPEG snapshot at 5fps (every 5th video frame) */
		if (frame_num % 5 == 0) {
			rss_iov_t jiov = {.data = fake_jpeg, .length = sizeof(fake_jpeg)};
			rss_iov_t j0iov =
				big_jpeg ? (rss_iov_t){.data = big_jpeg, .length = big_len} : jiov;
			if (jpeg0)
				rss_ring_publish_iov(jpeg0, &j0iov, 1, vts, 0x30, 1,
						     RSS_SRC_SEQ_NONE);
			if (jpeg1)
				rss_ring_publish_iov(jpeg1, &jiov, 1, vts, 0x30, 1,
						     RSS_SRC_SEQ_NONE);
		}

		/* 2 audio frames per video frame (20ms audio x 2 = 40ms = 1 video frame) */
		for (int a = 0; a < 2; a++) {
			int alen = make_audio_frame(audio_frame, sizeof(audio_frame), audio_codec,
						    frame_num * 2 + a);
			if (alen > 0 && audio) {
				rss_iov_t aiov = {.data = audio_frame, .length = (uint32_t)alen};
				rss_ring_publish_iov(audio, &aiov, 1, ats, audio_codec, 0,
						     RSS_SRC_SEQ_NONE);
			}
			ats += 20000; /* 20ms in us */
		}

		vts += 40000; /* 40ms = 25fps */
		frame_num++;

		usleep(40000);
	}

	/* Cleanup */
	if (main_ring)
		rss_ring_destroy(main_ring);
	if (sub_ring)
		rss_ring_destroy(sub_ring);
	free(big_jpeg);
	if (jpeg0)
		rss_ring_destroy(jpeg0);
	if (jpeg1)
		rss_ring_destroy(jpeg1);
	if (audio)
		rss_ring_destroy(audio);
	if (speaker)
		rss_ring_destroy(speaker);

	RSS_INFO("rings destroyed");
	return 0;
}
