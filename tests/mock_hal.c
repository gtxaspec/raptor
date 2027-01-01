/*
 * mock_hal.c -- Mock HAL for host-side ASan testing.
 *
 * Simulates an Ingenic encoder: produces H.264 frames at 25fps,
 * supports SHM-backed refmode (zerocopy), and provides stubs for
 * all HAL operations. Per-channel state tracks encoder config,
 * SHM injection, and buffer ping-pong rotation.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <raptor_hal.h>

/* ── Log callback (matches hal_common.c) ── */

static const char *mock_level_str[] = {"FTL", "ERR", "WRN", "INF", "DBG"};

static void mock_log_stderr(int level, const char *file, int line, const char *fmt, ...)
{
	if (level < 0)
		level = 0;
	if (level > 4)
		level = 4;
	fprintf(stderr, "[HAL %s] %s:%d: ", mock_level_str[level], file, line);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

rss_hal_log_func_t rss_hal_log_fn = mock_log_stderr;

void rss_hal_set_log_func(rss_hal_log_func_t func)
{
	rss_hal_log_fn = func ? func : mock_log_stderr;
}

/* ── Per-channel encoder state ── */

#define MOCK_MAX_CHANNELS 8
#define MOCK_NAL_MAX	  4
#define MOCK_FRAME_BUF	  8192

/* H.264 NAL start codes */
static const uint8_t h264_sps[] = {
	0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xC8,
};
static const uint8_t h264_pps[] = {
	0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80,
};
static const uint8_t h264_idr_sc[] = {0x00, 0x00, 0x00, 0x01, 0x65};
static const uint8_t h264_p_sc[] = {0x00, 0x00, 0x00, 0x01, 0x41};

/* H.265 NAL start codes (2-byte header: type<<1 | 0, tid=1) */
static const uint8_t h265_vps[] = {
	0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x01,
	0xFF, 0xFF, 0x01, 0x60, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t h265_sps[] = {
	0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
	0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t h265_pps[] = {
	0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x72,
};
static const uint8_t h265_idr_sc[] = {0x00, 0x00, 0x00, 0x01, 0x26, 0x01};
static const uint8_t h265_p_sc[] = {0x00, 0x00, 0x00, 0x01, 0x02, 0x01};

typedef struct {
	bool active;
	/* Set from the ctrl thread, consumed by the encoder thread: the
	 * two never synchronise, so a plain bool is a data race (TSan
	 * caught it the first time the suite ran a real tsan build). */
	_Atomic bool force_idr;
	uint32_t frame_seq;
	uint8_t buf_idx;

	uint8_t *shm_addr;
	uint32_t shm_size;
	uint32_t buf_count;
	uint32_t buf_stride;

	rss_video_config_t cfg;

	uint8_t frame_storage[MOCK_FRAME_BUF];
	rss_nal_unit_t nals[MOCK_NAL_MAX];
} mock_channel_t;

struct rss_hal_ctx {
	const rss_hal_ops_t *ops;
	bool initialized;
	mock_channel_t channels[MOCK_MAX_CHANNELS];
};

/* ── Stub implementations ── */

static int64_t mock_epoch_us;

static int64_t mock_mono_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int mock_init(void *ctx, const rss_multi_sensor_config_t *cfg)
{
	(void)ctx;
	(void)cfg;
	mock_epoch_us = mock_mono_us();
	return RSS_OK;
}

/* Media clock: µs since mock_init. Video frames are stamped from this
 * same clock at production, the way the SDK stamps them from its
 * hardware clock; a synthetic seq*40ms timeline paced by nanosleep
 * runs slow by the sleep overshoot (thousands of ppm), which the
 * consumers' media-to-monotonic mapping is not built to follow. */
static int mock_sys_get_timestamp(void *ctx, int64_t *ts)
{
	(void)ctx;
	if (!ts)
		return RSS_ERR_INVAL;
	*ts = mock_mono_us() - mock_epoch_us;
	return RSS_OK;
}

static int mock_deinit(void *ctx)
{
	(void)ctx;
	return RSS_OK;
}

static int mock_ok(void *ctx, ...)
{
	(void)ctx;
	return RSS_OK;
}

/*
 * Named, not folded into mock_ok: the jpeg IDR gate in rvd is
 * unobservable on real hardware (skipping a call that was a no-op
 * there), so this trace line is the only artifact a regression test
 * can assert on.
 */
static int mock_enc_request_idr(void *ctx, int chn)
{
	rss_hal_ctx_t *hal = ctx;
	if (hal && chn >= 0 && chn < MOCK_MAX_CHANNELS)
		atomic_store(&hal->channels[chn].force_idr, true);
	fprintf(stderr, "mock: enc_request_idr chn=%d\n", chn);
	return RSS_OK;
}

static void *mock_null_ptr(void *ctx, ...)
{
	(void)ctx;
	return NULL;
}

/* ── Encoder: per-channel operations ── */

/* What the OSD and ISP calls below do to the picture of a stream */
static _Atomic bool mock_sensor_ran, mock_covered[MOCK_MAX_CHANNELS]; /* by a cover or a mask */
static _Atomic int mock_mask_late;  /* frames of main until its mask is drawn */
static _Atomic int mock_main_width; /* tells main's snapshots from the others */

/* A covered frame is filled with 0x11 instead */
static int mock_fill(int chn, int scene)
{
	if (chn == 0 && mock_mask_late > 0) {
		mock_mask_late--;
		return scene;
	}
	return mock_covered[chn] ? 0x11 : scene;
}

/*
 * RSS_MOCK_ENC_CREATE_FAIL=<chn>[:<max_pixels>]  channel <chn> can't be
 * created (-ENOMEM, as the IMP encoder answers when rmem runs out), or only
 * above max_pixels when that is given. Lets a test run out of encoder
 * memory on one channel without touching the others.
 */
static bool mock_enc_create_fails(int chn, const rss_video_config_t *cfg)
{
	const char *v = getenv("RSS_MOCK_ENC_CREATE_FAIL");
	if (!v || !*v || atoi(v) != chn)
		return false;
	const char *colon = strchr(v, ':');
	if (!colon)
		return true;
	unsigned long max_px = strtoul(colon + 1, NULL, 10);
	return (unsigned long)cfg->width * cfg->height > max_px;
}

static int mock_enc_create_channel(void *ctx, int chn, const rss_video_config_t *cfg)
{
	rss_hal_ctx_t *hal = ctx;
	if (chn < 0 || chn >= MOCK_MAX_CHANNELS)
		return -EINVAL;
	if (mock_enc_create_fails(chn, cfg))
		return -ENOMEM;

	mock_channel_t *ch = &hal->channels[chn];
	ch->cfg = *cfg;
	if (chn == 0)
		mock_main_width = cfg->width;
	ch->frame_seq = 0;
	ch->active = true;
	if (getenv("RSS_MOCK_TRACE_ENC"))
		fprintf(stderr, "mock: enc chn %d %s %ux%u ivdc=%d\n", chn,
			cfg->codec == RSS_CODEC_JPEG ? "jpeg" : "video", cfg->width, cfg->height,
			cfg->ivdc ? 1 : 0);
	return RSS_OK;
}

static int mock_enc_inject_stream_shm(void *ctx, int chn, void *shm_addr, uint32_t shm_size)
{
	rss_hal_ctx_t *hal = ctx;
	if (chn < 0 || chn >= MOCK_MAX_CHANNELS)
		return -EINVAL;
	if (!shm_addr || shm_size == 0)
		return -EINVAL;

	mock_channel_t *ch = &hal->channels[chn];
	ch->shm_addr = shm_addr;
	ch->shm_size = shm_size;
	ch->buf_count = 2;
	ch->buf_stride = shm_size / ch->buf_count;
	ch->buf_idx = 0;
	return RSS_OK;
}

static int mock_enc_poll(void *ctx, int chn, uint32_t timeout_ms)
{
	rss_hal_ctx_t *hal = ctx;
	if (chn < 0 || chn >= MOCK_MAX_CHANNELS)
		return -EAGAIN;

	mock_channel_t *ch = &hal->channels[chn];
	if (!ch->active)
		return -EAGAIN;

	uint32_t sleep_ms = 40;
	if (sleep_ms > timeout_ms)
		sleep_ms = timeout_ms;
	struct timespec ts = {
		.tv_sec = sleep_ms / 1000,
		.tv_nsec = (sleep_ms % 1000) * 1000000ULL,
	};
	nanosleep(&ts, NULL);
	return RSS_OK;
}

static int mock_fs_snap_frame(void *ctx, int chn, void **frame_data, rss_frame_info_t *info)
{
	(void)ctx;
	(void)chn;
	if (!frame_data || !info || info->width == 0 || info->height == 0)
		return -EINVAL;
	uint32_t size = (uint32_t)info->width * info->height * 3 / 2;
	uint8_t *buf = malloc(size);
	if (!buf)
		return -ENOMEM;
	/* luma gradient + neutral chroma — decodable, visually obvious */
	uint32_t luma = (uint32_t)info->width * info->height;
	for (uint32_t i = 0; i < luma; i++)
		buf[i] = (uint8_t)(i % 251);
	memset(buf + luma, 128, size - luma);
	info->pixfmt = RSS_PIXFMT_NV12;
	info->size = size;
	info->timestamp = 0;
	*frame_data = buf;
	return RSS_OK;
}

static int mock_enc_get_frame(void *ctx, int chn, rss_frame_t *frame)
{
	rss_hal_ctx_t *hal = ctx;
	if (chn < 0 || chn >= MOCK_MAX_CHANNELS)
		return -EINVAL;

	mock_channel_t *ch = &hal->channels[chn];
	if (!ch->active)
		return -EAGAIN;

	uint32_t gop = ch->cfg.gop_length ? ch->cfg.gop_length : 50;
	bool is_key = (ch->frame_seq % gop == 0) || atomic_exchange(&ch->force_idr, false);
	bool is_jpeg = (ch->cfg.codec == RSS_CODEC_JPEG || ch->cfg.codec == RSS_CODEC_MJPEG);

	uint8_t *dest;
	uint32_t dest_cap;

	if (ch->shm_addr && !is_jpeg) {
		uint32_t offset = (uint32_t)ch->buf_idx * ch->buf_stride;
		dest = ch->shm_addr + offset;
		dest_cap = ch->buf_stride;
	} else {
		dest = ch->frame_storage;
		dest_cap = MOCK_FRAME_BUF;
	}

	uint32_t pos = 0;
	uint32_t nal_idx = 0;

	bool is_h265 = (ch->cfg.codec == RSS_CODEC_H265);

	if (is_jpeg) {
		static const uint8_t fake_jpeg[] = {
			0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00,
			0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xD9,
		};
		if (sizeof(fake_jpeg) > dest_cap)
			return -ENOSPC;
		memcpy(dest, fake_jpeg, sizeof(fake_jpeg));
		/* A snapshot of main says by its density whether the scene is in it */
		if (ch->cfg.width == mock_main_width && (!mock_covered[0] || mock_mask_late > 0))
			dest[15] = 0xAB;
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest,
			.length = sizeof(fake_jpeg),
			.type = RSS_NAL_JPEG_FRAME,
			.frame_end = true,
		};
		pos = sizeof(fake_jpeg);
	} else if (is_key && is_h265) {
		memcpy(dest + pos, h265_vps, sizeof(h265_vps));
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest + pos,
			.length = sizeof(h265_vps),
			.type = RSS_NAL_H265_VPS,
			.frame_end = false,
		};
		pos += sizeof(h265_vps);

		memcpy(dest + pos, h265_sps, sizeof(h265_sps));
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest + pos,
			.length = sizeof(h265_sps),
			.type = RSS_NAL_H265_SPS,
			.frame_end = false,
		};
		pos += sizeof(h265_sps);

		memcpy(dest + pos, h265_pps, sizeof(h265_pps));
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest + pos,
			.length = sizeof(h265_pps),
			.type = RSS_NAL_H265_PPS,
			.frame_end = false,
		};
		pos += sizeof(h265_pps);

		/* IDR_W_RADL slice after param sets */
		uint32_t idr_start = pos;
		memcpy(dest + pos, h265_idr_sc, sizeof(h265_idr_sc));
		pos += sizeof(h265_idr_sc);
		uint32_t fill = 2048;
		if (pos + fill > dest_cap)
			fill = dest_cap - pos;
		memset(dest + pos, mock_fill(chn, 0xAB), fill);
		pos += fill;
		ch->nals[nal_idx - 1].frame_end = false;
		/* reuse last slot for IDR - need MOCK_NAL_MAX >= 4 */
		if (nal_idx < MOCK_NAL_MAX) {
			ch->nals[nal_idx++] = (rss_nal_unit_t){
				.data = dest + idr_start,
				.length = pos - idr_start,
				.type = RSS_NAL_H265_IDR,
				.frame_end = true,
			};
		}
	} else if (is_key) {
		memcpy(dest + pos, h264_sps, sizeof(h264_sps));
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest + pos,
			.length = sizeof(h264_sps),
			.type = RSS_NAL_H264_SPS,
			.frame_end = false,
		};
		pos += sizeof(h264_sps);

		memcpy(dest + pos, h264_pps, sizeof(h264_pps));
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest + pos,
			.length = sizeof(h264_pps),
			.type = RSS_NAL_H264_PPS,
			.frame_end = false,
		};
		pos += sizeof(h264_pps);

		uint32_t idr_start = pos;
		memcpy(dest + pos, h264_idr_sc, sizeof(h264_idr_sc));
		pos += sizeof(h264_idr_sc);
		uint32_t fill = 16384;
		if (pos + fill > dest_cap)
			fill = dest_cap - pos;
		memset(dest + pos, mock_fill(chn, 0xAB), fill);
		pos += fill;
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest + idr_start,
			.length = pos - idr_start,
			.type = RSS_NAL_H264_IDR,
			.frame_end = true,
		};
	} else if (is_h265) {
		memcpy(dest + pos, h265_p_sc, sizeof(h265_p_sc));
		pos += sizeof(h265_p_sc);
		uint32_t fill = 256;
		if (pos + fill > dest_cap)
			fill = dest_cap - pos;
		memset(dest + pos, mock_fill(chn, 0xCD), fill);
		pos += fill;
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest,
			.length = pos,
			.type = RSS_NAL_H265_SLICE,
			.frame_end = true,
		};
	} else {
		memcpy(dest + pos, h264_p_sc, sizeof(h264_p_sc));
		pos += sizeof(h264_p_sc);
		uint32_t fill = 256;
		if (pos + fill > dest_cap)
			fill = dest_cap - pos;
		memset(dest + pos, mock_fill(chn, 0xCD), fill);
		pos += fill;
		ch->nals[nal_idx++] = (rss_nal_unit_t){
			.data = dest,
			.length = pos,
			.type = RSS_NAL_H264_SLICE,
			.frame_end = true,
		};
	}

	memset(frame, 0, sizeof(*frame));
	frame->nals = ch->nals;
	frame->nal_count = nal_idx;
	frame->codec = ch->cfg.codec;
	frame->timestamp = mock_mono_us() - mock_epoch_us;
	frame->seq = ch->frame_seq;
	frame->is_key = is_key;

	if (ch->shm_addr && !is_jpeg)
		ch->buf_idx = (ch->buf_idx + 1) % ch->buf_count;
	ch->frame_seq++;

	return RSS_OK;
}

static int mock_enc_get_rmem_info(void *ctx, uintptr_t *virt_base, uint32_t *size,
				  uint32_t *mmap_offset)
{
	(void)ctx;
	*virt_base = 0;
	*size = 0;
	*mmap_offset = 0;
	return RSS_OK;
}

static int mock_enc_get_channel_attr(void *ctx, int chn, rss_video_config_t *cfg)
{
	rss_hal_ctx_t *hal = ctx;
	if (chn >= 0 && chn < MOCK_MAX_CHANNELS && hal->channels[chn].active) {
		*cfg = hal->channels[chn].cfg;
		return RSS_OK;
	}
	memset(cfg, 0, sizeof(*cfg));
	cfg->codec = RSS_CODEC_H264;
	cfg->width = 1920;
	cfg->height = 1080;
	cfg->profile = 2;
	cfg->rc_mode = RSS_RC_VBR;
	cfg->bitrate = 2000000;
	cfg->max_bitrate = 4000000;
	cfg->init_qp = -1;
	cfg->min_qp = 15;
	cfg->max_qp = 45;
	cfg->fps_num = 25;
	cfg->fps_den = 1;
	cfg->gop_length = 50;
	cfg->gop_mode = RSS_GOP_DEFAULT;
	cfg->max_same_scene_cnt = 2;
	cfg->buf_size = 1048576;
	return RSS_OK;
}

static int mock_fs_create_channel(void *ctx, int chn, const rss_fs_config_t *cfg)
{
	(void)ctx;
	(void)chn;
	(void)cfg;
	return RSS_OK;
}

static int mock_enc_get_fps(void *ctx, int chn, uint32_t *fps_num, uint32_t *fps_den)
{
	/* The rate the channel was created with, as the SDK reports it. */
	rss_hal_ctx_t *hal = ctx;
	if (chn >= 0 && chn < MOCK_MAX_CHANNELS && hal->channels[chn].active &&
	    hal->channels[chn].cfg.fps_num > 0) {
		*fps_num = hal->channels[chn].cfg.fps_num;
		*fps_den = hal->channels[chn].cfg.fps_den ? hal->channels[chn].cfg.fps_den : 1;
		return RSS_OK;
	}
	*fps_num = 25;
	*fps_den = 1;
	return RSS_OK;
}

static int mock_enc_get_gop_attr(void *ctx, int chn, uint32_t *gop_length)
{
	(void)ctx;
	(void)chn;
	*gop_length = 50;
	return RSS_OK;
}

static int mock_enc_get_gop_mode(void *ctx, int chn, rss_gop_mode_t *mode)
{
	(void)ctx;
	(void)chn;
	*mode = RSS_GOP_DEFAULT;
	return RSS_OK;
}

static int mock_enc_get_rc_options(void *ctx, int chn, uint32_t *options)
{
	(void)ctx;
	(void)chn;
	*options = 0;
	return RSS_OK;
}

static int mock_enc_get_max_same_scene_cnt(void *ctx, int chn, uint32_t *count)
{
	(void)ctx;
	(void)chn;
	*count = 2;
	return RSS_OK;
}

static int mock_enc_get_color2grey(void *ctx, int chn, bool *enable)
{
	(void)ctx;
	(void)chn;
	*enable = false;
	return RSS_OK;
}

static int mock_enc_get_mbrc(void *ctx, int chn, bool *enable)
{
	(void)ctx;
	(void)chn;
	*enable = false;
	return RSS_OK;
}

static int mock_enc_get_qpg_mode(void *ctx, int chn, int *mode)
{
	(void)ctx;
	(void)chn;
	*mode = 0;
	return RSS_OK;
}

static int mock_enc_get_stream_buf_size(void *ctx, int chn, uint32_t *size)
{
	(void)ctx;
	(void)chn;
	*size = 1048576;
	return RSS_OK;
}

static int mock_enc_get_jpeg_qp(void *ctx, int chn, int *qp)
{
	(void)ctx;
	(void)chn;
	*qp = 75;
	return RSS_OK;
}

/* ── OSD ── */

#define MOCK_MAX_REGIONS 256
static bool mock_is_cover[MOCK_MAX_REGIONS];

static int mock_osd_create_region(void *ctx, int *handle, const rss_osd_region_t *attr)
{
	(void)ctx;
	static int next_handle = 0;
	if (next_handle < MOCK_MAX_REGIONS)
		mock_is_cover[next_handle] = attr && attr->type == RSS_OSD_COVER;
	*handle = next_handle++;
	return RSS_OK;
}

static int mock_osd_show_region(void *ctx, int handle, int grp, int show, int layer)
{
	(void)ctx;
	(void)layer;
	if (handle >= 0 && handle < MOCK_MAX_REGIONS && mock_is_cover[handle] && grp >= 0 &&
	    grp < MOCK_MAX_CHANNELS)
		mock_covered[grp] = show;
	return RSS_OK;
}

/* RSS_MOCK_TRACE_COVER=1: say whether a stream is covered when its encoder starts */
static int mock_enc_start(void *ctx, int chn)
{
	(void)ctx;
	if (chn >= 0 && chn < MOCK_MAX_CHANNELS && getenv("RSS_MOCK_TRACE_COVER"))
		fprintf(stderr, "mock: encoder %d starts %s\n", chn,
			mock_covered[chn] ? "covered" : "open");
	return RSS_OK;
}

/* ── ISP ── */

static int mock_get_exposure(void *ctx, rss_exposure_t *exp)
{
	(void)ctx;
	memset(exp, 0, sizeof(*exp));
	exp->total_gain = 1000;
	exp->exposure_time = 33333;
	exp->ae_luma = 128;
	exp->ev = 50000;
	exp->wb_rgain = 256;
	exp->wb_bgain = 192;
	exp->valid_mask = RSS_EXPOSURE_VALID_TOTAL_GAIN | RSS_EXPOSURE_VALID_TIME |
			  RSS_EXPOSURE_VALID_AE_LUMA | RSS_EXPOSURE_VALID_EV |
			  RSS_EXPOSURE_VALID_WB_RGAIN | RSS_EXPOSURE_VALID_WB_BGAIN;
	return RSS_OK;
}

static int mock_isp_get_u8(void *ctx, int *val)
{
	(void)ctx;
	*val = 128;
	return RSS_OK;
}

static int mock_isp_get_hvflip(void *ctx, int *hflip, int *vflip)
{
	(void)ctx;
	*hflip = 0;
	*vflip = 0;
	return RSS_OK;
}

static int mock_isp_get_ae_comp(void *ctx, int *val)
{
	(void)ctx;
	*val = 128;
	return RSS_OK;
}

static int mock_isp_get_u32(void *ctx, uint32_t *val)
{
	(void)ctx;
	*val = 1024;
	return RSS_OK;
}

static int mock_isp_get_wb(void *ctx, rss_wb_config_t *wb_cfg)
{
	(void)ctx;
	wb_cfg->mode = RSS_WB_AUTO;
	wb_cfg->r_gain = 256;
	wb_cfg->g_gain = 256;
	wb_cfg->b_gain = 256;
	return RSS_OK;
}

/*
 * Sensor rate, and the two knobs that let a test choose which platform
 * this mock imitates. Defaults reproduce a settable sensor with no
 * read-back, so a suite that sets neither sees the behavior it always saw.
 *
 * RSS_MOCK_SENSOR_FPS_SET=notsup   the setter refuses as unsupported, as a
 *                                  SoC whose rate is fixed at bring-up does
 * RSS_MOCK_SENSOR_FPS_SET=error    the setter fails outright, which is a
 *                                  fault and must still be reported as one
 * RSS_MOCK_SENSOR_FPS_ACTUAL=<n>   the getter reports n fps; absent, it
 *                                  refuses too, as a backend with no
 *                                  read-back does
 */
static int mock_isp_set_sensor_fps(void *ctx, uint32_t fps_num, uint32_t fps_den)
{
	(void)ctx;
	(void)fps_num;
	(void)fps_den;
	const char *mode = getenv("RSS_MOCK_SENSOR_FPS_SET");

	if (mode && strcmp(mode, "notsup") == 0)
		return RSS_ERR_NOTSUP;
	if (mode && strcmp(mode, "error") == 0)
		return RSS_ERR;
	return RSS_OK;
}

static int mock_isp_get_sensor_fps(void *ctx, uint32_t *fps_num, uint32_t *fps_den)
{
	(void)ctx;
	const char *v = getenv("RSS_MOCK_SENSOR_FPS_ACTUAL");
	int actual = v ? atoi(v) : 0;

	if (actual <= 0)
		return RSS_ERR_NOTSUP;
	if (!fps_num || !fps_den)
		return RSS_ERR_INVAL;
	*fps_num = (uint32_t)actual;
	*fps_den = 1;
	return RSS_OK;
}

/*
 * RSS_MOCK_DIRECT_SENSORS=<n>  the ISP driver was loaded with direct_mode=n;
 *                              absent, the HAL cannot tell, as on SoCs where
 *                              the parameter means something else; "error",
 *                              the parameter exists but cannot be read
 */
static int mock_isp_get_direct_sensors(void *ctx, int *count)
{
	(void)ctx;
	const char *v = getenv("RSS_MOCK_DIRECT_SENSORS");

	if (!v)
		return RSS_ERR_NOTSUP;
	if (strcmp(v, "error") == 0)
		return RSS_ERR_IO;
	if (!count)
		return RSS_ERR_INVAL;
	*count = atoi(v);
	return RSS_OK;
}

/* The per-sensor slot takes the sensor index before the struct */
static int mock_get_exposure_n(void *ctx, int sensor_idx, rss_exposure_t *exp)
{
	(void)sensor_idx;
	return mock_get_exposure(ctx, exp);
}

/* ── Audio ── */

static int mock_audio_init(void *ctx, const rss_audio_config_t *cfg)
{
	(void)ctx;
	(void)cfg;
	return RSS_OK;
}

static int mock_audio_read_frame(void *ctx, int dev, int chn, rss_audio_frame_t *frame, bool block)
{
	(void)ctx;
	(void)dev;
	(void)chn;
	(void)block;
	static int16_t pcm_buf[320];
	static uint32_t seq;
	static struct timespec next;

	/* Pace on an absolute 20ms grid like a real ADC: a relative sleep adds
	 * the caller's per-chunk work to every period, so the mock delivered
	 * audio slower than its sample rate and rad's clock (correctly) slewed
	 * frame intervals off the codec grid once several encoders ran. */
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t now_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
	int64_t next_ns = (int64_t)next.tv_sec * 1000000000 + next.tv_nsec;
	if (next_ns == 0 || now_ns - next_ns > 1000000000LL)
		next_ns = now_ns; /* first call, or stalled > 1s: restart the grid */
	next_ns += 20000000;
	next.tv_sec = (time_t)(next_ns / 1000000000);
	next.tv_nsec = (long)(next_ns % 1000000000);
	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

	/* RSS_MOCK_TONE=1: a square wave instead of silence */
	if (seq == 0 && getenv("RSS_MOCK_TONE"))
		for (size_t i = 0; i < sizeof(pcm_buf) / sizeof(pcm_buf[0]); i++)
			pcm_buf[i] = i / 8 % 2 ? 8000 : -8000;

	frame->data = pcm_buf;
	frame->length = sizeof(pcm_buf);
	frame->timestamp = (int64_t)seq * 20000;
	frame->seq = seq++;
	frame->_priv = NULL;
	return RSS_OK;
}

/* ── IVS ── */

static int mock_ivs_get_result(void *ctx, int chn, void **result)
{
	(void)ctx;
	(void)chn;
	*result = NULL;
	return -EAGAIN;
}

/* ── Capabilities ── */

static const rss_hal_caps_t mock_caps = {
	.soc_name = "T31_MOCK",
	.sdk_version = "mock-1.0",
	.has_h265 = true,
	.has_smartp_gop = true,
	.has_rc_options = true,
	.has_roi = true,
	.has_h264_trans = true,
	.has_h265_trans = true,
	.has_super_frame = true,
	.has_gop_attr = true,
	.has_set_bitrate = true,
	.has_stream_buf_size = false,
	.has_color2grey = true,
	.has_mbrc = true,
	.has_qpg_mode = true,
	.has_jpeg_qp = true,
	.has_sinter = true,
	.has_temper = true,
	.has_ae_comp = true,
	.has_max_gain = true,
	.has_bcsh_hue = true,
};

/* What get_caps answers, filled once by rss_hal_create: the encoder threads
 * read it.
 * RSS_MOCK_ISP_OSD=1: report an ISP OSD, as T23/T32/T33/T40/T41 do
 * RSS_MOCK_FRAMESOURCE=1: report a framesource, so that rvd builds the whole
 * chain of a stream, its OSD included */
static rss_hal_caps_t mock_caps_now;

static void mock_caps_fill(void)
{
	mock_caps_now = mock_caps;
	if (getenv("RSS_MOCK_ISP_OSD")) {
		mock_caps_now.has_isp_osd = true;
		mock_caps_now.max_isp_osd_regions = 8;
	}
	if (getenv("RSS_MOCK_FRAMESOURCE"))
		mock_caps_now.has_framesource = true;
}

static const rss_hal_caps_t *mock_get_caps(void *ctx)
{
	(void)ctx;
	return &mock_caps_now;
}

/* A mask set before the sensor has run is lost, as on a T41, and one that is set is
 * drawn two frames late, as on a T23. */
static int mock_fs_enable(void *ctx, int chn)
{
	(void)ctx;
	(void)chn;
	mock_sensor_ran = true;
	return 0;
}

static int mock_isp_osd_set_mask(void *ctx, int sensor, int chx, int pinum, int enable, int x,
				 int y, int w, int h, uint32_t color)
{
	(void)ctx;
	(void)chx;
	(void)pinum;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	(void)color;
	if (sensor == 0 && mock_sensor_ran) {
		if (enable && !mock_covered[0])
			mock_mask_late = 2;
		mock_covered[0] = enable;
	}
	return 0;
}

/* ── Static ops table ── */

static const rss_hal_ops_t mock_ops = {
	/* System */
	.init = mock_init,
	.deinit = mock_deinit,
	.get_caps = mock_get_caps,
	.bind = (void *)mock_ok,
	.unbind = (void *)mock_ok,
	.sys_get_timestamp = mock_sys_get_timestamp,

	/* Framesource */
	.fs_create_channel = (void *)mock_fs_create_channel,
	.fs_destroy_channel = (void *)mock_ok,
	.fs_enable_channel = mock_fs_enable,
	.fs_disable_channel = (void *)mock_ok,
	.fs_set_fifo = (void *)mock_ok,
	.fs_snap_frame = mock_fs_snap_frame,
	.fs_set_frame_depth = (void *)mock_ok,

	/* Encoder */
	.enc_create_group = (void *)mock_ok,
	.enc_destroy_group = (void *)mock_ok,
	.enc_create_channel = mock_enc_create_channel,
	.enc_destroy_channel = (void *)mock_ok,
	.enc_register_channel = (void *)mock_ok,
	.enc_unregister_channel = (void *)mock_ok,
	.enc_start = mock_enc_start,
	.isp_osd_set_mask = mock_isp_osd_set_mask,
	.enc_stop = (void *)mock_ok,
	.enc_poll = mock_enc_poll,
	.enc_get_frame = mock_enc_get_frame,
	.enc_release_frame = (void *)mock_ok,
	.enc_request_idr = mock_enc_request_idr,
	.enc_inject_stream_shm = mock_enc_inject_stream_shm,
	.enc_get_rmem_info = mock_enc_get_rmem_info,
	.enc_set_rc_mode = (void *)mock_ok,
	.enc_set_bitrate = (void *)mock_ok,
	.enc_set_gop = (void *)mock_ok,
	.enc_set_fps = (void *)mock_ok,
	.enc_set_bufshare = (void *)mock_ok,
	.enc_get_channel_attr = mock_enc_get_channel_attr,
	.enc_get_fps = mock_enc_get_fps,
	.enc_get_gop_attr = mock_enc_get_gop_attr,
	.enc_set_gop_attr = (void *)mock_ok,
	.enc_get_avg_bitrate = (void *)mock_ok,
	.enc_set_qp_bounds = (void *)mock_ok,
	.enc_set_stream_buf_size = (void *)mock_ok,
	.enc_get_stream_buf_size = mock_enc_get_stream_buf_size,
	.enc_set_gop_mode = (void *)mock_ok,
	.enc_get_gop_mode = mock_enc_get_gop_mode,
	.enc_set_rc_options = (void *)mock_ok,
	.enc_get_rc_options = mock_enc_get_rc_options,
	.enc_set_max_same_scene_cnt = (void *)mock_ok,
	.enc_get_max_same_scene_cnt = mock_enc_get_max_same_scene_cnt,
	.enc_set_color2grey = (void *)mock_ok,
	.enc_get_color2grey = mock_enc_get_color2grey,
	.enc_set_roi = (void *)mock_ok,
	.enc_set_mbrc = (void *)mock_ok,
	.enc_get_mbrc = mock_enc_get_mbrc,
	.enc_set_qpg_mode = (void *)mock_ok,
	.enc_get_qpg_mode = mock_enc_get_qpg_mode,
	.enc_set_super_frame = (void *)mock_ok,
	.enc_set_h264_trans = (void *)mock_ok,
	.enc_get_h264_trans = (void *)mock_ok,
	.enc_set_h265_trans = (void *)mock_ok,
	.enc_get_h265_trans = (void *)mock_ok,
	.enc_set_jpeg_qp = (void *)mock_ok,
	.enc_get_jpeg_qp = mock_enc_get_jpeg_qp,
	.enc_set_pskip = (void *)mock_ok,
	.enc_get_pskip = (void *)mock_ok,
	.enc_request_pskip = (void *)mock_ok,
	.enc_set_srd = (void *)mock_ok,
	.enc_get_srd = (void *)mock_ok,
	.enc_set_denoise = (void *)mock_ok,
	.enc_get_denoise = (void *)mock_ok,
	.enc_set_gdr = (void *)mock_ok,
	.enc_get_gdr = (void *)mock_ok,
	.enc_request_gdr = (void *)mock_ok,
	.enc_set_crop = (void *)mock_ok,
	.enc_get_crop = (void *)mock_ok,
	.enc_get_roi = (void *)mock_ok,
	.enc_get_super_frame = (void *)mock_ok,
	.enc_set_qp_bounds_per_frame = (void *)mock_ok,
	.enc_set_max_pic_size = (void *)mock_ok,
	.enc_set_resize_mode = (void *)mock_ok,
	.enc_set_qp = (void *)mock_ok,
	.enc_set_qp_ip_delta = (void *)mock_ok,
	.enc_set_qp_pb_delta = (void *)mock_ok,
	.enc_set_max_psnr = (void *)mock_ok,
	.enc_set_chn_entropy_mode = (void *)mock_ok,

	/* ISP setters */
	.isp_set_brightness = (void *)mock_ok,
	.isp_set_contrast = (void *)mock_ok,
	.isp_set_saturation = (void *)mock_ok,
	.isp_set_sharpness = (void *)mock_ok,
	.isp_set_hue = (void *)mock_ok,
	.isp_set_hflip = (void *)mock_ok,
	.isp_set_vflip = (void *)mock_ok,
	.isp_set_running_mode = (void *)mock_ok,
	.isp_set_sensor_fps = mock_isp_set_sensor_fps,
	.isp_set_antiflicker = (void *)mock_ok,
	.isp_set_bypass = (void *)mock_ok,
	.isp_set_sinter_strength = (void *)mock_ok,
	.isp_set_temper_strength = (void *)mock_ok,
	.isp_set_ae_comp = (void *)mock_ok,
	.isp_set_max_again = (void *)mock_ok,
	.isp_set_max_dgain = (void *)mock_ok,
	.isp_set_wb = (void *)mock_ok,
	.isp_set_defog = (void *)mock_ok,
	.isp_set_dpc_strength = (void *)mock_ok,
	.isp_set_drc_strength = (void *)mock_ok,
	.isp_set_highlight_depress = (void *)mock_ok,
	.isp_set_backlight_comp = (void *)mock_ok,
	.isp_set_defog_strength = (void *)mock_ok,

	/* ISP getters */
	.isp_get_exposure = (void *)mock_get_exposure,
	.isp_get_brightness = (void *)mock_isp_get_u8,
	.isp_get_contrast = (void *)mock_isp_get_u8,
	.isp_get_saturation = (void *)mock_isp_get_u8,
	.isp_get_sharpness = (void *)mock_isp_get_u8,
	.isp_get_hue = (void *)mock_isp_get_u8,
	.isp_get_hvflip = mock_isp_get_hvflip,
	.isp_get_ae_comp = mock_isp_get_ae_comp,
	.isp_get_max_again = (void *)mock_isp_get_u32,
	.isp_get_max_dgain = (void *)mock_isp_get_u32,
	.isp_get_sensor_fps = mock_isp_get_sensor_fps,
	.isp_get_direct_sensors = mock_isp_get_direct_sensors,
	.isp_get_sinter_strength = (void *)mock_isp_get_u8,
	.isp_get_temper_strength = (void *)mock_isp_get_u8,
	.isp_get_dpc_strength = (void *)mock_isp_get_u8,
	.isp_get_drc_strength = (void *)mock_isp_get_u8,
	.isp_get_highlight_depress = (void *)mock_isp_get_u8,
	.isp_get_backlight_comp = (void *)mock_isp_get_u8,
	.isp_get_defog_strength = (void *)mock_isp_get_u8,
	.isp_get_wb = mock_isp_get_wb,

	/* ISP multi-sensor setters */
	.isp_set_brightness_n = (void *)mock_ok,
	.isp_set_contrast_n = (void *)mock_ok,
	.isp_set_saturation_n = (void *)mock_ok,
	.isp_set_sharpness_n = (void *)mock_ok,
	.isp_set_hue_n = (void *)mock_ok,
	.isp_set_hflip_n = (void *)mock_ok,
	.isp_set_vflip_n = (void *)mock_ok,
	.isp_set_running_mode_n = (void *)mock_ok,
	.isp_set_sensor_fps_n = (void *)mock_ok,
	.isp_set_antiflicker_n = (void *)mock_ok,
	.isp_set_sinter_strength_n = (void *)mock_ok,
	.isp_set_temper_strength_n = (void *)mock_ok,
	.isp_set_ae_comp_n = (void *)mock_ok,
	.isp_set_max_again_n = (void *)mock_ok,
	.isp_set_max_dgain_n = (void *)mock_ok,
	.isp_get_exposure_n = mock_get_exposure_n,

	/* OSD */
	.osd_set_pool_size = (void *)mock_ok,
	.osd_create_group = (void *)mock_ok,
	.osd_destroy_group = (void *)mock_ok,
	.osd_create_region = (void *)mock_osd_create_region,
	.osd_destroy_region = (void *)mock_ok,
	.osd_register_region = (void *)mock_ok,
	.osd_unregister_region = (void *)mock_ok,
	.osd_set_region_attr = (void *)mock_ok,
	.osd_update_region_data = (void *)mock_ok,
	.osd_show_region = mock_osd_show_region,
	.osd_start = (void *)mock_ok,
	.osd_stop = (void *)mock_ok,

	/* Audio input */
	.audio_init = (void *)mock_audio_init,
	.audio_deinit = (void *)mock_ok,
	.audio_set_volume = (void *)mock_ok,
	.audio_set_gain = (void *)mock_ok,
	.audio_enable_ns = (void *)mock_ok,
	.audio_disable_ns = (void *)mock_ok,
	.audio_enable_hpf = (void *)mock_ok,
	.audio_disable_hpf = (void *)mock_ok,
	.audio_enable_agc = (void *)mock_ok,
	.audio_disable_agc = (void *)mock_ok,
	.audio_read_frame = (void *)mock_audio_read_frame,
	.audio_release_frame = (void *)mock_ok,
	.audio_set_aec_profile_path = (void *)mock_ok,
	.audio_enable_aec = (void *)mock_ok,
	.audio_disable_aec = (void *)mock_ok,
	.audio_get_volume = (void *)mock_ok,
	.audio_get_gain = (void *)mock_ok,
	.audio_set_mute = (void *)mock_ok,
	.audio_set_alc_gain = (void *)mock_ok,

	/* Audio output */
	.ao_init = (void *)mock_ok,
	.ao_deinit = (void *)mock_ok,
	.ao_set_volume = (void *)mock_ok,
	.ao_set_gain = (void *)mock_ok,
	.ao_send_frame = (void *)mock_ok,
	.ao_pause = (void *)mock_ok,
	.ao_resume = (void *)mock_ok,
	.ao_clear_buf = (void *)mock_ok,
	.ao_flush_buf = (void *)mock_ok,

	/* Audio encoding */
	.aenc_create_channel = (void *)mock_ok,
	.aenc_destroy_channel = (void *)mock_ok,
	.aenc_send_frame = (void *)mock_ok,

	/* Audio decoding */
	.adec_create_channel = (void *)mock_ok,
	.adec_destroy_channel = (void *)mock_ok,
	.adec_send_stream = (void *)mock_ok,
	.adec_clear_buf = (void *)mock_ok,

	/* IVS */
	.ivs_create_group = (void *)mock_ok,
	.ivs_destroy_group = (void *)mock_ok,
	.ivs_create_channel = (void *)mock_ok,
	.ivs_destroy_channel = (void *)mock_ok,
	.ivs_register_channel = (void *)mock_ok,
	.ivs_unregister_channel = (void *)mock_ok,
	.ivs_start = (void *)mock_ok,
	.ivs_stop = (void *)mock_ok,
	.ivs_poll_result = (void *)mock_ok,
	.ivs_get_result = mock_ivs_get_result,
	.ivs_release_result = (void *)mock_ok,
	.ivs_get_param = (void *)mock_ok,
	.ivs_set_param = (void *)mock_ok,
	.ivs_release_data = (void *)mock_ok,
	.ivs_create_persondet_interface = (void *)mock_null_ptr,
	.ivs_destroy_persondet_interface = (void *)mock_ok,
	.ivs_create_jzdl_interface = (void *)mock_null_ptr,
	.ivs_destroy_jzdl_interface = (void *)mock_ok,

	/* GPIO / IR-cut */
	.gpio_set = (void *)mock_ok,
	.gpio_get = (void *)mock_ok,
	.ircut_set = (void *)mock_ok,
};

/* ── Public API matching raptor_hal.h ── */

rss_hal_ctx_t *rss_hal_create(void)
{
	rss_hal_ctx_t *ctx = calloc(1, sizeof(*ctx));
	mock_caps_fill();
	if (ctx)
		ctx->ops = &mock_ops;
	return ctx;
}

/* The mock carries only the "imp" surface; asking for anything else
 * answers NULL exactly like a real build without that backend. */
rss_hal_ctx_t *rss_hal_create_backend(const char *backend)
{
	if (backend && strcmp(backend, "imp") != 0)
		return NULL;
	return rss_hal_create();
}

void rss_hal_destroy(rss_hal_ctx_t *ctx)
{
	free(ctx);
}

const rss_hal_ops_t *rss_hal_get_ops(rss_hal_ctx_t *ctx)
{
	return ctx ? ctx->ops : NULL;
}

int rss_hal_get_imp_version(char *buf, int size)
{
	snprintf(buf, size, "MOCK-IMP-1.0.0");
	return 0;
}

int rss_hal_get_sysutils_version(char *buf, int size)
{
	snprintf(buf, size, "MOCK-SYSUTILS-1.0.0");
	return 0;
}

const char *rss_hal_get_cpu_info(void)
{
	return "MOCK-CPU";
}

const char *rss_hal_get_platform_name(void)
{
	return "MOCK";
}

void rss_hal_check_platform(const char *name)
{
	(void)name;
}

__attribute__((weak)) void rss_daemon_request_shutdown(void)
{
}
__attribute__((weak)) void rss_daemon_request_restart(void)
{
}
