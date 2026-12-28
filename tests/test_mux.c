#include "greatest.h"
#include "rmr_mux.h"
#include "rmr_timelapse.h"

#include <stdlib.h>
#include <string.h>

/* ── Memory write callback ── */

static uint8_t *g_buf;
static uint32_t g_len;
static uint32_t g_cap;

static void mux_buf_reset(void)
{
	free(g_buf);
	g_buf = NULL;
	g_len = 0;
	g_cap = 0;
}

static int mem_write(const void *buf, uint32_t len, void *ctx)
{
	(void)ctx;
	if (g_len + len > g_cap) {
		uint32_t new_cap = (g_cap + len) * 2;
		if (new_cap < 65536)
			new_cap = 65536;
		uint8_t *nb = realloc(g_buf, new_cap);
		if (!nb)
			return -1;
		g_buf = nb;
		g_cap = new_cap;
	}
	memcpy(g_buf + g_len, buf, len);
	g_len += len;
	return 0;
}

/* ── Box parsing helpers ── */

static uint32_t rd32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t rd64(const uint8_t *p)
{
	return ((uint64_t)rd32(p) << 32) | rd32(p + 4);
}

/* Find a box by 4cc type in [start, start+len). Returns offset or -1. */
static int find_box(const uint8_t *data, uint32_t len, const char *type)
{
	uint32_t off = 0;
	while (off + 8 <= len) {
		uint32_t box_size = rd32(data + off);
		if (box_size < 8 || off + box_size > len)
			break;
		if (memcmp(data + off + 4, type, 4) == 0)
			return (int)off;
		off += box_size;
	}
	return -1;
}

/* Find a box inside a container box (skip container's 8-byte header) */
static int find_child_box(const uint8_t *data, uint32_t len, uint32_t parent_off, const char *type)
{
	uint32_t parent_size = rd32(data + parent_off);
	if (parent_off + parent_size > len)
		return -1;
	uint32_t payload_off = parent_off + 8;
	uint32_t payload_len = parent_size - 8;
	int child = find_box(data + payload_off, payload_len, type);
	return child >= 0 ? (int)(payload_off + (uint32_t)child) : -1;
}

/* Test data */
static const uint8_t test_sps[] = {0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xC8};
static const uint8_t test_pps[] = {0x68, 0xCE, 0x38, 0x80};

static uint8_t *make_fake_nal(uint32_t payload_size, uint8_t nal_type, uint32_t *out_size)
{
	*out_size = 4 + payload_size;
	uint8_t *buf = malloc(*out_size);
	if (!buf)
		return NULL;
	buf[0] = (payload_size >> 24) & 0xFF;
	buf[1] = (payload_size >> 16) & 0xFF;
	buf[2] = (payload_size >> 8) & 0xFF;
	buf[3] = payload_size & 0xFF;
	buf[4] = nal_type;
	memset(buf + 5, 0xAB, payload_size - 1);
	return buf;
}

/* ── Tests ── */

TEST mux_video_h264(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	/* One GOP: IDR + 4 P-frames */
	for (int i = 0; i < 5; i++) {
		bool key = (i == 0);
		uint32_t ns;
		uint8_t *nal = make_fake_nal(key ? 2048 : 512, key ? 0x65 : 0x41, &ns);
		rmr_video_sample_t vs = {
			.data = nal, .size = ns, .dts = i * 3600, .pts = i * 3600, .is_key = key};
		rmr_mux_write_video(mux, &vs);
		free(nal);
	}
	rmr_mux_flush_fragment(mux);
	rmr_mux_destroy(mux);

	/* Verify boxes */
	ASSERT(g_len > 0);
	int ftyp = find_box(g_buf, g_len, "ftyp");
	ASSERT(ftyp >= 0);
	/* ftyp should contain "isom" brand */
	ASSERT(memmem(g_buf + ftyp, rd32(g_buf + ftyp), "isom", 4));

	int moov = find_box(g_buf, g_len, "moov");
	ASSERT(moov >= 0);

	int moof = find_box(g_buf, g_len, "moof");
	ASSERT(moof >= 0);

	int mdat = find_box(g_buf, g_len, "mdat");
	ASSERT(mdat >= 0);

	mux_buf_reset();
	PASS();
}

TEST mux_video_h265(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	/* H.265 VPS/SPS/PPS (minimal test data) */
	uint8_t vps[] = {0x40, 0x01, 0x0C, 0x01};
	uint8_t sps265[] = {0x42, 0x01, 0x01, 0x01};
	uint8_t pps265[] = {0x44, 0x01, 0xC0};

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H265, .width = 1920, .height = 1080, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, sps265, sizeof(sps265), pps265, sizeof(pps265), vps,
			  sizeof(vps));
	rmr_mux_start(mux);

	/* One keyframe */
	uint32_t ns;
	uint8_t *nal = make_fake_nal(1024, 0x26, &ns); /* IDR NAL for H.265 */
	rmr_video_sample_t vs = {.data = nal, .size = ns, .dts = 0, .pts = 0, .is_key = true};
	rmr_mux_write_video(mux, &vs);
	free(nal);
	rmr_mux_flush_fragment(mux);
	rmr_mux_destroy(mux);

	/* Verify moov contains hev1 or hvc1 box (H.265 codec) */
	int moov = find_box(g_buf, g_len, "moov");
	ASSERT(moov >= 0);
	/* Look for hvcC configuration box somewhere in the output */
	ASSERT(memmem(g_buf, g_len, "hvcC", 4) || memmem(g_buf, g_len, "hev1", 4));

	mux_buf_reset();
	PASS();
}

/* Timelapse shape: fragment per sample, so no sample ever has a
 * successor to derive its duration from. The declared duration must be
 * the caller's grid step; the legacy 25fps guess contradicts any other
 * playback rate's DTS grid and players drop or stretch frames. */
TEST mux_single_sample_fragment_duration(void)
{
	for (int pass = 0; pass < 2; pass++) {
		uint32_t declared = pass == 0 ? 3000 : 0; /* 30fps grid vs legacy */
		uint32_t expect = pass == 0 ? 3000 : 3600;

		mux_buf_reset();
		rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
		ASSERT(mux);
		rmr_video_params_t vp = {.codec = RMR_CODEC_H264,
					 .width = 640,
					 .height = 480,
					 .timescale = 90000,
					 .default_duration = declared};
		rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps),
				  NULL, 0);
		rmr_mux_start(mux);

		for (int i = 0; i < 3; i++) {
			if (i > 0)
				rmr_mux_flush_fragment(mux);
			uint32_t ns;
			uint8_t *nal = make_fake_nal(1024, 0x65, &ns);
			rmr_video_sample_t vs = {.data = nal,
						 .size = ns,
						 .dts = i * 3000,
						 .pts = i * 3000,
						 .is_key = true};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		rmr_mux_flush_fragment(mux);
		rmr_mux_destroy(mux);

		/* Every trun holds one sample declaring the expected step
		 * (layout: tag, ver/flags, sample_count, data_offset,
		 * then the first sample's duration). */
		int truns = 0;
		const uint8_t *p = g_buf;
		uint32_t left = g_len;
		for (;;) {
			const uint8_t *hit = memmem(p, left, "trun", 4);
			if (!hit)
				break;
			ASSERT(hit + 20 <= g_buf + g_len);
			ASSERT_EQ(1, rd32(hit + 8));
			ASSERT_EQ(expect, rd32(hit + 16));
			truns++;
			left -= (uint32_t)(hit + 4 - p);
			p = hit + 4;
		}
		ASSERT_EQ(3, truns);
		mux_buf_reset();
	}
	PASS();
}

/* The seam the timelapse writer lives on: rmr_tl_sample_dts90's grid
 * and the mux's declared duration must describe the same timeline for
 * ANY playback rate the user can set (config or runtime). Drive both
 * the way the daemon does (fragment per sample, default_duration =
 * 90000/fps) and assert the file agrees with itself: each fragment's
 * tfdt equals the previous tfdt plus its declared duration, within
 * the 1-tick truncation wobble of a rate that does not divide 90000.
 * This is the pairing whose absence shipped files that declared a
 * 25fps duration on a 30fps DTS grid. */
TEST mux_timelapse_grid_all_rates(void)
{
	static const int rates[] = {1, 7, 15, 24, 30, 60, 120};
	for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
		int fps = rates[r];
		mux_buf_reset();
		rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
		ASSERT(mux);
		rmr_video_params_t vp = {.codec = RMR_CODEC_H264,
					 .width = 640,
					 .height = 480,
					 .timescale = 90000,
					 .default_duration = 90000u / (uint32_t)fps};
		rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps),
				  NULL, 0);
		rmr_mux_start(mux);

		rmr_tl_t tl;
		rmr_tl_init(&tl, 10, fps, 0);
		rmr_tl_file_opened(&tl, 20260827);

		for (int i = 0; i < 10; i++) {
			if (i > 0)
				rmr_mux_flush_fragment(mux);
			uint32_t ns;
			uint8_t *nal = make_fake_nal(512, 0x65, &ns);
			int64_t dts = rmr_tl_sample_dts90(&tl);
			rmr_video_sample_t vs = {
				.data = nal, .size = ns, .dts = dts, .pts = dts, .is_key = true};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		rmr_mux_flush_fragment(mux);
		rmr_mux_destroy(mux);

		/* Walk fragments: each tfdt must continue where the prior
		 * fragment's declared duration left off. */
		int frags = 0;
		uint64_t expect = 0;
		const uint8_t *p = g_buf;
		uint32_t left = g_len;
		for (;;) {
			const uint8_t *tfdt = memmem(p, left, "tfdt", 4);
			if (!tfdt)
				break;
			ASSERT(tfdt + 16 <= g_buf + g_len);
			uint64_t base = rd64(tfdt + 8);
			uint32_t after = (uint32_t)(g_buf + g_len - (tfdt + 4));
			const uint8_t *trun = memmem(tfdt + 4, after, "trun", 4);
			ASSERT(trun && trun + 20 <= g_buf + g_len);
			uint32_t dur = rd32(trun + 16);
			if (frags == 0)
				ASSERT_EQ(0, (int)base);
			else
				ASSERT(base >= expect && base - expect <= 1);
			expect = base + dur;
			frags++;
			left -= (uint32_t)(tfdt + 4 - p);
			p = tfdt + 4;
		}
		ASSERT_EQ(10, frags);
		mux_buf_reset();
	}
	PASS();
}

TEST mux_audio_pcmu(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_audio_params_t ap = {
		.codec = RMR_AUDIO_PCMU, .sample_rate = 8000, .channels = 1, .bits_per_sample = 8};
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_start(mux);

	/* Push audio samples */
	uint8_t audio[160];
	memset(audio, 0x80, sizeof(audio));
	for (int i = 0; i < 10; i++) {
		rmr_audio_sample_t as = {.data = audio, .size = sizeof(audio), .dts = i * 160};
		rmr_mux_write_audio(mux, &as);
	}
	rmr_mux_flush_fragment(mux);
	rmr_mux_destroy(mux);

	ASSERT(g_len > 0);
	ASSERT(find_box(g_buf, g_len, "moov") >= 0);
	ASSERT(find_box(g_buf, g_len, "moof") >= 0);
	ASSERT(find_box(g_buf, g_len, "mdat") >= 0);

	mux_buf_reset();
	PASS();
}

TEST mux_combined(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_audio_params_t ap = {
		.codec = RMR_AUDIO_L16, .sample_rate = 16000, .channels = 1, .bits_per_sample = 16};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_start(mux);

	/* 1 keyframe + audio */
	uint32_t ns;
	uint8_t *nal = make_fake_nal(1024, 0x65, &ns);
	rmr_video_sample_t vs = {.data = nal, .size = ns, .dts = 0, .pts = 0, .is_key = true};
	rmr_mux_write_video(mux, &vs);
	free(nal);

	uint8_t audio[320];
	memset(audio, 0x80, sizeof(audio));
	rmr_audio_sample_t as = {.data = audio, .size = sizeof(audio), .dts = 0};
	rmr_mux_write_audio(mux, &as);

	rmr_mux_flush_fragment(mux);
	rmr_mux_destroy(mux);

	ASSERT(g_len > 0);
	int moov = find_box(g_buf, g_len, "moov");
	ASSERT(moov >= 0);

	/* moov should contain mvhd + at least 2 trak boxes */
	int trak1 = find_child_box(g_buf, g_len, (uint32_t)moov, "trak");
	ASSERT(trak1 >= 0);
	/* Find second trak after first */
	uint32_t first_trak_size = rd32(g_buf + trak1);
	uint32_t after_trak1 = (uint32_t)trak1 + first_trak_size;
	uint32_t moov_end = (uint32_t)moov + rd32(g_buf + moov);
	int trak2 = find_box(g_buf + after_trak1, moov_end - after_trak1, "trak");
	ASSERT(trak2 >= 0);

	mux_buf_reset();
	PASS();
}

TEST mux_multi_fragment(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	int64_t dts = 0;
	for (int gop = 0; gop < 3; gop++) {
		for (int f = 0; f < 5; f++) {
			bool key = (f == 0);
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 1024 : 256, key ? 0x65 : 0x41, &ns);
			rmr_video_sample_t vs = {
				.data = nal, .size = ns, .dts = dts, .pts = dts, .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
			dts += 3600;
		}
		rmr_mux_flush_fragment(mux);
	}
	rmr_mux_destroy(mux);

	/* Count moof boxes — should be 3 */
	int moof_count = 0;
	uint32_t off = 0;
	while (off + 8 <= g_len) {
		uint32_t box_size = rd32(g_buf + off);
		if (box_size < 8 || off + box_size > g_len)
			break;
		if (memcmp(g_buf + off + 4, "moof", 4) == 0)
			moof_count++;
		off += box_size;
	}
	ASSERT_EQ(3, moof_count);

	mux_buf_reset();
	PASS();
}

TEST mux_verify_avcC(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);
	rmr_mux_destroy(mux);

	/* Just the init segment (ftyp + moov), check for avcC box containing SPS/PPS */
	ASSERT(g_len > 0);
	void *avcc = memmem(g_buf, g_len, "avcC", 4);
	ASSERT(avcc);
	/* SPS data should appear in the output after avcC */
	ASSERT(memmem(g_buf, g_len, test_sps, sizeof(test_sps)));
	/* PPS data should appear too */
	ASSERT(memmem(g_buf, g_len, test_pps, sizeof(test_pps)));

	mux_buf_reset();
	PASS();
}

TEST mux_finalize(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	uint32_t ns;
	uint8_t *nal = make_fake_nal(512, 0x65, &ns);
	rmr_video_sample_t vs = {.data = nal, .size = ns, .dts = 0, .pts = 0, .is_key = true};
	rmr_mux_write_video(mux, &vs);
	free(nal);
	rmr_mux_flush_fragment(mux);

	uint32_t pre_finalize = g_len;
	rmr_mux_finalize(mux);
	/* finalize should write something (mfra box) */
	ASSERT(g_len > pre_finalize);
	ASSERT(find_box(g_buf, g_len, "mfra") >= 0);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* ── Edge-case tests ── */

TEST mux_empty_flush(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	uint32_t after_init = g_len;
	/* Flush with zero samples — should not crash, should not write anything */
	int ret = rmr_mux_flush_fragment(mux);
	ASSERT_EQ(0, ret);
	ASSERT_EQ(after_init, g_len); /* no new data */

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_double_flush(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	uint32_t ns;
	uint8_t *nal = make_fake_nal(256, 0x65, &ns);
	rmr_video_sample_t vs = {.data = nal, .size = ns, .dts = 0, .pts = 0, .is_key = true};
	rmr_mux_write_video(mux, &vs);
	free(nal);

	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	uint32_t after_first_flush = g_len;

	/* Second flush with no new data — should be harmless */
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	ASSERT_EQ(after_first_flush, g_len);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_start_no_tracks(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	/* Start without setting any tracks — should fail */
	int ret = rmr_mux_start(mux);
	ASSERT_EQ(-1, ret);
	ASSERT_EQ(0u, g_len); /* nothing written */

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_single_sample_fragment(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	/* Single keyframe, immediate flush */
	uint32_t ns;
	uint8_t *nal = make_fake_nal(512, 0x65, &ns);
	rmr_video_sample_t vs = {.data = nal, .size = ns, .dts = 0, .pts = 0, .is_key = true};
	rmr_mux_write_video(mux, &vs);
	free(nal);

	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));

	/* Should produce valid ftyp + moov + moof + mdat */
	ASSERT(find_box(g_buf, g_len, "ftyp") >= 0);
	ASSERT(find_box(g_buf, g_len, "moov") >= 0);
	ASSERT(find_box(g_buf, g_len, "moof") >= 0);
	ASSERT(find_box(g_buf, g_len, "mdat") >= 0);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_large_timestamps(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	/* Simulate 24 hours of recording at 90kHz timescale.
	 * 24h = 86400s * 90000 = 7,776,000,000 — exceeds uint32 max.
	 * The muxer uses int64_t for DTS and 64-bit tfdt, so this should work. */
	int64_t base_dts = 7776000000LL;
	for (int i = 0; i < 5; i++) {
		bool key = (i == 0);
		uint32_t ns;
		uint8_t *nal = make_fake_nal(key ? 1024 : 256, key ? 0x65 : 0x41, &ns);
		rmr_video_sample_t vs = {.data = nal,
					 .size = ns,
					 .dts = base_dts + i * 3600,
					 .pts = base_dts + i * 3600,
					 .is_key = key};
		rmr_mux_write_video(mux, &vs);
		free(nal);
	}
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));

	/* Should not crash and should produce valid boxes */
	ASSERT(find_box(g_buf, g_len, "moof") >= 0);
	ASSERT(find_box(g_buf, g_len, "mdat") >= 0);

	/* Verify tfdt contains 64-bit timestamp: look for tfdt box,
	 * version byte should be 1 (64-bit decode time) */
	void *tfdt = memmem(g_buf, g_len, "tfdt", 4);
	ASSERT(tfdt);
	/* tfdt box: [size:4][type:4][version:1][flags:3][base_media_decode_time:8]
	 * version byte is right after the "tfdt" fourcc */
	uint8_t *tfdt_ver = (uint8_t *)tfdt + 4;
	ASSERT_EQ(1, *tfdt_ver); /* version 1 = 64-bit timestamps */

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_cts_offset(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);

	/* PTS != DTS: simulate reordering (PTS ahead of DTS by 2 frames) */
	uint32_t ns;
	uint8_t *nal = make_fake_nal(512, 0x65, &ns);
	rmr_video_sample_t vs = {.data = nal, .size = ns, .dts = 0, .pts = 7200, .is_key = true};
	rmr_mux_write_video(mux, &vs);
	free(nal);

	nal = make_fake_nal(256, 0x41, &ns);
	rmr_video_sample_t vs2 = {
		.data = nal, .size = ns, .dts = 3600, .pts = 3600, .is_key = false};
	rmr_mux_write_video(mux, &vs2);
	free(nal);

	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));

	/* Verify trun has composition_time_offsets flag (0x000800) */
	void *trun = memmem(g_buf, g_len, "trun", 4);
	ASSERT(trun);
	/* trun box: [size:4]["trun":4][version:1][flags:3] */
	uint8_t *trun_flags = (uint8_t *)trun + 4 + 1; /* skip version byte */
	uint32_t flags =
		((uint32_t)trun_flags[0] << 16) | ((uint32_t)trun_flags[1] << 8) | trun_flags[2];
	ASSERT(flags & 0x000800); /* sample_composition_time_offsets_present */

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_null_inputs(void)
{
	/* NULL write function */
	ASSERT_EQ(NULL, rmr_mux_create(NULL, NULL));

	/* NULL mux */
	ASSERT_EQ(-1, rmr_mux_start(NULL));
	ASSERT_EQ(-1, rmr_mux_flush_fragment(NULL));
	ASSERT_EQ(-1, rmr_mux_finalize(NULL));

	/* set_video with missing params */
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);
	ASSERT_EQ(-1, rmr_mux_set_video(mux, NULL, test_sps, sizeof(test_sps), test_pps,
					sizeof(test_pps), NULL, 0));

	/* write_video with NULL sample */
	ASSERT_EQ(-1, rmr_mux_write_video(mux, NULL));

	/* write_video with zero-size sample */
	rmr_video_sample_t vs = {.data = test_sps, .size = 0, .dts = 0, .pts = 0, .is_key = true};
	ASSERT_EQ(-1, rmr_mux_write_video(mux, &vs));

	rmr_mux_destroy(mux);
	PASS();
}

TEST mux_audio_aac(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_audio_params_t ap = {
		.codec = RMR_AUDIO_AAC, .sample_rate = 16000, .channels = 1, .bits_per_sample = 16};
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_start(mux);

	/* Push AAC frames (1024 samples per frame at 16kHz = 64ms) */
	uint8_t aac_frame[128];
	memset(aac_frame, 0x21, sizeof(aac_frame));
	for (int i = 0; i < 10; i++) {
		rmr_audio_sample_t as = {
			.data = aac_frame, .size = sizeof(aac_frame), .dts = i * 1024};
		rmr_mux_write_audio(mux, &as);
	}
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));

	/* Verify mp4a + esds boxes exist (AAC-specific) */
	ASSERT(memmem(g_buf, g_len, "mp4a", 4));
	ASSERT(memmem(g_buf, g_len, "esds", 4));

	/* esds should NOT be present for non-AAC codecs — verify by absence of
	 * "ulaw" or "Opus" boxes */
	ASSERT_FALSE(memmem(g_buf, g_len, "ulaw", 4));
	ASSERT_FALSE(memmem(g_buf, g_len, "dOps", 4));

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_audio_opus(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_audio_params_t ap = {.codec = RMR_AUDIO_OPUS,
				 .sample_rate = 16000,
				 .channels = 1,
				 .bits_per_sample = 16};
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_start(mux);

	/* Push Opus frames (20ms at 16kHz = 320 samples) */
	uint8_t opus_frame[64];
	memset(opus_frame, 0x42, sizeof(opus_frame));
	for (int i = 0; i < 10; i++) {
		rmr_audio_sample_t as = {
			.data = opus_frame, .size = sizeof(opus_frame), .dts = i * 320};
		rmr_mux_write_audio(mux, &as);
	}
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));

	/* Verify Opus + dOps boxes exist */
	ASSERT(memmem(g_buf, g_len, "Opus", 4));
	ASSERT(memmem(g_buf, g_len, "dOps", 4));

	/* Should NOT have AAC or PCM boxes */
	ASSERT_FALSE(memmem(g_buf, g_len, "mp4a", 4));
	ASSERT_FALSE(memmem(g_buf, g_len, "esds", 4));

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_av_duration(void)
{
	/* Real-world scenario: 25fps video (3600 ticks at 90kHz) interleaved
	 * with 50fps audio (160 samples at 8kHz = 20ms frames).
	 * Two audio frames per video frame. Verify both tracks produce
	 * valid fragments with correct sample counts and mdat sizes. */
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_audio_params_t ap = {
		.codec = RMR_AUDIO_PCMU, .sample_rate = 8000, .channels = 1, .bits_per_sample = 8};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_start(mux);

	int64_t v_dts = 0;
	int64_t a_dts = 0;
	uint32_t total_v_data = 0;
	uint32_t total_a_data = 0;

	/* 1 second: 25 video frames + 50 audio frames */
	for (int f = 0; f < 25; f++) {
		bool key = (f == 0);
		uint32_t ns;
		uint8_t *nal = make_fake_nal(key ? 4096 : 512, key ? 0x65 : 0x41, &ns);
		rmr_video_sample_t vs = {
			.data = nal, .size = ns, .dts = v_dts, .pts = v_dts, .is_key = key};
		rmr_mux_write_video(mux, &vs);
		total_v_data += ns;
		free(nal);
		v_dts += 3600;

		/* 2 audio frames per video frame */
		for (int a = 0; a < 2; a++) {
			uint8_t audio[160]; /* 20ms at 8kHz, 8-bit */
			memset(audio, 0x80, sizeof(audio));
			rmr_audio_sample_t as = {
				.data = audio, .size = sizeof(audio), .dts = a_dts};
			rmr_mux_write_audio(mux, &as);
			total_a_data += sizeof(audio);
			a_dts += 160;
		}
	}
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));

	/* Verify structure */
	ASSERT(find_box(g_buf, g_len, "moof") >= 0);

	int mdat_off = find_box(g_buf, g_len, "mdat");
	ASSERT(mdat_off >= 0);
	uint32_t mdat_size = rd32(g_buf + mdat_off);
	/* mdat should contain all video + audio data + 8 byte header */
	ASSERT_EQ(8 + total_v_data + total_a_data, mdat_size);

	/* Count trun boxes — should be 2 (one video, one audio) */
	int trun_count = 0;
	for (uint32_t i = 0; i + 4 <= g_len; i++) {
		if (memcmp(g_buf + i, "trun", 4) == 0)
			trun_count++;
	}
	ASSERT_EQ(2, trun_count);

	/* Find the two trun boxes and verify sample counts.
	 * trun format: [size:4]["trun":4][ver:1][flags:3][sample_count:4]... */
	int truns_found = 0;
	for (uint32_t i = 0; i + 16 <= g_len; i++) {
		if (memcmp(g_buf + i + 4, "trun", 4) == 0) {
			uint32_t sample_count = rd32(g_buf + i + 12);
			if (truns_found == 0)
				ASSERT_EQ(25u, sample_count); /* video: 25 frames */
			else
				ASSERT_EQ(50u, sample_count); /* audio: 50 frames */
			truns_found++;
		}
	}
	ASSERT_EQ(2, truns_found);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_discard_fragment_leaves_gap(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);
	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_start(mux);
	ASSERT_EQ(0, rmr_mux_pending_bytes(mux));

	/* GOP 1 is discarded, GOP 2 (90000 ticks later) is written */
	for (int g = 0; g < 2; g++) {
		for (int i = 0; i < 5; i++) {
			bool key = (i == 0);
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 2048 : 512, key ? 0x65 : 0x41, &ns);
			int64_t dts = g * 90000 + i * 3600;
			rmr_video_sample_t vs = {
				.data = nal, .size = ns, .dts = dts, .pts = dts, .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		if (g == 0) {
			uint32_t before = g_len;
			ASSERT(rmr_mux_pending_bytes(mux) > 2048 + 4 * 512);
			ASSERT_EQ(5, rmr_mux_discard_fragment(mux));
			ASSERT_EQ(0, rmr_mux_pending_bytes(mux));
			ASSERT_EQ(before, g_len); /* nothing written */
		}
	}
	rmr_mux_flush_fragment(mux);
	rmr_mux_destroy(mux);

	/* one fragment only, its tfdt the second GOP's own start */
	int moof = find_box(g_buf, g_len, "moof");
	ASSERT(moof >= 0);
	ASSERT_EQ(-1, find_box(g_buf + moof + 8, g_len - moof - 8, "moof"));
	uint8_t *tfdt = memmem(g_buf + moof, g_len - moof, "tfdt", 4);
	ASSERT(tfdt);
	uint64_t base = 0;
	for (int i = 0; i < 8; i++)
		base = base << 8 | tfdt[8 + i];
	ASSERT_EQ(90000, (int)base);
	PASS();
}

/* ── sidx / mehd / mfro (the seekable index of a fragmented file) ── */

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}

/* Check the sidx at sidx_off (reserved for cap references) against the
 * moof+mdat pairs that follow it, one reference each, then mfra. `stride`
 * is one trun entry's size: 16 for video (duration, size, flags, cts), 8
 * for audio (duration, size). Returns the number of references checked
 * (the ASSERTs report any mismatch). */
static int check_sidx_index(uint32_t sidx_off, uint32_t cap, uint32_t ref_id, uint32_t timescale,
			    const uint32_t *dur_per_frag, int frags, uint32_t stride)
{
	const uint8_t *s = g_buf + sidx_off;
	ASSERT(memcmp(s + 4, "sidx", 4) == 0);
	ASSERT_EQ(40u + 12u * cap, rd32(s)); /* the box keeps its reserved size */
	ASSERT_EQ(1, s[8]);
	ASSERT_EQ(ref_id, rd32(s + 12));
	ASSERT_EQ(timescale, rd32(s + 16));
	ASSERT_EQ(0u, (uint32_t)rd64(s + 28)); /* first_offset */
	ASSERT_EQ(frags, rd16(s + 38));	       /* reference_count */

	/* the fragments follow the box, one reference each, contiguous */
	uint32_t off = sidx_off + rd32(s);
	int64_t ept_expect = 0;
	for (int g = 0; g < frags; g++) {
		const uint8_t *r = s + 40 + 12 * g;
		const uint8_t *m = g_buf + off;
		ASSERT(memcmp(m + 4, "moof", 4) == 0);
		uint32_t moof_size = rd32(m);
		uint32_t mdat_off = off + moof_size;
		ASSERT(memcmp(g_buf + mdat_off + 4, "mdat", 4) == 0);
		uint32_t span = moof_size + rd32(g_buf + mdat_off);
		if (g + 1 == frags)
			span += 16; /* the count box, inside the last reference */

		/* media reference, the whole moof + mdat, starts on a sync sample */
		ASSERT_EQ(0u, rd32(r) >> 31);
		ASSERT_EQ(span, rd32(r) & 0x7FFFFFFFu);
		ASSERT_EQ(dur_per_frag[g], rd32(r + 4));
		ASSERT_EQ(0x90000000u, rd32(r + 8));

		/* the moof's decode time is the running sum, its trun sums to the
		 * reference's duration */
		uint8_t *tfdt = memmem(m, moof_size, "tfdt", 4);
		ASSERT(tfdt);
		ASSERT_EQ((uint64_t)ept_expect, rd64(tfdt + 8));
		uint8_t *trun = memmem(m, moof_size, "trun", 4);
		ASSERT(trun);
		uint32_t n = rd32(trun + 8), sum = 0;
		for (uint32_t i = 0; i < n; i++)
			sum += rd32(trun + 16 + stride * i);
		ASSERT_EQ(dur_per_frag[g], sum);

		ept_expect += sum;
		off = mdat_off + rd32(g_buf + mdat_off);
	}
	if (memcmp(g_buf + off + 4, "free", 4) == 0) {
		ASSERT(memcmp(g_buf + off + 8, "RMR1", 4) == 0);
		ASSERT_EQ(frags, rd16(g_buf + off + 12));
		off += rd32(g_buf + off);
	}
	ASSERT(memcmp(g_buf + off + 4, "mfra", 4) == 0);
	return frags;
}

TEST mux_sidx_mehd_video(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	/* three GOPs of three frames, 25 fps on the 90 kHz clock */
	for (int g = 0; g < 3; g++) {
		for (int f = 0; f < 3; f++) {
			int i = g * 3 + f;
			bool key = f == 0;
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 512 : 128, key ? 0x65 : 0x41, &ns);
			rmr_video_sample_t vs = {.data = nal,
						 .size = ns,
						 .dts = i * 3600LL,
						 .pts = i * 3600LL,
						 .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	/* ftyp, moov, then the sidx reservation right after it */
	ASSERT(memcmp(g_buf + 4, "ftyp", 4) == 0);
	uint32_t moov_off = rd32(g_buf);
	ASSERT(memcmp(g_buf + moov_off + 4, "moov", 4) == 0);
	uint32_t first = moov_off + rd32(g_buf + moov_off);
	ASSERT(memcmp(g_buf + first + 4, "sidx", 4) == 0);
	ASSERT_EQ(40u + 12u * 8, rd32(g_buf + first));

	/* until the caller patches it the reservation reads as an empty index */
	ASSERT_EQ(0, g_buf[first + 8]);
	ASSERT_EQ(0u, (uint32_t)rd64(g_buf + first + 20));
	ASSERT_EQ(0, rd16(g_buf + first + 38));

	uint32_t durs[3] = {3 * 3600, 3 * 3600, 3 * 3600};
	uint8_t *ipatch;
	uint32_t ilen;
	uint64_t ioff;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &ipatch, &ilen, &ioff));
	ASSERT_EQ(40u + 12u * 3, ilen);
	ASSERT_EQ((uint64_t)first, ioff);
	memcpy(g_buf + ioff, ipatch, ilen);
	free(ipatch);
	ASSERT_EQ(3, check_sidx_index(first, 8, 1, 90000, durs, 3, 16));

	/* mfra is last; its mfro (8 bytes in) holds the mfra size in its own
	 * size field, the last 4 bytes of mfro */
	uint8_t *mfra = memmem(g_buf + first, g_len - first, "mfra", 4) - 4;
	ASSERT(mfra);
	ASSERT_EQ(rd32(mfra), rd32(mfra + 20));
	ASSERT_EQ((uint32_t)(mfra - g_buf) + rd32(mfra), g_len);

	/* mehd in mvex: zero until the caller patches it */
	uint32_t mvex = (uint32_t)find_child_box(g_buf, g_len, moov_off, "mvex");
	uint32_t mehd = (uint32_t)find_child_box(g_buf, g_len, mvex, "mehd");
	ASSERT(memcmp(g_buf + mehd + 4, "mehd", 4) == 0);
	ASSERT_EQ(20u, rd32(g_buf + mehd));
	ASSERT_EQ(1, g_buf[mehd + 8]);
	ASSERT_EQ(0u, (uint32_t)rd64(g_buf + mehd + 12));

	/* the index names it, with the duration of the fragments written */
	uint8_t *patch;
	uint32_t plen;
	uint64_t poff;
	ASSERT_EQ(0, rmr_mux_mehd_index(mux, &patch, &plen, &poff));
	ASSERT_EQ(20u, plen);
	ASSERT_EQ((uint64_t)mehd, poff);
	memcpy(g_buf + poff, patch, plen);
	free(patch);
	ASSERT_EQ(9 * 3600u, (uint32_t)rd64(g_buf + mehd + 12));

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

TEST mux_sidx_audio_only(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_audio_params_t ap = {
		.codec = RMR_AUDIO_PCMU, .sample_rate = 8000, .channels = 1, .bits_per_sample = 8};
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_enable_index(mux, 4, 0);
	rmr_mux_start(mux);

	uint8_t audio[160];
	memset(audio, 0x80, sizeof(audio));
	for (int i = 0; i < 4; i++) {
		rmr_audio_sample_t as = {.data = audio, .size = sizeof(audio), .dts = i * 160};
		rmr_mux_write_audio(mux, &as);
	}
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	/* audio-only: the reference track is the audio track, on the sample
	 * rate's clock; mehd counts in that clock too */
	uint32_t moov_off = rd32(g_buf);
	ASSERT(memcmp(g_buf + moov_off + 4, "moov", 4) == 0);
	uint32_t first = moov_off + rd32(g_buf + moov_off);
	ASSERT(memcmp(g_buf + first + 4, "sidx", 4) == 0);
	uint32_t durs[1] = {4 * 160};
	uint8_t *ipatch;
	uint32_t ilen;
	uint64_t ioff;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &ipatch, &ilen, &ioff));
	memcpy(g_buf + ioff, ipatch, ilen);
	free(ipatch);
	ASSERT_EQ(1, check_sidx_index(first, 4, 2, 8000, durs, 1, 8));

	uint32_t mvex = (uint32_t)find_child_box(g_buf, g_len, moov_off, "mvex");
	uint32_t mehd = (uint32_t)find_child_box(g_buf, g_len, mvex, "mehd");
	uint8_t *patch;
	uint32_t plen;
	uint64_t poff;
	ASSERT_EQ(0, rmr_mux_mehd_index(mux, &patch, &plen, &poff));
	memcpy(g_buf + poff, patch, plen);
	free(patch);
	ASSERT_EQ(4 * 160u, (uint32_t)rd64(g_buf + mehd + 12));

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* Check a sidx whose references each cover per_ref consecutive fragments
 * (dur_per_frag[] gives each one's duration, each starts on a keyframe).
 * Per reference: its size is the sum of its fragments' moof..mdat spans,
 * its duration the sum of theirs, and its first fragment's decode time the
 * running total. Returns the number of references. */
static int check_sidx_groups(uint32_t sidx_off, uint32_t cap, uint32_t ref_id, uint32_t timescale,
			     const uint32_t *dur_per_frag, int frags, int per_ref)
{
	const uint8_t *s = g_buf + sidx_off;
	int refs = (frags + per_ref - 1) / per_ref;
	ASSERT(memcmp(s + 4, "sidx", 4) == 0);
	ASSERT_EQ(40u + 12u * cap, rd32(s));
	ASSERT_EQ(ref_id, rd32(s + 12));
	ASSERT_EQ(timescale, rd32(s + 16));
	ASSERT_EQ(refs, rd16(s + 38));
	ASSERT_EQ(0u, (uint32_t)rd64(s + 20)); /* earliest presentation time (pts = 0) */

	uint32_t off = sidx_off + rd32(s);
	uint64_t ept = 0;
	for (int r = 0; r < refs; r++) {
		const uint8_t *ref = s + 40 + 12 * r;
		uint32_t rsize = 0, rdur = 0;
		ASSERT_EQ(0u, rd32(ref) >> 31);
		ASSERT_EQ(0x90000000u, rd32(ref + 8)); /* starts on a keyframe */
		for (int g = r * per_ref; g < frags && g < (r + 1) * per_ref; g++) {
			const uint8_t *m = g_buf + off;
			ASSERT(memcmp(m + 4, "moof", 4) == 0);
			uint32_t moof_size = rd32(m);
			uint32_t mdat_off = off + moof_size;
			ASSERT(memcmp(g_buf + mdat_off + 4, "mdat", 4) == 0);
			uint32_t mdat_size = rd32(g_buf + mdat_off);
			uint8_t *tfdt = memmem(m, moof_size, "tfdt", 4);
			ASSERT(tfdt);
			if (g == r * per_ref)
				ASSERT_EQ(ept, rd64(tfdt + 8));
			rsize += moof_size + mdat_size;
			rdur += dur_per_frag[g];
			ept += dur_per_frag[g];
			off = mdat_off + mdat_size;
		}
		if (r + 1 == refs)
			rsize += 16; /* the count box, inside the last reference */
		ASSERT_EQ(rsize, rd32(ref) & 0x7FFFFFFFu);
		ASSERT_EQ(rdur, rd32(ref + 4));
	}
	if (memcmp(g_buf + off + 4, "free", 4) == 0) {
		ASSERT(memcmp(g_buf + off + 8, "RMR1", 4) == 0);
		ASSERT_EQ(refs, rd16(g_buf + off + 12));
		off += rd32(g_buf + off);
	}
	ASSERT(memcmp(g_buf + off + 4, "mfra", 4) == 0);
	return refs;
}

/* Two-second references: at 240 ms (21600 ticks at 90 kHz) a reference
 * takes two of the 3-frame GOPs, ten GOPs make five references, and every
 * one starts on a keyframe. */
TEST mux_sidx_grouped(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 16, 240);
	rmr_mux_start(mux);

	for (int g = 0; g < 10; g++) {
		for (int f = 0; f < 3; f++) {
			int i = g * 3 + f;
			bool key = f == 0;
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 512 : 128, key ? 0x65 : 0x41, &ns);
			rmr_video_sample_t vs = {.data = nal,
						 .size = ns,
						 .dts = i * 3600LL,
						 .pts = i * 3600LL,
						 .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint32_t moov_off = rd32(g_buf);
	ASSERT(memcmp(g_buf + moov_off + 4, "moov", 4) == 0);
	uint32_t first = moov_off + rd32(g_buf + moov_off);
	ASSERT(memcmp(g_buf + first + 4, "sidx", 4) == 0);

	uint8_t *ipatch;
	uint32_t ilen;
	uint64_t ioff;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &ipatch, &ilen, &ioff));
	ASSERT_EQ(40u + 12u * 5, ilen);
	memcpy(g_buf + ioff, ipatch, ilen);
	free(ipatch);

	uint32_t durs[10];
	for (int g = 0; g < 10; g++)
		durs[g] = 3 * 3600;
	ASSERT_EQ(5, check_sidx_groups(first, 16, 1, 90000, durs, 10, 2));

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* Bytes written by the caller between fragments (a GPS record or a signature
 * box) belong to the reference before them: the first reference is 40 bytes
 * longer than its moof and mdat, the second is exactly its own. */
TEST mux_sidx_gap(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	uint8_t gap[40];
	memset(gap, 0xEE, sizeof(gap));
	for (int g = 0; g < 2; g++) {
		for (int f = 0; f < 3; f++) {
			int i = g * 3 + f;
			bool key = f == 0;
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 512 : 128, key ? 0x65 : 0x41, &ns);
			rmr_video_sample_t vs = {.data = nal,
						 .size = ns,
						 .dts = i * 3600LL,
						 .pts = i * 3600LL,
						 .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
		if (g == 0) {
			mem_write(gap, sizeof(gap), NULL);
			rmr_mux_note_extra(mux, sizeof(gap));
		}
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint32_t moov_off = rd32(g_buf);
	uint32_t first = moov_off + rd32(g_buf + moov_off);
	uint8_t *ipatch;
	uint32_t ilen;
	uint64_t ioff;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &ipatch, &ilen, &ioff));
	memcpy(g_buf + ioff, ipatch, ilen);
	free(ipatch);

	const uint8_t *s = g_buf + first;
	ASSERT_EQ(2, rd16(s + 38));
	uint32_t m0 = first + rd32(s);
	ASSERT(memcmp(g_buf + m0 + 4, "moof", 4) == 0);
	uint32_t m0s = rd32(g_buf + m0);
	uint32_t d0 = rd32(g_buf + m0 + m0s);
	ASSERT_EQ(m0s + d0 + 40u, rd32(s + 40) & 0x7FFFFFFFu);

	uint32_t m1 = m0 + m0s + d0 + 40;
	ASSERT(memcmp(g_buf + m1 + 4, "moof", 4) == 0);
	uint32_t m1s = rd32(g_buf + m1);
	uint32_t d1 = rd32(g_buf + m1 + m1s);
	ASSERT_EQ(m1s + d1 + 16u, rd32(s + 52) & 0x7FFFFFFFu);
	uint32_t tail = m1 + m1s + d1;
	ASSERT(memcmp(g_buf + tail + 4, "free", 4) == 0);
	ASSERT(memcmp(g_buf + tail + 8, "RMR1", 4) == 0);
	ASSERT_EQ(2, rd16(g_buf + tail + 12));
	tail += rd32(g_buf + tail);
	ASSERT(memcmp(g_buf + tail + 4, "mfra", 4) == 0);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* Audio written to a file that has no audio track (rad came up after the file
 * was started), in fragments whose video was dropped: it has no clock, so the
 * index has no reference for it, only its bytes. Those before the first video
 * move first_offset; those after it belong to the reference before them. */
TEST mux_sidx_audio_without_track(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	uint32_t audio_len[2], video_len[2];
	for (int g = 0; g < 2; g++) {
		uint32_t from = g_len;
		for (int f = 0; f < 3; f++) {
			uint8_t aac[64] = {0};
			rmr_audio_sample_t as = {
				.data = aac, .size = sizeof(aac), .dts = (g * 3 + f) * 1024LL};
			rmr_mux_write_audio(mux, &as);
		}
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
		audio_len[g] = g_len - from;

		from = g_len;
		for (int f = 0; f < 3; f++) {
			int i = 10 + g * 3 + f;
			bool key = f == 0;
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 512 : 128, key ? 0x65 : 0x41, &ns);
			rmr_video_sample_t vs = {.data = nal,
						 .size = ns,
						 .dts = i * 3600LL,
						 .pts = i * 3600LL,
						 .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
		video_len[g] = g_len - from;
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint32_t moov_off = rd32(g_buf);
	uint32_t first = moov_off + rd32(g_buf + moov_off);
	uint8_t *ipatch;
	uint32_t ilen;
	uint64_t ioff;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &ipatch, &ilen, &ioff));
	memcpy(g_buf + ioff, ipatch, ilen);
	free(ipatch);

	const uint8_t *s = g_buf + first;
	ASSERT_EQ(2, rd16(s + 38));			 /* one reference per video fragment */
	ASSERT_EQ(10 * 3600u, (uint32_t)rd64(s + 20));	 /* the first video sample's time */
	ASSERT_EQ(audio_len[0], (uint32_t)rd64(s + 28)); /* first_offset */
	ASSERT_EQ(video_len[0] + audio_len[1], rd32(s + 40) & 0x7FFFFFFFu);
	ASSERT_EQ(3 * 3600u, rd32(s + 44));
	ASSERT_EQ(0x90000000u, rd32(s + 48));
	ASSERT_EQ(video_len[1] + 16u, rd32(s + 52) & 0x7FFFFFFFu); /* and the count box */
	ASSERT_EQ(3 * 3600u, rd32(s + 56));
	ASSERT_EQ(0x90000000u, rd32(s + 60));

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* `n` video frames of 3600 ticks from dts on, a keyframe first */
static void put_video(rmr_mux_t *mux, int64_t dts, int n)
{
	for (int f = 0; f < n; f++, dts += 3600) {
		uint32_t ns;
		uint8_t *nal = make_fake_nal(f ? 128 : 512, f ? 0x41 : 0x65, &ns);
		rmr_video_sample_t vs = {
			.data = nal, .size = ns, .dts = dts, .pts = dts, .is_key = !f};
		rmr_mux_write_video(mux, &vs);
		free(nal);
	}
}

/* Lost frames between two fragments: the reference before the gap lasts until
 * the next fragment's own start, and mehd counts the gap, so a reader's time
 * is the fragments' own. */
TEST mux_sidx_lost_time(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	/* 60 s lost after the first fragment; the third starts 100 ticks early */
	const int64_t starts[3] = {0, 60 * 90000LL + 10800, 60 * 90000LL + 21500};
	for (int g = 0; g < 3; g++) {
		put_video(mux, starts[g], 3);
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint8_t *p;
	uint32_t len;
	uint64_t off;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &p, &len, &off));
	ASSERT_EQ(3, rd16(p + 38));
	ASSERT_EQ((uint32_t)(starts[1] - starts[0]), rd32(p + 44));
	ASSERT_EQ((uint32_t)(starts[2] - starts[1]), rd32(p + 56));
	ASSERT_EQ(10800u, rd32(p + 68));
	free(p);
	ASSERT_EQ(0, rmr_mux_mehd_index(mux, &p, &len, &off));
	ASSERT_EQ((uint64_t)(starts[2] + 10800), rd64(p + 12));
	free(p);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* References grouped to 2 s, the first video 1 s into the file: a gap makes
 * the open reference long enough, so the next keyframe starts another, and
 * mehd counts from the first video sample. A gap the 32-bit duration cannot
 * hold ends the index. */
TEST mux_sidx_lost_time_grouped(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 2000);
	rmr_mux_start(mux);

	const int64_t t0 = 90000, t1 = t0 + 5 * 90000, t2 = t1 + 10800;
	const int64_t far = t2 + 5000000000LL;
	const int64_t starts[4] = {t0, t1, t2, far};
	for (int g = 0; g < 4; g++) {
		put_video(mux, starts[g], 3);
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint8_t *p;
	uint32_t len;
	uint64_t off;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &p, &len, &off));
	ASSERT_EQ(2, rd16(p + 38));
	ASSERT_EQ((uint64_t)t0, rd64(p + 20));
	ASSERT_EQ((uint32_t)(t1 - t0), rd32(p + 44));
	ASSERT_EQ(2 * 10800u, rd32(p + 56));
	free(p);
	ASSERT_EQ(0, rmr_mux_mehd_index(mux, &p, &len, &off));
	ASSERT_EQ((uint64_t)(far + 10800 - t0), rd64(p + 12));
	free(p);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* A fragment's last sample takes the duration of the one before it, which is
 * too long after a gap inside the fragment. The next fragment's start puts
 * that right in the reference, and in mehd. */
TEST mux_sidx_gap_inside(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	const int64_t gap = 10 * 90000LL;
	put_video(mux, 0, 1);
	put_video(mux, gap, 1);
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	put_video(mux, gap + 3600, 3);
	ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint8_t *p;
	uint32_t len;
	uint64_t off;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &p, &len, &off));
	ASSERT_EQ(2, rd16(p + 38));
	ASSERT_EQ((uint32_t)gap + 3600u, rd32(p + 44));
	ASSERT_EQ(10800u, rd32(p + 56));
	free(p);
	ASSERT_EQ(0, rmr_mux_mehd_index(mux, &p, &len, &off));
	ASSERT_EQ((uint64_t)gap + 4 * 3600u, rd64(p + 12));
	free(p);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* rad came back late, so the audio's times are seconds behind the video's,
 * and one fragment's video was dropped: the audio left in it ends nothing.
 * The index goes on to the last fragment, its bytes and its time. */
TEST mux_sidx_audio_behind(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_audio_params_t ap = {.codec = RMR_AUDIO_AAC, .sample_rate = 16000, .channels = 1};
	rmr_mux_set_audio(mux, &ap);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	const int64_t t0 = 4 * 90000;
	uint32_t at[5];
	for (int g = 0; g < 4; g++) {
		at[g] = g_len;
		if (g != 2)
			put_video(mux, t0 + g * 10800, 3);
		uint8_t aac[64] = {0};
		rmr_audio_sample_t as = {.data = aac, .size = sizeof(aac), .dts = g * 1024LL};
		rmr_mux_write_audio(mux, &as);
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	}
	at[4] = g_len;
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint8_t *p;
	uint32_t len;
	uint64_t off;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &p, &len, &off));
	ASSERT_EQ(3, rd16(p + 38));
	ASSERT_EQ((uint64_t)t0, rd64(p + 20));
	ASSERT_EQ(at[1] - at[0], rd32(p + 40) & 0x7FFFFFFFu);
	ASSERT_EQ(10800u, rd32(p + 44));
	ASSERT_EQ(at[3] - at[1], rd32(p + 52) & 0x7FFFFFFFu);
	ASSERT_EQ(2 * 10800u, rd32(p + 56));
	ASSERT_EQ(at[4] - at[3] + 16u, rd32(p + 64) & 0x7FFFFFFFu); /* and the count box */
	ASSERT_EQ(10800u, rd32(p + 68));
	free(p);
	ASSERT_EQ(0, rmr_mux_mehd_index(mux, &p, &len, &off));
	ASSERT_EQ((uint64_t)4 * 10800, rd64(p + 12));
	free(p);

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* A clock set back: a fragment that starts before the open reference does
 * ends the index, and mehd does not go below 0. */
TEST mux_sidx_time_back(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 8, 0);
	rmr_mux_start(mux);

	const int64_t t0 = 10 * 90000;
	const int64_t starts[4] = {t0, t0 + 10800, t0, t0 - 90000};
	const uint16_t refs[4] = {1, 2, 2, 2};
	const uint64_t total[4] = {10800, 21600, 10800, 0};
	for (int g = 0; g < 4; g++) {
		uint8_t *p;
		uint32_t len;
		uint64_t off;
		put_video(mux, starts[g], 3);
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
		ASSERT_EQ(0, rmr_mux_sidx_index(mux, &p, &len, &off));
		ASSERT_EQ(refs[g], rd16(p + 38));
		free(p);
		ASSERT_EQ(0, rmr_mux_mehd_index(mux, &p, &len, &off));
		ASSERT_EQ(total[g], rd64(p + 12));
		free(p);
	}

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

/* A reservation of two references and four fragments: the index names the
 * first two fragments and ends there; the other two follow it unindexed, and
 * the file still has its mfra at the end. */
TEST mux_sidx_capacity(void)
{
	mux_buf_reset();
	rmr_mux_t *mux = rmr_mux_create(mem_write, NULL);
	ASSERT(mux);

	rmr_video_params_t vp = {
		.codec = RMR_CODEC_H264, .width = 640, .height = 480, .timescale = 90000};
	rmr_mux_set_video(mux, &vp, test_sps, sizeof(test_sps), test_pps, sizeof(test_pps), NULL,
			  0);
	rmr_mux_enable_index(mux, 2, 0);
	rmr_mux_start(mux);

	for (int g = 0; g < 4; g++) {
		for (int f = 0; f < 3; f++) {
			int i = g * 3 + f;
			bool key = f == 0;
			uint32_t ns;
			uint8_t *nal = make_fake_nal(key ? 512 : 128, key ? 0x65 : 0x41, &ns);
			rmr_video_sample_t vs = {.data = nal,
						 .size = ns,
						 .dts = i * 3600LL,
						 .pts = i * 3600LL,
						 .is_key = key};
			rmr_mux_write_video(mux, &vs);
			free(nal);
		}
		ASSERT_EQ(0, rmr_mux_flush_fragment(mux));
	}
	ASSERT_EQ(0, rmr_mux_finalize(mux));

	uint32_t moov_off = rd32(g_buf);
	uint32_t first = moov_off + rd32(g_buf + moov_off);
	uint8_t *ipatch;
	uint32_t ilen;
	uint64_t ioff;
	ASSERT_EQ(0, rmr_mux_sidx_index(mux, &ipatch, &ilen, &ioff));
	memcpy(g_buf + ioff, ipatch, ilen);
	free(ipatch);

	const uint8_t *s = g_buf + first;
	ASSERT_EQ(2, rd16(s + 38));
	uint32_t off = first + rd32(s);
	for (int r = 0; r < 2; r++) {
		uint32_t moof_size = rd32(g_buf + off);
		uint32_t mdat_size = rd32(g_buf + off + moof_size);
		ASSERT_EQ(moof_size + mdat_size, rd32(s + 40 + 12 * r) & 0x7FFFFFFFu);
		off += moof_size + mdat_size;
	}
	/* the third fragment is there, unindexed, before the mfra */
	ASSERT(memcmp(g_buf + off + 4, "moof", 4) == 0);
	uint32_t n = 0;
	while (memcmp(g_buf + off + 4, "mfra", 4) != 0) {
		if (memcmp(g_buf + off + 4, "free", 4) == 0) {
			ASSERT(memcmp(g_buf + off + 8, "RMR1", 4) == 0);
			ASSERT_EQ(2, rd16(g_buf + off + 12));
			off += rd32(g_buf + off);
			continue;
		}
		uint32_t msz = rd32(g_buf + off);
		off += msz;
		n++;
	}
	ASSERT_EQ(4u, n); /* two more fragments, each a moof and an mdat */

	rmr_mux_destroy(mux);
	mux_buf_reset();
	PASS();
}

SUITE(mux_suite)
{
	RUN_TEST(mux_sidx_capacity);
	RUN_TEST(mux_sidx_gap);
	RUN_TEST(mux_sidx_lost_time);
	RUN_TEST(mux_sidx_lost_time_grouped);
	RUN_TEST(mux_sidx_gap_inside);
	RUN_TEST(mux_sidx_audio_behind);
	RUN_TEST(mux_sidx_time_back);
	RUN_TEST(mux_sidx_audio_without_track);
	RUN_TEST(mux_sidx_grouped);
	RUN_TEST(mux_sidx_mehd_video);
	RUN_TEST(mux_sidx_audio_only);
	RUN_TEST(mux_discard_fragment_leaves_gap);
	RUN_TEST(mux_video_h264);
	RUN_TEST(mux_video_h265);
	RUN_TEST(mux_single_sample_fragment_duration);
	RUN_TEST(mux_timelapse_grid_all_rates);
	RUN_TEST(mux_audio_pcmu);
	RUN_TEST(mux_combined);
	RUN_TEST(mux_multi_fragment);
	RUN_TEST(mux_verify_avcC);
	RUN_TEST(mux_finalize);
	RUN_TEST(mux_empty_flush);
	RUN_TEST(mux_double_flush);
	RUN_TEST(mux_start_no_tracks);
	RUN_TEST(mux_single_sample_fragment);
	RUN_TEST(mux_large_timestamps);
	RUN_TEST(mux_cts_offset);
	RUN_TEST(mux_null_inputs);
	RUN_TEST(mux_audio_aac);
	RUN_TEST(mux_audio_opus);
	RUN_TEST(mux_av_duration);
}
