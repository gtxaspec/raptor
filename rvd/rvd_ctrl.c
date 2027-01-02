/*
 * rvd_ctrl.c -- Control socket command handler
 *
 * Handles raptorctl commands for encoder settings, ISP tuning,
 * config management, privacy mode, and IVS status.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
#include <limits.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <unistd.h>
#include <glob.h>
#include <sys/stat.h>

#include "rvd.h"

/* White balance mode name lookup */
static const struct {
	const char *name;
	rss_wb_mode_t mode;
} wb_mode_table[] = {
	{"auto", RSS_WB_AUTO},
	{"manual", RSS_WB_MANUAL},
	{"daylight", RSS_WB_DAYLIGHT},
	{"cloudy", RSS_WB_CLOUDY},
	{"incandescent", RSS_WB_INCANDESCENT},
	{"fluorescent", RSS_WB_FLUORESCENT},
	{"twilight", RSS_WB_TWILIGHT},
	{"shade", RSS_WB_SHADE},
	{"warm_fluorescent", RSS_WB_WARM_FLUORESCENT},
	{"custom", RSS_WB_CUSTOM},
};
#define WB_MODE_COUNT (sizeof(wb_mode_table) / sizeof(wb_mode_table[0]))

static const char *wb_mode_str(rss_wb_mode_t m)
{
	for (unsigned i = 0; i < WB_MODE_COUNT; i++)
		if (wb_mode_table[i].mode == m)
			return wb_mode_table[i].name;
	return "unknown";
}

static rss_wb_mode_t wb_mode_from_str(const char *s)
{
	for (unsigned i = 0; i < WB_MODE_COUNT; i++)
		if (strcasecmp(wb_mode_table[i].name, s) == 0)
			return wb_mode_table[i].mode;
	return RSS_WB_AUTO;
}

/* ── Helpers ── */

/*
 * Sub-handler return convention:
 *   > 0  = handled, return value is response byte count
 *   0    = not my command, try next handler
 *   < 0  = error
 */

/* Format HAL return code into JSON error response */
static int fmt_hal_result(char *buf, int bufsz, int ret)
{
	if (ret == 0)
		return rss_ctrl_resp_ok(buf, bufsz);
	else if (ret == RSS_ERR_NOTSUP)
		return rss_ctrl_resp_error(buf, bufsz, "not supported by this backend/SoC");
	else {
		char reason[32];
		snprintf(reason, sizeof(reason), "failed (%d)", ret);
		return rss_ctrl_resp_error(buf, bufsz, reason);
	}
}

/*
 * Runtime sensor-rate change with coherent encoder follow-through.
 * Sensor timing is the half that buys exposure headroom (frame period
 * bounds integration time); it moves first, and a driver rejection
 * aborts the whole change so nothing is left half-applied. Encoder
 * rate control then budgets bits per frame from its fps parameter and
 * counts GOP in frames, so both follow -- otherwise half the target
 * bitrate evaporates and the IDR interval silently stretches in
 * seconds, which rmr's segment alignment and the keyframe-first join
 * depend on. A stream configured slower than the sensor (decimated
 * substream) keeps its own rate. Nothing here touches enc_cfg or the
 * config: the override is transient by design, and applying the base
 * rate through this same path lands every stream back on its
 * configured values.
 *
 * Caveat: a stream restart (set-codec/set-resolution) rebuilds its
 * encoder from enc_cfg, so a restarted stream runs its configured
 * rate until the next override call -- benign (RC over-budgets), and
 * ric re-asserts on mode edges.
 */
static int rvd_apply_sensor_fps(rvd_state_t *st, uint32_t num, uint32_t den)
{
	if (!st || num < 1 || den < 1 || num / den < 1 || num / den > 120)
		return RSS_ERR_INVAL;

	int ret;
	if (st->sensor_count > 1 && st->ops->isp_set_sensor_fps_n) {
		ret = 0;
		for (int s = 0; s < st->sensor_count && ret == 0; s++)
			ret = RSS_HAL_CALL(st->ops, isp_set_sensor_fps_n, st->hal_ctx, s, num, den);
	} else {
		ret = RSS_HAL_CALL(st->ops, isp_set_sensor_fps, st->hal_ctx, num, den);
	}
	if (ret != 0)
		return ret;

	uint32_t sensor_fps = (num + den / 2) / den;
	for (int i = 0; i < st->stream_count; i++) {
		rvd_stream_t *s = &st->streams[i];
		if (!s->enabled || s->is_jpeg)
			continue;
		uint32_t cfg_den = s->enc_cfg.fps_den ? s->enc_cfg.fps_den : 1;
		uint32_t cfg_fps = s->enc_cfg.fps_num / cfg_den;
		if (!cfg_fps)
			continue;
		bool limited = sensor_fps < cfg_fps;
		uint32_t eff_num = limited ? num : s->enc_cfg.fps_num;
		uint32_t eff_den = limited ? den : cfg_den;
		uint32_t eff_fps = limited ? sensor_fps : cfg_fps;
		if (RSS_HAL_CALL(st->ops, enc_set_fps, st->hal_ctx, s->chn, eff_num, eff_den) != 0)
			RSS_WARN("stream %d: encoder rate %u fps not applied", i, eff_fps);
		if (s->enc_cfg.gop_length > 0) {
			uint32_t gop = (s->enc_cfg.gop_length * eff_fps + cfg_fps / 2) / cfg_fps;
			if (gop < 1)
				gop = 1;
			if (RSS_HAL_CALL(st->ops, enc_set_gop, st->hal_ctx, s->chn, gop) != 0)
				RSS_WARN("stream %d: gop %u not applied", i, gop);
		}
		s->active_fps_num = limited ? eff_num : 0;
		s->active_fps_den = limited ? eff_den : 0;
		rvd_stream_publish_info(st, i);
	}
	return 0;
}

/*
 * The encoder values a stream can be given at run time. The HAL hands them to
 * the SDK, which takes nearly anything, and rvd keeps them for the next time
 * the stream is built. On a T31, libimp's encoder thread then loops for ever
 * on a bitrate of -1, or of 700 Mbit/s in vbr mode: every stream stops, and
 * the next stream-restart hangs the control thread. A bitrate of 1 and QP
 * bounds of -1 end the process, and so does stream-restart after a bitrate
 * under 1000, which is 0 in the SDK's kbit/s.
 *
 * A GOP of 0 is a value: the T31 and the T41 make every frame a keyframe, and
 * the SDKs that have no use for it refuse it themselves.
 */
#define RVD_BITRATE_MIN 1000
#define RVD_BITRATE_MAX 300000000 /* H.264 level 5.2, High profile */
#define RVD_GOP_MAX	65535	  /* 16 bits in the SDK: 65536 is 0 there */
#define RVD_FPS_MAX	120	  /* as rvd_apply_sensor_fps() */
#define RVD_QP_MAX	51

static bool bitrate_valid(int bps)
{
	return bps >= RVD_BITRATE_MIN && bps <= RVD_BITRATE_MAX;
}

static bool qp_bounds_valid(int min, int max)
{
	return min >= 0 && max <= RVD_QP_MAX && min <= max;
}

/* One frame type's bounds: -1 -1 gives it none of its own */
static bool qp_frame_bounds_valid(int min, int max)
{
	return (min == -1 && max == -1) || qp_bounds_valid(min, max);
}

/*
 * Which config key persists this encoder setting for this stream, or NULL if
 * this stream has nowhere to write it.
 *
 * A JPEG snapshot channel shares its parent video stream's section but not its
 * keys: what it takes from there is jpeg_-prefixed. The H.26x rate-control keys
 * have no snapshot counterpart at all, so those changes apply to the running
 * encoder and are deliberately not written down -- persisting them under the
 * parent's plain key would retune the video stream at the next boot, from a
 * command that never mentioned it.
 */
static const char *rvd_persist_key(const rvd_stream_t *s, const char *key)
{
	if (!s->is_jpeg)
		return key;
	if (strcmp(key, "fps") == 0)
		return "jpeg_fps";
	return NULL;
}

/* ── Encoder commands ── */

static int handle_encoder_cmd(const char *cmd, const char *cmd_json, rvd_state_t *st, char *resp,
			      int resp_size)
{
	int chn, val, val2;

	if (strcmp(cmd, "request-idr") == 0) {
		/* Thread contract: this runs on the ctrl thread while each
		 * encoder thread sits in poll/get_frame on the same channel.
		 * Serialization is delegated to the codec command layer
		 * beneath -- the vendor SDK by long production tolerance,
		 * the AL codec mailbox on the OpenIMP bridge -- so neither
		 * branch takes a userspace lock. If IDR anomalies ever
		 * surface, route the request through the encoder thread
		 * with an atomic flag (the pending_pipeline_reinit
		 * pattern) instead of adding locking here. */
		int target = -1;
		rss_json_get_int(cmd_json, "channel", &target);
		for (int i = 0; i < st->stream_count; i++) {
			if (target >= 0 && i != target)
				continue;
			/* Same reason the frame loop skips them: every MJPEG
			 * frame is already intra, so there is no keyframe to
			 * ask for, and an encoder may reject the request. */
			if (st->streams[i].is_jpeg)
				continue;
			RSS_HAL_CALL(st->ops, enc_request_idr, st->hal_ctx, st->streams[i].chn);
		}
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "set-rc-mode") == 0) {
		char mode_str[20] = "";
		rss_json_get_str(cmd_json, "mode", mode_str, sizeof(mode_str));
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count && mode_str[0]) {
			static const struct {
				const char *name;
				rss_rc_mode_t mode;
			} rc_map[] = {
				{"fixqp", RSS_RC_FIXQP},
				{"cbr", RSS_RC_CBR},
				{"vbr", RSS_RC_VBR},
				{"smart", RSS_RC_SMART},
				{"capped_vbr", RSS_RC_CAPPED_VBR},
				{"capped_quality", RSS_RC_CAPPED_QUALITY},
			};
			const unsigned rc_count = sizeof(rc_map) / sizeof(rc_map[0]);
			unsigned m = 0;
			while (m < rc_count && strcasecmp(rc_map[m].name, mode_str) != 0)
				m++;
			if (m == rc_count)
				return rss_ctrl_resp_error(
					resp, resp_size,
					"need mode (fixqp, cbr, vbr, smart, capped_vbr, "
					"capped_quality)");
			rss_rc_mode_t mode = rc_map[m].mode;
			uint32_t bitrate = st->streams[chn].enc_cfg.bitrate;
			int br = 0; /* 0 or not given: the stream's own */
			rss_json_get_int(cmd_json, "bitrate", &br);
			if (br != 0 && !bitrate_valid(br))
				return rss_ctrl_resp_error(resp, resp_size,
							   "need bitrate (1000-300000000)");
			if (br != 0)
				bitrate = (uint32_t)br;
			int ret = RSS_HAL_CALL(st->ops, enc_set_rc_mode, st->hal_ctx,
					       st->streams[chn].chn, mode, bitrate);
			const char *key = rvd_persist_key(&st->streams[chn], "rc_mode");
			if (ret == 0) {
				st->streams[chn].enc_cfg.rc_mode = mode;
				if (key)
					rss_config_set_str(st->cfg, st->streams[chn].cfg_sect, key,
							   mode_str);
			}
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", ret == 0 ? "ok" : "error");
			cJSON_AddStringToObject(r, "rc_mode", mode_str);
			return rss_ctrl_resp_json(resp, resp_size, r);
		} else {
			return rss_ctrl_resp_error(resp, resp_size, "need channel and mode");
		}
	}

	if (strcmp(cmd, "set-bitrate") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "value", &val) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			if (!bitrate_valid(val))
				return rss_ctrl_resp_error(resp, resp_size,
							   "need value (1000-300000000)");
			int ret = RSS_HAL_CALL(st->ops, enc_set_bitrate, st->hal_ctx,
					       st->streams[chn].chn, val);
			const char *key = rvd_persist_key(&st->streams[chn], "bitrate");
			if (ret == 0) {
				st->streams[chn].enc_cfg.bitrate = val;
				if (key)
					rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, key,
							   val);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel and value");
	}

	if (strcmp(cmd, "set-gop") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "value", &val) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			if (val < 0 || val > RVD_GOP_MAX)
				return rss_ctrl_resp_error(resp, resp_size, "need value (0-65535)");
			int ret = RSS_HAL_CALL(st->ops, enc_set_gop, st->hal_ctx,
					       st->streams[chn].chn, val);
			const char *key = rvd_persist_key(&st->streams[chn], "gop");
			if (ret == 0) {
				st->streams[chn].enc_cfg.gop_length = val;
				if (key)
					rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, key,
							   val);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel and value");
	}

	if (strcmp(cmd, "set-fps") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "value", &val) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			if (val < 1 || val > RVD_FPS_MAX)
				return rss_ctrl_resp_error(resp, resp_size, "need value (1-120)");
			int ret = RSS_HAL_CALL(st->ops, enc_set_fps, st->hal_ctx,
					       st->streams[chn].chn, val, 1);
			const char *key = rvd_persist_key(&st->streams[chn], "fps");
			if (ret == 0) {
				st->streams[chn].enc_cfg.fps_num = val;
				st->streams[chn].enc_cfg.fps_den = 1;
				/* An explicit configured rate supersedes any
				 * transient sensor-rate override on this stream. */
				st->streams[chn].active_fps_num = 0;
				st->streams[chn].active_fps_den = 0;
				if (key)
					rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, key,
							   val);
				rvd_stream_publish_info(st, chn);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel and value");
	}

	if (strcmp(cmd, "set-qp-bounds") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "min", &val) == 0 &&
		    rss_json_get_int(cmd_json, "max", &val2) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			if (!qp_bounds_valid(val, val2))
				return rss_ctrl_resp_error(resp, resp_size,
							   "need min and max (0-51, min <= max)");
			int ret = RSS_HAL_CALL(st->ops, enc_set_qp_bounds, st->hal_ctx,
					       st->streams[chn].chn, val, val2);
			const char *min_key = rvd_persist_key(&st->streams[chn], "min_qp");
			const char *max_key = rvd_persist_key(&st->streams[chn], "max_qp");
			if (ret == 0) {
				st->streams[chn].enc_cfg.min_qp = val;
				st->streams[chn].enc_cfg.max_qp = val2;
				if (min_key)
					rss_config_set_int(st->cfg, st->streams[chn].cfg_sect,
							   min_key, val);
				if (max_key)
					rss_config_set_int(st->cfg, st->streams[chn].cfg_sect,
							   max_key, val2);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, min, max");
	}

	if (strcmp(cmd, "get-bitrate") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			uint32_t avg = 0;
			RSS_HAL_CALL(st->ops, enc_get_avg_bitrate, st->hal_ctx,
				     st->streams[chn].chn, &avg);
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddNumberToObject(r, "bitrate",
						(double)st->streams[chn].enc_cfg.bitrate);
			cJSON_AddNumberToObject(r, "avg_bitrate", (double)avg);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	if (strcmp(cmd, "get-fps") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			uint32_t num = st->streams[chn].enc_cfg.fps_num;
			uint32_t den = st->streams[chn].enc_cfg.fps_den;
			RSS_HAL_CALL(st->ops, enc_get_fps, st->hal_ctx, st->streams[chn].chn, &num,
				     &den);
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddNumberToObject(r, "fps_num", (double)num);
			cJSON_AddNumberToObject(r, "fps_den", (double)den);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* Transient sensor-rate override: sensor timing + encoder RC +
	 * GOP move together (rvd_apply_sensor_fps above), nothing is
	 * persisted, and value 0 restores the rate captured at pipeline
	 * init. The exposure ceiling is the point: frame period bounds
	 * integration time, so ric drops the rate at night for photons
	 * instead of gain. */
	if (strcmp(cmd, "set-sensor-fps") == 0) {
		if (rss_json_get_int(cmd_json, "value", &val) != 0 || val < 0)
			return rss_ctrl_resp_error(resp, resp_size, "need value (fps, 0=base)");
		uint32_t num = (uint32_t)val, den = 1;
		if (val == 0) {
			if (!st->sensor_base_fps_num)
				return rss_ctrl_resp_error(resp, resp_size,
							   "base rate unknown on this backend");
			num = st->sensor_base_fps_num;
			den = st->sensor_base_fps_den;
		}
		int ret = rvd_apply_sensor_fps(st, num, den);
		if (ret != 0)
			return fmt_hal_result(resp, resp_size, ret);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddNumberToObject(r, "fps_num", (double)num);
		cJSON_AddNumberToObject(r, "fps_den", (double)den);
		cJSON *streams = cJSON_AddArrayToObject(r, "streams");
		for (int i = 0; i < st->stream_count; i++) {
			rvd_stream_t *s = &st->streams[i];
			if (!s->enabled || s->is_jpeg)
				continue;
			cJSON *item = cJSON_CreateObject();
			cJSON_AddNumberToObject(item, "channel", (double)i);
			uint32_t fn = s->active_fps_num ? s->active_fps_num : s->enc_cfg.fps_num;
			uint32_t fd = s->active_fps_num ? s->active_fps_den : s->enc_cfg.fps_den;
			cJSON_AddNumberToObject(item, "fps", (double)(fd ? fn / fd : fn));
			cJSON_AddItemToArray(streams, item);
		}
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "get-sensor-fps") == 0) {
		uint32_t num = 0, den = 0;
		int ret = RSS_HAL_CALL(st->ops, isp_get_sensor_fps, st->hal_ctx, &num, &den);
		if (ret != 0 && !st->sensor_base_fps_num)
			return fmt_hal_result(resp, resp_size, ret);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddNumberToObject(r, "fps_num", (double)num);
		cJSON_AddNumberToObject(r, "fps_den", (double)den);
		cJSON_AddNumberToObject(r, "base_fps_num", (double)st->sensor_base_fps_num);
		cJSON_AddNumberToObject(r, "base_fps_den", (double)st->sensor_base_fps_den);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "get-gop") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			uint32_t gop = st->streams[chn].enc_cfg.gop_length;
			RSS_HAL_CALL(st->ops, enc_get_gop_attr, st->hal_ctx, st->streams[chn].chn,
				     &gop);
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddNumberToObject(r, "gop", (double)gop);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	if (strcmp(cmd, "get-qp-bounds") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddNumberToObject(r, "min_qp",
						(double)st->streams[chn].enc_cfg.min_qp);
			cJSON_AddNumberToObject(r, "max_qp",
						(double)st->streams[chn].enc_cfg.max_qp);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	if (strcmp(cmd, "get-rc-mode") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			static const char *rc_names[] = {"fixqp", "cbr",	"vbr",
							 "smart", "capped_vbr", "capped_quality"};
			int mode = st->streams[chn].enc_cfg.rc_mode;
			const char *name =
				(mode >= 0 && mode < (int)(sizeof(rc_names) / sizeof(rc_names[0])))
					? rc_names[mode]
					: "unknown";
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddStringToObject(r, "rc_mode", name);
			cJSON_AddNumberToObject(r, "rc_mode_id", (double)mode);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	return 0; /* not an encoder command */
}

/* ── Advanced encoder commands ── */

static int handle_encoder_advanced_cmd(const char *cmd, const char *cmd_json, rvd_state_t *st,
				       char *resp, int resp_size)
{
	int chn, val, val2;

	/* ── Table-driven encoder params (enc-set / enc-get / enc-list) ── */

	typedef enum { EP_INT, EP_U32, EP_BOOL } enc_param_type_t;

	typedef struct {
		const char *name;
		enc_param_type_t type;
		size_t set_off;
		size_t get_off;
	} enc_param_t;

	/* Typed function pointer signatures for the generic dispatch */
	typedef int (*enc_set_int_fn)(void *, int, int);
	typedef int (*enc_set_u32_fn)(void *, int, uint32_t);
	typedef int (*enc_set_bool_fn)(void *, int, bool);
	typedef int (*enc_get_int_fn)(void *, int, int *);
	typedef int (*enc_get_u32_fn)(void *, int, uint32_t *);
	typedef int (*enc_get_bool_fn)(void *, int, bool *);

/* Read a function pointer from ops at a given offset without
 * violating strict aliasing (memcpy is aliasing-safe). */
#define OPS_FN(ops, off, type)                                                                     \
	({                                                                                         \
		type __fn;                                                                         \
		memcpy(&__fn, (const char *)(ops) + (off), sizeof(__fn));                          \
		__fn;                                                                              \
	})

#define EP_OFF(field) offsetof(rss_hal_ops_t, field)

	static const enc_param_t enc_params[] = {
		{"qp", EP_INT, EP_OFF(enc_set_qp), 0},
		{"qp_ip_delta", EP_INT, EP_OFF(enc_set_qp_ip_delta), 0},
		{"qp_pb_delta", EP_INT, EP_OFF(enc_set_qp_pb_delta), 0},
		{"max_psnr", EP_INT, EP_OFF(enc_set_max_psnr), 0},
		{"gop_mode", EP_INT, EP_OFF(enc_set_gop_mode), EP_OFF(enc_get_gop_mode)},
		{"rc_options", EP_U32, EP_OFF(enc_set_rc_options), EP_OFF(enc_get_rc_options)},
		{"max_same_scene", EP_U32, EP_OFF(enc_set_max_same_scene_cnt),
		 EP_OFF(enc_get_max_same_scene_cnt)},
		{"qpg_mode", EP_INT, EP_OFF(enc_set_qpg_mode), EP_OFF(enc_get_qpg_mode)},
		{"entropy_mode", EP_INT, EP_OFF(enc_set_chn_entropy_mode), 0},
		{"stream_buf_size", EP_U32, EP_OFF(enc_set_stream_buf_size),
		 EP_OFF(enc_get_stream_buf_size)},
		{"jpeg_qp", EP_INT, EP_OFF(enc_set_jpeg_qp), EP_OFF(enc_get_jpeg_qp)},
		{"color2grey", EP_BOOL, EP_OFF(enc_set_color2grey), EP_OFF(enc_get_color2grey)},
		{"mbrc", EP_BOOL, EP_OFF(enc_set_mbrc), EP_OFF(enc_get_mbrc)},
		{"resize_mode", EP_INT, EP_OFF(enc_set_resize_mode), 0},
	};

#undef EP_OFF

#define ENC_PARAM_COUNT (sizeof(enc_params) / sizeof(enc_params[0]))

	static const char *ep_type_str[] = {"int", "uint", "bool"};

	if (strcmp(cmd, "enc-set") == 0) {
		char param[32] = "";
		rss_json_get_str(cmd_json, "param", param, sizeof(param));
		if (rss_json_get_int(cmd_json, "channel", &chn) != 0 || chn < 0 ||
		    chn >= st->stream_count || !param[0])
			return rss_ctrl_resp_error(resp, resp_size, "need channel, param, value");
		if (rss_json_get_int(cmd_json, "value", &val) != 0)
			return rss_ctrl_resp_error(resp, resp_size, "need value");
		for (unsigned i = 0; i < ENC_PARAM_COUNT; i++) {
			if (strcmp(param, enc_params[i].name) != 0)
				continue;
			if (enc_params[i].set_off == 0)
				return rss_ctrl_resp_error(resp, resp_size, "no setter");
			if (!OPS_FN(st->ops, enc_params[i].set_off, void *))
				return rss_ctrl_resp_error(resp, resp_size,
							   "not supported on this SoC");
			int ret;
			int hw_chn = st->streams[chn].chn;
			switch (enc_params[i].type) {
			case EP_INT:
				ret = OPS_FN(st->ops, enc_params[i].set_off,
					     enc_set_int_fn)(st->hal_ctx, hw_chn, val);
				break;
			case EP_U32:
				ret = OPS_FN(st->ops, enc_params[i].set_off,
					     enc_set_u32_fn)(st->hal_ctx, hw_chn, (uint32_t)val);
				break;
			case EP_BOOL:
				ret = OPS_FN(st->ops, enc_params[i].set_off,
					     enc_set_bool_fn)(st->hal_ctx, hw_chn, (bool)val);
				break;
			default:
				ret = RSS_ERR;
				break;
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "unknown param");
	}

	if (strcmp(cmd, "enc-get") == 0) {
		char param[32] = "";
		rss_json_get_str(cmd_json, "param", param, sizeof(param));
		if (rss_json_get_int(cmd_json, "channel", &chn) != 0 || chn < 0 ||
		    chn >= st->stream_count || !param[0])
			return rss_ctrl_resp_error(resp, resp_size, "need channel and param");
		for (unsigned i = 0; i < ENC_PARAM_COUNT; i++) {
			if (strcmp(param, enc_params[i].name) != 0)
				continue;
			if (enc_params[i].get_off == 0)
				return rss_ctrl_resp_error(resp, resp_size, "no getter");
			if (!OPS_FN(st->ops, enc_params[i].get_off, void *))
				return rss_ctrl_resp_error(resp, resp_size,
							   "not supported on this SoC");
			int hw_chn = st->streams[chn].chn;
			int ret;
			cJSON *r = cJSON_CreateObject();
			if (!r)
				return rss_ctrl_resp_error(resp, resp_size, "alloc");
			switch (enc_params[i].type) {
			case EP_INT: {
				int out = 0;
				ret = OPS_FN(st->ops, enc_params[i].get_off,
					     enc_get_int_fn)(st->hal_ctx, hw_chn, &out);
				if (ret == 0) {
					cJSON_AddStringToObject(r, "status", "ok");
					cJSON_AddStringToObject(r, "param", param);
					cJSON_AddNumberToObject(r, "value", (double)out);
					return rss_ctrl_resp_json(resp, resp_size, r);
				}
				break;
			}
			case EP_U32: {
				uint32_t out = 0;
				ret = OPS_FN(st->ops, enc_params[i].get_off,
					     enc_get_u32_fn)(st->hal_ctx, hw_chn, &out);
				if (ret == 0) {
					cJSON_AddStringToObject(r, "status", "ok");
					cJSON_AddStringToObject(r, "param", param);
					cJSON_AddNumberToObject(r, "value", (double)out);
					return rss_ctrl_resp_json(resp, resp_size, r);
				}
				break;
			}
			case EP_BOOL: {
				bool out = false;
				ret = OPS_FN(st->ops, enc_params[i].get_off,
					     enc_get_bool_fn)(st->hal_ctx, hw_chn, &out);
				if (ret == 0) {
					cJSON_AddStringToObject(r, "status", "ok");
					cJSON_AddStringToObject(r, "param", param);
					cJSON_AddBoolToObject(r, "value", out);
					return rss_ctrl_resp_json(resp, resp_size, r);
				}
				break;
			}
			default:
				ret = RSS_ERR;
				break;
			}
			cJSON_Delete(r);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "unknown param");
	}

	if (strcmp(cmd, "enc-list") == 0) {
		int list_chn = -1;
		rss_json_get_int(cmd_json, "channel", &list_chn);
		int hw_list_chn = -1;
		if (list_chn >= 0 && list_chn < st->stream_count)
			hw_list_chn = st->streams[list_chn].chn;

		cJSON *r = cJSON_CreateObject();
		if (!r)
			return rss_ctrl_resp_error(resp, resp_size, "alloc");
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *arr = cJSON_AddArrayToObject(r, "params");
		for (unsigned i = 0; i < ENC_PARAM_COUNT; i++) {
			const enc_param_t *p = &enc_params[i];
			cJSON *obj = cJSON_CreateObject();
			if (!obj)
				continue;
			cJSON_AddStringToObject(obj, "name", p->name);
			cJSON_AddStringToObject(obj, "type", ep_type_str[p->type]);
			bool has_set = p->set_off && OPS_FN(st->ops, p->set_off, void *) != NULL;
			bool has_get = p->get_off && OPS_FN(st->ops, p->get_off, void *) != NULL;
			cJSON_AddBoolToObject(obj, "set", has_set);
			cJSON_AddBoolToObject(obj, "get", has_get);

			if (hw_list_chn >= 0 && has_get) {
				switch (p->type) {
				case EP_INT: {
					int out = 0;
					if (OPS_FN(st->ops, p->get_off, enc_get_int_fn)(
						    st->hal_ctx, hw_list_chn, &out) == 0)
						cJSON_AddNumberToObject(obj, "value", (double)out);
					break;
				}
				case EP_U32: {
					uint32_t out = 0;
					if (OPS_FN(st->ops, p->get_off, enc_get_u32_fn)(
						    st->hal_ctx, hw_list_chn, &out) == 0)
						cJSON_AddNumberToObject(obj, "value", (double)out);
					break;
				}
				case EP_BOOL: {
					bool out = false;
					if (OPS_FN(st->ops, p->get_off, enc_get_bool_fn)(
						    st->hal_ctx, hw_list_chn, &out) == 0)
						cJSON_AddBoolToObject(obj, "value", out);
					break;
				}
				default:
					break;
				}
			}

			cJSON_AddItemToArray(arr, obj);
		}
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

#undef ENC_PARAM_COUNT

	/* ── QP bounds per frame (I/P separate) ── */
	if (strcmp(cmd, "set-qp-bounds-per-frame") == 0) {
		int min_i, max_i, min_p, max_p;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "min_i", &min_i) == 0 &&
		    rss_json_get_int(cmd_json, "max_i", &max_i) == 0 &&
		    rss_json_get_int(cmd_json, "min_p", &min_p) == 0 &&
		    rss_json_get_int(cmd_json, "max_p", &max_p) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			if (!qp_frame_bounds_valid(min_i, max_i) ||
			    !qp_frame_bounds_valid(min_p, max_p))
				return rss_ctrl_resp_error(
					resp, resp_size,
					"need each min and max (0-51, min <= max, or -1 -1)");
			int ret = RSS_HAL_CALL(st->ops, enc_set_qp_bounds_per_frame, st->hal_ctx,
					       st->streams[chn].chn, min_i, max_i, min_p, max_p);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size,
					   "need channel, min_i, max_i, min_p, max_p");
	}

	/* ── Max picture size ── */
	if (strcmp(cmd, "set-max-pic-size") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "i_kbits", &val) == 0 &&
		    rss_json_get_int(cmd_json, "p_kbits", &val2) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			int ret = RSS_HAL_CALL(st->ops, enc_set_max_pic_size, st->hal_ctx,
					       st->streams[chn].chn, (uint32_t)val, (uint32_t)val2);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, i_kbits, p_kbits");
	}

	/* ── H.264 transform ── */
	if (strcmp(cmd, "set-h264-trans") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "value", &val) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_h264_trans_t cfg = {.chroma_qp_index_offset = val};
			int ret = RSS_HAL_CALL(st->ops, enc_set_h264_trans, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel and value");
	}

	if (strcmp(cmd, "get-h264-trans") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_h264_trans_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_h264_trans, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddNumberToObject(r, "chroma_qp_offset",
							(double)cfg.chroma_qp_index_offset);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── H.265 transform ── */
	if (strcmp(cmd, "set-h265-trans") == 0) {
		int cr_off, cb_off;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "cr_offset", &cr_off) == 0 &&
		    rss_json_get_int(cmd_json, "cb_offset", &cb_off) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_h265_trans_t cfg = {.chroma_cr_qp_offset = cr_off,
						    .chroma_cb_qp_offset = cb_off};
			int ret = RSS_HAL_CALL(st->ops, enc_set_h265_trans, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, cr_offset, cb_offset");
	}

	if (strcmp(cmd, "get-h265-trans") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_h265_trans_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_h265_trans, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddNumberToObject(r, "cr_offset",
							(double)cfg.chroma_cr_qp_offset);
				cJSON_AddNumberToObject(r, "cb_offset",
							(double)cfg.chroma_cb_qp_offset);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── ROI ── */
	if (strcmp(cmd, "set-roi") == 0) {
		int idx, enable, x, y, w, h, qp;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "index", &idx) == 0 &&
		    rss_json_get_int(cmd_json, "enable", &enable) == 0 &&
		    rss_json_get_int(cmd_json, "x", &x) == 0 &&
		    rss_json_get_int(cmd_json, "y", &y) == 0 &&
		    rss_json_get_int(cmd_json, "w", &w) == 0 &&
		    rss_json_get_int(cmd_json, "h", &h) == 0 &&
		    rss_json_get_int(cmd_json, "qp", &qp) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_roi_t roi = {.index = (uint32_t)idx,
					     .enable = (bool)enable,
					     .qp = qp,
					     .x = x,
					     .y = y,
					     .w = w,
					     .h = h};
			int ret = RSS_HAL_CALL(st->ops, enc_set_roi, st->hal_ctx,
					       st->streams[chn].chn, &roi);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size,
					   "need channel, index, enable, x, y, w, h, qp");
	}

	if (strcmp(cmd, "get-roi") == 0) {
		int idx;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "index", &idx) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_roi_t roi = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_roi, st->hal_ctx,
					       st->streams[chn].chn, (uint32_t)idx, &roi);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddNumberToObject(r, "index", (double)roi.index);
				cJSON_AddBoolToObject(r, "enable", roi.enable);
				cJSON_AddNumberToObject(r, "x", (double)roi.x);
				cJSON_AddNumberToObject(r, "y", (double)roi.y);
				cJSON_AddNumberToObject(r, "w", (double)roi.w);
				cJSON_AddNumberToObject(r, "h", (double)roi.h);
				cJSON_AddNumberToObject(r, "qp", (double)roi.qp);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel and index");
	}

	/* ── Super frame ── */
	if (strcmp(cmd, "set-super-frame") == 0) {
		int mode, i_thr, p_thr;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "mode", &mode) == 0 &&
		    rss_json_get_int(cmd_json, "i_thr", &i_thr) == 0 &&
		    rss_json_get_int(cmd_json, "p_thr", &p_thr) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_super_frame_cfg_t cfg = {.mode = (rss_super_frame_mode_t)mode,
						     .i_bits_thr = (uint32_t)i_thr,
						     .p_bits_thr = (uint32_t)p_thr,
						     .priority = RSS_RC_PRIO_BITRATE};
			int ret = RSS_HAL_CALL(st->ops, enc_set_super_frame, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, mode, i_thr, p_thr");
	}

	if (strcmp(cmd, "get-super-frame") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_super_frame_cfg_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_super_frame, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddNumberToObject(r, "mode", (double)cfg.mode);
				cJSON_AddNumberToObject(r, "i_thr", (double)cfg.i_bits_thr);
				cJSON_AddNumberToObject(r, "p_thr", (double)cfg.p_bits_thr);
				cJSON_AddNumberToObject(r, "priority", (double)cfg.priority);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── P-skip ── */
	if (strcmp(cmd, "set-pskip") == 0) {
		int enable, max_frames;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "enable", &enable) == 0 &&
		    rss_json_get_int(cmd_json, "max_frames", &max_frames) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_pskip_cfg_t cfg = {.enable = (bool)enable, .max_frames = max_frames};
			int ret = RSS_HAL_CALL(st->ops, enc_set_pskip, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, enable, max_frames");
	}

	if (strcmp(cmd, "get-pskip") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_pskip_cfg_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_pskip, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddBoolToObject(r, "enable", cfg.enable);
				cJSON_AddNumberToObject(r, "max_frames", (double)cfg.max_frames);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	if (strcmp(cmd, "request-pskip") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			int ret = RSS_HAL_CALL(st->ops, enc_request_pskip, st->hal_ctx,
					       st->streams[chn].chn);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── SRD (static scene refresh) ── */
	if (strcmp(cmd, "set-srd") == 0) {
		int enable, level;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "enable", &enable) == 0 &&
		    rss_json_get_int(cmd_json, "level", &level) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_srd_cfg_t cfg = {.enable = (bool)enable, .level = (uint8_t)level};
			int ret = RSS_HAL_CALL(st->ops, enc_set_srd, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, enable, level");
	}

	if (strcmp(cmd, "get-srd") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_srd_cfg_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_srd, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddBoolToObject(r, "enable", cfg.enable);
				cJSON_AddNumberToObject(r, "level", (double)cfg.level);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── Encoder denoise ── */
	if (strcmp(cmd, "set-enc-denoise") == 0) {
		int enable, dn_type, i_qp, p_qp;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "enable", &enable) == 0 &&
		    rss_json_get_int(cmd_json, "type", &dn_type) == 0 &&
		    rss_json_get_int(cmd_json, "i_qp", &i_qp) == 0 &&
		    rss_json_get_int(cmd_json, "p_qp", &p_qp) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_denoise_cfg_t cfg = {.enable = (bool)enable,
						     .dn_type = dn_type,
						     .dn_i_qp = i_qp,
						     .dn_p_qp = p_qp};
			int ret = RSS_HAL_CALL(st->ops, enc_set_denoise, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size,
					   "need channel, enable, type, i_qp, p_qp");
	}

	if (strcmp(cmd, "get-enc-denoise") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_denoise_cfg_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_denoise, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddBoolToObject(r, "enable", cfg.enable);
				cJSON_AddNumberToObject(r, "type", (double)cfg.dn_type);
				cJSON_AddNumberToObject(r, "i_qp", (double)cfg.dn_i_qp);
				cJSON_AddNumberToObject(r, "p_qp", (double)cfg.dn_p_qp);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── GDR (gradual decoder refresh) ── */
	if (strcmp(cmd, "set-gdr") == 0) {
		int enable, cycle;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "enable", &enable) == 0 &&
		    rss_json_get_int(cmd_json, "cycle", &cycle) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_gdr_cfg_t cfg = {.enable = (bool)enable, .gdr_cycle = cycle};
			int ret = RSS_HAL_CALL(st->ops, enc_set_gdr, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, enable, cycle");
	}

	if (strcmp(cmd, "get-gdr") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_gdr_cfg_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_gdr, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddBoolToObject(r, "enable", cfg.enable);
				cJSON_AddNumberToObject(r, "cycle", (double)cfg.gdr_cycle);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	if (strcmp(cmd, "request-gdr") == 0) {
		int frames;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "value", &frames) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			int ret = RSS_HAL_CALL(st->ops, enc_request_gdr, st->hal_ctx,
					       st->streams[chn].chn, frames);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel and value");
	}

	/* ── Encoder crop ── */
	if (strcmp(cmd, "set-enc-crop") == 0) {
		int enable, x, y, w, h;
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 &&
		    rss_json_get_int(cmd_json, "enable", &enable) == 0 &&
		    rss_json_get_int(cmd_json, "x", &x) == 0 &&
		    rss_json_get_int(cmd_json, "y", &y) == 0 &&
		    rss_json_get_int(cmd_json, "w", &w) == 0 &&
		    rss_json_get_int(cmd_json, "h", &h) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_crop_cfg_t cfg = {.enable = (bool)enable,
						  .x = (uint32_t)x,
						  .y = (uint32_t)y,
						  .w = (uint32_t)w,
						  .h = (uint32_t)h};
			int ret = RSS_HAL_CALL(st->ops, enc_set_crop, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel, enable, x, y, w, h");
	}

	if (strcmp(cmd, "get-enc-crop") == 0) {
		if (rss_json_get_int(cmd_json, "channel", &chn) == 0 && chn >= 0 &&
		    chn < st->stream_count) {
			rss_enc_crop_cfg_t cfg = {0};
			int ret = RSS_HAL_CALL(st->ops, enc_get_crop, st->hal_ctx,
					       st->streams[chn].chn, &cfg);
			if (ret == 0) {
				cJSON *r = cJSON_CreateObject();
				cJSON_AddStringToObject(r, "status", "ok");
				cJSON_AddBoolToObject(r, "enable", cfg.enable);
				cJSON_AddNumberToObject(r, "x", (double)cfg.x);
				cJSON_AddNumberToObject(r, "y", (double)cfg.y);
				cJSON_AddNumberToObject(r, "w", (double)cfg.w);
				cJSON_AddNumberToObject(r, "h", (double)cfg.h);
				return rss_ctrl_resp_json(resp, resp_size, r);
			}
			return fmt_hal_result(resp, resp_size, ret);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need channel");
	}

	/* ── Encoder capabilities query ── */
	if (strcmp(cmd, "get-enc-caps") == 0) {
		const rss_hal_caps_t *caps =
			st->ops->get_caps ? st->ops->get_caps(st->hal_ctx) : NULL;
		if (!caps)
			return rss_ctrl_resp_error(resp, resp_size, "caps not available");
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddBoolToObject(r, "smartp_gop", caps->has_smartp_gop);
		cJSON_AddBoolToObject(r, "smart_rc", caps->has_smart_rc);
		cJSON_AddBoolToObject(r, "capped_rc", caps->has_capped_rc);
		cJSON_AddBoolToObject(r, "rc_options", caps->has_rc_options);
		cJSON_AddBoolToObject(r, "pskip", caps->has_pskip);
		cJSON_AddBoolToObject(r, "srd", caps->has_srd);
		cJSON_AddBoolToObject(r, "max_pic_size", caps->has_max_pic_size);
		cJSON_AddBoolToObject(r, "super_frame", caps->has_super_frame);
		cJSON_AddBoolToObject(r, "color2grey", caps->has_color2grey);
		cJSON_AddBoolToObject(r, "roi", caps->has_roi);
		cJSON_AddBoolToObject(r, "map_roi", caps->has_map_roi);
		cJSON_AddBoolToObject(r, "qp_bounds_per_frame", caps->has_qp_bounds_per_frame);
		cJSON_AddBoolToObject(r, "qpg_mode", caps->has_qpg_mode);
		cJSON_AddBoolToObject(r, "mbrc", caps->has_mbrc);
		cJSON_AddBoolToObject(r, "enc_denoise", caps->has_enc_denoise);
		cJSON_AddBoolToObject(r, "gdr", caps->has_gdr);
		cJSON_AddBoolToObject(r, "h264_trans", caps->has_h264_trans);
		cJSON_AddBoolToObject(r, "h265_trans", caps->has_h265_trans);
		cJSON_AddBoolToObject(r, "enc_crop", caps->has_enc_crop);
		cJSON_AddBoolToObject(r, "resize_mode", caps->has_resize_mode);
		cJSON_AddBoolToObject(r, "jpeg_ql", caps->has_jpeg_ql);
		cJSON_AddBoolToObject(r, "jpeg_qp", caps->has_jpeg_qp);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	return 0;
}

/* ── ISP commands ── */

/*
 * get-isp's knob report. A knob the ISP runs from the tuning's curve reads back
 * RSS_ISP_AUTO: its value becomes the tuning's neutral, which is what the
 * picture is near, and its name goes in "auto", so the reply's values stay
 * numbers for every reader. "caps" gives each knob's range in its own units,
 * where the HAL publishes it.
 */
struct isp_knob_val {
	const char *name;
	int *val;
};

static void isp_knobs_report(rvd_state_t *st, cJSON *r, const struct isp_knob_val *k)
{
	cJSON *autos = cJSON_CreateArray();
	cJSON *caps_obj = cJSON_CreateObject();

	for (; k->name; k++) {
		rss_isp_knob_t caps;
		bool have = st->ops->isp_get_knob_caps &&
			    st->ops->isp_get_knob_caps(st->hal_ctx, k->name, &caps) == RSS_OK;
		if (*k->val == RSS_ISP_AUTO) {
			*k->val = have ? caps.neutral : 0;
			cJSON_AddItemToArray(autos, cJSON_CreateString(k->name));
		}
		if (have) {
			cJSON *c = cJSON_CreateObject();
			cJSON_AddNumberToObject(c, "min", (double)caps.min);
			cJSON_AddNumberToObject(c, "max", (double)caps.max);
			cJSON_AddNumberToObject(c, "neutral", (double)caps.neutral);
			cJSON_AddBoolToObject(c, "auto", caps.has_auto);
			cJSON_AddBoolToObject(c, "enabled", caps.enabled);
			cJSON_AddBoolToObject(c, "overridden", caps.overridden);
			cJSON_AddItemToObject(caps_obj, k->name, c);
		}
	}
	cJSON_AddItemToObject(r, "auto", autos);
	cJSON_AddItemToObject(r, "caps", caps_obj);
}

/*
 * The value of a set-<knob>: a number in the knob's own units, or the word
 * "auto". Auto reaches the HAL only where its caps say the knob has an auto
 * mode; a HAL that publishes no caps never sees RSS_ISP_AUTO, since its
 * setters predate the sentinel and would take it for a number.
 * 0 with *val set, or an error message.
 */
static const char *isp_knob_arg(rvd_state_t *st, const char *cmd_json, const char *knob, int *val)
{
	char word[8];
	rss_isp_knob_t caps;

	if (rss_json_get_int(cmd_json, "value", val) == 0) {
		/* A number at or past INT_MIN arrives as INT_MIN, which is
		 * RSS_ISP_AUTO: it would reach the HAL without the caps check. */
		if (*val == RSS_ISP_AUTO)
			return "value out of range";
		return NULL;
	}
	if (rss_json_get_str(cmd_json, "value", word, sizeof(word)) != 0)
		return "need value";
	if (strcasecmp(word, "auto") != 0)
		return "value must be a number or auto";
	if (!st->ops->isp_get_knob_caps ||
	    st->ops->isp_get_knob_caps(st->hal_ctx, knob, &caps) != RSS_OK || !caps.has_auto)
		return "this knob has no auto mode";
	*val = RSS_ISP_AUTO;
	return NULL;
}

static int handle_isp_cmd(const char *cmd, const char *cmd_json, rvd_state_t *st, char *resp,
			  int resp_size)
{
	int val;
	int sensor_idx = -1;
	rss_json_get_int(cmd_json, "sensor", &sensor_idx);

/* ISP_SET_N: supports --sensor N via _n variant */
#define ISP_SET_N(name, fn)                                                                        \
	if (strcmp(cmd, name) == 0) {                                                              \
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {                              \
			int ret;                                                                   \
			if (sensor_idx >= 0)                                                       \
				ret = RSS_HAL_CALL(st->ops, fn##_n, st->hal_ctx, sensor_idx, val); \
			else                                                                       \
				ret = RSS_HAL_CALL(st->ops, fn, st->hal_ctx, val);                 \
			return fmt_hal_result(resp, resp_size, ret);                               \
		}                                                                                  \
		return rss_ctrl_resp_error(resp, resp_size, "need value");                         \
	}

/* ISP_KNOB_N / ISP_KNOB: an image knob, which also takes "auto" */
#define ISP_KNOB_N(name, knob, fn)                                                                 \
	if (strcmp(cmd, name) == 0) {                                                              \
		const char *err = isp_knob_arg(st, cmd_json, knob, &val);                          \
		int ret;                                                                           \
		if (err)                                                                           \
			return rss_ctrl_resp_error(resp, resp_size, err);                          \
		if (sensor_idx >= 0)                                                               \
			ret = RSS_HAL_CALL(st->ops, fn##_n, st->hal_ctx, sensor_idx, val);         \
		else                                                                               \
			ret = RSS_HAL_CALL(st->ops, fn, st->hal_ctx, val);                         \
		return fmt_hal_result(resp, resp_size, ret);                                       \
	}

#define ISP_KNOB(name, knob, fn)                                                                   \
	if (strcmp(cmd, name) == 0) {                                                              \
		const char *err = isp_knob_arg(st, cmd_json, knob, &val);                          \
		if (err)                                                                           \
			return rss_ctrl_resp_error(resp, resp_size, err);                          \
		return fmt_hal_result(resp, resp_size,                                             \
				      RSS_HAL_CALL(st->ops, fn, st->hal_ctx, val));                \
	}

/* ISP_SET: single-sensor only (no _n variant) */
#define ISP_SET(name, fn)                                                                          \
	if (strcmp(cmd, name) == 0) {                                                              \
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {                              \
			int ret = RSS_HAL_CALL(st->ops, fn, st->hal_ctx, val);                     \
			return fmt_hal_result(resp, resp_size, ret);                               \
		}                                                                                  \
		return rss_ctrl_resp_error(resp, resp_size, "need value");                         \
	}

	ISP_KNOB_N("set-brightness", "brightness", isp_set_brightness)
	ISP_KNOB_N("set-contrast", "contrast", isp_set_contrast)
	ISP_KNOB_N("set-saturation", "saturation", isp_set_saturation)
	ISP_KNOB_N("set-sharpness", "sharpness", isp_set_sharpness)
	ISP_KNOB_N("set-hue", "hue", isp_set_hue)
	ISP_KNOB_N("set-sinter", "sinter", isp_set_sinter_strength)
	ISP_KNOB_N("set-temper", "temper", isp_set_temper_strength)
	ISP_KNOB("set-dpc", "dpc_strength", isp_set_dpc_strength)
	ISP_KNOB("set-drc", "drc_strength", isp_set_drc_strength)
	ISP_KNOB("set-highlight-depress", "highlight_depress", isp_set_highlight_depress)
	ISP_KNOB("set-backlight-comp", "backlight_comp", isp_set_backlight_comp)
	ISP_KNOB("set-defog-strength", "defog_strength", isp_set_defog_strength)
	ISP_KNOB_N("set-ae-comp", "ae_comp", isp_set_ae_comp)
	ISP_SET_N("set-max-again", isp_set_max_again)
	ISP_SET_N("set-max-dgain", isp_set_max_dgain)
	ISP_SET_N("set-hflip", isp_set_hflip)
	ISP_SET_N("set-vflip", isp_set_vflip)
	ISP_SET("set-defog", isp_set_defog)
	ISP_SET("set-wdr", isp_wdr_enable)
	ISP_SET_N("set-antiflicker", isp_set_antiflicker)

#undef ISP_KNOB_N
#undef ISP_KNOB
#undef ISP_SET_N
#undef ISP_SET

	if (strcmp(cmd, "set-wb") == 0) {
		rss_wb_config_t wb = {0};
		RSS_HAL_CALL(st->ops, isp_get_wb, st->hal_ctx, &wb);
		char mode_str[20] = "";
		rss_json_get_str(cmd_json, "mode", mode_str, sizeof(mode_str));
		if (mode_str[0])
			wb.mode = wb_mode_from_str(mode_str);
		int r_gain, b_gain, g_gain;
		if (rss_json_get_int(cmd_json, "r_gain", &r_gain) == 0)
			wb.r_gain = (uint16_t)r_gain;
		if (rss_json_get_int(cmd_json, "b_gain", &b_gain) == 0)
			wb.b_gain = (uint16_t)b_gain;
		/* Manual on the T41 writes the RGB offsets, which do have a green.
		 * An absent g_gain stays 0 and the HAL reads that as "keep the
		 * green already set". */
		if (rss_json_get_int(cmd_json, "g_gain", &g_gain) == 0)
			wb.g_gain = (uint16_t)g_gain;
		int ret = RSS_HAL_CALL(st->ops, isp_set_wb, st->hal_ctx, &wb);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", ret == 0 ? "ok" : "error");
		cJSON_AddStringToObject(r, "mode", wb_mode_str(wb.mode));
		cJSON_AddNumberToObject(r, "r_gain", (double)wb.r_gain);
		cJSON_AddNumberToObject(r, "g_gain", (double)wb.g_gain);
		cJSON_AddNumberToObject(r, "b_gain", (double)wb.b_gain);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	/* A HAL without white balance answers NOTSUP; reporting "ok" with zero
	 * gains would tell a client the camera runs auto WB it can adjust. */
	if (strcmp(cmd, "get-wb") == 0) {
		rss_wb_config_t wb = {0};
		int ret = RSS_HAL_CALL(st->ops, isp_get_wb, st->hal_ctx, &wb);
		if (ret == RSS_ERR_NOTSUP)
			return rss_ctrl_resp_error(resp, resp_size, "not supported");
		if (ret != 0)
			return rss_ctrl_resp_error(resp, resp_size, "get-wb failed");
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "mode", wb_mode_str(wb.mode));
		cJSON_AddNumberToObject(r, "r_gain", (double)wb.r_gain);
		cJSON_AddNumberToObject(r, "g_gain", (double)wb.g_gain);
		cJSON_AddNumberToObject(r, "b_gain", (double)wb.b_gain);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	/* The RGB coefficients are a different control from the AWB gains
	 * get-wb reports, on a different scale, so they get their own verb
	 * rather than being folded into that answer. */
	if (strcmp(cmd, "get-rgb-coefft") == 0) {
		uint16_t rg = 0, gg = 0, bg = 0;
		int ret = RSS_HAL_CALL(st->ops, isp_get_awb_rgb_coefft, st->hal_ctx, &rg, &gg, &bg);
		if (ret != 0)
			return rss_ctrl_resp_error(resp, resp_size, "not supported");
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddNumberToObject(r, "r_coefft", (double)rg);
		cJSON_AddNumberToObject(r, "g_coefft", (double)gg);
		cJSON_AddNumberToObject(r, "b_coefft", (double)bg);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "set-rgb-coefft") == 0) {
		uint16_t rg = 0, gg = 0, bg = 0;
		if (RSS_HAL_CALL(st->ops, isp_get_awb_rgb_coefft, st->hal_ctx, &rg, &gg, &bg) != 0)
			return rss_ctrl_resp_error(resp, resp_size, "not supported");
		int v;
		if (rss_json_get_int(cmd_json, "r_coefft", &v) == 0)
			rg = (uint16_t)v;
		if (rss_json_get_int(cmd_json, "g_coefft", &v) == 0)
			gg = (uint16_t)v;
		if (rss_json_get_int(cmd_json, "b_coefft", &v) == 0)
			bg = (uint16_t)v;
		int ret = RSS_HAL_CALL(st->ops, isp_set_awb_rgb_coefft, st->hal_ctx, rg, gg, bg);
		if (ret != 0)
			return rss_ctrl_resp_error(resp, resp_size, "failed");
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddNumberToObject(r, "r_coefft", (double)rg);
		cJSON_AddNumberToObject(r, "g_coefft", (double)gg);
		cJSON_AddNumberToObject(r, "b_coefft", (double)bg);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "get-isp") == 0) {
		int bri = 0, con = 0, sat = 0, shp = 0, hue = 0, sin = 0, tem = 0;
		int dpc = 0, drc = 0, hld = 0, blc = 0, dfg = 0;
		int hf = 0, vf = 0, ae = 0;
		uint32_t again = 0, dgain = 0;
		RSS_HAL_CALL(st->ops, isp_get_brightness, st->hal_ctx, &bri);
		RSS_HAL_CALL(st->ops, isp_get_contrast, st->hal_ctx, &con);
		RSS_HAL_CALL(st->ops, isp_get_saturation, st->hal_ctx, &sat);
		RSS_HAL_CALL(st->ops, isp_get_sharpness, st->hal_ctx, &shp);
		RSS_HAL_CALL(st->ops, isp_get_hue, st->hal_ctx, &hue);
		RSS_HAL_CALL(st->ops, isp_get_sinter_strength, st->hal_ctx, &sin);
		RSS_HAL_CALL(st->ops, isp_get_temper_strength, st->hal_ctx, &tem);
		RSS_HAL_CALL(st->ops, isp_get_hvflip, st->hal_ctx, &hf, &vf);
		RSS_HAL_CALL(st->ops, isp_get_ae_comp, st->hal_ctx, &ae);
		RSS_HAL_CALL(st->ops, isp_get_max_again, st->hal_ctx, &again);
		RSS_HAL_CALL(st->ops, isp_get_max_dgain, st->hal_ctx, &dgain);
		RSS_HAL_CALL(st->ops, isp_get_dpc_strength, st->hal_ctx, &dpc);
		RSS_HAL_CALL(st->ops, isp_get_drc_strength, st->hal_ctx, &drc);
		RSS_HAL_CALL(st->ops, isp_get_highlight_depress, st->hal_ctx, &hld);
		RSS_HAL_CALL(st->ops, isp_get_backlight_comp, st->hal_ctx, &blc);
		RSS_HAL_CALL(st->ops, isp_get_defog_strength, st->hal_ctx, &dfg);
		int wdr = -1;
		RSS_HAL_CALL(st->ops, isp_wdr_get_enable, st->hal_ctx, &wdr);
		rss_wb_config_t wb = {0};
		RSS_HAL_CALL(st->ops, isp_get_wb, st->hal_ctx, &wb);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		isp_knobs_report(st, r,
				 (struct isp_knob_val[]){
					 {"brightness", &bri},
					 {"contrast", &con},
					 {"saturation", &sat},
					 {"sharpness", &shp},
					 {"hue", &hue},
					 {"sinter", &sin},
					 {"temper", &tem},
					 {"ae_comp", &ae},
					 {"dpc_strength", &dpc},
					 {"drc_strength", &drc},
					 {"highlight_depress", &hld},
					 {"backlight_comp", &blc},
					 {"defog_strength", &dfg},
					 {NULL, NULL},
				 });
		cJSON_AddNumberToObject(r, "brightness", (double)bri);
		cJSON_AddNumberToObject(r, "contrast", (double)con);
		cJSON_AddNumberToObject(r, "saturation", (double)sat);
		cJSON_AddNumberToObject(r, "sharpness", (double)shp);
		cJSON_AddNumberToObject(r, "hue", (double)hue);
		cJSON_AddNumberToObject(r, "sinter", (double)sin);
		cJSON_AddNumberToObject(r, "temper", (double)tem);
		cJSON_AddNumberToObject(r, "hflip", (double)hf);
		cJSON_AddNumberToObject(r, "vflip", (double)vf);
		cJSON_AddNumberToObject(r, "ae_comp", (double)ae);
		cJSON_AddNumberToObject(r, "max_again", (double)again);
		cJSON_AddNumberToObject(r, "max_dgain", (double)dgain);
		cJSON_AddNumberToObject(r, "dpc_strength", (double)dpc);
		cJSON_AddNumberToObject(r, "drc_strength", (double)drc);
		cJSON_AddNumberToObject(r, "highlight_depress", (double)hld);
		cJSON_AddNumberToObject(r, "backlight_comp", (double)blc);
		cJSON_AddNumberToObject(r, "defog_strength", (double)dfg);
		if (wdr >= 0)
			cJSON_AddNumberToObject(r, "wdr", (double)wdr);
		cJSON_AddStringToObject(r, "wb_mode", wb.mode == RSS_WB_MANUAL ? "manual" : "auto");
		cJSON_AddNumberToObject(r, "wb_r", (double)wb.r_gain);
		cJSON_AddNumberToObject(r, "wb_b", (double)wb.b_gain);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "get-exposure") == 0) {
		rss_exposure_t exp = {0};
		RSS_HAL_CALL(st->ops, isp_get_exposure, st->hal_ctx, &exp);
		cJSON *r = cJSON_CreateObject();
		cJSON_AddNumberToObject(r, "valid_mask", (double)exp.valid_mask);
		cJSON_AddNumberToObject(r, "total_gain", (double)exp.total_gain);
		cJSON_AddNumberToObject(r, "exposure_us", (double)exp.exposure_time);
		cJSON_AddNumberToObject(r, "ae_luma", (double)exp.ae_luma);
		cJSON_AddNumberToObject(r, "ev", (double)exp.ev);
		cJSON_AddNumberToObject(r, "wb_rgain", (double)exp.wb_rgain);
		cJSON_AddNumberToObject(r, "wb_bgain", (double)exp.wb_bgain);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "set-running-mode") == 0) {
		char mode_str[8];
		if (rss_json_get_str(cmd_json, "value", mode_str, sizeof(mode_str)) == 0) {
			rss_isp_mode_t mode =
				(strcmp(mode_str, "night") == 0) ? RSS_ISP_NIGHT : RSS_ISP_DAY;
			int ret = RSS_OK;
			/* Every sensor, through the per-sensor call: a T23 multi-camera
			 * build must use its MultiCamera API for sensor 0 as well */
			if (mode == st->isp_mode) {
				/* already applied */
			} else if (st->sensor_count > 1 && st->ops->isp_set_running_mode_n) {
				ret = RSS_OK;
				for (int s = 0; s < st->sensor_count && ret == RSS_OK; s++)
					ret = RSS_HAL_CALL(st->ops, isp_set_running_mode_n,
							   st->hal_ctx, s, mode);
			} else {
				ret = RSS_HAL_CALL(st->ops, isp_set_running_mode, st->hal_ctx,
						   mode);
			}
			if (ret != RSS_OK)
				return fmt_hal_result(resp, resp_size, ret);
			st->isp_mode = mode;
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddStringToObject(r, "mode", mode ? "night" : "day");
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "need value");
	}

	return 0;
}

/* ── IVS commands ── */

static int handle_ivs_cmd(const char *cmd, const char *cmd_json, rvd_state_t *st, char *resp,
			  int resp_size)
{
	if (strcmp(cmd, "ivs-status") == 0) {
		bool motion = atomic_load(&st->ivs_motion);
		int64_t ts = atomic_load(&st->ivs_motion_ts);
		int persons = st->ivs_persondet ? atomic_load(&st->ivs_person_count) : -1;
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddBoolToObject(r, "active", atomic_load(&st->ivs_active));
		cJSON_AddBoolToObject(r, "motion", motion);
		cJSON_AddBoolToObject(r, "persondet", st->ivs_persondet);
		cJSON_AddNumberToObject(r, "persons", (double)persons);
		cJSON_AddNumberToObject(r, "timestamp", (double)ts);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "ivs-detections") == 0) {
		if (!atomic_load(&st->ivs_active)) {
			return rss_ctrl_resp_error(resp, resp_size, "ivs not active");
		}
		rss_ivs_detect_result_t snap;
		int ivs_w, ivs_h;
		pthread_mutex_lock(&st->ivs_det_lock);
		snap = st->ivs_detections;
		ivs_w = st->ivs_w;
		ivs_h = st->ivs_h;
		pthread_mutex_unlock(&st->ivs_det_lock);

		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddNumberToObject(r, "count", (double)snap.count);
		cJSON_AddNumberToObject(r, "width", (double)ivs_w);
		cJSON_AddNumberToObject(r, "height", (double)ivs_h);
		cJSON_AddNumberToObject(r, "timestamp", (double)snap.timestamp);
		cJSON *arr = cJSON_AddArrayToObject(r, "detections");
		for (int i = 0; i < snap.count; i++) {
			rss_ivs_detection_t *d = &snap.detections[i];
			cJSON *item = cJSON_CreateObject();
			cJSON_AddNumberToObject(item, "x0", (double)d->box.p0_x);
			cJSON_AddNumberToObject(item, "y0", (double)d->box.p0_y);
			cJSON_AddNumberToObject(item, "x1", (double)d->box.p1_x);
			cJSON_AddNumberToObject(item, "y1", (double)d->box.p1_y);
			cJSON_AddNumberToObject(item, "confidence", (double)d->confidence);
			cJSON_AddNumberToObject(item, "class", (double)d->class_id);
			cJSON_AddItemToArray(arr, item);
		}
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "ivs-set-sensitivity") == 0) {
		int sens = -1;
		if (rss_json_get_int(cmd_json, "value", &sens) == 0 &&
		    atomic_load(&st->ivs_active) && sens >= 0 && sens <= 4) {
			rss_ivs_move_param_t mp;
			memset(&mp, 0, sizeof(mp));
			if (RSS_HAL_CALL(st->ops, ivs_get_param, st->hal_ctx, st->ivs_chn, &mp) ==
			    0) {
				for (int i = 0; i < mp.roi_count; i++)
					mp.sense[i] = sens;
				RSS_HAL_CALL(st->ops, ivs_set_param, st->hal_ctx, st->ivs_chn, &mp);
			}
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddNumberToObject(r, "sensitivity", (double)sens);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "invalid or ivs not active");
	}

	if (strcmp(cmd, "ivs-set-skip-frames") == 0) {
		int val = -1;
		if (rss_json_get_int(cmd_json, "value", &val) == 0 &&
		    atomic_load(&st->ivs_active) && val >= 0) {
			rss_ivs_move_param_t mp;
			memset(&mp, 0, sizeof(mp));
			if (RSS_HAL_CALL(st->ops, ivs_get_param, st->hal_ctx, st->ivs_chn, &mp) ==
			    0) {
				mp.skip_frame_count = val;
				RSS_HAL_CALL(st->ops, ivs_set_param, st->hal_ctx, st->ivs_chn, &mp);
			}
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddNumberToObject(r, "skip_frames", (double)val);
			return rss_ctrl_resp_json(resp, resp_size, r);
		}
		return rss_ctrl_resp_error(resp, resp_size, "invalid or ivs not active");
	}

	return 0;
}

/* ── Pipeline lifecycle commands ── */

/* Stop IVS thread and pause detection (vendor SDK step order) */
static void ivs_thread_stop(rvd_state_t *st)
{
	rvd_ivs_pause(st);
	atomic_store(&st->ivs_active, false);
	if (st->ivs_tid) {
		pthread_join(st->ivs_tid, NULL);
		st->ivs_tid = 0;
	}
}

/* Resume detection and relaunch IVS thread (after FS streaming) */
static void ivs_thread_start(rvd_state_t *st)
{
	atomic_store(&st->ivs_active, true);
	rvd_ivs_resume(st);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 64 * 1024);
	if (pthread_create(&st->ivs_tid, &attr, rvd_ivs_thread, st) != 0) {
		RSS_ERROR("IVS thread create failed");
		atomic_store(&st->ivs_active, false);
	}
	pthread_attr_destroy(&attr);
}

/* Find the JPEG stream paired with a video stream (same FS channel) */
static int find_jpeg_for_video_ctrl(rvd_state_t *st, int video_idx)
{
	int target_fs = st->streams[video_idx].fs_chn;
	for (int j = 0; j < st->jpeg_count; j++) {
		int ji = st->jpeg_streams[j];
		if (ji >= 0 && st->streams[ji].fs_chn == target_fs)
			return ji;
	}
	return -1;
}

/*
 * Core restart sequence for a video stream + its paired JPEG.
 * Returns 0 on success, or positive response length on failure
 * (error already written to resp).
 */
static int do_stream_restart_core(rvd_state_t *st, int chn, char *resp, int resp_size,
				  bool recreate_fs);

/* A base stream rebuilt while extra streams hold rmem might not get its
 * buffers back: step every extra aside first and attach them again after
 * (one may then not fit, which only costs that one). */
static bool extras_step_aside(rvd_state_t *st)
{
	if (st->stream_count == st->extra_base)
		return false;
	rvd_extra_detach(st);
	return true;
}

/*
 * Rebuild extra stream `chn` as `want` (its config with a change applied):
 * every extra comes down, the change goes into its saved copy, and all
 * attach again. If it no longer fits, the old config goes back and they
 * attach once more. Callers find the stream again through its saved
 * copy (extra_saved[slot]): its streams[] index may differ afterwards if
 * an extra before it dropped out. Returns 0, or the response length of
 * the error written (-1 with no response buffer).
 */
static int extra_rebuild(rvd_state_t *st, int chn, const rvd_stream_t *want, char *resp,
			 int resp_size)
{
	int slot = st->streams[chn].extra_slot;
	rvd_stream_t *x = &st->extra_saved[slot];
	rss_video_config_t old_enc;
	rss_fs_config_t old_fs;

	rvd_extra_detach(st);
	old_enc = x->enc_cfg;
	old_fs = x->fs_cfg;
	x->enc_cfg = want->enc_cfg;
	x->fs_cfg = want->fs_cfg;
	rvd_extra_attach(st);
	if (rvd_extra_index(st, slot) >= 0)
		return 0;

	rvd_extra_detach(st);
	x->enc_cfg = old_enc;
	x->fs_cfg = old_fs;
	rvd_extra_attach(st);
	bool back = rvd_extra_index(st, slot) >= 0;
	RSS_WARN("extra [%s]: new settings don't fit; %s", x->cfg_sect,
		 back ? "kept the old ones" : "and the old ones no longer do: now off");
	if (!resp)
		return -1;
	return rss_ctrl_resp_error(resp, resp_size,
				   back ? "doesn't fit, kept old settings"
					: "doesn't fit, stream now off");
}

static int do_stream_restart_ex(rvd_state_t *st, int chn, char *resp, int resp_size,
				bool recreate_fs)
{
	if (st->streams[chn].is_extra) {
		rvd_stream_t want = st->streams[chn];
		return extra_rebuild(st, chn, &want, resp, resp_size);
	}
	bool extras_off = extras_step_aside(st);
	int ret = do_stream_restart_core(st, chn, resp, resp_size, recreate_fs);
	if (extras_off)
		rvd_extra_attach(st);
	return ret;
}

static int do_stream_restart_core(rvd_state_t *st, int chn, char *resp, int resp_size,
				  bool recreate_fs)
{
	int jpeg = find_jpeg_for_video_ctrl(st, chn);
	bool has_ivs = (st->streams[chn].fs_chn == st->ivs_fs_chn && atomic_load(&st->ivs_active));

	RSS_INFO("stream-restart: channel %d (jpeg=%d ivs=%d)", chn, jpeg, has_ivs);

	/* Stop: IVS → JPEG → video */
	if (has_ivs)
		ivs_thread_stop(st);
	if (jpeg >= 0)
		rvd_stream_stop(st, jpeg);
	rvd_stream_stop(st, chn);

	/* Deinit: JPEG → video. IVS channel stays alive (SDK limitation). */
	if (jpeg >= 0)
		rvd_stream_deinit(st, jpeg);
	rvd_stream_deinit(st, chn);

	if (has_ivs)
		atomic_store(&st->ivs_active, true); /* re-enable for bind chain */

	if (recreate_fs && st->hal_caps && st->hal_caps->has_framesource) {
		/* Framesource channels are normally created once for the
		 * process lifetime; a buffer-count change only lands by
		 * building the channel again while the bind chain is down. */
		int fsc = st->streams[chn].fs_chn;
		RSS_HAL_CALL(st->ops, fs_destroy_channel, st->hal_ctx, fsc);
		int cret = RSS_HAL_CALL(st->ops, fs_create_channel, st->hal_ctx, fsc,
					&st->streams[chn].fs_cfg);
		if (cret != RSS_OK)
			RSS_ERROR("stream-restart: fs_create_channel(%d) failed: %d", fsc, cret);
		RSS_HAL_CALL(st->ops, fs_set_fifo, st->hal_ctx, fsc, 0);
		RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, fsc, 0);
	}

	int ret = rvd_stream_init(st, chn);
	if (ret != RSS_OK) {
		RSS_ERROR("stream-restart: init stream %d failed: %d", chn, ret);
		if (has_ivs)
			atomic_store(&st->ivs_active, false);
		return resp ? rss_ctrl_resp_error(resp, resp_size, "init failed") : -1;
	}
	if (jpeg >= 0) {
		/* JPEG inherits parent video's resolution */
		st->streams[jpeg].enc_cfg.width = st->streams[chn].enc_cfg.width;
		st->streams[jpeg].enc_cfg.height = st->streams[chn].enc_cfg.height;
		ret = rvd_stream_init(st, jpeg);
		if (ret != RSS_OK)
			RSS_WARN("stream-restart: jpeg init failed: %d (non-fatal)", ret);
	}

	/* Start: video → JPEG, then IVS (SDK requires FS streaming before IVS channel) */
	rvd_stream_start(st, chn);
	if (jpeg >= 0 && st->streams[jpeg].ring)
		rvd_stream_start(st, jpeg);

	/* IVS resume after FS streaming (vendor SDK step 7: StartRecvPic) */
	if (has_ivs)
		ivs_thread_start(st);

	RSS_INFO("stream-restart: channel %d complete", chn);
	return 0;
}

static int do_stream_restart(rvd_state_t *st, int chn, char *resp, int resp_size)
{
	return do_stream_restart_ex(st, chn, resp, resp_size, false);
}

/*
 * One-shot fallback for a stream that never produced a frame: the
 * tx-isp driver can refuse a multi-buffer schedule, and rmem can be
 * too small for it, and neither failure surfaces as an error -- the
 * channel just stays silent. Rebuild it with a single DMA buffer.
 */
int rvd_stream_restart_vbs_fallback(rvd_state_t *st, int chn)
{
	st->streams[chn].fs_cfg.nr_vbs = 1;
	return do_stream_restart_ex(st, chn, NULL, 0, true);
}

/* Returns 0 if valid, or positive response length (error already written) */
/* ── save bayer helpers ── */

#if !defined(PLATFORM_T20)
/* Kernel road: the tx-isp VIC debug node dumps one pre-ISP sensor
 * frame and writes /tmp/snap*.raw. Needs a streaming pipeline (VIC
 * active). Only T30 needs the ispmem= bootarg reserve; see the
 * per-platform cmd_str notes below. Arg differs by generation:
 * gen3 takes the VI number, 3.10 a count. */
static int bayer_snapraw_grab(char *found, size_t found_sz)
{
	glob_t g;
	if (glob("/tmp/snap*.raw", 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++)
			unlink(g.gl_pathv[i]);
		globfree(&g);
	}

	int fd = open("/proc/jz/isp/isp-w02", O_WRONLY);
	if (fd < 0)
		return -ENOENT;
#if defined(PLATFORM_T40) || defined(PLATFORM_T41)
	static const char cmd_str[] = "snapraw 0";
#elif defined(PLATFORM_T30)
	/* T30's VIC only implements snapraw, and its buffer comes from
	 * the ispmem= private region (tx-isp-videobuf.c): the one SoC
	 * that needs the carve (sensor w*h*2 bytes, e.g. 6M for 4MP). */
	static const char cmd_str[] = "snapraw 1";
#else
	/* saveraw self-buffers, so no ispmem= reserve is needed (snapraw
	 * on these blobs DMAs into ispmem and silently does nothing
	 * without it). */
	static const char cmd_str[] = "saveraw 1";
#endif
	ssize_t wr = write(fd, cmd_str, sizeof(cmd_str) - 1);
	close(fd);
	if (wr < 0)
		return -EPERM;

	long last = -1;
	for (int ms = 0; ms < 3000; ms += 200) {
		usleep(200 * 1000);
		if (glob("/tmp/snap*.raw", 0, NULL, &g) != 0)
			continue;
		struct stat sb;
		int ok = (stat(g.gl_pathv[0], &sb) == 0 && sb.st_size > 0);
		if (ok && sb.st_size == last) {
			rss_strlcpy(found, g.gl_pathv[0], found_sz);
			globfree(&g);
			return 0;
		}
		last = ok ? sb.st_size : -1;
		globfree(&g);
	}
	return -ETIMEDOUT;
}

/* Sensor native dims from the ISP debug node (bayer frames are
 * sensor-sized, not stream-sized). Best effort. */
static void bayer_sensor_dims(int *w, int *h)
{
	*w = 0;
	*h = 0;
	FILE *f = fopen("/proc/jz/isp/isp-m0", "r");
	if (!f)
		return;
	char line[160];
	while (fgets(line, sizeof(line), f)) {
		int v;
		if (sscanf(line, " SENSOR OUTPUT WIDTH : %d", &v) == 1)
			*w = v;
		else if (sscanf(line, " SENSOR OUTPUT HEIGHT : %d", &v) == 1)
			*h = v;
	}
	fclose(f);
}
#endif

#if !defined(PLATFORM_T20)
/* Move a produced file to the requested path; rename first, copy on
 * cross-device (targets on SD/NFS). */
static int bayer_move(const char *src, const char *dst)
{
	if (rename(src, dst) == 0)
		return 0;
	if (errno != EXDEV)
		return -1;
	int in = open(src, O_RDONLY);
	if (in < 0)
		return -1;
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		close(in);
		return -1;
	}
	char buf[65536];
	ssize_t n;
	int ret = 0;
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n) {
			ret = -1;
			break;
		}
	}
	if (n < 0)
		ret = -1;
	close(in);
	close(out);
	if (ret == 0)
		unlink(src);
	else
		unlink(dst);
	return ret;
}
#endif

/* Resize an extra stream: rebuild it at the new size; if that doesn't fit,
 * go back to the old size (and say so). Never larger than its sensor's
 * main: the scaler only shrinks. */
static int extra_set_resolution(rvd_state_t *st, int chn, int w, int h, char *resp, int resp_size)
{
	int m = rvd_sensor_main(st, st->streams[chn].sensor_idx);
	if (m < 0)
		return rss_ctrl_resp_error(resp, resp_size, "no main stream for this sensor");
	const rss_fs_config_t *mfs = &st->streams[m].fs_cfg;
	if (w > (int)mfs->width || h > (int)mfs->height)
		return rss_ctrl_resp_error(resp, resp_size, "can't be larger than main");

	rvd_stream_t want = st->streams[chn];
	int slot = want.extra_slot;
	want.enc_cfg.width = w;
	want.enc_cfg.height = h;
	want.fs_cfg.width = w;
	want.fs_cfg.height = h;
	want.fs_cfg.scaler.enable = (w != (int)mfs->width || h != (int)mfs->height);
	want.fs_cfg.scaler.out_width = w;
	want.fs_cfg.scaler.out_height = h;
	RSS_INFO("set-resolution: [%s] (channel %d) → %dx%d", want.cfg_sect, chn, w, h);

	int vret = extra_rebuild(st, chn, &want, resp, resp_size);
	if (vret != 0)
		return vret;
	rss_config_set_int(st->cfg, st->extra_saved[slot].cfg_sect, "width", w);
	rss_config_set_int(st->cfg, st->extra_saved[slot].cfg_sect, "height", h);
	return rss_ctrl_resp_ok(resp, resp_size);
}

static int validate_video_channel(rvd_state_t *st, const char *cmd_json, int *out_chn, char *resp,
				  int resp_size)
{
	if (rss_json_get_int(cmd_json, "channel", out_chn) != 0 || *out_chn < 0 ||
	    *out_chn >= st->stream_count || st->streams[*out_chn].is_jpeg)
		return rss_ctrl_resp_error(resp, resp_size, "need valid video channel");
	return 0;
}

/* Write an NV12 frame to file (via file.tmp) and answer the save command. */
static int rvd_ctrl_save_raw_reply(const char *file, const void *data, uint32_t size, uint32_t w,
				   uint32_t h, char *resp, int resp_size)
{
	char tmp[272];
	snprintf(tmp, sizeof(tmp), "%s.tmp", file);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ssize_t wr = -1;
	if (fd >= 0) {
		wr = write(fd, data, size);
		close(fd);
	}
	if (fd < 0 || wr != (ssize_t)size || rename(tmp, file) != 0) {
		unlink(tmp);
		return rss_ctrl_resp_error(resp, resp_size, strerror(errno));
	}

	RSS_INFO("save: %s (%u bytes, raw %ux%u)", file, size, w, h);
	cJSON *r = cJSON_CreateObject();
	if (!r)
		return rss_ctrl_resp_error(resp, resp_size, "out of memory");
	cJSON_AddStringToObject(r, "status", "ok");
	cJSON_AddStringToObject(r, "file", file);
	cJSON_AddStringToObject(r, "format", "raw");
	cJSON_AddStringToObject(r, "pixfmt", "nv12");
	cJSON_AddNumberToObject(r, "width", w);
	cJSON_AddNumberToObject(r, "height", h);
	cJSON_AddNumberToObject(r, "bytes", (double)size);
	return rss_ctrl_resp_json(resp, resp_size, r);
}

/* save raw on the channel the JZDL thread reads: it owns that channel's frame
 * depth, so the frame comes from it (rvd_ivs_grab_raw) instead of a second
 * SetFrameDepth/GetFrame user, which crashes the SDK. */
static int rvd_ctrl_save_raw_ivs(rvd_state_t *st, int ch, const char *file, char *resp,
				 int resp_size)
{
	size_t cap = (size_t)st->streams[ch].enc_cfg.width * st->streams[ch].enc_cfg.height * 3 / 2;
	uint8_t *buf = malloc(cap);
	if (!buf)
		return rss_ctrl_resp_error(resp, resp_size, "out of memory");
	uint32_t size = 0, w = 0, h = 0;
	if (rvd_ivs_grab_raw(st, buf, cap, &size, &w, &h, 2000) != 0 || size == 0) {
		free(buf);
		return rss_ctrl_resp_error(resp, resp_size, "raw frame grab failed");
	}
	int ret = rvd_ctrl_save_raw_reply(file, buf, size, w, h, resp, resp_size);
	free(buf);
	return ret;
}

static int handle_pipeline_cmd(const char *cmd, const char *cmd_json, rvd_state_t *st, char *resp,
			       int resp_size)
{
	int chn, vret;

	if (strcmp(cmd, "stream-restart") == 0) {
		vret = validate_video_channel(st, cmd_json, &chn, resp, resp_size);
		if (vret > 0)
			return vret;
		vret = do_stream_restart(st, chn, resp, resp_size);
		if (vret > 0)
			return vret;
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "stream-stop") == 0) {
		vret = validate_video_channel(st, cmd_json, &chn, resp, resp_size);
		if (vret > 0)
			return vret;
		if (!atomic_load(&st->stream_active[chn]))
			return rss_ctrl_resp_ok(resp, resp_size);

		int jpeg = find_jpeg_for_video_ctrl(st, chn);
		bool has_ivs =
			(st->streams[chn].fs_chn == st->ivs_fs_chn && atomic_load(&st->ivs_active));

		RSS_INFO("stream-stop: channel %d (jpeg=%d ivs=%d)", chn, jpeg, has_ivs);

		if (has_ivs)
			ivs_thread_stop(st);
		if (jpeg >= 0 && atomic_load(&st->stream_active[jpeg]))
			rvd_stream_stop(st, jpeg);
		rvd_stream_stop(st, chn);

		RSS_INFO("stream-stop: channel %d stopped", chn);
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "stream-start") == 0) {
		vret = validate_video_channel(st, cmd_json, &chn, resp, resp_size);
		if (vret > 0)
			return vret;
		if (atomic_load(&st->stream_active[chn]))
			return rss_ctrl_resp_ok(resp, resp_size);
		if (!st->streams[chn].ring)
			return rss_ctrl_resp_error(resp, resp_size, "stream not initialized");

		int jpeg = find_jpeg_for_video_ctrl(st, chn);
		bool has_ivs = (st->streams[chn].fs_chn == st->ivs_fs_chn && st->ivs_enabled &&
				!atomic_load(&st->ivs_active));

		RSS_INFO("stream-start: channel %d (jpeg=%d ivs=%d)", chn, jpeg, has_ivs);

		rvd_stream_start(st, chn);
		if (jpeg >= 0 && st->streams[jpeg].ring && !atomic_load(&st->stream_active[jpeg]))
			rvd_stream_start(st, jpeg);

		if (has_ivs)
			ivs_thread_start(st);

		RSS_INFO("stream-start: channel %d started", chn);
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "set-codec") == 0) {
		char val[8];
		vret = validate_video_channel(st, cmd_json, &chn, resp, resp_size);
		if (vret > 0)
			return vret;
		if (rss_json_get_str(cmd_json, "value", val, sizeof(val)) != 0) {
			return rss_ctrl_resp_error(resp, resp_size, "need value (h264|h265)");
		}

		rss_codec_t codec;
		if (strcasecmp(val, "h265") == 0 || strcasecmp(val, "hevc") == 0)
			codec = RSS_CODEC_H265;
		else if (strcasecmp(val, "h264") == 0 || strcasecmp(val, "avc") == 0)
			codec = RSS_CODEC_H264;
		else {
			return rss_ctrl_resp_error(resp, resp_size, "unknown codec");
		}

		/* Check H.265 capability */
		const rss_hal_caps_t *caps =
			st->ops->get_caps ? st->ops->get_caps(st->hal_ctx) : NULL;
		if (codec == RSS_CODEC_H265 && caps && !caps->has_h265) {
			return rss_ctrl_resp_error(resp, resp_size, "h265 not supported");
		}

		if (st->streams[chn].enc_cfg.codec == codec) {
			return rss_ctrl_resp_ok(resp, resp_size); /* already set */
		}

		if (st->streams[chn].is_extra) {
			/* extra_rebuild restores the old codec itself on failure */
			rvd_stream_t want = st->streams[chn];
			int slot = want.extra_slot;
			want.enc_cfg.codec = codec;
			RSS_INFO("set-codec: [%s] (channel %d) → %s", want.cfg_sect, chn, val);
			vret = extra_rebuild(st, chn, &want, resp, resp_size);
			if (vret > 0)
				return vret;
			rss_config_set_str(st->cfg, st->extra_saved[slot].cfg_sect, "codec", val);
			return rss_ctrl_resp_ok(resp, resp_size);
		}

		/* Save old codec, update, restart, restore on failure */
		rss_codec_t old_codec = st->streams[chn].enc_cfg.codec;
		st->streams[chn].enc_cfg.codec = codec;
		RSS_INFO("set-codec: channel %d → %s", chn, val);

		vret = do_stream_restart(st, chn, resp, resp_size);
		if (vret > 0) {
			st->streams[chn].enc_cfg.codec = old_codec;
			return vret;
		}
		rss_config_set_str(st->cfg, st->streams[chn].cfg_sect, "codec", val);
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "set-resolution") == 0) {
		int w, h;
		vret = validate_video_channel(st, cmd_json, &chn, resp, resp_size);
		if (vret > 0)
			return vret;
		if (rss_json_get_int(cmd_json, "width", &w) != 0 ||
		    rss_json_get_int(cmd_json, "height", &h) != 0 || w < 32 || h < 32 || w > 4096 ||
		    h > 4096) {
			return rss_ctrl_resp_error(resp, resp_size,
						   "need width and height (32-4096)");
		}

		/* Width a multiple of 16 (the T30 encoder refuses anything else),
		 * height even. Rounded down, so a size up to the sensor's stays
		 * within it. */
		w &= ~15;
		h &= ~1;

		if ((int)st->streams[chn].enc_cfg.width == w &&
		    (int)st->streams[chn].enc_cfg.height == h) {
			return rss_ctrl_resp_ok(resp, resp_size);
		}

		if (st->streams[chn].is_extra)
			return extra_set_resolution(st, chn, w, h, resp, resp_size);

		/* The scalers only shrink; a larger size fails deep in teardown
		 * (T30X: libimp cannot allocate the buffer and rvd dies). */
		if (st->streams[chn].src_w > 0 && st->streams[chn].src_h > 0 &&
		    (w > st->streams[chn].src_w || h > st->streams[chn].src_h))
			return rss_ctrl_resp_error(resp, resp_size, "larger than the sensor");

		bool extras_off = extras_step_aside(st);

		/* Save old config for rollback */
		int old_enc_w = st->streams[chn].enc_cfg.width;
		int old_enc_h = st->streams[chn].enc_cfg.height;
		int old_fs_w = st->streams[chn].fs_cfg.width;
		int old_fs_h = st->streams[chn].fs_cfg.height;
		int old_sc_w = st->streams[chn].fs_cfg.scaler.out_width;
		int old_sc_h = st->streams[chn].fs_cfg.scaler.out_height;
		bool old_sc_en = st->streams[chn].fs_cfg.scaler.enable;

		int jpeg = find_jpeg_for_video_ctrl(st, chn);
		bool has_ivs =
			(st->streams[chn].fs_chn == st->ivs_fs_chn && atomic_load(&st->ivs_active));

		/*
		 * A vendor IVS algorithm cannot be recreated and keeps the frame
		 * size it was created with: fed larger frames it overruns its
		 * buffers. Keyed on the object, not ivs_active, which a failed
		 * start leaves set and stream-stop clears while the object stays.
		 */
		bool vendor_ivs = st->streams[chn].fs_chn == st->ivs_fs_chn &&
				  (st->ivs_algo_handle || st->jzdl_handle);
		if (vendor_ivs)
			return rss_ctrl_resp_error(
				resp, resp_size,
				"motion detection uses this stream: turn motion off "
				"or restart rvd to change its resolution");

		/* Stop first, then mutate config */
		if (has_ivs)
			ivs_thread_stop(st);
		if (jpeg >= 0)
			rvd_stream_stop(st, jpeg);
		rvd_stream_stop(st, chn);

		/* Update encoder + framesource config (threads stopped) */
		st->streams[chn].enc_cfg.width = w;
		st->streams[chn].enc_cfg.height = h;
		st->streams[chn].fs_cfg.width = w;
		st->streams[chn].fs_cfg.height = h;
		/*
		 * Same rule as pipeline init: the scaler runs whenever the stream
		 * differs from the sensor. A full-size main stream starts without
		 * one, so shrinking it must turn the scaler on or the channel
		 * gets the whole sensor frame in a smaller buffer.
		 */
		rvd_stream_t *rs = &st->streams[chn];
		if (rs->src_w > 0 && rs->src_h > 0)
			rs->fs_cfg.scaler.enable = w != rs->src_w || h != rs->src_h;
		if (rs->fs_cfg.scaler.enable) {
			rs->fs_cfg.scaler.out_width = w;
			rs->fs_cfg.scaler.out_height = h;
		}
		RSS_INFO("set-resolution: channel %d → %dx%d", chn, w, h);

		/* Deinit (IVS channel stays alive — SDK limitation) */
		if (jpeg >= 0)
			rvd_stream_deinit(st, jpeg);
		rvd_stream_deinit(st, chn);

		/* Reconfigure FS scaler (channel disabled, not destroyed) */
		RSS_HAL_CALL(st->ops, fs_set_channel_attr, st->hal_ctx, st->streams[chn].fs_chn,
			     &st->streams[chn].fs_cfg);

		/* Reinit */
		if (has_ivs)
			atomic_store(&st->ivs_active, true);

		int ret = rvd_stream_init(st, chn);
		if (ret != RSS_OK) {
			RSS_ERROR("set-resolution: init failed: %d, restoring old config", ret);
			st->streams[chn].enc_cfg.width = old_enc_w;
			st->streams[chn].enc_cfg.height = old_enc_h;
			st->streams[chn].fs_cfg.width = old_fs_w;
			st->streams[chn].fs_cfg.height = old_fs_h;
			st->streams[chn].fs_cfg.scaler.out_width = old_sc_w;
			st->streams[chn].fs_cfg.scaler.out_height = old_sc_h;
			st->streams[chn].fs_cfg.scaler.enable = old_sc_en;
			/* Restore FS scaler and attempt re-init with old config */
			RSS_HAL_CALL(st->ops, fs_set_channel_attr, st->hal_ctx,
				     st->streams[chn].fs_chn, &st->streams[chn].fs_cfg);
			if (rvd_stream_init(st, chn) == RSS_OK) {
				rvd_stream_start(st, chn);
				/* its JPEG was deinited above and still has the old size */
				if (jpeg >= 0 && rvd_stream_init(st, jpeg) == RSS_OK)
					rvd_stream_start(st, jpeg);
				if (has_ivs)
					ivs_thread_start(st);
			} else if (has_ivs) {
				atomic_store(&st->ivs_active, false);
			}
			if (extras_off)
				rvd_extra_attach(st);
			return rss_ctrl_resp_error(resp, resp_size, "init failed");
		}
		if (jpeg >= 0) {
			st->streams[jpeg].enc_cfg.width = w;
			st->streams[jpeg].enc_cfg.height = h;
			ret = rvd_stream_init(st, jpeg);
			if (ret != RSS_OK)
				RSS_WARN("set-resolution: jpeg init failed: %d", ret);
		}

		/* Start streams first, then IVS (SDK requires FS streaming) */
		int start_ret = rvd_stream_start(st, chn);
		if (jpeg >= 0 && st->streams[jpeg].ring)
			rvd_stream_start(st, jpeg);
		if (has_ivs)
			ivs_thread_start(st);
		if (extras_off)
			rvd_extra_attach(st);

		/* Persist config only after successful restart */
		rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, "width", w);
		rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, "height", h);
		if (start_ret != RSS_OK) {
			RSS_ERROR("set-resolution: channel %d did not start at %dx%d: %d", chn, w,
				  h, start_ret);
			return rss_ctrl_resp_error(resp, resp_size, "stream start failed");
		}
		RSS_INFO("set-resolution: channel %d → %dx%d complete", chn, w, h);
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "save") == 0) {
		char format[16] = "";
		char file[256] = "";
		int jpeg_ch = 0;
		rss_json_get_str(cmd_json, "format", format, sizeof(format));
		rss_json_get_str(cmd_json, "file", file, sizeof(file));
		rss_json_get_int(cmd_json, "channel", &jpeg_ch);
		if (!format[0] || !file[0])
			return rss_ctrl_resp_error(resp, resp_size, "need format and file");
		bool want_raw = (strcmp(format, "raw") == 0);
		bool want_bayer = (strcmp(format, "bayer") == 0);
		if (strcmp(format, "jpeg") != 0 && !want_raw && !want_bayer)
			return rss_ctrl_resp_error(
				resp, resp_size,
				"unsupported format (supported: jpeg, raw, bayer)");
		if (file[0] != '/')
			return rss_ctrl_resp_error(resp, resp_size,
						   "file must be an absolute path");

		if (want_bayer) {
#if defined(PLATFORM_T20)
			/* T20 has no kernel raw dump; its old-SDK libimp honors
			 * PIX_FMT_RAW on fs channel 0 only, so flip the main
			 * stream's framesource to RAW around one grab. Brief
			 * main-stream interruption, set-resolution pattern. */
			int chn = 0;
			if (chn >= st->stream_count || !atomic_load(&st->stream_active[chn]))
				return rss_ctrl_resp_error(resp, resp_size,
							   "main stream not active");
			int jpeg = find_jpeg_for_video_ctrl(st, chn);
			bool has_ivs = (st->streams[chn].fs_chn == st->ivs_fs_chn &&
					atomic_load(&st->ivs_active));
			if (has_ivs)
				ivs_thread_stop(st);
			if (jpeg >= 0)
				rvd_stream_stop(st, jpeg);
			rvd_stream_stop(st, chn);
			if (jpeg >= 0)
				rvd_stream_deinit(st, jpeg);
			rvd_stream_deinit(st, chn);

			/* Full destroy/recreate on both sides of the pixfmt
			 * flip: reconfiguring a created channel between NV12
			 * and RAW leaves the old-SDK buffer pool sized for the
			 * wrong format and corrupts the restored stream. */
			rss_pixfmt_t old_fmt = st->streams[chn].fs_cfg.pixfmt;
			RSS_HAL_CALL(st->ops, fs_destroy_channel, st->hal_ctx,
				     st->streams[chn].fs_chn);
			st->streams[chn].fs_cfg.pixfmt = RSS_PIXFMT_RAW;
			RSS_HAL_CALL(st->ops, fs_create_channel, st->hal_ctx,
				     st->streams[chn].fs_chn, &st->streams[chn].fs_cfg);
			RSS_HAL_CALL(st->ops, fs_enable_channel, st->hal_ctx,
				     st->streams[chn].fs_chn);
			RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx,
				     st->streams[chn].fs_chn, 1);

			rss_frame_info_t info = {0};
			void *frame = NULL;
			int gret = RSS_HAL_CALL(st->ops, fs_get_frame, st->hal_ctx,
						st->streams[chn].fs_chn, &frame, &info);
			int wret = -1;
			if (gret == 0 && frame && info.virt_addr && info.size) {
				char tmp[272];
				snprintf(tmp, sizeof(tmp), "%s.tmp", file);
				int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (fd >= 0) {
					if (write(fd, info.virt_addr, info.size) ==
					    (ssize_t)info.size)
						wret = 0;
					close(fd);
				}
				if (wret == 0 && rename(tmp, file) != 0)
					wret = -1;
				if (wret != 0)
					unlink(tmp);
				RSS_HAL_CALL(st->ops, fs_release_frame, st->hal_ctx,
					     st->streams[chn].fs_chn, frame);
			}

			RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx,
				     st->streams[chn].fs_chn, 0);
			RSS_HAL_CALL(st->ops, fs_disable_channel, st->hal_ctx,
				     st->streams[chn].fs_chn);
			st->streams[chn].fs_cfg.pixfmt = old_fmt;

			/* The old-SDK VBM pool does not survive an in-place
			 * RAW cycle: any surgical restore leaves the encoder
			 * emitting truncated NALs. Schedule a full pipeline
			 * reinit; the frame loop runs it after this response
			 * is flushed (a few seconds of stream outage). */
			atomic_store(&st->pending_pipeline_reinit, true);

			if (gret != 0 || wret != 0)
				return rss_ctrl_resp_error(resp, resp_size,
							   gret != 0 ? "raw grab failed"
								     : strerror(errno));

			RSS_INFO("save: %s (%u bytes, bayer %ux%u)", file, info.size, info.width,
				 info.height);
			cJSON *r = cJSON_CreateObject();
			if (!r)
				return rss_ctrl_resp_error(resp, resp_size, "out of memory");
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddStringToObject(r, "file", file);
			cJSON_AddStringToObject(r, "format", "bayer");
			cJSON_AddStringToObject(r, "pixfmt", "bayer-bg12-16le");
			cJSON_AddNumberToObject(r, "width", info.width);
			cJSON_AddNumberToObject(r, "height", info.height);
			cJSON_AddNumberToObject(r, "bytes", (double)info.size);
			cJSON_AddBoolToObject(r, "stream_restart", 1);
			return rss_ctrl_resp_json(resp, resp_size, r);
#else
			/* Kernel road: tx-isp VIC snapraw into the ispmem
			 * reserve. Pipeline must be streaming. */
			char found[280];
			int gret = bayer_snapraw_grab(found, sizeof(found));
			if (gret == -ENOENT)
				return rss_ctrl_resp_error(
					resp, resp_size,
					"no kernel raw-dump node on this platform");
			if (gret == -EPERM)
				return rss_ctrl_resp_error(
					resp, resp_size,
					"snapraw rejected (pipeline not streaming?)");
			if (gret != 0)
				return rss_ctrl_resp_error(
					resp, resp_size,
					"no raw produced within 3s (ispmem= bootarg "
					"reserved?)");
			if (bayer_move(found, file) != 0)
				return rss_ctrl_resp_error(resp, resp_size, strerror(errno));
			struct stat sb;
			long bytes = (stat(file, &sb) == 0) ? (long)sb.st_size : 0;
			int sw = 0, sh = 0;
			bayer_sensor_dims(&sw, &sh);
			RSS_INFO("save: %s (%ld bytes, bayer %dx%d)", file, bytes, sw, sh);
			cJSON *r = cJSON_CreateObject();
			if (!r)
				return rss_ctrl_resp_error(resp, resp_size, "out of memory");
			cJSON_AddStringToObject(r, "status", "ok");
			cJSON_AddStringToObject(r, "file", file);
			cJSON_AddStringToObject(r, "format", "bayer");
			cJSON_AddStringToObject(r, "pixfmt", "bayer16");
			if (sw && sh) {
				cJSON_AddNumberToObject(r, "width", sw);
				cJSON_AddNumberToObject(r, "height", sh);
			}
			cJSON_AddNumberToObject(r, "bytes", (double)bytes);
			return rss_ctrl_resp_json(resp, resp_size, r);
#endif
		}

		if (want_raw) {
			/* raw = NV12 from the framesource. SnapFrame is unreliable on
			 * a live encoder-bound channel (blocks or ENOTTY, SDK-
			 * dependent); use the vendor-proven transient-depth pattern:
			 * SetFrameDepth(1) -> GetFrame -> write -> release -> depth 0.
			 * channel = video stream index. */
			if (jpeg_ch < 0 || jpeg_ch >= st->stream_count)
				return rss_ctrl_resp_error(resp, resp_size, "bad video channel");
			int fs_chn = st->streams[jpeg_ch].fs_chn;
			if (rvd_ivs_owns_fs(st, fs_chn))
				return rvd_ctrl_save_raw_ivs(st, jpeg_ch, file, resp, resp_size);
			int ret = RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, fs_chn, 1);
			if (ret == RSS_ERR_NOTSUP)
				return rss_ctrl_resp_error(resp, resp_size,
							   "raw snap not supported on this SoC");
			if (ret != 0)
				return rss_ctrl_resp_error(resp, resp_size,
							   "frame depth alloc failed (rmem?)");

			rss_frame_info_t info = {0};
			void *frame = NULL;
			ret = RSS_HAL_CALL(st->ops, fs_get_frame, st->hal_ctx, fs_chn, &frame,
					   &info);
			if (ret != 0 || !frame || !info.virt_addr || info.size == 0) {
				RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, fs_chn, 0);
				return rss_ctrl_resp_error(resp, resp_size,
							   "raw frame grab failed");
			}

			int rc = rvd_ctrl_save_raw_reply(file, info.virt_addr, info.size,
							 info.width, info.height, resp, resp_size);
			RSS_HAL_CALL(st->ops, fs_release_frame, st->hal_ctx, fs_chn, frame);
			RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, fs_chn, 0);
			return rc;
		}

		if (jpeg_ch < 0 || jpeg_ch >= RVD_MAX_JPEG)
			return rss_ctrl_resp_error(resp, resp_size, "bad jpeg channel");
		/* A skipped snapshot (disabled, or an IVDC main that has none)
		 * keeps its index with no stream behind it */
		int jstream = jpeg_ch < st->jpeg_count ? st->jpeg_streams[jpeg_ch] : -1;
		if (jstream < 0)
			return rss_ctrl_resp_error(resp, resp_size,
						   "no snapshot on this jpeg channel");

		char ring_name[24];
		rvd_jpeg_ring_name(st, jpeg_ch, ring_name, sizeof(ring_name));
		rss_ring_t *ring = rss_ring_open(ring_name);
		if (!ring)
			return rss_ctrl_resp_error(resp, resp_size,
						   "jpeg ring not available (jpeg disabled?)");
		/* Attach as a real consumer: the demand loop starts the JPEG
		 * encoder on reader_count, exactly as for rhd. Skip history --
		 * small jpeg rings recycle their data region ahead of the slot
		 * ring, so only a frame written after attach is trustworthy
		 * (and it still gets the SOI/EOI check below). write_seq is
		 * the newest frame already published, which on an on-demand
		 * channel is the last one before it stopped, however long
		 * ago: start one past it. */
		rss_ring_acquire(ring);
		uint64_t read_seq =
			atomic_load(&((rss_ring_header_t *)rss_ring_get_header(ring))->write_seq) +
			1;

		uint32_t buf_size = rss_ring_max_frame_size(ring);
		uint8_t *buf = malloc(buf_size);
		uint32_t len = 0;
		bool got = false;
		if (buf) {
			for (int waited = 0; waited < 3000; waited += 200) {
				if (rss_ring_wait(ring, 200) != 0)
					continue;
				rss_ring_slot_t meta;
				if (rss_ring_read(ring, &read_seq, buf, buf_size, &len, &meta) != 0)
					continue;
				/* SOI only: a torn frame loses its head, and gen3
				 * encoders emit no trailing EOI at all. */
				if (len >= 4 && buf[0] == 0xFF && buf[1] == 0xD8) {
					got = true;
					break;
				}
			}
		}
		rss_ring_release(ring);
		rss_ring_close(ring);
		if (!buf)
			return rss_ctrl_resp_error(resp, resp_size, "out of memory");
		if (!got) {
			free(buf);
			return rss_ctrl_resp_error(resp, resp_size,
						   "no complete jpeg frame within 3s");
		}

		/* Write via temp + rename so watchers never see a partial file */
		char tmp[272];
		snprintf(tmp, sizeof(tmp), "%s.tmp", file);
		int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		ssize_t wr = -1;
		if (fd >= 0) {
			wr = write(fd, buf, len);
			close(fd);
		}
		free(buf);
		if (fd < 0 || wr != (ssize_t)len || rename(tmp, file) != 0) {
			unlink(tmp);
			return rss_ctrl_resp_error(resp, resp_size, strerror(errno));
		}

		RSS_INFO("save: %s (%u bytes, %s)", file, len, format);
		cJSON *r = cJSON_CreateObject();
		if (!r)
			return rss_ctrl_resp_error(resp, resp_size, "out of memory");
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddStringToObject(r, "file", file);
		cJSON_AddStringToObject(r, "format", format);
		cJSON_AddNumberToObject(r, "bytes", (double)len);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "set-jpeg-quality") == 0) {
		int quality;
		if (rss_json_get_int(cmd_json, "channel", &chn) != 0 || chn < 0 ||
		    chn >= st->stream_count || !st->streams[chn].is_jpeg) {
			return rss_ctrl_resp_error(resp, resp_size, "need valid jpeg channel");
		}
		if (rss_json_get_int(cmd_json, "value", &quality) != 0 || quality < 1 ||
		    quality > 100) {
			return rss_ctrl_resp_error(resp, resp_size, "need value (1-100)");
		}

		if (st->streams[chn].enc_cfg.init_qp == quality)
			return rss_ctrl_resp_ok(resp, resp_size);

		int old_qp = st->streams[chn].enc_cfg.init_qp;

		/* Try QL tables first (old SDK: instant, no teardown) */
		int ret = RSS_HAL_CALL(st->ops, enc_set_jpeg_qp, st->hal_ctx, st->streams[chn].chn,
				       quality);
		if (ret == RSS_OK) {
			st->streams[chn].enc_cfg.init_qp = quality;
			rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, "jpeg_quality",
					   quality);
			RSS_INFO("set-jpeg-quality: chn %d quality %d → %d (ql tables)", chn,
				 old_qp, quality);
			return rss_ctrl_resp_ok(resp, resp_size);
		}

		/* Fallback: channel recreate (new SDK). JPEG channels are base
		 * channels: extras give way while it gets its buffers back. */
		bool extras_off = extras_step_aside(st);
		rvd_stream_stop(st, chn);
		rvd_stream_deinit(st, chn);

		st->streams[chn].enc_cfg.init_qp = quality;

		ret = rvd_stream_init(st, chn);
		if (ret != RSS_OK) {
			RSS_ERROR("set-jpeg-quality: init failed: %d, restoring", ret);
			st->streams[chn].enc_cfg.init_qp = old_qp;
			if (rvd_stream_init(st, chn) == RSS_OK)
				rvd_stream_start(st, chn);
			if (extras_off)
				rvd_extra_attach(st);
			return rss_ctrl_resp_error(resp, resp_size, "init failed");
		}
		rvd_stream_start(st, chn);
		if (extras_off)
			rvd_extra_attach(st);

		rss_config_set_int(st->cfg, st->streams[chn].cfg_sect, "jpeg_quality", quality);
		RSS_INFO("set-jpeg-quality: chn %d quality %d → %d (recreate)", chn, old_qp,
			 quality);
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "osd-show") == 0) {
		int stream = -1, show = -1;
		char region[RVD_OSD_NAME_LEN] = "";
		rss_json_get_int(cmd_json, "stream", &stream);
		rss_json_get_int(cmd_json, "show", &show);
		rss_json_get_str(cmd_json, "region", region, sizeof(region));

		if (stream < 0 || stream >= st->stream_count || show < 0 || !region[0])
			return rss_ctrl_resp_error(resp, resp_size, "need stream, region, show");

		pthread_mutex_lock(&st->osd_lock);
		rvd_osd_region_t *reg = rvd_osd_find_region(st, stream, region);
		if (!reg || reg->hal_handle < 0) {
			pthread_mutex_unlock(&st->osd_lock);
			return rss_ctrl_resp_error(resp, resp_size, "region not active");
		}
		if (st->use_isp_osd && st->streams[stream].fs_chn % RVD_FS_PER_SENSOR == 0) {
			int sensor = st->streams[stream].sensor_idx;
			RSS_HAL_CALL(st->ops, isp_osd_show_region, st->hal_ctx, sensor,
				     reg->hal_handle, show);
		} else {
			int grp = st->streams[stream].chn;
			RSS_HAL_CALL(st->ops, osd_show_region, st->hal_ctx, reg->hal_handle, grp,
				     show, reg->layer + 1);
		}
		reg->shown = !!show;
		/* Remember that this was asked for: the OSD check re-shows a
		 * region that is not shown whenever its producer pushes a
		 * frame, which would otherwise undo this on the next update. A
		 * text element survived only because rod stops rendering it
		 * when hidden, so nothing arrived to trigger the re-show; an
		 * image kept its content and came straight back. */
		reg->want_hidden = !show;
		pthread_mutex_unlock(&st->osd_lock);

		RSS_DEBUG("osd-show: stream %d %s %s", stream, region, show ? "on" : "off");
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "osd-position") == 0) {
		int stream = -1;
		char region[RVD_OSD_NAME_LEN] = "", pos[32] = "";
		rss_json_get_int(cmd_json, "stream", &stream);
		rss_json_get_str(cmd_json, "region", region, sizeof(region));
		rss_json_get_str(cmd_json, "pos", pos, sizeof(pos));

		if (stream < 0 || stream >= st->stream_count || !region[0] || !pos[0])
			return rss_ctrl_resp_error(resp, resp_size, "need stream, region, pos");

		pthread_mutex_lock(&st->osd_lock);

		char pos_key[64];
		snprintf(pos_key, sizeof(pos_key), "stream%d_%s_pos", stream, region);
		rss_config_set_str(st->cfg, "osd", pos_key, pos);
		rvd_osd_region_t *reg = rvd_osd_find_region(st, stream, region);
		if (!reg || reg->hal_handle < 0) {
			pthread_mutex_unlock(&st->osd_lock);
			RSS_DEBUG("osd-position: stream %d %s -> %s (saved, region pending)",
				  stream, region, pos);
			return rss_ctrl_resp_ok(resp, resp_size);
		}

		int stream_w = st->streams[stream].enc_cfg.width;
		int stream_h = st->streams[stream].enc_cfg.height;
		int x, y;
		rvd_osd_calc_position(stream_w, stream_h, (int)reg->width, (int)reg->height, pos,
				      &x, &y);
		rss_osd_region_t attr = {
			.type = RSS_OSD_PIC,
			.x = x,
			.y = y,
			.width = (int)reg->width,
			.height = (int)reg->height,
			.bitmap_data = reg->local_buf,
			.bitmap_fmt = RSS_PIXFMT_BGRA,
		};
		if (st->use_isp_osd && st->streams[stream].fs_chn % RVD_FS_PER_SENSOR == 0) {
			int sensor = st->streams[stream].sensor_idx;
			int chx = st->streams[stream].fs_chn % RVD_FS_PER_SENSOR;
			RSS_HAL_CALL(st->ops, isp_osd_set_region_attr, st->hal_ctx, sensor,
				     reg->hal_handle, chx, &attr);
		} else {
			RSS_HAL_CALL(st->ops, osd_set_region_attr, st->hal_ctx, reg->hal_handle,
				     &attr);
		}
		pthread_mutex_unlock(&st->osd_lock);

		RSS_DEBUG("osd-position: stream %d %s -> %s (%d,%d)", stream, reg->name, pos, x, y);
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	if (strcmp(cmd, "osd-restart") == 0) {
		int pool_kb = 0;
		int font_size = 0;
		rss_json_get_int(cmd_json, "pool_kb", &pool_kb);
		rss_json_get_int(cmd_json, "font_size", &font_size);

		/* Update font_size in running config so rvd_osd_init_stream
		 * calculates correct region dimensions on reinit. */
		if (font_size > 0) {
			rss_config_set_int(st->cfg, "osd", "font_size", font_size);
			RSS_INFO("osd-restart: font_size=%d", font_size);
		}

		RSS_INFO("osd-restart: stopping all streams (pool_kb=%d)", pool_kb);

		/* Extra streams come down first and are attached again once the
		 * base streams are back (rmem order, as at startup). */
		bool extras_off = extras_step_aside(st);

		/* Count video streams (non-JPEG) */
		int video_count = 0;
		int video_indices[RVD_MAX_STREAMS];
		int jpeg_indices[RVD_MAX_STREAMS];
		int jpeg_count_local = 0;
		for (int i = 0; i < st->stream_count; i++) {
			if (st->streams[i].is_jpeg)
				jpeg_indices[jpeg_count_local++] = i;
			else
				video_indices[video_count++] = i;
		}

		/* IVS: stop before streams (IVS is bound to sub-stream) */
		bool has_ivs = false;
		for (int j = 0; j < video_count; j++) {
			if (st->streams[video_indices[j]].fs_chn == st->ivs_fs_chn &&
			    atomic_load(&st->ivs_active)) {
				has_ivs = true;
				break;
			}
		}
		if (has_ivs)
			ivs_thread_stop(st);

		/* Stop all: JPEG first, then video (reverse of start order) */
		for (int j = jpeg_count_local - 1; j >= 0; j--)
			rvd_stream_stop(st, jpeg_indices[j]);
		for (int j = video_count - 1; j >= 0; j--)
			rvd_stream_stop(st, video_indices[j]);

		/* Deinit all: JPEG first (unregister from group before destroy) */
		for (int j = jpeg_count_local - 1; j >= 0; j--)
			rvd_stream_deinit(st, jpeg_indices[j]);
		for (int j = video_count - 1; j >= 0; j--)
			rvd_stream_deinit(st, video_indices[j]);
		/* IVS group stays alive (SDK limitation — can't recreate) */

		/* Store ROD's requested pool size so rvd_stream_init uses it */
		if (pool_kb > 0) {
			uint32_t new_pool = (uint32_t)pool_kb * 1024;
			st->osd_pool_override = new_pool;
			RSS_INFO("osd-restart: pool override %u KB", pool_kb);
			int ret = RSS_HAL_CALL(st->ops, osd_set_pool_size, st->hal_ctx, new_pool);
			RSS_INFO("osd-restart: osd_set_pool_size returned %d", ret);
		}

		if (has_ivs)
			atomic_store(&st->ivs_active, true);

		/* Reinit all: video first, then JPEG */
		bool init_ok[RVD_MAX_STREAMS] = {0};
		for (int j = 0; j < video_count; j++) {
			int ret = rvd_stream_init(st, video_indices[j]);
			if (ret != RSS_OK)
				RSS_ERROR("osd-restart: stream%d init failed: %d", video_indices[j],
					  ret);
			else
				init_ok[video_indices[j]] = true;
		}
		for (int j = 0; j < jpeg_count_local; j++) {
			int ret = rvd_stream_init(st, jpeg_indices[j]);
			if (ret != RSS_OK)
				RSS_WARN("osd-restart: jpeg stream%d init failed: %d",
					 jpeg_indices[j], ret);
			else
				init_ok[jpeg_indices[j]] = true;
		}

		/* Start all: video first, then JPEG (skip failed inits) */
		for (int j = 0; j < video_count; j++) {
			if (init_ok[video_indices[j]])
				rvd_stream_start(st, video_indices[j]);
		}
		for (int j = 0; j < jpeg_count_local; j++) {
			if (init_ok[jpeg_indices[j]])
				rvd_stream_start(st, jpeg_indices[j]);
		}

		/* IVS start + thread relaunch (after streams — SDK requires FS streaming) */
		if (has_ivs)
			ivs_thread_start(st);
		if (extras_off)
			rvd_extra_attach(st);

		RSS_INFO("osd-restart: complete");
		return rss_ctrl_resp_ok(resp, resp_size);
	}

	return 0;
}

/* ── Config and status commands ── */

static int handle_config_cmd(const char *cmd, const char *cmd_json, rvd_state_t *st, char *resp,
			     int resp_size)
{
	if (strcmp(cmd, "config-show") == 0) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *cfg = cJSON_AddObjectToObject(r, "config");
		cJSON *arr = cJSON_AddArrayToObject(cfg, "streams");
		for (int i = 0; i < st->stream_count; i++) {
			rvd_stream_t *s = &st->streams[i];
			uint32_t avg_br = 0;
			RSS_HAL_CALL(st->ops, enc_get_avg_bitrate, st->hal_ctx, s->chn, &avg_br);
			cJSON *item = cJSON_CreateObject();
			cJSON_AddNumberToObject(item, "chn", (double)s->chn);
			cJSON_AddNumberToObject(item, "w", (double)s->enc_cfg.width);
			cJSON_AddNumberToObject(item, "h", (double)s->enc_cfg.height);
			cJSON_AddNumberToObject(item, "codec", (double)s->enc_cfg.codec);
			cJSON_AddNumberToObject(item, "bitrate", (double)s->enc_cfg.bitrate);
			cJSON_AddNumberToObject(item, "avg_bitrate", (double)avg_br);
			cJSON_AddNumberToObject(item, "gop", (double)s->enc_cfg.gop_length);
			cJSON_AddNumberToObject(item, "fps", (double)s->enc_cfg.fps_num);
			cJSON_AddNumberToObject(item, "min_qp", (double)s->enc_cfg.min_qp);
			cJSON_AddNumberToObject(item, "max_qp", (double)s->enc_cfg.max_qp);
			cJSON_AddNumberToObject(item, "rc_mode", (double)s->enc_cfg.rc_mode);
			cJSON_AddNumberToObject(item, "profile", (double)s->enc_cfg.profile);
			/* Source-loss ledger: frames the encoder produced that
			 * never reached the ring, split by where they went
			 * missing. Only meaningful on streams that stamp a
			 * source counter (video; JPEG channels do not). */
			if (s->ring && !s->is_jpeg) {
				rss_ring_loss_t loss;
				rss_ring_get_loss(s->ring, &loss);
				cJSON_AddNumberToObject(item, "drop_source",
							(double)loss.drop_source);
				cJSON_AddNumberToObject(item, "drop_publish",
							(double)loss.drop_publish);
				cJSON_AddNumberToObject(item, "src_seq_resets",
							(double)loss.src_seq_resets);
			}
			cJSON_AddItemToArray(arr, item);
		}
		cJSON_AddStringToObject(cfg, "config_path", st->config_path);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "privacy") == 0) {
		char val_str[8];
		int channel = -1;
		rss_json_get_int(cmd_json, "channel", &channel);

		bool enable;
		if (rss_json_get_str(cmd_json, "value", val_str, sizeof(val_str)) == 0)
			enable = (strcmp(val_str, "on") == 0 || strcmp(val_str, "1") == 0);
		else if (channel >= 0 && channel < st->stream_count)
			enable = !st->privacy[channel];
		else
			enable = !st->privacy[0];

		rvd_osd_set_privacy(st, enable, channel);

		/* Mute/unmute audio to match privacy state */
		bool any_privacy = false;
		for (int i = 0; i < st->stream_count; i++) {
			if (!st->streams[i].is_jpeg && st->privacy[i])
				any_privacy = true;
		}
		char rad_resp[64];
		rss_ctrl_cmd(RSS_RUN_DIR "/rad.sock", any_privacy ? "mute" : "unmute", rad_resp,
			     sizeof(rad_resp), 1000);

		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *arr = cJSON_AddArrayToObject(r, "privacy");
		for (int i = 0; i < st->stream_count; i++) {
			if (st->streams[i].is_jpeg)
				continue;
			cJSON_AddItemToArray(arr,
					     cJSON_CreateString(st->privacy[i] ? "on" : "off"));
		}
		cJSON_AddBoolToObject(r, "audio_muted", any_privacy);
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	if (strcmp(cmd, "status") == 0) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *arr = cJSON_AddArrayToObject(r, "streams");
		for (int i = 0; i < st->stream_count; i++) {
			uint32_t avg_br = 0;
			RSS_HAL_CALL(st->ops, enc_get_avg_bitrate, st->hal_ctx, st->streams[i].chn,
				     &avg_br);
			cJSON *item = cJSON_CreateObject();
			cJSON_AddNumberToObject(item, "chn", (double)st->streams[i].chn);
			cJSON_AddNumberToObject(item, "w", (double)st->streams[i].enc_cfg.width);
			cJSON_AddNumberToObject(item, "h", (double)st->streams[i].enc_cfg.height);
			cJSON_AddNumberToObject(item, "codec",
						(double)st->streams[i].enc_cfg.codec);
			cJSON_AddNumberToObject(item, "bitrate",
						(double)st->streams[i].enc_cfg.bitrate);
			cJSON_AddNumberToObject(item, "avg_bitrate", (double)avg_br);
			cJSON_AddNumberToObject(item, "gop",
						(double)st->streams[i].enc_cfg.gop_length);
			cJSON_AddNumberToObject(item, "fps",
						(double)st->streams[i].enc_cfg.fps_num);
			if (!st->streams[i].is_jpeg && st->streams[i].ring_type[0]) {
				/* Lets a consumer find a stream by its ring, which
				 * stays put when an extra stream before it drops out
				 * and its index moves. */
				char ring[32];
				if (st->streams[i].sensor_idx == 0)
					rss_strlcpy(ring, st->streams[i].ring_type, sizeof(ring));
				else
					snprintf(ring, sizeof(ring), "s%d_%s",
						 st->streams[i].sensor_idx,
						 st->streams[i].ring_type);
				cJSON_AddStringToObject(item, "ring", ring);
				cJSON_AddStringToObject(item, "section", st->streams[i].cfg_sect);
				cJSON_AddBoolToObject(item, "on_demand", st->streams[i].on_demand);
			}
			cJSON_AddItemToArray(arr, item);
		}
		return rss_ctrl_resp_json(resp, resp_size, r);
	}

	return 0;
}

/* ── Main dispatch ── */

int rvd_ctrl_handler(const char *cmd_json, char *resp_buf, int resp_buf_size, void *userdata)
{
	rvd_state_t *st = userdata;
	int len;

	int rc =
		rss_ctrl_handle_common(cmd_json, resp_buf, resp_buf_size, st->cfg, st->config_path);
	if (rc >= 0)
		return rc;

	char cmd[64];
	if (rss_json_get_str(cmd_json, "cmd", cmd, sizeof(cmd)) != 0)
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "missing cmd");

	if ((len = handle_encoder_cmd(cmd, cmd_json, st, resp_buf, resp_buf_size)) > 0)
		return len;
	if ((len = handle_encoder_advanced_cmd(cmd, cmd_json, st, resp_buf, resp_buf_size)) > 0)
		return len;
	if ((len = handle_isp_cmd(cmd, cmd_json, st, resp_buf, resp_buf_size)) > 0)
		return len;
	if ((len = handle_ivs_cmd(cmd, cmd_json, st, resp_buf, resp_buf_size)) > 0)
		return len;
	if ((len = handle_pipeline_cmd(cmd, cmd_json, st, resp_buf, resp_buf_size)) > 0)
		return len;
	if ((len = handle_config_cmd(cmd, cmd_json, st, resp_buf, resp_buf_size)) > 0)
		return len;

	return rss_ctrl_resp_error(resp_buf, resp_buf_size, "unknown command");
}
