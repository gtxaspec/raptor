/*
 * rvd_pipeline.c -- HAL pipeline setup and teardown
 *
 * Reads config, initializes the sensor/ISP, creates framesource channels,
 * encoder groups/channels, OSD groups, binds the pipeline, and creates
 * SHM ring buffers.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rvd.h"
#include "rvd_ring_size.h"
#include "rvd_osd_pool.h"
#include "rvd_image.h"

#define RVD_PAGE_SIZE 4096u

/* Map HAL profile enum (0=base,1=main,2=high) to H.264 profile_idc */
static uint8_t rvd_profile_idc(int profile)
{
	switch (profile) {
	case 0:
		return 66; /* Baseline */
	case 1:
		return 77; /* Main */
	case 2:
		return 100; /* High */
	default:
		return 100;
	}
}

/* Derive H.264 level_idc from resolution (Table A-1 in H.264 spec) */
static const struct {
	uint32_t max_mbs;
	uint8_t level;
} h264_level_table[] = {
	{99, 10},    /* 1.0: 176x144 (QCIF) */
	{396, 13},   /* 1.3: 352x288 (CIF) */
	{792, 21},   /* 2.1: 480x360 */
	{1620, 30},  /* 3.0: 720x576 */
	{3600, 31},  /* 3.1: 1280x720 */
	{5120, 32},  /* 3.2: 1280x1024 */
	{8192, 40},  /* 4.0: 1920x1080 */
	{8704, 42},  /* 4.2: 2048x1088 */
	{22080, 50}, /* 5.0: 2560x1920 */
	{36864, 51}, /* 5.1: 4096x2160 */
};

static uint8_t rvd_level_idc(int width, int height)
{
	uint32_t mbs = (uint32_t)(((width + 15) / 16) * ((height + 15) / 16));
	for (unsigned i = 0; i < sizeof(h264_level_table) / sizeof(h264_level_table[0]); i++) {
		if (mbs <= h264_level_table[i].max_mbs)
			return h264_level_table[i].level;
	}
	return 52; /* 5.2 */
}

/*
 * Publish a stream's geometry and rate into its ring header.
 *
 * rsd builds the SDP from this header, so anything that changes a stream at
 * runtime has to call it again -- otherwise the next client to connect is
 * told the value the stream started with.
 */
void rvd_stream_publish_info(rvd_state_t *st, int idx)
{
	rvd_stream_t *s;

	if (!st || idx < 0 || idx >= st->stream_count)
		return;

	s = &st->streams[idx];
	if (!s->ring)
		return;

	if (s->is_jpeg) {
		int jpeg_idx = 0;
		for (int j = 0; j < st->jpeg_count; j++) {
			if (st->jpeg_streams[j] == idx) {
				jpeg_idx = j;
				break;
			}
		}
		rss_ring_set_stream_info(s->ring, RVD_JPEG_STREAM_ID_BASE + jpeg_idx,
					 RSS_CODEC_JPEG, s->enc_cfg.width, s->enc_cfg.height,
					 s->enc_cfg.fps_num, s->enc_cfg.fps_den, 0, 0);
	} else {
		/* A sensor-rate override reflects the ACTUAL rate into the ring
		 * header; rsd already tracks in-place header rate changes for
		 * a=framerate and pacing, so downstream follows automatically. */
		uint32_t fn = s->active_fps_num ? s->active_fps_num : s->enc_cfg.fps_num;
		uint32_t fd = s->active_fps_num ? s->active_fps_den : s->enc_cfg.fps_den;
		rss_ring_set_stream_info(s->ring, idx, s->enc_cfg.codec, s->enc_cfg.width,
					 s->enc_cfg.height, fn, fd,
					 rvd_profile_idc(s->enc_cfg.profile),
					 rvd_level_idc(s->enc_cfg.width, s->enc_cfg.height));
	}
}

/*
 * (Re-)declare the ring's reference-mode region from CURRENT encoder
 * state. Runs at ring creation and again on every reuse across an
 * encoder restart -- the restart replaces the backing region (new SHM
 * injection, possibly a new stride), and each enable bumps the ring's
 * ref generation so live consumers remap instead of reading frozen
 * bytes from the old object under fresh slot metadata.
 *
 * Capacity stays declared at the tracking maximum, not the encoder's
 * nominal buffer count: after RequestIDR+Flush the T41 encoder emits
 * IDR AUs from a buffer beyond max_stream_cnt, and a buf_idx past the
 * declared count makes publish_ref reject exactly the keyframes. The
 * stride still describes the real per-buffer size.
 */
static void rvd_stream_enable_refmode(rvd_state_t *st, int idx)
{
	rvd_stream_t *s = &st->streams[idx];

	if (!s->ring || s->is_jpeg || s->enc_cfg.codec == RSS_CODEC_JPEG || !st->refmode)
		return;

	if (st->refmode_shm && st->enc_shm_size[idx] > 0) {
		uint8_t cnt = s->enc_cfg.max_stream_cnt;
		if (!cnt)
			cnt = 2;
		rss_ring_enable_refmode(s->ring, st->enc_shm_size[idx], 0, RSS_RING_MAX_REF_BUFS,
					st->enc_shm_size[idx] / cnt);
	} else if (!st->refmode_shm && st->rmem_size > 0) {
		uint32_t actual_stride = 0;
		RSS_HAL_CALL(st->ops, enc_get_stream_buf_size, st->hal_ctx, s->chn, &actual_stride);
		rss_ring_enable_refmode(s->ring, st->rmem_size, st->rmem_mmap_offset,
					RSS_RING_MAX_REF_BUFS, actual_stride);
	}
}

/* Parse codec string from config */
static rss_codec_t parse_codec(const char *s)
{
	if (!s)
		return RSS_CODEC_H264;
	if (strcasecmp(s, "h265") == 0 || strcasecmp(s, "hevc") == 0)
		return RSS_CODEC_H265;
	if (strcasecmp(s, "jpeg") == 0 || strcasecmp(s, "mjpeg") == 0)
		return RSS_CODEC_JPEG;
	return RSS_CODEC_H264;
}

/* Parse rate control mode string */
static rss_rc_mode_t parse_rc_mode(const char *s)
{
	if (!s)
		return RSS_RC_VBR;
	if (strcasecmp(s, "cbr") == 0)
		return RSS_RC_CBR;
	if (strcasecmp(s, "vbr") == 0)
		return RSS_RC_VBR;
	if (strcasecmp(s, "fixqp") == 0)
		return RSS_RC_FIXQP;
	if (strcasecmp(s, "smart") == 0)
		return RSS_RC_SMART;
	if (strcasecmp(s, "capped_vbr") == 0)
		return RSS_RC_CAPPED_VBR;
	if (strcasecmp(s, "capped_quality") == 0)
		return RSS_RC_CAPPED_QUALITY;
	return RSS_RC_VBR;
}

/* Parse the dual-sensor ISP input mode ([sensor0] dual_mode, T40) */
static rss_dual_mode_t parse_dual_mode(const char *s)
{
	if (!s || !s[0])
		return RSS_DUAL_MODE_DEFAULT;
	if (strcasecmp(s, "allcached") == 0)
		return RSS_DUAL_MODE_ALLCACHED;
	if (strcasecmp(s, "singlecached") == 0)
		return RSS_DUAL_MODE_SINGLECACHED;
	if (strcasecmp(s, "direct") == 0)
		return RSS_DUAL_MODE_DIRECT;
	if (strcasecmp(s, "select") == 0)
		return RSS_DUAL_MODE_SELECT;
	if (strcasecmp(s, "bypass") == 0)
		return RSS_DUAL_MODE_BYPASS;
	RSS_WARN("unknown dual_mode '%s', using the platform default", s);
	return RSS_DUAL_MODE_DEFAULT;
}

static const char *codec_str(rss_codec_t c)
{
	switch (c) {
	case RSS_CODEC_H264:
		return "H.264";
	case RSS_CODEC_H265:
		return "H.265";
	case RSS_CODEC_JPEG:
		return "JPEG";
	case RSS_CODEC_MJPEG:
		return "MJPEG";
	default:
		return "unknown";
	}
}

static const char *rc_mode_str(rss_rc_mode_t m)
{
	switch (m) {
	case RSS_RC_FIXQP:
		return "fixqp";
	case RSS_RC_CBR:
		return "cbr";
	case RSS_RC_VBR:
		return "vbr";
	case RSS_RC_SMART:
		return "smart";
	case RSS_RC_CAPPED_VBR:
		return "capped_vbr";
	case RSS_RC_CAPPED_QUALITY:
		return "capped_quality";
	default:
		return "unknown";
	}
}

static void load_stream_config(rss_config_t *cfg, const char *section, rvd_stream_t *s,
			       int default_w, int default_h, int default_fps, int default_br);

/* ── ISP tuning defaults from [image], shared by every backend whose
 * table carries the isp ops (the v4l2 backend inherits them). ── */

/* The HAL's caps for an [image] knob, or NULL where it publishes none. */
static const rss_isp_knob_t *img_caps(rvd_state_t *st, const char *key, rss_isp_knob_t *caps)
{
	if (!st->ops->isp_get_knob_caps ||
	    st->ops->isp_get_knob_caps(st->hal_ctx, key, caps) != RSS_OK)
		return NULL;
	return caps;
}

/* Say so when the HAL refuses a start-up value, out of range for this
 * camera's units most often; get-isp's caps give the range. A knob this
 * camera cannot set is reported only where the config names it, and as
 * information: rvd sets every knob, most cameras lack some, and a shared
 * config may name them (Thingino's names sinter and temper on a T41). */
static void img_refused(const char *key, bool named, int v, int ret)
{
	if (ret == RSS_OK)
		return;
	if (ret == RSS_ERR_NOTSUP) {
		if (named)
			RSS_INFO("[image] %s: this camera cannot set it; ignored", key);
		return;
	}
	if (v == RSS_ISP_AUTO)
		RSS_WARN("[image] %s = auto: refused by the HAL (%d)", key, ret);
	else
		RSS_WARN("[image] %s = %d: refused by the HAL (%d); get-isp caps has its range",
			 key, v, ret);
}

/*
 * What an [image] knob starts at: the config's number or "auto", else the
 * rule in rvd_image.h. True with *out to set; *named says whether the config
 * named the knob. A knob the config leaves out is listed by config-get-section
 * with what rvd starts it at, a number or "auto", as before the caps.
 */
static bool img_start(rvd_state_t *st, const char *key, int legacy, int *out, bool *named)
{
	rss_isp_knob_t caps;
	const rss_isp_knob_t *cp = img_caps(st, key, &caps);
	const char *s = rss_config_get_str(st->cfg, "image", key, NULL);
	int val = 0;
	rvd_image_action_t a;

	*named = rvd_image_parse(s, &val);
	if (s && *s && !*named)
		RSS_WARN("[image] %s = %s: not a number or auto; ignored", key, s);
	a = rvd_image_start_value(*named, val, cp, legacy, out);

	if (a == RVD_IMAGE_LEAVE)
		RSS_DEBUG("  %s: left to the tuning", key);
	else if (a == RVD_IMAGE_NO_AUTO)
		RSS_WARN("[image] %s = auto: this camera's %s has no auto mode; left as it is", key,
			 key);
	else if (a == RVD_IMAGE_CLAMPED)
		RSS_WARN("[image] %s = %d: outside this camera's %d..%d; set to %d", key, val,
			 cp->min, cp->max, *out);
	else if (*out == RSS_ISP_AUTO)
		RSS_DEBUG("  %s=auto", key);
	else
		RSS_DEBUG("  %s=%d", key, *out);

	if (!*named) {
		char shown[16];
		if (a == RVD_IMAGE_LEAVE)
			snprintf(shown, sizeof(shown), "auto");
		else
			snprintf(shown, sizeof(shown), "%d", *out);
		rss_config_get_str(st->cfg, "image", key, shown);
	}
	return a == RVD_IMAGE_SET || a == RVD_IMAGE_CLAMPED;
}

#define IMG_KNOB(key, legacy, op)                                                                  \
	do {                                                                                       \
		int v_;                                                                            \
		bool n_;                                                                           \
		if (img_start(st, key, legacy, &v_, &n_))                                          \
			img_refused(key, n_, v_, RSS_HAL_CALL(st->ops, op, st->hal_ctx, v_));      \
	} while (0)

static void rvd_apply_image_defaults(rvd_state_t *st)
{
	rss_config_t *cfg = st->cfg;
	bool multi = st->sensor_count > 1;
	int ret;

	const char *img = "image";
	int max_again = rss_config_get_int(cfg, img, "max_again", 160);
	int max_dgain = rss_config_get_int(cfg, img, "max_dgain", 80);
	int wdr = rss_config_get_int(cfg, img, "wdr", -1);
	int hflip = rss_config_get_int(cfg, img, "hflip", 0);
	int vflip = rss_config_get_int(cfg, img, "vflip", 0);
	int antiflicker = rss_config_get_int(cfg, multi ? "sensor0" : "sensor", "antiflicker", 2);

	RSS_DEBUG("isp tuning:");
	IMG_KNOB("brightness", 128, isp_set_brightness);
	IMG_KNOB("contrast", 128, isp_set_contrast);
	IMG_KNOB("saturation", 128, isp_set_saturation);
	IMG_KNOB("sharpness", 128, isp_set_sharpness);
	IMG_KNOB("sinter", 128, isp_set_sinter_strength);
	IMG_KNOB("temper", 128, isp_set_temper_strength);
	IMG_KNOB("hue", 128, isp_set_hue);
	IMG_KNOB("ae_comp", 128, isp_set_ae_comp);
	RSS_HAL_CALL(st->ops, isp_set_max_again, st->hal_ctx, max_again);
	RSS_HAL_CALL(st->ops, isp_set_max_dgain, st->hal_ctx, max_dgain);
	IMG_KNOB("dpc_strength", 128, isp_set_dpc_strength);
	IMG_KNOB("drc_strength", 128, isp_set_drc_strength);
	IMG_KNOB("highlight_depress", 0, isp_set_highlight_depress);
	IMG_KNOB("backlight_comp", 0, isp_set_backlight_comp);
	{
		/* A number goes through the byte-wide _adv op, as it always has; auto,
		 * or a knob the tuning can take back, needs the int setter. */
		rss_isp_knob_t caps;
		const rss_isp_knob_t *cp = img_caps(st, "defog_strength", &caps);
		int v;
		bool named;
		if (img_start(st, "defog_strength", 128, &v, &named)) {
			if (v == RSS_ISP_AUTO || (cp && cp->has_auto)) {
				img_refused("defog_strength", named, v,
					    RSS_HAL_CALL(st->ops, isp_set_defog_strength,
							 st->hal_ctx, v));
			} else {
				uint8_t defog = (uint8_t)v;
				RSS_HAL_CALL(st->ops, isp_set_defog_strength_adv, st->hal_ctx,
					     &defog);
			}
		}
	}
	/* unset leaves the sensor tuning's own WDR setting */
	if (wdr >= 0)
		RSS_HAL_CALL(st->ops, isp_wdr_enable, st->hal_ctx, wdr);
	RSS_HAL_CALL(st->ops, isp_set_running_mode, st->hal_ctx, RSS_ISP_DAY);
	st->isp_mode = RSS_ISP_DAY;
	ret = RSS_HAL_CALL(st->ops, isp_set_bypass, st->hal_ctx, 1);
	RSS_HAL_CALL(st->ops, isp_set_antiflicker, st->hal_ctx, antiflicker);
	RSS_HAL_CALL(st->ops, isp_set_hflip, st->hal_ctx, hflip);
	RSS_HAL_CALL(st->ops, isp_set_vflip, st->hal_ctx, vflip);

	RSS_DEBUG("  max_again=%d max_dgain=%d wdr=%d", max_again, max_dgain, wdr);
	RSS_DEBUG("  hflip=%d vflip=%d antiflicker=%d bypass=%d", hflip, vflip, antiflicker,
		  ret == RSS_OK);
}

#undef IMG_KNOB

/* T32 loses a flip set before the channels run (get-isp reads 0/0), so the
 * configured one is applied again once they do. Single sensor: the
 * per-sensor path sets its own. */
void rvd_apply_flip(rvd_state_t *st)
{
	if (st->sensor_count > 1)
		return;
	int hflip = rss_config_get_int(st->cfg, "image", "hflip", 0);
	int vflip = rss_config_get_int(st->cfg, "image", "vflip", 0);
	if (!hflip && !vflip)
		return;
	int hr = RSS_HAL_CALL(st->ops, isp_set_hflip, st->hal_ctx, hflip);
	int vr = RSS_HAL_CALL(st->ops, isp_set_vflip, st->hal_ctx, vflip);
	RSS_DEBUG("flip re-applied after stream start: hflip=%d (%d) vflip=%d (%d)", hflip, hr,
		  vflip, vr);
}

static int read_sensor_proc_int(int idx, const char *key, int base, int def);
static int find_active_sensor_proc_index(void);
static void load_sensor_from_section(rss_config_t *cfg, const char *section,
				     rss_sensor_config_t *sensor, int proc_idx);

static int rvd_pipeline_init_v4l2(rvd_state_t *st)
{
	rss_multi_sensor_config_t multi_cfg = {0};
	rvd_stream_t *stream = &st->streams[0];
	const char *device;
	int ret;

	st->v4l2_backend = true;
	st->sensor_count = 1;
	st->stream_count = 1;
	st->jpeg_count = 0;
	st->refmode = false;
	st->refmode_shm = false;
	st->osd_enabled = false;
	st->use_isp_osd = false;
	st->ivs_enabled = false;
	atomic_store(&st->ivs_active, false);

	/* The capture node exposes frames from the TX-ISP pipeline, but
	 * opening it does not bind or start a sensor. Bring up ISP and
	 * sensor through the same ops->init the IMP path uses. */
	load_sensor_from_section(st->cfg, "sensor", &multi_cfg.sensors[0], 0);
	multi_cfg.sensor_count = 1;
	if (!multi_cfg.sensors[0].name[0] || multi_cfg.sensors[0].i2c_addr == 0) {
		RSS_FATAL("sensor name/i2c_addr not in config or /proc/jz/sensor");
		return RSS_ERR;
	}
	ret = RSS_HAL_CALL(st->ops, init, st->hal_ctx, &multi_cfg);
	if (ret != RSS_OK) {
		RSS_FATAL("HAL init failed: %d", ret);
		return ret;
	}
	st->hal_initialized = true;
	rvd_apply_image_defaults(st);

	/* Default geometry and cadence from the active sensor registry
	 * entry; the node has no framesource decimator, so a configured
	 * rate the sensor does not run at would skew rc, GOP, and every
	 * downstream clock. */
	int proc_idx = find_active_sensor_proc_index();
	int sensor_w = read_sensor_proc_int(proc_idx, "width", 10, 0);
	int sensor_h = read_sensor_proc_int(proc_idx, "height", 10, 0);
	if (sensor_w <= 0 || sensor_h <= 0) {
		sensor_w = 1920;
		sensor_h = 1080;
		RSS_WARN("active sensor resolution unknown; using %dx%d", sensor_w, sensor_h);
	}
	int sensor_fps = read_sensor_proc_int(proc_idx, "max_fps", 10, 0);
	if (sensor_fps <= 0)
		sensor_fps = read_sensor_proc_int(proc_idx, "fps", 10, 0);
	bool sensor_fps_known = sensor_fps > 0;
	if (sensor_fps <= 0)
		sensor_fps = 25;

	load_stream_config(st->cfg, "stream0", stream, sensor_w, sensor_h, sensor_fps, 8000000);
#ifdef RAPTOR_V4L2_OPENIMP
	device = rss_config_get_str(st->cfg, "system", "video_device", NULL);
	if (!device || !device[0]) {
#if defined(PLATFORM_T20)
		/* T20 exposes the full-resolution path on video1 and the scaled
		 * path on video2.  Select by requested geometry, never by sensor
		 * identity; an explicit video_device still takes precedence. */
		if (stream->enc_cfg.width < (uint32_t)sensor_w ||
		    stream->enc_cfg.height < (uint32_t)sensor_h)
			device = "/dev/video2";
		else
			device = "/dev/video1";
#else
		device = "/dev/video0";
#endif
	}
	rss_hal_v4l2_set_device(st->hal_ctx, device);
#else
	device = "/dev/video0";
#endif
	stream->fs_chn = 0;
	stream->chn = 0;
	stream->sensor_idx = 0;
	rss_strlcpy(stream->cfg_sect, "stream0", sizeof(stream->cfg_sect));
	rss_strlcpy(stream->ring_type, "main", sizeof(stream->ring_type));
	if (stream->enc_cfg.codec != RSS_CODEC_H264) {
		RSS_FATAL("V4L2 backend currently requires stream0 codec=h264");
		return RSS_ERR_NOTSUP;
	}
	if (sensor_fps_known &&
	    (stream->enc_cfg.fps_num != (uint32_t)sensor_fps || stream->enc_cfg.fps_den != 1)) {
		RSS_WARN("V4L2 stream0 rate %u/%u overridden by sensor%d registry rate %d/1",
			 stream->enc_cfg.fps_num, stream->enc_cfg.fps_den, proc_idx, sensor_fps);
		stream->fs_cfg.fps_num = (uint32_t)sensor_fps;
		stream->fs_cfg.fps_den = 1;
		stream->enc_cfg.fps_num = (uint32_t)sensor_fps;
		stream->enc_cfg.fps_den = 1;
		if (!rss_config_get_str(st->cfg, "stream0", "gop", NULL))
			stream->enc_cfg.gop_length = (uint32_t)sensor_fps;
	}
	if (sensor_fps_known) {
		st->sensor_base_fps_num = (uint32_t)sensor_fps;
		st->sensor_base_fps_den = 1;
	}
	if (rss_config_get_bool(st->cfg, "stream1", "enabled", true) ||
	    rss_config_get_bool(st->cfg, "jpeg", "enabled", true) ||
	    rss_config_get_bool(st->cfg, "osd", "enabled", true) ||
	    rss_config_get_bool(st->cfg, "motion", "enabled", false))
		RSS_WARN("V4L2 backend exposes stream0 only; sub/JPEG/OSD/IVS are disabled");

	ret = rvd_stream_init(st, 0);
	if (ret != RSS_OK)
		return ret;
	st->pipeline_ready = true;
	RSS_INFO("pipeline ready: V4L2 %s -> OpenIMP AVC -> main ring", device);
	return RSS_OK;
}

#ifdef PLATFORM_NA51055
/*
 * Novatek HDAL: like v4l2 there is no framesource; the backend's encoder
 * slot owns capture -> ISP -> encoder. The sensor is whatever nvt_sen_*
 * module the board loaded, its pins come from /etc/sensor, so an empty
 * sensor config is the normal case.
 */
static int rvd_pipeline_init_novatek(rvd_state_t *st)
{
	rss_multi_sensor_config_t multi_cfg = {0};
	rvd_stream_t *stream = &st->streams[0];
	const char *model = rss_config_get_str(st->cfg, "sensor", "model", NULL);
	int ret;

	st->sensor_count = 1;
	st->stream_count = 1;
	st->jpeg_count = 0;
	st->refmode = false;
	st->refmode_shm = false;
	st->osd_enabled = rss_config_get_bool(st->cfg, "osd", "enabled", true);
	st->use_isp_osd = false;
	st->ivs_enabled = false;
	atomic_store(&st->ivs_active, false);

	if (model && model[0])
		rss_strlcpy(multi_cfg.sensors[0].name, model, sizeof(multi_cfg.sensors[0].name));
	/* boot 1 = the sensor's two-exposure HDR mode, fixed for the run. Two
	 * exposures per frame stop the sensor modes at 30 fps, and the HAL
	 * commits direct capture and its pools at init, so a faster main
	 * stream runs linear instead of failing to start. */
	int boot = rss_config_get_int(st->cfg, "sensor", "boot", 0);
	int fps0 = rss_config_get_int(st->cfg, "stream0", "fps", 30);
	if (boot == 1 && fps0 > 30) {
		RSS_WARN("sensor HDR runs up to 30 fps; stream0 at %d fps runs linear", fps0);
		boot = 0;
	}
	multi_cfg.sensors[0].default_boot = boot;
	multi_cfg.sensor_count = 1;
	ret = RSS_HAL_CALL(st->ops, init, st->hal_ctx, &multi_cfg);
	if (ret != RSS_OK) {
		RSS_FATAL("HAL init failed: %d", ret);
		return ret;
	}
	st->hal_initialized = true;
	rvd_apply_image_defaults(st);

	load_stream_config(st->cfg, "stream0", stream, 1920, 1080, 30, 8000000);
	stream->fs_chn = 0;
	stream->chn = 0;
	stream->sensor_idx = 0;
	rss_strlcpy(stream->cfg_sect, "stream0", sizeof(stream->cfg_sect));
	rss_strlcpy(stream->ring_type, "main", sizeof(stream->ring_type));
	st->sensor_base_fps_num = stream->enc_cfg.fps_num;
	st->sensor_base_fps_den = stream->enc_cfg.fps_den;

	/* The sub stream is a second ISP output scaled from the same capture. */
	if (rss_config_get_bool(st->cfg, "stream1", "enabled", true)) {
		rvd_stream_t *sub = &st->streams[1];

		load_stream_config(st->cfg, "stream1", sub, 640, 360, stream->enc_cfg.fps_num,
				   1000000);
		sub->fs_chn = 1;
		sub->chn = 1;
		sub->sensor_idx = 0;
		rss_strlcpy(sub->cfg_sect, "stream1", sizeof(sub->cfg_sect));
		rss_strlcpy(sub->ring_type, "sub", sizeof(sub->ring_type));
		st->stream_count = 2;
	}

	/* JPEG snapshots: one per video stream, each its own ISP output and
	 * encoder channel after the video ones, as on the IMP path. */
	for (int j = 0; j < RVD_MAX_JPEG; j++)
		st->jpeg_streams[j] = -1;
	if (rss_config_get_bool(st->cfg, "jpeg", "enabled", true)) {
		int def_quality = rss_config_get_int(st->cfg, "jpeg", "quality", 75);
		int def_fps = rss_config_get_int(st->cfg, "jpeg", "fps", 1);
		int video_count = st->stream_count;

		for (int v = 0; v < video_count && st->jpeg_count < RVD_MAX_JPEG; v++) {
			const char *sect = st->streams[v].cfg_sect;
			rvd_stream_t *js = &st->streams[st->stream_count];
			int quality, fps;

			if (!rss_config_get_bool(st->cfg, sect, "jpeg", true))
				continue;
			quality = rss_config_get_int(st->cfg, sect, "jpeg_quality", def_quality);
			quality = quality < 1 ? 1 : quality > 100 ? 100 : quality;
			fps = rss_config_get_int(st->cfg, sect, "jpeg_fps", def_fps);
			if (fps < 1)
				fps = 1;
			js->enc_cfg = (rss_video_config_t){
				.codec = RSS_CODEC_JPEG,
				.width = st->streams[v].enc_cfg.width,
				.height = st->streams[v].enc_cfg.height,
				.fps_num = (uint32_t)fps,
				.fps_den = 1,
				.init_qp = (int16_t)quality,
			};
			js->fs_chn = st->streams[v].fs_chn;
			js->chn = video_count + st->jpeg_count;
			js->sensor_idx = 0;
			st->jpeg_sensor[st->jpeg_count] = 0;
			st->jpeg_local[st->jpeg_count] = st->jpeg_count;
			rss_strlcpy(js->cfg_sect, sect, sizeof(js->cfg_sect));
			js->is_jpeg = true;
			js->jpeg_idle = rss_config_get_bool(st->cfg, "jpeg", "idle", true);
			st->jpeg_streams[st->jpeg_count++] = st->stream_count++;
		}
	}

	if (rss_config_get_bool(st->cfg, "motion", "enabled", false))
		RSS_WARN("Novatek backend has no IVS yet; motion is disabled");

	for (int i = 0; i < st->stream_count; i++) {
		ret = rvd_stream_init(st, i);
		if (ret != RSS_OK)
			return ret;
		/* Encoder stamps: the no-framesource path skips OSD setup. */
		if (st->osd_enabled && !st->streams[i].is_jpeg) {
			RSS_HAL_CALL(st->ops, osd_create_group, st->hal_ctx, st->streams[i].chn);
			rvd_osd_init_stream(st, i);
			RSS_HAL_CALL(st->ops, osd_start, st->hal_ctx, st->streams[i].chn);
		}
		RSS_INFO("stream%d: HDAL capture -> ISP -> %s %ux%u", i,
			 st->streams[i].is_jpeg				  ? "JPEG"
			 : st->streams[i].enc_cfg.codec == RSS_CODEC_H265 ? "H.265"
									  : "H.264",
			 st->streams[i].enc_cfg.width, st->streams[i].enc_cfg.height);
	}
	st->pipeline_ready = true;
	return RSS_OK;
}
#endif

/* Load one stream's config from INI section */
static void load_stream_config(rss_config_t *cfg, const char *section, rvd_stream_t *s,
			       int default_w, int default_h, int default_fps, int default_br)
{
	int w = rss_config_get_int(cfg, section, "width", default_w);
	int h = rss_config_get_int(cfg, section, "height", default_h);
	int fps = rss_config_get_int(cfg, section, "fps", default_fps);

	/* Framesource config */
	s->fs_cfg = (rss_fs_config_t){
		.width = w,
		.height = h,
		.pixfmt = RSS_PIXFMT_NV12,
		.fps_num = fps,
		.fps_den = 1,
		.nr_vbs = rss_config_get_int(cfg, section, "nr_vbs", -1),
	};
	/* No configured value: default to 2 and allow the runtime
	 * single-buffer fallback; an explicit value is trusted as-is. */
	s->nr_vbs_auto = (s->fs_cfg.nr_vbs <= 0);
	if (s->nr_vbs_auto)
		s->fs_cfg.nr_vbs = 2;

	/* Encoder config */
	s->enc_cfg = (rss_video_config_t){
		.codec = parse_codec(rss_config_get_str(cfg, section, "codec", "h264")),
		.width = w,
		.height = h,
		.profile = rss_config_get_int(cfg, section, "profile", 2),
		.rc_mode = parse_rc_mode(rss_config_get_str(cfg, section, "rc_mode", "cbr")),
		.bitrate = rss_config_get_int(cfg, section, "bitrate", default_br),
		.max_bitrate = rss_config_get_int(cfg, section, "max_bitrate", 0),
		.fps_num = fps,
		.fps_den = 1,
		.gop_length = rss_config_get_int(cfg, section, "gop", fps),
		.init_qp = rss_config_get_int(cfg, section, "init_qp", -1),
		.min_qp = rss_config_get_int(cfg, section, "min_qp", -1),
		.max_qp = rss_config_get_int(cfg, section, "max_qp", -1),
		.ip_delta = rss_config_get_int(cfg, section, "ip_delta", -1),
		.pb_delta = rss_config_get_int(cfg, section, "pb_delta", -1),
		.max_psnr = rss_config_get_int(cfg, section, "max_psnr", 0),
	};
}

static int read_procfs_int(const char *path, int base, int def)
{
	char *s = rss_read_file(path, NULL);
	if (!s)
		return def;
	int val = (int)strtol(s, NULL, base);
	free(s);
	return val;
}

/* The sensor registry publishes per-index dirs: /proc/jz/sensor/sensorN/<key> */
static void sensor_proc_path(char *buf, size_t len, int idx, const char *key)
{
	snprintf(buf, len, "/proc/jz/sensor/sensor%d/%s", idx, key);
}

static int read_sensor_proc_int(int idx, const char *key, int base, int def)
{
	char path[64];
	sensor_proc_path(path, sizeof(path), idx, key);
	return read_procfs_int(path, base, def);
}

/* Which /proc/jz/sensor slot is the active one (falls back to 0). */
static int find_active_sensor_proc_index(void)
{
	for (int idx = 0; idx < RVD_MAX_SENSORS; idx++) {
		char path[64];
		char *status;
		char *end;

		sensor_proc_path(path, sizeof(path), idx, "status");
		status = rss_read_file(path, NULL);
		if (!status)
			continue;
		end = status + strlen(status);
		while (end > status &&
		       (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
			*--end = '\0';
		if (strcmp(status, "active") == 0) {
			free(status);
			return idx;
		}
		free(status);
	}

	return 0;
}

/* Load sensor config from an INI section, with a per-index procfs
 * fallback (proc_idx < 0 disables it) */
static void load_sensor_from_section(rss_config_t *cfg, const char *section,
				     rss_sensor_config_t *sensor, int proc_idx)
{
	bool use_procfs = proc_idx >= 0;

	memset(sensor, 0, sizeof(*sensor));

	const char *cfg_name = rss_config_get_str(cfg, section, "name", "");
	if (cfg_name[0]) {
		rss_strlcpy(sensor->name, cfg_name, sizeof(sensor->name));
	} else if (use_procfs) {
		char path[64];
		sensor_proc_path(path, sizeof(path), proc_idx, "name");
		char *s = rss_read_file(path, NULL);
		if (s) {
			char *nl = strchr(s, '\n');
			if (nl)
				*nl = '\0';
			rss_strlcpy(sensor->name, s, sizeof(sensor->name));
			free(s);
		}
	}

	sensor->i2c_addr = rss_config_get_int(cfg, section, "i2c_addr", 0);
	if (sensor->i2c_addr == 0 && use_procfs)
		sensor->i2c_addr = (uint16_t)read_sensor_proc_int(proc_idx, "i2c_addr", 0, 0);

	sensor->i2c_adapter = rss_config_get_int(cfg, section, "i2c_adapter", -1);
	if (sensor->i2c_adapter < 0 && use_procfs)
		sensor->i2c_adapter = read_sensor_proc_int(proc_idx, "i2c_adapter", 10, -1);
	if (sensor->i2c_adapter < 0)
		sensor->i2c_adapter = 0;

	sensor->sensor_id = rss_config_get_int(cfg, section, "sensor_id", 0);
	sensor->pwdn_gpio = rss_config_get_int(cfg, section, "pwdn_gpio", -1);
	if (sensor->pwdn_gpio == -1 && use_procfs)
		sensor->pwdn_gpio = read_sensor_proc_int(proc_idx, "pwdn_gpio", 10, -1);
	sensor->power_gpio = rss_config_get_int(cfg, section, "power_gpio", -1);
	sensor->rst_gpio = rss_config_get_int(cfg, section, "rst_gpio", -1);
	if (sensor->rst_gpio == -1 && use_procfs)
		sensor->rst_gpio = read_sensor_proc_int(proc_idx, "rst_gpio", 10, -1);

	sensor->default_boot = rss_config_get_int(cfg, section, "boot", -1);
	if (sensor->default_boot < 0 && use_procfs)
		sensor->default_boot = read_sensor_proc_int(proc_idx, "boot", 10, 0);
	if (sensor->default_boot < 0)
		sensor->default_boot = 0;

	/* vin_type/mclk are enum-typed (unsigned on MIPS): resolve in a
	 * signed local so the <0 "unset" checks actually work */
	int mclk = rss_config_get_int(cfg, section, "mclk", -1);
	if (mclk < 0 && use_procfs)
		mclk = read_sensor_proc_int(proc_idx, "mclk", 10, -1);
	if (mclk < 0)
		mclk = 1;
	sensor->mclk = (rss_sensor_mclk_t)mclk;

	int vin = rss_config_get_int(cfg, section, "video_interface", -1);
	if (vin < 0 && use_procfs)
		vin = read_sensor_proc_int(proc_idx, "video_interface", 10, -1);
	if (vin < 0)
		vin = 0;
	sensor->vin_type = (rss_sensor_vin_t)vin;
}

/* FS channel base for a given sensor index (hardware mapping) */
/* On T32/T33 the ISP driver's direct_mode decides which mains go straight
 * to the encoder, and libimp cannot run against it: an IVDC encoder over a
 * memory-mode ISP never receives a frame, and a memory-mode encoder over a
 * direct ISP rebooted a T32LQ. Where the HAL can read the driver, the
 * driver wins over the config's ivdc. */
static void apply_isp_direct_mode(rvd_state_t *st, rss_config_t *cfg)
{
	int n = 0;
	int ret = RSS_HAL_CALL(st->ops, isp_get_direct_sensors, st->hal_ctx, &n);

	st->direct_sensors = -1;
	if (ret == RSS_ERR_NOTSUP)
		return;
	if (ret != RSS_OK) {
		RSS_WARN("ISP direct mode unreadable (%d); trusting the configured ivdc", ret);
		return;
	}
	st->direct_sensors = n;

	for (int i = 0; i < st->stream_count; i++) {
		rvd_stream_t *s = &st->streams[i];
		if (s->fs_chn % RVD_FS_PER_SENSOR != 0)
			continue;
		bool want = s->sensor_idx < n;
		if (rss_config_get_str(cfg, s->cfg_sect, "ivdc", NULL) && s->enc_cfg.ivdc != want)
			RSS_WARN("[%s] ivdc = %s, but the ISP driver was loaded with "
				 "direct_mode=%d; "
				 "encoding %s",
				 s->cfg_sect, s->enc_cfg.ivdc ? "true" : "false", n,
				 want ? "straight from the ISP" : "from memory");
		s->enc_cfg.ivdc = want;
		if (want)
			RSS_INFO("%s: IVDC, the ISP driver feeds it straight to the encoder",
				 s->cfg_sect);
	}

	/* A direct sensor's other channels encode behind its IVDC main and hand
	 * their buffers back late: with two, the ISP dropped a third of a T32LQ
	 * sub stream's frames (19 of 29 fps). A third buffer keeps them. */
	for (int i = 0; i < st->stream_count; i++) {
		rvd_stream_t *s = &st->streams[i];
		if (s->fs_chn % RVD_FS_PER_SENSOR == 0 || s->sensor_idx >= n || !s->nr_vbs_auto ||
		    s->fs_cfg.nr_vbs >= 3)
			continue;
		s->fs_cfg.nr_vbs = 3;
		RSS_INFO("%s: 3 frame buffers beside an IVDC main", s->cfg_sect);
	}
}

static int fs_base_channel(int sensor_idx)
{
	return sensor_idx * RVD_FS_PER_SENSOR; /* sensor 0→0, sensor 1→3, sensor 2→6 */
}

/*
 * Ring name an extra stream may take: short, [a-z0-9_], and not one that
 * a base stream, a JPEG channel, audio or another sensor's prefix uses.
 */
static bool extra_ring_name_ok(const rvd_state_t *st, const char *name, int upto)
{
	size_t n = strlen(name);
	if (n == 0 || n >= sizeof(((rvd_stream_t *)0)->ring_type))
		return false;
	for (size_t i = 0; i < n; i++)
		if (!islower((unsigned char)name[i]) && !isdigit((unsigned char)name[i]) &&
		    name[i] != '_')
			return false;
	if (strcmp(name, "main") == 0 || strcmp(name, "sub") == 0 ||
	    strncmp(name, "jpeg", 4) == 0 || strncmp(name, "audio", 5) == 0 ||
	    (name[0] == 's' && isdigit((unsigned char)name[1])))
		return false;
	for (int i = 0; i < upto; i++)
		if (st->streams[i].is_extra && strcmp(st->streams[i].ring_type, name) == 0)
			return false;
	return true;
}

int rvd_sensor_main(const rvd_state_t *st, int sensor_idx)
{
	for (int i = 0; i < st->stream_count; i++) {
		const rvd_stream_t *s = &st->streams[i];
		if (!s->is_jpeg && !s->is_extra && s->sensor_idx == sensor_idx &&
		    s->fs_chn == fs_base_channel(sensor_idx))
			return i;
	}
	return -1;
}

/*
 * clamp_ring_slots -- force a configured slot count into what the ring accepts.
 *
 * rss_ring_create takes a power-of-two count no greater than
 * RSS_RING_MAX_SLOTS and rejects everything else by returning NULL, which
 * reaches the caller as a fatal "failed to create ring <name>" naming neither
 * the key nor the constraint. Round instead, and name both.
 *
 * Down rather than up, so a fixed-up value never costs more memory than the
 * one that was asked for -- these boards are sized to their rings.
 */
static int clamp_ring_slots(int slots, const char *key)
{
	int orig = slots;
	int pow2 = 1;

	if (slots < 2)
		slots = 2;
	if (slots > RSS_RING_MAX_SLOTS)
		slots = RSS_RING_MAX_SLOTS;

	while (pow2 * 2 <= slots)
		pow2 *= 2;

	if (pow2 != orig)
		RSS_WARN("[ring] %s = %d is not a power of two in 2..%d, using %d", key, orig,
			 RSS_RING_MAX_SLOTS, pow2);

	return pow2;
}

/* Parse before backend dispatch so a backend without framesources cannot
 * silently serve a different orientation. Only the two base streams of a
 * single sensor have a rotation key. */
static int read_rotation(rvd_state_t *st, int idx, const char *section)
{
	rss_config_t *cfg = st->cfg;
	const char *val = rss_config_get_str(cfg, section, "rotation", "0");
	if (strcmp(val, "0") == 0)
		return RSS_OK;
	if (strcmp(val, "90") != 0 && strcmp(val, "270") != 0) {
		RSS_FATAL("[%s] rotation must be 0, 90 or 270", section);
		return RSS_ERR_INVAL;
	}
	if (!st->ops->fs_check_rotation || !st->ops->fs_set_rotation) {
		RSS_FATAL("[%s] rotation unsupported by this backend", section);
		return RSS_ERR_NOTSUP;
	}
	if (rss_config_get_str(cfg, "sensor1", "name", "")[0]) {
		RSS_FATAL("[%s] rotation requires a single sensor", section);
		return RSS_ERR_NOTSUP;
	}
	if (rss_config_get_bool(cfg, "osd", "isp_osd", false)) {
		RSS_FATAL("[%s] rotation requires isp_osd = false", section);
		return RSS_ERR_NOTSUP;
	}
	/* ROD cannot infer the sensor's size. Require the same explicit
	 * source dimensions in both daemons, within set-resolution's range. */
	const char *keys[] = {"width", "height"};
	for (int k = 0; k < 2; k++) {
		const char *raw = rss_config_get_str(cfg, section, keys[k], "");
		char *end;
		long n = strtol(raw, &end, 0);
		if (*end || n < 32 || n > 4096) {
			RSS_FATAL("[%s] rotation requires explicit %s (32-4096)", section, keys[k]);
			return RSS_ERR_INVAL;
		}
	}
	st->streams[idx].rotation = strcmp(val, "90") == 0 ? 90 : 270;
	return RSS_OK;
}

int rvd_pipeline_init(rvd_state_t *st)
{
	rss_config_t *cfg = st->cfg;
	int ret;

	/* The ISP hands the encoder BT.601 full-range YUV (its CSC boot
	 * default; nothing here reprograms it), but the SPS VUI the
	 * encoder emits declares limited-range BT.709. Parse the
	 * correction knobs once here; the encoder threads apply them. */
	st->vui_full_range = rss_config_get_bool(cfg, "system", "vui_full_range", true);
	const char *vm = rss_config_get_str(cfg, "system", "vui_matrix", "smpte170m");
	if (strcasecmp(vm, "smpte170m") == 0 || strcasecmp(vm, "bt601") == 0)
		st->vui_matrix = 6;
	else if (strcasecmp(vm, "bt470bg") == 0)
		st->vui_matrix = 5;
	else if (strcasecmp(vm, "bt709") == 0)
		st->vui_matrix = 1;
	else if (strcasecmp(vm, "unspecified") == 0)
		st->vui_matrix = 2;
	else {
		if (strcasecmp(vm, "keep") != 0)
			RSS_WARN("system.vui_matrix '%s' unknown, keeping the encoder's value", vm);
		st->vui_matrix = -1;
	}

	pthread_mutex_init(&st->osd_lock, NULL);
	for (int i = 0; i < RVD_MAX_STREAMS; i++)
		st->enc_shm_fd[i] = -1;

	/* ── 1. Create HAL ── */
	const char *backend = rss_config_get_str(cfg, "system", "video_backend", "imp");
#ifdef PLATFORM_NA51055
	/* "imp" is the shipped config's word for the native backend. */
	if (strcasecmp(backend, "imp") == 0)
		backend = "novatek";
#endif
	st->hal_ctx = rss_hal_create_backend(backend);
	if (!st->hal_ctx) {
		if (strcasecmp(backend, "imp") != 0)
			RSS_FATAL("video_backend '%s' is not in this build "
				  "(the v4l2 backend needs V4L2_OPENIMP=1)",
				  backend);
		else
			RSS_FATAL("rss_hal_create failed");
		return RSS_ERR;
	}
	st->ops = rss_hal_get_ops(st->hal_ctx);
	st->hal_caps = st->ops->get_caps ? st->ops->get_caps(st->hal_ctx) : NULL;
	ret = read_rotation(st, 0, "stream0");
	if (ret == RSS_OK && rss_config_get_bool(cfg, "stream1", "enabled", true))
		ret = read_rotation(st, 1, "stream1");
	if (ret != RSS_OK)
		return ret;
	if (strcasecmp(backend, "v4l2") == 0)
		return rvd_pipeline_init_v4l2(st);
#ifdef PLATFORM_NA51055
	if (strcasecmp(backend, "novatek") == 0)
		return rvd_pipeline_init_novatek(st);
#endif

	/* ── 2. Sensor config ── */
	rss_multi_sensor_config_t multi_cfg = {0};

	/* Detect multi-sensor: if [sensor1] has a name, use [sensor0]+[sensor1]+... */
	bool multi = (rss_config_get_str(cfg, "sensor1", "name", "")[0] != '\0');
	if (multi) {
		load_sensor_from_section(cfg, "sensor0", &multi_cfg.sensors[0], 0);
		load_sensor_from_section(cfg, "sensor1", &multi_cfg.sensors[1], 1);
		multi_cfg.sensor_count = 2;
		/* Set sensor_id for secondary sensor */
		if (multi_cfg.sensors[1].sensor_id == 0)
			multi_cfg.sensors[1].sensor_id = 1;

		if (rss_config_get_str(cfg, "sensor2", "name", "")[0] != '\0') {
			load_sensor_from_section(cfg, "sensor2", &multi_cfg.sensors[2], 2);
			if (multi_cfg.sensors[2].sensor_id == 0)
				multi_cfg.sensors[2].sensor_id = 2;
			multi_cfg.sensor_count = 3;
		}

		/* MIPI switch config (T23 dual/triple camera) */
		if (rss_config_get_bool(cfg, "mipi_switch", "enabled", false)) {
			multi_cfg.mipi_switch.enable = true;
			multi_cfg.mipi_switch.switch_gpio =
				rss_config_get_int(cfg, "mipi_switch", "switch_gpio", 0);
			multi_cfg.mipi_switch.main_gstate =
				rss_config_get_int(cfg, "mipi_switch", "main_gstate", 0);
			multi_cfg.mipi_switch.sec_gstate =
				rss_config_get_int(cfg, "mipi_switch", "sec_gstate", 1);
			multi_cfg.mipi_switch.switch_gpio2 =
				rss_config_get_int(cfg, "mipi_switch", "switch_gpio2", 0);
		}

		/* Dual-sensor ISP input mode (T40) */
		multi_cfg.dual_mode =
			parse_dual_mode(rss_config_get_str(cfg, "sensor0", "dual_mode", ""));
		multi_cfg.dual_select = rss_config_get_int(cfg, "sensor0", "dual_select", 0);

		RSS_INFO("multi-sensor mode: %d sensors", multi_cfg.sensor_count);
	} else {
		/* Legacy single-sensor: load from [sensor] section */
		load_sensor_from_section(cfg, "sensor", &multi_cfg.sensors[0], 0);
		multi_cfg.sensor_count = 1;
		if (rss_config_get_str(cfg, "sensor2", "name", "")[0] != '\0')
			RSS_WARN("[sensor2] defined but [sensor1] missing — "
				 "using single-sensor mode");
	}
	if (multi_cfg.sensor_count > RVD_MAX_SENSORS) {
		RSS_FATAL("sensor_count %d exceeds RVD_MAX_SENSORS %d", multi_cfg.sensor_count,
			  RVD_MAX_SENSORS);
		rss_hal_destroy(st->hal_ctx);
		st->hal_ctx = NULL;
		return RSS_ERR;
	}
	st->sensor_count = multi_cfg.sensor_count;

	/* Validate primary sensor */
	if (!multi_cfg.sensors[0].name[0]) {
		RSS_FATAL("sensor name not in config and not in /proc/jz/sensor/sensor0/name");
		rss_hal_destroy(st->hal_ctx);
		st->hal_ctx = NULL;
		return RSS_ERR;
	}

	if (multi_cfg.sensors[0].i2c_addr == 0) {
		RSS_FATAL("i2c_addr not in config and not in /proc/jz/sensor/sensor0/i2c_addr");
		rss_hal_destroy(st->hal_ctx);
		st->hal_ctx = NULL;
		return RSS_ERR;
	}

	for (int s = 0; s < multi_cfg.sensor_count; s++) {
		RSS_DEBUG("sensor%d: %s i2c=0x%02x bus=%d id=%d mclk=%d vin=%d boot=%d", s,
			  multi_cfg.sensors[s].name, multi_cfg.sensors[s].i2c_addr,
			  multi_cfg.sensors[s].i2c_adapter, multi_cfg.sensors[s].sensor_id,
			  multi_cfg.sensors[s].mclk, multi_cfg.sensors[s].vin_type,
			  multi_cfg.sensors[s].default_boot);
	}

	/* ── 3. OSD pool sizing — must be set before HAL init (SDK requirement).
	 * Scan [osd.*] config sections to estimate total region bytes.
	 * Pool cannot be resized after init, so we must get it right here.
	 * The sensor resolution is unknowable at this point — the procfs
	 * nodes under /proc/jz/sensor/sensorN/ are created by ISP init,
	 * which this must precede (confirmed on a z55: a pre-init read
	 * finds nothing once the previous instance has deinitialized) —
	 * so unset stream dims fall back to a 4MP-class ceiling for POOL
	 * sizing only. The streams themselves resolve their dims after
	 * init from the sensor; the values stored by these reads are
	 * display-only and never become configuration. */
	{
		uint32_t osd_pool = rvd_osd_pool_bytes(cfg);

		/* Privacy cover regions (no bitmap, just color — negligible) */
		/* 25% headroom for SDK alignment + metadata */
		osd_pool = osd_pool * 5 / 4;
		if (st->osd_pool_override > osd_pool)
			osd_pool = st->osd_pool_override;
		if (osd_pool < 448 * 1024)
			osd_pool = 448 * 1024;
		osd_pool = (osd_pool + 0xFFFFu) & ~0xFFFFu;
		RSS_HAL_CALL(st->ops, osd_set_pool_size, st->hal_ctx, osd_pool);
		RSS_DEBUG("osd pool: %u KB", osd_pool / 1024);
	}

	/* ── 4. Init HAL (brings up ISP + sensor(s)) ── */
	ret = RSS_HAL_CALL(st->ops, init, st->hal_ctx, &multi_cfg);
	if (ret != RSS_OK) {
		RSS_FATAL("HAL init failed: %d", ret);
		return ret;
	}
	st->hal_initialized = true;

	/* Log system info */
	{
		char ver[64];
		if (rss_hal_get_imp_version(ver, sizeof(ver)) == 0)
			RSS_INFO("LIBIMP Version %s", ver);
		const char *cpu = rss_hal_get_cpu_info();
		if (cpu)
			RSS_INFO("CPU: %s", cpu);
	}

	/* Check caps for codec fallback */
	const rss_hal_caps_t *caps = st->ops->get_caps ? st->ops->get_caps(st->hal_ctx) : NULL;

	/* ── 3b. Set sensor FPS (per sensor for multi-sensor) ── */
	int sensor_fps;
	{
		const char *fps_section = multi ? "sensor0" : "sensor";
		sensor_fps = rss_config_get_int(cfg, fps_section, "fps", 0);
		if (sensor_fps <= 0)
			sensor_fps = read_sensor_proc_int(0, "max_fps", 10, 0);
		if (sensor_fps <= 0)
			/* families without max_fps report the live default-mode rate */
			sensor_fps = read_sensor_proc_int(0, "fps", 10, 0);
		if (sensor_fps <= 0)
			sensor_fps = 25;
		/* Sensor 0 FPS via legacy ops */
		ret = RSS_HAL_CALL(st->ops, isp_set_sensor_fps, st->hal_ctx, sensor_fps, 1);
		if (ret == RSS_ERR_NOTSUP) {
			/*
			 * Not a fault, so not a warning. An op a backend leaves out
			 * answers NOTSUP through the RSS_HAL_CALL NULL guard, and a
			 * backend may return it outright; either way the daemon is
			 * expected to carry on (docs 10-hal-api.md 9.3). On some SoCs
			 * the sensor rate is fixed when the mode is selected during
			 * bring-up and cannot be changed afterwards -- the encoder
			 * framerate is what varies there.
			 *
			 * Report the rate the sensor actually runs at rather than the
			 * one that was refused. The refused number describes nothing,
			 * and printing it invites the conclusion that the pipeline is
			 * running at it.
			 */
			uint32_t num = 0, den = 0;
			int actual = 0;

			if (RSS_HAL_CALL(st->ops, isp_get_sensor_fps, st->hal_ctx, &num, &den) ==
				    RSS_OK &&
			    num && den)
				actual = (int)((num + den / 2) / den);

			if (!actual)
				/* Nothing can report the rate, and sensor_fps may be the
				 * 25 fallback rather than anything measured, so do not
				 * present it as the sensor's. */
				RSS_INFO("sensor0 fps: neither settable nor readable on this "
					 "platform -- streams are configured against %d, which "
					 "no source confirmed",
					 sensor_fps);
			else if (actual != sensor_fps)
				RSS_INFO("sensor0 fps: not settable on this platform -- the "
					 "sensor runs at %d, not the %d asked for, and streams "
					 "are paced down from it",
					 actual, sensor_fps);
			else
				RSS_INFO("sensor0 fps: not settable on this platform; the "
					 "sensor runs at %d",
					 actual);
		} else if (ret != RSS_OK)
			RSS_WARN("isp_set_sensor_fps failed: %d (non-fatal)", ret);
		else
			RSS_INFO("sensor0 fps: %d", sensor_fps);

		/* Additional sensors via _n ops */
		for (int s = 1; s < st->sensor_count; s++) {
			char sect[20];
			snprintf(sect, sizeof(sect), "sensor%d", s);
			int fps = rss_config_get_int(cfg, sect, "fps", sensor_fps);
			RSS_HAL_CALL(st->ops, isp_set_sensor_fps_n, st->hal_ctx, s, fps, 1);
			RSS_DEBUG("sensor%d fps: %d", s, fps);
		}
	}

	/* ── 3c. ISP tuning defaults (apply to all sensors) ── */
	rvd_apply_image_defaults(st);

	/* Dual-sensor: read sensor attrs + disable AeFreeze + set CustomMode (prudynt pattern).
	 * GetSensorAttr may trigger ISP to initialize the sensor pipeline. */
	if (st->sensor_count > 1) {
		rss_exposure_t dummy;
		RSS_HAL_CALL(st->ops, isp_get_exposure_n, st->hal_ctx, 0, &dummy);
		for (int s = 1; s < st->sensor_count; s++)
			RSS_HAL_CALL(st->ops, isp_get_exposure_n, st->hal_ctx, s, &dummy);
		RSS_HAL_CALL(st->ops, isp_set_ae_freeze_n, st->hal_ctx, 0, 0);
		RSS_HAL_CALL(st->ops, isp_set_custom_mode_n, st->hal_ctx, 0, 0);
	}

	/* Apply defaults to additional sensors */
	for (int s = 1; s < st->sensor_count; s++) {
		char img_sect[32];
		snprintf(img_sect, sizeof(img_sect), "sensor%d_image", s);
		RSS_HAL_CALL(st->ops, isp_set_brightness_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "brightness", 128));
		RSS_HAL_CALL(st->ops, isp_set_contrast_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "contrast", 128));
		RSS_HAL_CALL(st->ops, isp_set_saturation_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "saturation", 128));
		RSS_HAL_CALL(st->ops, isp_set_sharpness_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "sharpness", 128));
		RSS_HAL_CALL(st->ops, isp_set_sinter_strength_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "sinter", 128));
		RSS_HAL_CALL(st->ops, isp_set_temper_strength_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "temper", 128));
		RSS_HAL_CALL(st->ops, isp_set_running_mode_n, st->hal_ctx, s, RSS_ISP_DAY);
		RSS_HAL_CALL(st->ops, isp_set_hflip_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "hflip", 0));
		RSS_HAL_CALL(st->ops, isp_set_vflip_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "vflip", 0));
		RSS_HAL_CALL(st->ops, isp_set_hue_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "hue", 128));
		RSS_HAL_CALL(st->ops, isp_set_ae_comp_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "ae_comp", 128));
		RSS_HAL_CALL(st->ops, isp_set_max_again_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "max_again", 160));
		RSS_HAL_CALL(st->ops, isp_set_max_dgain_n, st->hal_ctx, s,
			     rss_config_get_int(cfg, img_sect, "max_dgain", 80));
		RSS_HAL_CALL(st->ops, isp_set_ae_freeze_n, st->hal_ctx, s, 0);
		RSS_HAL_CALL(st->ops, isp_set_custom_mode_n, st->hal_ctx, s, 0);
	}

	/* ── 3d. Read actual sensor resolution from /proc — the nodes are
	 * created by ISP init, so this cannot run any earlier. With the
	 * display-only getter defaults, the values resolved here (and the
	 * sensor-derived stream fallbacks below) can no longer be shadowed
	 * by the OSD estimate's earlier ceiling guesses. */
	int sensor_w = 0, sensor_h = 0;
	sensor_w = read_sensor_proc_int(0, "width", 10, 0);
	sensor_h = read_sensor_proc_int(0, "height", 10, 0);
	if (sensor_w > 0 && sensor_h > 0) {
		RSS_INFO("sensor resolution: %dx%d", sensor_w, sensor_h);
	} else {
		/* T40/T41: /proc/jz/sensor doesn't exist — use stream0 config as reference */
		int cfg_w = rss_config_get_int(cfg, "stream0", "width", 0);
		int cfg_h = rss_config_get_int(cfg, "stream0", "height", 0);
		if (cfg_w > 0 && cfg_h > 0) {
			sensor_w = cfg_w;
			sensor_h = cfg_h;
			RSS_INFO("sensor resolution from config: %dx%d", sensor_w, sensor_h);
		} else {
			/* Multi-sensor: procfs may not report resolution with s0/s1 drivers.
			 * Read from sensor0 config section. */
			const char *res_sect = multi ? "sensor0" : "sensor";
			int cfg_sw = rss_config_get_int(cfg, res_sect, "width", 0);
			int cfg_sh = rss_config_get_int(cfg, res_sect, "height", 0);
			if (cfg_sw > 0 && cfg_sh > 0) {
				sensor_w = cfg_sw;
				sensor_h = cfg_sh;
				RSS_INFO("sensor resolution from config: %dx%d", sensor_w,
					 sensor_h);
			} else {
				RSS_WARN("could not determine sensor resolution");
			}
		}
	}

	/* Baseline sensor rate — the restore target for the transient
	 * set-sensor-fps override. Queried here because the tuning API is
	 * only answerable once the ISP is up. A backend without the getter
	 * reports 0/0 and the override verb degrades to explicit rates. */
	st->sensor_base_fps_num = 0;
	st->sensor_base_fps_den = 0;
	if (RSS_HAL_CALL(st->ops, isp_get_sensor_fps, st->hal_ctx, &st->sensor_base_fps_num,
			 &st->sensor_base_fps_den) == 0 &&
	    st->sensor_base_fps_num > 0 && st->sensor_base_fps_den > 0) {
		RSS_INFO("sensor rate: %u/%u fps", st->sensor_base_fps_num,
			 st->sensor_base_fps_den);
	} else {
		st->sensor_base_fps_num = 0;
		st->sensor_base_fps_den = 0;
	}

	/* Low latency: encoder releases frames immediately (saves 40-120ms) */
	st->low_latency = rss_config_get_bool(cfg, "sensor", "low_latency", false);
	if (st->low_latency)
		RSS_INFO("low latency mode enabled");

	/* Ring reference mode: zero-copy from encoder output buffers.
	 * Allegro (T31/T40/T41): encoder DMA's to rmem, consumers mmap /dev/rmem.
	 * Ingenic VPU (T10-T30/T32/T33): SHM injection into channel struct,
	 *   encoder writes to POSIX SHM via DMMU, consumers mmap the SHM. */
	st->refmode = rss_config_get_bool(cfg, "ring", "refmode", false);
	if (st->refmode) {
		if (!caps) {
			RSS_WARN("refmode enabled but HAL caps unavailable, disabling");
			st->refmode = false;
		} else {
			st->refmode_shm = !caps->has_stream_buf_size;
			RSS_INFO("ring reference mode enabled (%s)",
				 st->refmode_shm ? "SHM injection" : "rmem zero-copy");
		}
	}

	/* ── 4. Load stream configs (per sensor) ── */
	int def_w = sensor_w > 0 ? sensor_w : 1920;
	int def_h = sensor_h > 0 ? sensor_h : 1080;
	int sub_w = def_w > 640 ? 640 : def_w / 2;
	int sub_h = def_h > 360 ? 360 : def_h / 2;
	st->stream_count = 0;
	int enc_grp_counter = 0; /* sequential encoder group assignment */

	for (int s = 0; s < st->sensor_count; s++) {
		int fs_base = fs_base_channel(s);
		char main_sect[32], sub_sect[32];

		if (s == 0) {
			/* Sensor 0: backward-compatible section names */
			rss_strlcpy(main_sect, "stream0", sizeof(main_sect));
			rss_strlcpy(sub_sect, "stream1", sizeof(sub_sect));
		} else {
			snprintf(main_sect, sizeof(main_sect), "sensor%d_stream0", s);
			snprintf(sub_sect, sizeof(sub_sect), "sensor%d_stream1", s);
		}

		/* Main stream */
		int si = st->stream_count;
		load_stream_config(cfg, main_sect, &st->streams[si], def_w, def_h, sensor_fps,
				   3000000);
		st->streams[si].enc_cfg.ivdc = rss_config_get_bool(cfg, main_sect, "ivdc", false);
		st->streams[si].fs_chn = fs_base;
		st->streams[si].chn = enc_grp_counter++;
		st->streams[si].sensor_idx = s;
		rss_strlcpy(st->streams[si].cfg_sect, main_sect, sizeof(st->streams[si].cfg_sect));
		rss_strlcpy(st->streams[si].ring_type, "main", sizeof(st->streams[si].ring_type));
		st->stream_count++;

		RSS_DEBUG("sensor%d main: fs_chn=%d enc_grp=%d %ux%u", s, st->streams[si].fs_chn,
			  st->streams[si].chn, st->streams[si].enc_cfg.width,
			  st->streams[si].enc_cfg.height);

		/* Sub stream (optional) */
		bool sub_enabled = (s == 0) ? rss_config_get_bool(cfg, "stream1", "enabled", true)
					    : rss_config_get_bool(cfg, sub_sect, "enabled", true);
		if (sub_enabled) {
			si = st->stream_count;
			load_stream_config(cfg, sub_sect, &st->streams[si], sub_w, sub_h,
					   sensor_fps, 1000000);
			st->streams[si].fs_chn = fs_base + 1;
			st->streams[si].chn = enc_grp_counter++;
			st->streams[si].sensor_idx = s;
			rss_strlcpy(st->streams[si].ring_type, "sub",
				    sizeof(st->streams[si].ring_type));
			rss_strlcpy(st->streams[si].cfg_sect, sub_sect,
				    sizeof(st->streams[si].cfg_sect));
			st->stream_count++;

			RSS_DEBUG("sensor%d sub: fs_chn=%d enc_grp=%d %ux%u", s,
				  st->streams[si].fs_chn, st->streams[si].chn,
				  st->streams[si].enc_cfg.width, st->streams[si].enc_cfg.height);
		}
	}

	apply_isp_direct_mode(st, cfg);

	/* Keep the sensor and scaler in source coordinates. The encoder, its
	 * snapshot and the downstream OSD see the turned frame. */
	for (int i = 0; i < st->stream_count; i++) {
		rvd_stream_t *s = &st->streams[i];
		if (!s->rotation)
			continue;
		if (st->streams[0].enc_cfg.ivdc) {
			RSS_FATAL("[%s] rotation requires memory mode", s->cfg_sect);
			return RSS_ERR_NOTSUP;
		}
		ret = RSS_HAL_CALL(st->ops, fs_check_rotation, st->hal_ctx, s->fs_chn, &s->fs_cfg,
				   s->rotation);
		if (ret != RSS_OK) {
			RSS_FATAL("[%s] rotation = %d unsupported for %ux%u (%d)", s->cfg_sect,
				  s->rotation, s->fs_cfg.width, s->fs_cfg.height, ret);
			return ret;
		}
		s->enc_cfg.width = s->fs_cfg.height;
		s->enc_cfg.height = s->fs_cfg.width;
	}

	/* IVDC encoder group reorder: SDK requires IVDC channels in
	 * groups 0..N-1. Reassign groups so IVDC mains come first. */
	{
		int ivdc_count = 0;
		for (int i = 0; i < st->stream_count; i++)
			if (st->streams[i].enc_cfg.ivdc)
				ivdc_count++;

		if (ivdc_count > 0) {
			int grp_ivdc = 0, grp_other = ivdc_count;
			for (int i = 0; i < st->stream_count; i++) {
				int old_grp = st->streams[i].chn;
				if (st->streams[i].enc_cfg.ivdc)
					st->streams[i].chn = grp_ivdc++;
				else
					st->streams[i].chn = grp_other++;
				if (st->streams[i].chn != old_grp)
					RSS_DEBUG("ivdc reorder: stream%d enc_grp %d -> %d", i,
						  old_grp, st->streams[i].chn);
			}
			enc_grp_counter = grp_other;
		}
	}

	/* JPEG snapshot channels (one per video stream) */
	int jpeg_chn_base = enc_grp_counter;
	st->jpeg_count = 0;
	for (int j = 0; j < RVD_MAX_JPEG; j++)
		st->jpeg_streams[j] = -1;

	if (rss_config_get_bool(cfg, "jpeg", "enabled", true)) {
		int def_quality = rss_config_get_int(cfg, "jpeg", "quality", 75);
		int def_fps = rss_config_get_int(cfg, "jpeg", "fps", 1);
		int video_count = st->stream_count;
		int sensor_slots[RVD_MAX_SENSORS] = {0};

		for (int v = 0; v < video_count && st->jpeg_count < RVD_MAX_JPEG; v++) {
			int sensor = st->streams[v].sensor_idx;
			/* An IVDC main's snapshot shares its group and is IVDC too, as
			 * in the vendor T32 sample. On T23 dual-sensor the SDK rejects
			 * that second IVDC channel, so where the driver's direct mode
			 * is unknown the snapshot is skipped, keeping the index for
			 * consistent ring naming. */
			if (st->streams[v].enc_cfg.ivdc && st->direct_sensors <= 0) {
				st->jpeg_sensor[st->jpeg_count] = sensor;
				st->jpeg_local[st->jpeg_count] = sensor_slots[sensor]++;
				st->jpeg_count++;
				continue;
			}
			const char *sect = st->streams[v].cfg_sect;
			if (!rss_config_get_bool(cfg, sect, "jpeg", true))
				continue;

			int quality = rss_config_get_int(cfg, sect, "jpeg_quality", def_quality);
			if (quality < 1)
				quality = 1;
			if (quality > 100)
				quality = 100;
			int fps = rss_config_get_int(cfg, sect, "jpeg_fps", def_fps);
			if (fps < 1)
				fps = 1;

			int ji = st->stream_count;
			int jpeg_chn = jpeg_chn_base + st->jpeg_count;

			st->streams[ji].enc_cfg = (rss_video_config_t){
				.codec = RSS_CODEC_JPEG,
				.width = st->streams[v].enc_cfg.width,
				.height = st->streams[v].enc_cfg.height,
				.fps_num = fps,
				.fps_den = 1,
				.bitrate = 0,
			};
			st->streams[ji].enc_cfg.ivdc = st->streams[v].enc_cfg.ivdc;
			st->streams[ji].fs_cfg = st->streams[v].fs_cfg;
			st->streams[ji].fs_chn = st->streams[v].fs_chn;
			st->streams[ji].chn = jpeg_chn;
			st->streams[ji].sensor_idx = st->streams[v].sensor_idx;
			/* Snapshot channels have no section of their own: they are
			 * configured from the parent stream's, under jpeg_-prefixed
			 * keys (jpeg_quality and jpeg_fps, read just above). Carrying
			 * that section here is what lets a runtime change be written
			 * back to the place it was read from -- left empty, a
			 * persisted key lands sectionless at the top of the file,
			 * where nothing reads it again. */
			rss_strlcpy(st->streams[ji].cfg_sect, sect,
				    sizeof(st->streams[ji].cfg_sect));
			st->streams[ji].is_jpeg = true;
			st->streams[ji].jpeg_idle = rss_config_get_bool(cfg, "jpeg", "idle", true);
			st->streams[ji].enc_cfg.init_qp = quality;
			st->jpeg_streams[st->jpeg_count] = ji;
			st->jpeg_sensor[st->jpeg_count] = sensor;
			st->jpeg_local[st->jpeg_count] = sensor_slots[sensor]++;
			st->stream_count = ji + 1;
			st->jpeg_count++;

			RSS_INFO("jpeg%d: [%s] sensor%d %ux%u @ %d fps, quality %d (enc chn %d)",
				 st->jpeg_count - 1, sect, st->streams[ji].sensor_idx,
				 st->streams[ji].enc_cfg.width, st->streams[ji].enc_cfg.height, fps,
				 quality, jpeg_chn);
		}
	}

	/* Extra video streams (optional): one per spare framesource slot of
	 * each sensor, [streamN] (N >= 2; sensorS_streamN for sensor S > 0).
	 * Each needs its own framesource channel and encoder channel and
	 * costs rmem for both, so which of them fit is up to the SoC and the
	 * rmem size: they are attached after every base channel holds its
	 * buffers (rvd_extra_attach), and one that doesn't fit is dropped.
	 * Appended after the JPEG channels so every base stream index stays
	 * where it was. Each publishes its own ring ("ring" key, default
	 * "streamN"). On demand by default: the encoder runs only while a
	 * consumer holds the ring, as the JPEG channels do. Off unless
	 * enabled. */
	st->extra_count = 0;
	{
		int extra_chn = jpeg_chn_base + st->jpeg_count;
		int osd_groups = (caps && caps->max_osd_groups > 0) ? caps->max_osd_groups : 0;

		for (int s = 0; s < st->sensor_count; s++) {
			int mi = rvd_sensor_main(st, s);
			if (mi < 0)
				continue;
			for (int local = 2; local < RVD_FS_PER_SENSOR; local++) {
				char sect[32], defring[16];
				if (s == 0)
					snprintf(sect, sizeof(sect), "stream%d", local);
				else
					snprintf(sect, sizeof(sect), "sensor%d_stream%d", s, local);
				if (!rss_config_get_bool(cfg, sect, "enabled", false))
					continue;
				if (st->stream_count >= RVD_MAX_STREAMS ||
				    st->extra_count >= RVD_MAX_EXTRA) {
					RSS_WARN("[%s]: no stream slot left, skipped", sect);
					continue;
				}

				int xi = st->stream_count;
				rvd_stream_t *x = &st->streams[xi];
				const rvd_stream_t *m = &st->streams[mi];

				/* Default: main's aspect at up to 1280 wide, and main's
				 * rate, not the sensor's (a 30 fps sensor with main at
				 * 25 would otherwise give 30). */
				int mw = (int)m->fs_cfg.width, mh = (int)m->fs_cfg.height;
				int xw = mw > 1280 ? 1280 : mw;
				int xh = (mw > 0) ? (int)((int64_t)mh * xw / mw) & ~1 : mh;
				int xfps = m->enc_cfg.fps_num > 0 ? (int)m->enc_cfg.fps_num
								  : sensor_fps;
				load_stream_config(cfg, sect, x, xw, xh, xfps, 1500000);
				x->fs_chn = fs_base_channel(s) + local;
				x->chn = extra_chn++;
				x->sensor_idx = s;
				x->is_extra = true;
				x->extra_slot = st->extra_count;
				x->on_demand = rss_config_get_bool(cfg, sect, "on_demand", true);
				/* A viewer that reconnects or reconfigures comes back
				 * within seconds; keeping the encoder warm that long
				 * spares it a stop/start and a fresh IDR wait. */
				int linger = rss_config_get_int(cfg, sect, "linger", 5);
				x->linger_ms = linger > 0 ? (uint32_t)linger * 1000u : 0;
				/* An OSD needs a group of its own. Past the SoC's last
				 * one, creating it fails (T41: 4 groups), so extras go
				 * without unless asked and a group is there. */
				x->no_osd = !rss_config_get_bool(cfg, sect, "osd_enabled", false) ||
					    x->chn >= osd_groups;
				rss_strlcpy(x->cfg_sect, sect, sizeof(x->cfg_sect));

				snprintf(defring, sizeof(defring), "stream%d", local);
				const char *ring = rss_config_get_str(cfg, sect, "ring", defring);
				if (!extra_ring_name_ok(st, ring, xi)) {
					RSS_WARN("[%s] ring = %s is not usable (a-z, 0-9, _; not "
						 "main, sub, jpeg*, audio*, sN*, or taken); using "
						 "%s",
						 sect, ring, defring);
					ring = defring;
				}
				rss_strlcpy(x->ring_type, ring, sizeof(x->ring_type));
				st->stream_count++;
				st->extra_count++;

				RSS_INFO("extra: [%s] sensor%d fs_chn=%d enc_grp=%d %ux%u -> ring "
					 "%s%s%s",
					 sect, s, x->fs_chn, x->chn, x->enc_cfg.width,
					 x->enc_cfg.height, ring,
					 x->on_demand ? " (on demand)" : "",
					 x->no_osd ? " (no OSD)" : "");
			}
		}
	}

	/* H.265 fallback on SoCs without support */
	if (caps && !caps->has_h265) {
		for (int i = 0; i < st->stream_count; i++) {
			if (st->streams[i].enc_cfg.codec == RSS_CODEC_H265) {
				RSS_WARN("stream%d: H.265 not supported, falling back to H.264", i);
				st->streams[i].enc_cfg.codec = RSS_CODEC_H264;
			}
		}
	}

	/* ── 4b. Enable crop + scaler for streams ── */
	if (sensor_w > 0 && sensor_h > 0) {
		for (int i = 0; i < st->stream_count; i++) {
			if (st->streams[i].is_jpeg)
				continue;
			rss_fs_config_t *fs = &st->streams[i].fs_cfg;

			/* In multi-sensor mode, ISP reports sensor resolution as 0x0 at
			 * framesource creation time. Enable crop on main streams (full res)
			 * to explicitly set the input resolution. Skip on sub streams
			 * since crop dimensions can't exceed scaler output. */
			if (st->sensor_count > 1 && fs->width == sensor_w &&
			    fs->height == sensor_h) {
				fs->crop.enable = true;
				fs->crop.x = 0;
				fs->crop.y = 0;
				fs->crop.w = sensor_w;
				fs->crop.h = sensor_h;
			}

			if (fs->width != sensor_w || fs->height != sensor_h) {
				fs->scaler.enable = true;
				fs->scaler.out_width = fs->width;
				fs->scaler.out_height = fs->height;
				RSS_DEBUG("stream%d: scaler %dx%d -> %dx%d", i, sensor_w, sensor_h,
					  fs->width, fs->height);
			}
		}
	}

	/* Hold the extra streams back. rvd_extra_attach() builds them once
	 * every base channel has its encoder and framesource buffers: on the
	 * T31 (rmem 29M) a 1080p extra stream created first left main's
	 * framesource unable to enable. Built last, the extra is what fails. */
	st->extra_base = st->stream_count - st->extra_count;
	for (int k = 0; k < st->extra_count; k++) {
		st->extra_saved[k] = st->streams[st->extra_base + k];
		memset(&st->streams[st->extra_base + k], 0, sizeof(rvd_stream_t));
	}
	st->stream_count = st->extra_base;

	/* ── 5. Create framesource channels ── */
	/* JPEG shares framesource with its video stream — skip FS creation for it */
	for (int i = 0; i < st->stream_count; i++) {
		if (st->streams[i].is_jpeg)
			continue;
		int fsc = st->streams[i].fs_chn;
		ret = RSS_HAL_CALL(st->ops, fs_create_channel, st->hal_ctx, fsc,
				   &st->streams[i].fs_cfg);
		if (ret != RSS_OK) {
			RSS_FATAL("fs_create_channel(%d) failed: %d", fsc, ret);
			return ret;
		}
		ret = rvd_apply_rotation(st, &st->streams[i]);
		if (ret != RSS_OK)
			return ret;
		{
			rss_fs_config_t *fs = &st->streams[i].fs_cfg;
			RSS_DEBUG("fs chn %d: %ux%u pixfmt=%d fps=%u/%u nr_vbs=%d type=%d", fsc,
				  fs->width, fs->height, fs->pixfmt, fs->fps_num, fs->fps_den,
				  fs->nr_vbs, fs->chn_type);
			RSS_DEBUG("  crop: enable=%d %dx%d+%d+%d", fs->crop.enable, fs->crop.w,
				  fs->crop.h, fs->crop.x, fs->crop.y);
			RSS_DEBUG("  scaler: enable=%d out=%dx%d", fs->scaler.enable,
				  fs->scaler.out_width, fs->scaler.out_height);
		}
		RSS_HAL_CALL(st->ops, fs_set_fifo, st->hal_ctx, fsc, 0);
		RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, fsc, 0);
	}

	/* ── 6. OSD config (pool sizing + mode selection) ── */
	st->osd_enabled = rss_config_get_bool(cfg, "osd", "enabled", true);
	st->use_isp_osd = rss_config_get_bool(cfg, "osd", "isp_osd", false);
	if (st->use_isp_osd && (!caps || !caps->has_isp_osd)) {
		RSS_WARN("isp_osd requested but not supported on this platform, using IPU OSD");
		st->use_isp_osd = false;
	}
	/* The IPU OSD sits between framesource and encoder, which an IVDC
	 * main bypasses, whether the driver or the config chose IVDC: IPU
	 * regions on one panicked a T41's kernel as soon as they were drawn */
	bool ivdc_main = false;
	for (int i = 0; i < st->stream_count; i++)
		if (!st->streams[i].is_jpeg && st->streams[i].enc_cfg.ivdc)
			ivdc_main = true;
	if (st->osd_enabled && !st->use_isp_osd && ivdc_main) {
		if (caps && caps->has_isp_osd) {
			if (rss_config_get_str(cfg, "osd", "isp_osd", NULL))
				RSS_WARN("isp_osd = false, but an IVDC main has no IPU OSD; "
					 "using the ISP OSD on the mains");
			st->use_isp_osd = true;
		} else {
			RSS_WARN("an IVDC main has no IPU OSD and this platform has no ISP OSD; "
				 "the main stream shows no OSD");
		}
	}
	if (st->osd_enabled && st->use_isp_osd) {
		RSS_HAL_CALL(st->ops, isp_osd_set_pool_size, st->hal_ctx, 512 * 1024);
		RSS_HAL_CALL(st->ops, osd_set_pool_size, st->hal_ctx, 512 * 1024);
		RSS_INFO("using hybrid OSD: ISP for mains, IPU for subs");
	} else if (st->osd_enabled) {
		RSS_HAL_CALL(st->ops, osd_set_pool_size, st->hal_ctx, 512 * 1024);
	}

	/* Initialize privacy state (before rvd_stream_init creates regions) */
	for (int s = 0; s < RVD_MAX_STREAMS; s++) {
		st->privacy_handles[s] = -1;
		st->privacy[s] = false;
	}

	/* ── 7-10. Create encoder, OSD, bind, rings per stream ── */
	/* IVS init must happen before bind (SDK requires all groups created) */
	st->ivs_enabled = rss_config_get_bool(cfg, "motion", "enabled", false);
	if (st->ivs_enabled) {
		int ivs_ret = rvd_ivs_init(st);
		if (ivs_ret != RSS_OK) {
			RSS_WARN("IVS init failed: %d (motion detection disabled)", ivs_ret);
			st->ivs_enabled = false;
		}
	}

	/* Refmode: discover /dev/rmem mapping (must happen after HAL init) */
	if (st->refmode) {
		ret = RSS_HAL_CALL(st->ops, enc_get_rmem_info, st->hal_ctx, &st->rmem_virt_base,
				   &st->rmem_size, &st->rmem_mmap_offset);
		if (ret != RSS_OK) {
			RSS_WARN("enc_get_rmem_info failed (%d), disabling refmode", ret);
			st->refmode = false;
		} else {
			RSS_INFO("rmem: virt_base=0x%lx size=%uKB mmap_offset=0x%x",
				 (unsigned long)st->rmem_virt_base, st->rmem_size / 1024,
				 st->rmem_mmap_offset);
		}
	}

	/* Init all streams: video first (creates encoder groups), then JPEG
	 * (registers into parent video's group). */
	for (int i = 0; i < st->stream_count; i++) {
		if (st->streams[i].is_jpeg)
			continue;
		ret = rvd_stream_init(st, i);
		if (ret != RSS_OK) {
			RSS_FATAL("stream%d init failed: %d", i, ret);
			return ret;
		}
	}
	for (int i = 0; i < st->stream_count; i++) {
		if (!st->streams[i].is_jpeg)
			continue;
		ret = rvd_stream_init(st, i);
		if (ret != RSS_OK) {
			RSS_FATAL("stream%d (JPEG) init failed: %d", i, ret);
			return ret;
		}
	}

	/* IVS: create algo interface + channel + register BEFORE FS enable.
	 * The SDK aborts if frames arrive at an IVS group with no channel. */
	if (st->ivs_active) {
		int ivs_ret = rvd_ivs_start(st);
		if (ivs_ret != RSS_OK)
			RSS_WARN("IVS start failed: %d (motion detection disabled)", ivs_ret);
	}

	/* FS enable + encoder start deferred to rvd_stream_start()
	 * (called from rvd_frame_loop for initial startup, or from ctrl
	 * handler for hot restart). */

	st->pipeline_ready = true;
	RSS_INFO("pipeline ready: %d streams", st->stream_count);
	return RSS_OK;
}

/* ================================================================
 * Per-stream lifecycle — hot restart primitives
 *
 * rvd_stream_stop:   stop encoder thread + disable FS  (Layer 3)
 * rvd_stream_deinit: unbind + destroy enc/OSD/ring     (Layer 2)
 * rvd_stream_init:   create enc/OSD + bind + ring      (Layer 2)
 * rvd_stream_start:  enable FS + start encoder + thread (Layer 3)
 *
 * pipeline_init/deinit call these in loops for full init/shutdown.
 * Ctrl commands call them individually for per-stream hot restart.
 * ================================================================ */

/* Find the encoder group of the video stream that owns a given FS channel */
static int find_video_group(rvd_state_t *st, int fs_chn)
{
	for (int v = 0; v < st->stream_count; v++) {
		if (!st->streams[v].is_jpeg && st->streams[v].fs_chn == fs_chn)
			return st->streams[v].chn;
	}
	return -1;
}

int rvd_stream_init(rvd_state_t *st, int idx)
{
	rvd_stream_t *s = &st->streams[idx];
	rss_config_t *cfg = st->cfg;
	int ret;

	if (st->hal_caps && !st->hal_caps->has_framesource) {
		/* No graph to build: the backend's encoder slot owns the
		 * whole capture path. */
		ret = RSS_HAL_CALL(st->ops, enc_create_channel, st->hal_ctx, s->chn, &s->enc_cfg);
		if (ret != RSS_OK) {
			RSS_ERROR("stream%d: backend create failed: %d", idx, ret);
			return ret;
		}
		goto create_ring;
	}
	/* ── Encoder group + channel ── */
	if (s->is_jpeg) {
		int video_grp = find_video_group(st, s->fs_chn);
		if (video_grp < 0) {
			RSS_ERROR("stream%d: JPEG has no paired video stream (fs_chn=%d)", idx,
				  s->fs_chn);
			return RSS_ERR;
		}
		if (rss_config_get_bool(cfg, "jpeg", "bufshare", false)) {
			ret = RSS_HAL_CALL(st->ops, enc_set_bufshare, st->hal_ctx, s->chn,
					   video_grp);
			if (ret == RSS_OK)
				RSS_DEBUG("jpeg bufshare chn %d -> group %d", s->chn, video_grp);
			else
				RSS_WARN("jpeg bufshare failed: %d (non-fatal)", ret);
		}

		RSS_DEBUG("stream%d encoder: JPEG %ux%u quality=%d fps=%u/%u", idx,
			  s->enc_cfg.width, s->enc_cfg.height, s->enc_cfg.init_qp,
			  s->enc_cfg.fps_num, s->enc_cfg.fps_den);

		ret = RSS_HAL_CALL(st->ops, enc_create_channel, st->hal_ctx, s->chn, &s->enc_cfg);
		if (ret != RSS_OK) {
			RSS_ERROR("enc_create_channel(%d/JPEG) failed: %d", s->chn, ret);
			return ret;
		}

		ret = RSS_HAL_CALL(st->ops, enc_register_channel, st->hal_ctx, video_grp, s->chn);
		if (ret != RSS_OK) {
			RSS_ERROR("enc_register_channel(%d, %d) failed: %d", video_grp, s->chn,
				  ret);
			RSS_HAL_CALL(st->ops, enc_destroy_channel, st->hal_ctx, s->chn);
			return ret;
		}
	} else {
		ret = RSS_HAL_CALL(st->ops, enc_create_group, st->hal_ctx, s->chn);
		if (ret != RSS_OK) {
			RSS_ERROR("enc_create_group(%d) failed: %d", s->chn, ret);
			return ret;
		}

		/* Pre-CreateChn tuning via config fields. JPEG-codec streams
		 * stay embedded like the paired JPEG channels — refmode's
		 * buffer generations recycle faster than consumers can copy
		 * a full JPEG frame. */
		if (st->refmode && !s->is_jpeg && s->enc_cfg.codec != RSS_CODEC_JPEG) {
			if (st->refmode_shm) {
				/* Ingenic VPU: 5 buffers, per-buffer sized from resolution.
				 * Must set buf_size — SDK defaults are huge on T20 (~1.8MB)
				 * and too small values crash T23 (needs ≥625KB at 1080p). */
				s->enc_cfg.max_stream_cnt = 5;
				uint32_t pbuf = s->enc_cfg.width * s->enc_cfg.height * 3 / 8;
				if (pbuf < 256 * 1024)
					pbuf = 256 * 1024;
				pbuf = (pbuf + RVD_PAGE_SIZE - 1) & ~(RVD_PAGE_SIZE - 1);
				s->enc_cfg.buf_size = pbuf;
			}
			/* Allegro (T31/T40/T41): leave SDK defaults.
			 * SetMaxStreamCnt consumes extra rmem and can
			 * starve JPEG bufshare channels. */

			/* SHM injection path: create named SHM and inject */
			if (st->refmode_shm) {
				char shm_name[64];
				rvd_ring_name(s->sensor_idx, s->ring_type, shm_name,
					      sizeof(shm_name));
				char full_shm[128];
				snprintf(full_shm, sizeof(full_shm), "/rss_enc_%s", shm_name);

				uint32_t shm_size = s->enc_cfg.max_stream_cnt * s->enc_cfg.buf_size;
				int sfd = -1;
				void *addr = MAP_FAILED;

				shm_unlink(full_shm);
				sfd = shm_open(full_shm, O_CREAT | O_RDWR | O_EXCL, 0600);
				if (sfd < 0) {
					RSS_WARN("stream%d: SHM open failed, embedded fallback",
						 idx);
					goto shm_fail;
				}
				if (ftruncate(sfd, shm_size) < 0) {
					RSS_WARN("stream%d: SHM truncate failed, embedded fallback",
						 idx);
					goto shm_fail;
				}
				addr = mmap(NULL, shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, sfd,
					    0);
				if (addr == MAP_FAILED) {
					RSS_WARN("stream%d: SHM mmap failed, embedded fallback",
						 idx);
					goto shm_fail;
				}
				ret = RSS_HAL_CALL(st->ops, enc_inject_stream_shm, st->hal_ctx,
						   s->chn, addr, shm_size);
				if (ret != RSS_OK) {
					RSS_WARN("stream%d: SHM inject failed (%d), embedded "
						 "fallback",
						 idx, ret);
					goto shm_fail;
				}

				st->enc_shm_addr[idx] = addr;
				st->enc_shm_size[idx] = shm_size;
				st->enc_shm_fd[idx] = -1;
				close(sfd);
				RSS_INFO("stream%d: encoder SHM %s (%uKB)", idx, full_shm,
					 shm_size / 1024);
				goto shm_done;
			shm_fail:
				if (addr != MAP_FAILED)
					munmap(addr, shm_size);
				if (sfd >= 0) {
					close(sfd);
					shm_unlink(full_shm);
				}
			shm_done:;
			}
		} else if (st->low_latency) {
			s->enc_cfg.max_stream_cnt = 1;
		}

		RSS_DEBUG("stream%d encoder: %s %ux%u profile=%d", idx, codec_str(s->enc_cfg.codec),
			  s->enc_cfg.width, s->enc_cfg.height, s->enc_cfg.profile);
		RSS_DEBUG("  rc: %s bitrate=%u max_bitrate=%u", rc_mode_str(s->enc_cfg.rc_mode),
			  s->enc_cfg.bitrate, s->enc_cfg.max_bitrate);
		RSS_DEBUG("  fps=%u/%u gop=%u gop_mode=%d", s->enc_cfg.fps_num, s->enc_cfg.fps_den,
			  s->enc_cfg.gop_length, s->enc_cfg.gop_mode);
		RSS_DEBUG("  qp: init=%d min=%d max=%d ip_delta=%d pb_delta=%d", s->enc_cfg.init_qp,
			  s->enc_cfg.min_qp, s->enc_cfg.max_qp, s->enc_cfg.ip_delta,
			  s->enc_cfg.pb_delta);
		RSS_DEBUG("  max_psnr=%u rc_options=0x%x max_same_scene=%u", s->enc_cfg.max_psnr,
			  s->enc_cfg.rc_options, s->enc_cfg.max_same_scene_cnt);
		RSS_DEBUG("  buf_size=%u max_stream_cnt=%u stream_buf_size=%u ivdc=%d",
			  s->enc_cfg.buf_size, s->enc_cfg.max_stream_cnt,
			  s->enc_cfg.stream_buf_size, s->enc_cfg.ivdc);

		ret = RSS_HAL_CALL(st->ops, enc_create_channel, st->hal_ctx, s->chn, &s->enc_cfg);
		if (ret != RSS_OK) {
			RSS_ERROR("enc_create_channel(%d) failed: %d", s->chn, ret);
			goto fail_enc_chn;
		}

		ret = RSS_HAL_CALL(st->ops, enc_register_channel, st->hal_ctx, s->chn, s->chn);
		if (ret != RSS_OK) {
			RSS_ERROR("enc_register_channel(%d) failed: %d", s->chn, ret);
			goto fail_enc_reg;
		}
	}

	/* ── OSD group + regions (IPU only, non-JPEG) ── */
	if (st->osd_enabled && !s->is_jpeg && !s->no_osd &&
	    (!st->use_isp_osd || s->fs_chn % RVD_FS_PER_SENSOR != 0)) {
		ret = RSS_HAL_CALL(st->ops, osd_create_group, st->hal_ctx, s->chn);
		if (ret != RSS_OK)
			RSS_WARN("osd_create_group(%d) failed: %d (non-fatal)", s->chn, ret);

		pthread_mutex_lock(&st->osd_lock);
		rvd_osd_init_stream(st, idx);
		pthread_mutex_unlock(&st->osd_lock);

		RSS_HAL_CALL(st->ops, osd_start, st->hal_ctx, s->chn);
	} else if (st->osd_enabled && !s->is_jpeg && !s->no_osd && st->use_isp_osd) {
		/* ISP OSD: regions only, no group/start */
		pthread_mutex_lock(&st->osd_lock);
		rvd_osd_init_stream(st, idx);
		pthread_mutex_unlock(&st->osd_lock);
	}

	/* ── Bind chain: FS [→ IVS] [→ OSD] → ENC ── */
	if (!s->is_jpeg) {
		rss_cell_t chain[RVD_MAX_BIND_STAGES];
		int chain_len = 0;

		chain[chain_len++] = (rss_cell_t){RSS_DEV_FS, s->fs_chn, 0};
		if (s->fs_chn == st->ivs_fs_chn && st->ivs_active)
			chain[chain_len++] = (rss_cell_t){RSS_DEV_IVS, st->ivs_grp, 0};
		if (st->osd_enabled && !s->no_osd &&
		    (!st->use_isp_osd || s->fs_chn % RVD_FS_PER_SENSOR != 0))
			chain[chain_len++] = (rss_cell_t){RSS_DEV_OSD, s->chn, 0};
		chain[chain_len++] = (rss_cell_t){RSS_DEV_ENC, s->chn, 0};

		for (int j = 0; j < chain_len - 1; j++) {
			ret = RSS_HAL_CALL(st->ops, bind, st->hal_ctx, &chain[j], &chain[j + 1]);
			if (ret != RSS_OK) {
				RSS_ERROR("bind step %d for stream%d failed: %d", j, idx, ret);
				/* Unbind what we already bound */
				for (int k = j - 1; k >= 0; k--)
					RSS_HAL_CALL(st->ops, unbind, st->hal_ctx, &chain[k],
						     &chain[k + 1]);
				goto fail_bind;
			}
		}
		memcpy(st->bind_chain[idx], chain, sizeof(rss_cell_t) * chain_len);
		st->bind_chain_len[idx] = chain_len;
		RSS_DEBUG("stream%d bind: %d stages", idx, chain_len);
	}

create_ring:
	/* ── Create ring (or reuse existing across encoder restart) ── */
	if (s->ring) {
		rvd_stream_publish_info(st, idx);
		/* The restart replaced the encoder's output region (the SHM
		 * injection recreated the object; a resize changed the buffer
		 * stride), but the REUSED ring still advertises the old one:
		 * consumers keep resolving frames through a mapping of a
		 * region nobody writes anymore and serve frozen bytes under
		 * fresh slot metadata. Re-enabling bumps the ring's ref
		 * generation, which is what tells them to remap. */
		rvd_stream_enable_refmode(st, idx);
		RSS_DEBUG("stream%d ring: reused", idx);
	} else {
		int local = s->fs_chn - fs_base_channel(s->sensor_idx);
		bool is_main = (local != 1); /* extra streams size like main */
		char ring_name[24];

		if (s->is_jpeg) {
			/* Find jpeg index */
			int jpeg_idx = 0;
			for (int j = 0; j < st->jpeg_count; j++) {
				if (st->jpeg_streams[j] == idx) {
					jpeg_idx = j;
					break;
				}
			}
			rvd_jpeg_ring_name(st, jpeg_idx, ring_name, sizeof(ring_name));

			uint32_t w = s->enc_cfg.width;
			uint32_t h = s->enc_cfg.height;
			uint32_t q = (uint32_t)s->enc_cfg.init_qp;
			uint32_t fps = s->enc_cfg.fps_num;
			uint32_t slots = rvd_jpeg_ring_slots(fps);
			uint32_t data = rvd_jpeg_ring_data(w, h, q, fps);

			s->ring = rss_ring_create(ring_name, slots, data);
			if (s->ring)
				rss_ring_set_stream_info(
					s->ring, RVD_JPEG_STREAM_ID_BASE + jpeg_idx, RSS_CODEC_JPEG,
					w, h, fps, s->enc_cfg.fps_den, 0, 0);
		} else {
			const char *type = s->ring_type;
			rvd_ring_name(s->sensor_idx, type, ring_name, sizeof(ring_name));

			char slots_key[24], mb_key[24];
			snprintf(slots_key, sizeof(slots_key), "%s_slots", type);
			snprintf(mb_key, sizeof(mb_key), "%s_data_mb", type);
			int slots_cfg = rss_config_get_int(cfg, "ring", slots_key, 32);
			/*
			 * rss_ring_create takes only a power-of-two slot count, and
			 * signals a bad one by returning NULL -- which arrives here as
			 * a fatal "failed to create ring". A config typo should not
			 * stop the daemon at startup with an error naming the wrong
			 * thing, so fix it up and say exactly what was done. Rounding
			 * down keeps the footprint at or under what was asked for.
			 */
			slots_cfg = clamp_ring_slots(slots_cfg, slots_key);
			int mb_cfg = rss_config_get_int(cfg, "ring", mb_key, 0);
			uint32_t min_data = is_main ? (256 * 1024) : (128 * 1024);
			uint32_t max_data = is_main ? (8 * 1024 * 1024) : (4 * 1024 * 1024);
			uint32_t min_frame = is_main ? 8192 : 4096;

			uint32_t data;
			if (mb_cfg > 0) {
				data = (uint32_t)mb_cfg * 1024 * 1024;
			} else if (s->enc_cfg.codec == RSS_CODEC_JPEG) {
				/* Bitrate heuristics undersize MJPEG wildly —
				 * size from resolution like the JPEG rings,
				 * with continuous-stream headroom. */
				uint32_t jpeg_max = s->enc_cfg.width * s->enc_cfg.height / 6;
				if (jpeg_max < 65536)
					jpeg_max = 65536;
				data = jpeg_max * 12;
				if (data < min_data)
					data = min_data;
				if (data > max_data)
					data = max_data;
			} else {
				uint32_t bps = s->enc_cfg.bitrate;
				uint32_t fps = s->enc_cfg.fps_num;
				if (fps == 0)
					fps = 25;
				/*
				 * I-frame headroom. The data region has to hold
				 * `slots` frames, and an I-frame is bigger than the
				 * bitrate's per-frame average; 4x covers that.
				 *
				 * 8x is meant for an all-intra stream, where every
				 * frame carries a whole picture. The test for that
				 * used to be `gop <= fps`, which is true of the
				 * default config rather than of an unusual one: gop
				 * is normally unset and defaults to fps in
				 * load_stream_config, and a one-second GOP is an
				 * ordinary GOP. So every board took the 8x branch and
				 * sized every ring at twice what it needed -- 3.2MB
				 * instead of 1.6MB for a 3Mbps main stream, out of a
				 * /dev/shm that on a 64MB board shares ~27MB with
				 * everything else. Ask for what the branch says.
				 */
				uint32_t gop = s->enc_cfg.gop_length;
				uint32_t iframe_mult = (gop > 0 && gop <= 2) ? 8 : 4;
				uint32_t max_frame =
					(uint32_t)((uint64_t)bps * iframe_mult / 8 / fps);
				if (max_frame < min_frame)
					max_frame = min_frame;
				data = max_frame * (uint32_t)slots_cfg;
				if (data < min_data)
					data = min_data;
				if (data > max_data)
					data = max_data;
			}

			/* Refmode: data region unused, minimal placeholder.
			 * JPEG (paired channels and JPEG-codec streams) stays
			 * embedded — needs full data region. */
			if (!s->is_jpeg && s->enc_cfg.codec != RSS_CODEC_JPEG && st->refmode &&
			    ((st->refmode_shm && st->enc_shm_size[idx] > 0) ||
			     (!st->refmode_shm && st->rmem_size > 0)))
				data = 4096;

			s->ring = rss_ring_create(ring_name, slots_cfg, data);
			if (s->ring) {
				rss_ring_set_stream_info(
					s->ring, idx, s->enc_cfg.codec, s->enc_cfg.width,
					s->enc_cfg.height, s->enc_cfg.fps_num, s->enc_cfg.fps_den,
					rvd_profile_idc(s->enc_cfg.profile),
					rvd_level_idc(s->enc_cfg.width, s->enc_cfg.height));

				rvd_stream_enable_refmode(st, idx);
			}
		}

		if (!s->ring) {
			RSS_ERROR("failed to create ring %s", ring_name);
			ret = RSS_ERR;
			goto fail_ring;
		}
		RSS_DEBUG("stream%d ring: %s", idx, ring_name);
	}

	return RSS_OK;

	/* Rollback on failure */
fail_ring:
	if (st->hal_caps && !st->hal_caps->has_framesource) {
		RSS_HAL_CALL(st->ops, enc_destroy_channel, st->hal_ctx, s->chn);
		return ret;
	}
fail_bind:
	if (st->osd_enabled && !s->is_jpeg && !s->no_osd) {
		pthread_mutex_lock(&st->osd_lock);
		rvd_osd_deinit_stream(st, idx);
		pthread_mutex_unlock(&st->osd_lock);
		if (!st->use_isp_osd || s->fs_chn % RVD_FS_PER_SENSOR != 0) {
			RSS_HAL_CALL(st->ops, osd_stop, st->hal_ctx, s->chn);
			RSS_HAL_CALL(st->ops, osd_destroy_group, st->hal_ctx, s->chn);
		}
	}
	RSS_HAL_CALL(st->ops, enc_unregister_channel, st->hal_ctx, s->chn);
fail_enc_reg:
	RSS_HAL_CALL(st->ops, enc_destroy_channel, st->hal_ctx, s->chn);
fail_enc_chn:
	if (!s->is_jpeg)
		RSS_HAL_CALL(st->ops, enc_destroy_group, st->hal_ctx, s->chn);
	return ret;
}

void rvd_stream_stop(rvd_state_t *st, int idx)
{
	rvd_stream_t *s = &st->streams[idx];

	/* Signal encoder thread to exit and join */
	atomic_store(&st->stream_active[idx], false);
	if (st->enc_tids[idx]) {
		pthread_join(st->enc_tids[idx], NULL);
		st->enc_tids[idx] = 0;
	}

	/* Stop encoder */
	if (s->enabled) {
		RSS_HAL_CALL(st->ops, enc_stop, st->hal_ctx, s->chn);
		s->enabled = false;
	}

	/* Disable framesource (JPEG shares FS, caller handles ordering;
	 * a graphless backend answers NOTSUP and that is fine) */
	if (!s->is_jpeg)
		RSS_HAL_CALL(st->ops, fs_disable_channel, st->hal_ctx, s->fs_chn);

	RSS_DEBUG("stream%d stopped", idx);
}

void rvd_stream_deinit(rvd_state_t *st, int idx)
{
	rvd_stream_t *s = &st->streams[idx];

	/* Skip if never successfully initialized (or already rolled back) */
	if (!s->ring)
		return;
	if (st->hal_caps && !st->hal_caps->has_framesource) {
		/* The OSD thread discovers ROD's regions on graphless streams
		 * too; release them before the channel goes. */
		if (st->osd_enabled && !s->is_jpeg) {
			pthread_mutex_lock(&st->osd_lock);
			rvd_osd_deinit_stream(st, idx);
			pthread_mutex_unlock(&st->osd_lock);
		}
		RSS_HAL_CALL(st->ops, enc_destroy_channel, st->hal_ctx, s->chn);
		RSS_DEBUG("stream%d backend deinit complete", idx);
		return;
	}

	/* Unbind chain in reverse */
	if (!s->is_jpeg) {
		int len = st->bind_chain_len[idx];
		for (int j = len - 1; j > 0; j--)
			RSS_HAL_CALL(st->ops, unbind, st->hal_ctx, &st->bind_chain[idx][j - 1],
				     &st->bind_chain[idx][j]);
		st->bind_chain_len[idx] = 0;
	}

	/* OSD region teardown (under lock — OSD thread may be running) */
	if (st->osd_enabled && !s->is_jpeg && !s->no_osd) {
		pthread_mutex_lock(&st->osd_lock);
		rvd_osd_deinit_stream(st, idx);
		pthread_mutex_unlock(&st->osd_lock);
	}

	/* OSD group teardown (IPU only, non-JPEG) */
	if (st->osd_enabled && !s->is_jpeg && !s->no_osd &&
	    (!st->use_isp_osd || s->fs_chn % RVD_FS_PER_SENSOR != 0)) {
		RSS_HAL_CALL(st->ops, osd_stop, st->hal_ctx, s->chn);
		RSS_HAL_CALL(st->ops, osd_destroy_group, st->hal_ctx, s->chn);
	}

	/* Encoder teardown */
	RSS_HAL_CALL(st->ops, enc_unregister_channel, st->hal_ctx, s->chn);
	RSS_HAL_CALL(st->ops, enc_destroy_channel, st->hal_ctx, s->chn);
	if (!s->is_jpeg)
		RSS_HAL_CALL(st->ops, enc_destroy_group, st->hal_ctx, s->chn);

	/* Cleanup encoder SHM (refmode) */
	if (st->enc_shm_addr[idx]) {
		munmap(st->enc_shm_addr[idx], st->enc_shm_size[idx]);
		st->enc_shm_addr[idx] = NULL;
		st->enc_shm_size[idx] = 0;

		char shm_name[64], full_shm[128];
		rvd_ring_name(s->sensor_idx, s->ring_type, shm_name, sizeof(shm_name));
		snprintf(full_shm, sizeof(full_shm), "/rss_enc_%s", shm_name);
		shm_unlink(full_shm);
	}
	if (st->enc_shm_fd[idx] >= 0) {
		close(st->enc_shm_fd[idx]);
		st->enc_shm_fd[idx] = -1;
	}

	RSS_DEBUG("stream%d deinit complete", idx);
}

int rvd_stream_start(rvd_state_t *st, int idx)
{
	rvd_stream_t *s = &st->streams[idx];

	s->started_us = rss_timestamp_us();

	/* JPEG on-demand: don't enable FS (shares with video) or start
	 * encoder here — the encoder thread handles start/stop based on
	 * ring consumer count. */
	if (s->is_jpeg && s->jpeg_idle) {
		s->enabled = false;
	} else if (s->on_demand) {
		/* On-demand video owns its framesource: enable that now, leave
		 * the encoder to the demand loop in the encoder thread. Enabling
		 * allocates its buffers, so this is where a short rmem shows. */
		int fret = RSS_HAL_CALL(st->ops, fs_enable_channel, st->hal_ctx, s->fs_chn);
		if (fret != RSS_OK && fret != RSS_ERR_NOTSUP) {
			RSS_ERROR("stream%d: framesource enable failed: %d", idx, fret);
			return fret;
		}
		s->enabled = false;
	} else {
		if (!s->is_jpeg)
			RSS_HAL_CALL(st->ops, fs_enable_channel, st->hal_ctx, s->fs_chn);
		int start_ret = RSS_HAL_CALL(st->ops, enc_start, st->hal_ctx, s->chn);
		if (start_ret != RSS_OK && start_ret != RSS_ERR_NOTSUP) {
			RSS_ERROR("stream%d: encoder start failed: %d", idx, start_ret);
			return start_ret;
		}
		s->enabled = true;
	}

	/* Launch encoder thread */
	atomic_store(&st->stream_active[idx], true);
	st->enc_args[idx] = (rvd_enc_thread_arg_t){.st = st, .idx = idx};

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 128 * 1024);
	int ret = pthread_create(&st->enc_tids[idx], &attr, rvd_encoder_thread, &st->enc_args[idx]);
	pthread_attr_destroy(&attr);
	if (ret != 0) {
		RSS_ERROR("stream%d: pthread_create failed: %d", idx, ret);
		atomic_store(&st->stream_active[idx], false);
		if (s->enabled) {
			RSS_HAL_CALL(st->ops, enc_stop, st->hal_ctx, s->chn);
			s->enabled = false;
		}
		if (!s->is_jpeg)
			RSS_HAL_CALL(st->ops, fs_disable_channel, st->hal_ctx, s->fs_chn);
		return RSS_ERR;
	}

	RSS_INFO("stream%d: %ux%u %s @ %u fps %s", idx, s->enc_cfg.width, s->enc_cfg.height,
		 s->is_jpeg			      ? "JPEG"
		 : s->enc_cfg.codec == RSS_CODEC_H265 ? "H.265"
						      : "H.264",
		 s->enc_cfg.fps_num,
		 ((s->is_jpeg && s->jpeg_idle) || s->on_demand) ? "(on-demand)" : "");
	return RSS_OK;
}

int rvd_extra_index(const rvd_state_t *st, int slot)
{
	for (int i = st->extra_base; i < st->stream_count; i++)
		if (st->streams[i].is_extra && st->streams[i].extra_slot == slot)
			return i;
	return -1;
}

/* A base stream's ring outlives its encoder restarts, but an extra stream's
 * slot is cleared when it comes down, so its ring goes with it (the next
 * attach creates a new one, as after a producer restart). */
static void extra_drop_ring(rvd_stream_t *s)
{
	if (s->ring) {
		rss_ring_destroy(s->ring);
		s->ring = NULL;
	}
}

/* Build extra_saved[slot] at the tail of streams[]. On any failure the
 * stream is torn down again and the camera runs without it. */
static int extra_attach_one(rvd_state_t *st, int slot)
{
	if (st->stream_count >= RVD_MAX_STREAMS)
		return RSS_ERR;

	int idx = st->stream_count;
	rvd_stream_t *s = &st->streams[idx];
	*s = st->extra_saved[slot];

	int ret = RSS_HAL_CALL(st->ops, fs_create_channel, st->hal_ctx, s->fs_chn, &s->fs_cfg);
	if (ret != RSS_OK) {
		RSS_WARN("extra [%s]: fs_create_channel(%d) failed: %d -- running without it",
			 s->cfg_sect, s->fs_chn, ret);
		memset(s, 0, sizeof(*s));
		return ret;
	}
	RSS_HAL_CALL(st->ops, fs_set_fifo, st->hal_ctx, s->fs_chn, 0);
	RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, s->fs_chn, 0);

	/* Without an OSD cover, privacy stops the encoder (encoder thread):
	 * take the sensor main's state before that thread can run. */
	int m = rvd_sensor_main(st, s->sensor_idx);
	st->privacy_handles[idx] = -1;
	__atomic_store_n(&st->privacy[idx],
			 m >= 0 ? __atomic_load_n(&st->privacy[m], __ATOMIC_RELAXED) : false,
			 __ATOMIC_RELAXED);

	ret = rvd_stream_init(st, idx);
	if (ret == RSS_OK) {
		ret = rvd_stream_start(st, idx);
		if (ret != RSS_OK) {
			rvd_stream_deinit(st, idx);
			extra_drop_ring(s);
		}
	}
	if (ret != RSS_OK) {
		RSS_WARN("extra [%s]: %ux%u doesn't fit (%d) -- running without it", s->cfg_sect,
			 s->enc_cfg.width, s->enc_cfg.height, ret);
		RSS_HAL_CALL(st->ops, fs_destroy_channel, st->hal_ctx, s->fs_chn);
		memset(s, 0, sizeof(*s));
		return ret;
	}

	/* The OSD thread walks streams[] up to stream_count under osd_lock:
	 * publishing the slot is what hands it over, so do it under the lock. */
	pthread_mutex_lock(&st->osd_lock);
	st->stream_count = idx + 1;
	pthread_mutex_unlock(&st->osd_lock);
	RSS_INFO("extra [%s]: attached as stream%d (%ux%u, enc chn %d, ring %s)", s->cfg_sect, idx,
		 s->enc_cfg.width, s->enc_cfg.height, s->chn, s->ring_type);
	return RSS_OK;
}

int rvd_extra_attach(rvd_state_t *st)
{
	int attached = 0;
	for (int k = 0; k < st->extra_count; k++) {
		if (rvd_extra_index(st, k) >= 0 || extra_attach_one(st, k) == RSS_OK)
			attached++;
	}
	return attached;
}

void rvd_extra_detach(rvd_state_t *st)
{
	while (st->stream_count > st->extra_base) {
		int idx = st->stream_count - 1;
		rvd_stream_t *s = &st->streams[idx];
		if (!s->is_extra)
			break;

		rvd_stream_stop(st, idx);
		/* Withdrawn under osd_lock: once this returns the OSD thread no
		 * longer reads the slot, which the memset below then clears. */
		pthread_mutex_lock(&st->osd_lock);
		st->stream_count = idx;
		pthread_mutex_unlock(&st->osd_lock);
		rvd_stream_deinit(st, idx);
		extra_drop_ring(s);
		RSS_HAL_CALL(st->ops, fs_destroy_channel, st->hal_ctx, s->fs_chn);
		/* keep runtime bitrate/fps/size changes for the next attach */
		st->extra_saved[s->extra_slot].enc_cfg = s->enc_cfg;
		st->extra_saved[s->extra_slot].fs_cfg = s->fs_cfg;
		RSS_DEBUG("extra [%s]: detached", s->cfg_sect);
		memset(s, 0, sizeof(*s));
	}
}

void rvd_pipeline_deinit(rvd_state_t *st)
{
	/* IVS stop: StopRecvPic + UnRegister + DestroyChn (before FS disable) */
	if (st->ivs_active)
		rvd_ivs_stop(st);

	/* Tear down all streams in reverse order */
	for (int i = st->stream_count - 1; i >= 0; i--)
		rvd_stream_deinit(st, i);

	/* Destroy rings (kept alive across encoder restarts, only destroyed here) */
	for (int i = st->stream_count - 1; i >= 0; i--) {
		if (st->streams[i].ring) {
			rss_ring_destroy(st->streams[i].ring);
			st->streams[i].ring = NULL;
		}
	}

	/* IVS group destroy — after unbind (SDK requirement) */
	if (st->ivs_active)
		rvd_ivs_deinit(st);

	/* Destroy framesource channels (Layer 1 — only on full shutdown;
	 * NOTSUP from a graphless backend is fine) */
	for (int i = st->stream_count - 1; i >= 0; i--) {
		if (!st->streams[i].is_jpeg)
			RSS_HAL_CALL(st->ops, fs_destroy_channel, st->hal_ctx,
				     st->streams[i].fs_chn);
	}

	pthread_mutex_destroy(&st->osd_lock);

	if (st->hal_ctx) {
		if (st->hal_initialized)
			RSS_HAL_CALL(st->ops, deinit, st->hal_ctx);
		rss_hal_destroy(st->hal_ctx);
		st->hal_ctx = NULL;
	}
}
