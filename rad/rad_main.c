/*
 * rad_main.c -- Raptor Audio Daemon
 *
 * Captures PCM audio from the ISP's audio input, encodes via pluggable
 * codec, and publishes to SHM ring buffer "audio".
 *
 * Supported codecs (config: [audio] codec):
 *   pcmu  — G.711 mu-law, 8kHz fixed (RTP PT 0)
 *   pcma  — G.711 A-law, 8kHz fixed (RTP PT 8)
 *   l16   — Uncompressed 16-bit PCM, any sample rate (RTP PT dynamic)
 *   aac   — AAC-LC via faac (compile with RAPTOR_AAC=1)
 *   opus  — Opus via libopus (compile with RAPTOR_OPUS=1)
 *
 * Optional extra outputs (config: [audio2] / [audio3] codec): the same
 * captured PCM feeds further encoders that publish to rings "audio2" /
 * "audio3", so consumers needing other codecs or bitrates (e.g. Opus for
 * live view, low-rate AAC-LC for recording) read them pre-encoded instead
 * of transcoding. On demand by default: encoded only while acquired.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>

#include <pthread.h>
#include <sys/select.h>

#include <raptor_hal.h>
#include <rss_ipc.h>
#include <rss_common.h>

#include "rad.h"
#include "rad_clock.h"
#include "rad_resync.h"

/* Synthetic audio clock: sample-count advance slewed toward
 * CLOCK_MONOTONIC. Control law and its history live in rad_clock.c. */

/* ── AO thread context (needed by ctrl handler for ao-enable/ao-disable) ── */

typedef struct {
	const rss_hal_ops_t *ops;
	rss_hal_ctx_t *hal_ctx;
	volatile sig_atomic_t *running;
	_Atomic bool stop;
	_Atomic int flush;
	_Atomic int rate_pending;
	_Atomic int sample_rate;
	/* ao-drain handshake: the ctrl handler requests, the AO thread
	 * executes (AO channel calls must come from the owning thread) */
	_Atomic int drain_requested;
	_Atomic uint64_t drain_target_seq;
	bool drain_done; /* guarded by drain_mtx */
	pthread_mutex_t drain_mtx;
	pthread_cond_t drain_cv;
} ao_thread_ctx_t;

static void *ao_playback_thread(void *arg);

/* ── Extra encoder outputs ([audio2], [audio3] → rings of the same name) ──
 *
 * Share the capture with the primary output: every PCM frame read for
 * "audio" is also handed to each configured extra encoder. Each is off
 * unless its section sets codec. Failures here are never fatal -- the
 * primary output carries on. Codec settings (bitrate, aac_profile,
 * opus_complexity) come from the output's own section; the sample rate
 * is the capture's. */

#define RAD_EXTRA_OUTPUTS 2

typedef struct {
	const char *name;	    /* ring name == config section */
	const rad_codec_ops_t *ops; /* NULL = inactive */
	rad_codec_ctx_t ctx;
	rss_ring_t *ring;
	uint8_t *buf;
	int buf_size;
	/* On demand (default): encode only while a consumer holds the ring
	 * (rss_ring_acquire), as rvd does for JPEG. Consumers of an
	 * on-demand output must acquire it. */
	bool on_demand;
	bool idle; /* no readers: encoder paused */
	int64_t last_reap_us;
	rss_config_t *cfg;
	int sample_rate;
} rad_out_t;

typedef struct {
	rad_out_t out[RAD_EXTRA_OUTPUTS];
} rad_extra_t;

static void out_stop(rad_out_t *o)
{
	if (o->ops && o->ops->deinit)
		o->ops->deinit(&o->ctx);
	o->ops = NULL;
	memset(&o->ctx, 0, sizeof(o->ctx));
	if (o->ring) {
		rss_ring_destroy(o->ring);
		o->ring = NULL;
	}
	free(o->buf);
	o->buf = NULL;
	o->buf_size = 0;
}

static void out_start(rad_out_t *o, rss_config_t *cfg, int sample_rate)
{
	const char *name = rss_config_get_str(cfg, o->name, "codec", "");
	if (!name[0] || strcmp(name, "none") == 0)
		return;

	const rad_codec_ops_t *ops = rad_codec_find(name);
	if (!ops) {
		RSS_WARN("%s: unknown codec '%s' (not built in?), disabled", o->name, name);
		return;
	}
	if ((ops->codec_id == RAD_CODEC_PCMU || ops->codec_id == RAD_CODEC_PCMA) &&
	    sample_rate != 8000) {
		RSS_WARN("%s: %s needs an 8000 Hz capture (have %d), disabled", o->name, name,
			 sample_rate);
		return;
	}

	memset(&o->ctx, 0, sizeof(o->ctx));
	o->ctx.codec_id = ops->codec_id;
	o->ctx.cfg_section = o->name;
	if (ops->init(&o->ctx, cfg, sample_rate) != 0) {
		RSS_WARN("%s: codec %s init failed, disabled", o->name, name);
		memset(&o->ctx, 0, sizeof(o->ctx));
		return;
	}
	o->ops = ops;

	int ring_data_size = (ops->codec_id == RAD_CODEC_L16) ? 256 * 1024 : 128 * 1024;
	o->ring = rss_ring_create(o->name, 32, ring_data_size);
	if (!o->ring) {
		RSS_WARN("%s: ring create failed, disabled", o->name);
		out_stop(o);
		return;
	}
	rss_ring_set_stream_info(o->ring, 0x10, ops->codec_id, (uint32_t)o->ctx.frame_samples, 0,
				 sample_rate, 1, o->ctx.aot, 0);
	o->ctx.ring = o->ring;

	o->buf_size = o->ctx.encode_buf_size;
	if (o->buf_size < sample_rate / 50 * 2)
		o->buf_size = sample_rate / 50 * 2;
	o->buf = malloc(o->buf_size);
	if (!o->buf) {
		RSS_WARN("%s: encode buffer alloc failed, disabled", o->name);
		out_stop(o);
		return;
	}

	o->cfg = cfg;
	o->sample_rate = sample_rate;
	o->on_demand = rss_config_get_bool(cfg, o->name, "on_demand", true);
	o->idle = o->on_demand;
	o->last_reap_us = rss_timestamp_us();

	RSS_INFO("%s: %s %d Hz -> ring %s%s", o->name, ops->name, sample_rate, o->name,
		 o->on_demand ? " (on demand)" : "");
}

/* Fresh encoder state for a resume: an AAC frame half-filled before the
 * pause would otherwise carry a stale first-sample timestamp. Same codec
 * and settings, so the ring's stream info stays valid. */
static bool out_reset_codec(rad_out_t *o)
{
	const rad_codec_ops_t *ops = o->ops;
	if (ops->deinit)
		ops->deinit(&o->ctx);
	memset(&o->ctx, 0, sizeof(o->ctx));
	o->ctx.codec_id = ops->codec_id;
	o->ctx.cfg_section = o->name;
	if (ops->init(&o->ctx, o->cfg, o->sample_rate) != 0) {
		o->ops = NULL;
		return false;
	}
	o->ctx.ring = o->ring;
	return true;
}

/* Returns true when the encoder should run for this chunk. */
static bool out_demand(rad_out_t *o)
{
	if (!o->on_demand)
		return true;

	int64_t now = rss_timestamp_us();
	if (now - o->last_reap_us >= 10000000) {
		uint32_t reaped = rss_ring_reap_dead_readers(o->ring);
		if (reaped)
			RSS_WARN("%s: reaped %u dead reader(s)", o->name, reaped);
		o->last_reap_us = now;
	}

	if (rss_ring_reader_count(o->ring) == 0) {
		if (!o->idle) {
			o->idle = true;
			RSS_DEBUG("%s: paused (no readers)", o->name);
		}
		return false;
	}
	if (o->idle) {
		if (!out_reset_codec(o)) {
			RSS_WARN("%s: codec re-init failed, disabled", o->name);
			out_stop(o);
			return false;
		}
		o->idle = false;
		RSS_DEBUG("%s: running (%u readers)", o->name, rss_ring_reader_count(o->ring));
	}
	return true;
}

static void out_encode(rad_out_t *o, const int16_t *pcm, int samples, int64_t ts)
{
	if (!o->ops || !out_demand(o))
		return;
	int n = o->ops->encode(&o->ctx, pcm, samples, o->buf, o->buf_size, ts);
	if (n > 0)
		rss_ring_publish(o->ring, o->buf, n, ts, o->ctx.codec_id, 0, RSS_SRC_SEQ_NONE);
}

static void extra_init(rad_extra_t *x)
{
	static const char *names[RAD_EXTRA_OUTPUTS] = {"audio2", "audio3"};
	memset(x, 0, sizeof(*x));
	for (int i = 0; i < RAD_EXTRA_OUTPUTS; i++)
		x->out[i].name = names[i];
}

static void extra_start(rad_extra_t *x, rss_config_t *cfg, int sample_rate)
{
	for (int i = 0; i < RAD_EXTRA_OUTPUTS; i++)
		out_start(&x->out[i], cfg, sample_rate);
}

static void extra_stop(rad_extra_t *x)
{
	for (int i = 0; i < RAD_EXTRA_OUTPUTS; i++)
		out_stop(&x->out[i]);
}

static void extra_encode(rad_extra_t *x, const int16_t *pcm, int samples, int64_t ts)
{
	for (int i = 0; i < RAD_EXTRA_OUTPUTS; i++)
		out_encode(&x->out[i], pcm, samples, ts);
}

/* status / config-show: "outputs": [{ring, codec, on_demand, running}] */
static void extra_json(const rad_extra_t *x, cJSON *parent)
{
	cJSON *arr = NULL;
	for (int i = 0; i < RAD_EXTRA_OUTPUTS; i++) {
		const rad_out_t *o = &x->out[i];
		if (!o->ops)
			continue;
		if (!arr)
			arr = cJSON_AddArrayToObject(parent, "outputs");
		cJSON *e = cJSON_CreateObject();
		cJSON_AddStringToObject(e, "ring", o->name);
		cJSON_AddStringToObject(e, "codec", o->ops->name);
		cJSON_AddBoolToObject(e, "on_demand", o->on_demand);
		cJSON_AddBoolToObject(e, "running", !o->idle);
		cJSON_AddItemToArray(arr, e);
	}
}

/* ── Control socket handler ── */

typedef struct {
	rss_config_t *cfg;
	const char *config_path;
	const rss_hal_ops_t *ops;
	rss_hal_ctx_t *hal_ctx;
	int ai_dev;
	rss_audio_input_t input_type;
	int volume;
	int gain;
	int sample_rate;
	int codec_id;
	const char *codec_str;
	bool ao_enabled;
	int ao_volume;
	int ao_gain;
	_Atomic int *ao_flush;
	_Atomic int *ao_rate_pending;
	_Atomic int *ao_sample_rate;
#ifdef RAPTOR_AUDIO_EFFECTS
	bool aec_enabled;
	bool ns_enabled;
	bool hpf_enabled;
	bool agc_enabled;
#endif
	bool muted;
	bool ao_muted;
	bool ai_disabled;
	/* AO thread lifecycle (for ao-disable/ao-enable) */
	ao_thread_ctx_t *ao_ctx;
	pthread_t *ao_tid;
	bool *ao_thread_started;
	/* Pipeline state — updated by ctrl handler on restart */
	rss_ring_t **ring;
	const rad_codec_ops_t **codec_ops;
	rad_codec_ctx_t *codec_ctx;
	uint8_t **encode_buf;
	int *encode_buf_size;
	rad_clock_t *synth_clock;
	rad_extra_t *extra;
} rad_ctrl_ctx_t;

static int rad_fmt_result(char *buf, int bufsz, int ret)
{
	if (ret == 0)
		return rss_ctrl_resp_ok(buf, bufsz);
	if (ret == RSS_ERR_NOTSUP)
		return rss_ctrl_resp_error(buf, bufsz, "not supported on this SoC");
	char reason[64];
	snprintf(reason, sizeof(reason), "failed (%d)", ret);
	return rss_ctrl_resp_error(buf, bufsz, reason);
}

static int rad_ctrl_handler(const char *cmd_json, char *resp_buf, int resp_buf_size, void *userdata)
{
	rad_ctrl_ctx_t *ctx = userdata;
	int val;

	int rc = rss_ctrl_handle_common(cmd_json, resp_buf, resp_buf_size, ctx->cfg,
					ctx->config_path);
	if (rc >= 0)
		return rc;

	char cmd[64];
	if (rss_json_get_str(cmd_json, "cmd", cmd, sizeof(cmd)) != 0)
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "missing cmd");

	if (strcmp(cmd, "set-volume") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {
			int ret = RSS_HAL_CALL(ctx->ops, audio_set_volume, ctx->hal_ctx,
					       ctx->ai_dev, 0, val);
			if (ret == 0) {
				ctx->volume = val;
				rss_config_set_int(ctx->cfg, "audio", "volume", val);
			}
			return rad_fmt_result(resp_buf, resp_buf_size, ret);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value");
	}

	if (strcmp(cmd, "set-gain") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {
			int ret = RSS_HAL_CALL(ctx->ops, audio_set_gain, ctx->hal_ctx, ctx->ai_dev,
					       0, val);
			if (ret == 0) {
				ctx->gain = val;
				rss_config_set_int(ctx->cfg, "audio", "gain", val);
			}
			return rad_fmt_result(resp_buf, resp_buf_size, ret);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value");
	}

	if (strcmp(cmd, "set-alc-gain") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {
			int ret = RSS_HAL_CALL(ctx->ops, audio_set_alc_gain, ctx->hal_ctx,
					       ctx->ai_dev, 0, val);
			if (ret == 0) {
				rss_config_set_int(ctx->cfg, "audio", "alc_gain", val);
				return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
			}
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   ret == RSS_ERR_NOTSUP
							   ? "not supported on this platform"
							   : "failed");
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value 0-7");
	}

	if (strcmp(cmd, "mute") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		int ret = RSS_HAL_CALL(ctx->ops, audio_set_mute, ctx->hal_ctx, ctx->ai_dev, 0, 1);
		if (ret == 0)
			ctx->muted = true;
		return rad_fmt_result(resp_buf, resp_buf_size, ret);
	}

	if (strcmp(cmd, "unmute") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		int ret = RSS_HAL_CALL(ctx->ops, audio_set_mute, ctx->hal_ctx, ctx->ai_dev, 0, 0);
		if (ret == 0)
			ctx->muted = false;
		return rad_fmt_result(resp_buf, resp_buf_size, ret);
	}

#ifdef RAPTOR_AUDIO_EFFECTS
	if (strcmp(cmd, "set-ns") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		int level = RSS_NS_MODERATE;
		rss_json_get_int(cmd_json, "level", &level);
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {
			int ret = RSS_OK;
			if (val && !ctx->ns_enabled) {
				if (level < RSS_NS_LOW || level > RSS_NS_VERYHIGH)
					level = RSS_NS_MODERATE;
				ret = RSS_HAL_CALL(ctx->ops, audio_enable_ns, ctx->hal_ctx,
						   (rss_ns_level_t)level);
			} else if (!val && ctx->ns_enabled) {
				ret = RSS_HAL_CALL(ctx->ops, audio_disable_ns, ctx->hal_ctx);
			}
			if (ret == RSS_OK)
				ctx->ns_enabled = !!val;
			if (ret == RSS_ERR_NOTSUP)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "not supported on this SoC");
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", ret == RSS_OK ? "ok" : "error");
			cJSON_AddBoolToObject(r, "ns", ctx->ns_enabled);
			return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value (0/1)");
	}

	if (strcmp(cmd, "set-hpf") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {
			int ret = RSS_OK;
			if (val && !ctx->hpf_enabled)
				ret = RSS_HAL_CALL(ctx->ops, audio_enable_hpf, ctx->hal_ctx);
			else if (!val && ctx->hpf_enabled)
				ret = RSS_HAL_CALL(ctx->ops, audio_disable_hpf, ctx->hal_ctx);
			if (ret == RSS_OK)
				ctx->hpf_enabled = !!val;
			if (ret == RSS_ERR_NOTSUP)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "not supported on this SoC");
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", ret == RSS_OK ? "ok" : "error");
			cJSON_AddBoolToObject(r, "hpf", ctx->hpf_enabled);
			return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value (0/1)");
	}

	if (strcmp(cmd, "set-agc") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		if (rss_json_get_int(cmd_json, "value", &val) == 0) {
			int ret = RSS_OK;
			if (val) {
				int target = 10, compression = 0;
				rss_json_get_int(cmd_json, "target", &target);
				rss_json_get_int(cmd_json, "compression", &compression);
				rss_agc_config_t agc_cfg = {
					.target_level_dbfs = target,
					.compression_gain_db = compression,
				};
				ret = RSS_HAL_CALL(ctx->ops, audio_enable_agc, ctx->hal_ctx,
						   &agc_cfg);
			} else if (ctx->agc_enabled) {
				ret = RSS_HAL_CALL(ctx->ops, audio_disable_agc, ctx->hal_ctx);
			}
			if (ret == RSS_OK)
				ctx->agc_enabled = !!val;
			if (ret == RSS_ERR_NOTSUP)
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "not supported on this SoC");
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "status", ret == RSS_OK ? "ok" : "error");
			cJSON_AddBoolToObject(r, "agc", ctx->agc_enabled);
			return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value (0/1)");
	}
#endif /* RAPTOR_AUDIO_EFFECTS */

	/* ── Audio input enable/disable ── */

	if (strcmp(cmd, "ai-disable") == 0) {
		if (ctx->ai_disabled)
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);

		/* Tear down codec */
		if (*ctx->codec_ops && (*ctx->codec_ops)->deinit)
			(*ctx->codec_ops)->deinit(ctx->codec_ctx);
		memset(ctx->codec_ctx, 0, sizeof(*ctx->codec_ctx));
		*ctx->codec_ops = NULL;

		/* Destroy ring */
		if (*ctx->ring) {
			rss_ring_destroy(*ctx->ring);
			*ctx->ring = NULL;
		}
		extra_stop(ctx->extra);

		/* Deinit HAL audio input */
		RSS_HAL_CALL(ctx->ops, audio_deinit, ctx->hal_ctx);

		ctx->ai_disabled = true;
		RSS_INFO("audio input disabled");
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "ai-enable") == 0) {
		if (!ctx->ai_disabled)
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);

		/* Reinit HAL audio input */
		rss_audio_config_t audio_cfg = {
			.sample_rate = ctx->sample_rate,
			.samples_per_frame = ctx->sample_rate / 50,
			.chn_count = 1,
			.frame_depth = 20,
			.ai_vol = ctx->volume,
			.ai_gain = ctx->gain,
			.input_type = ctx->input_type,
			.dmic_count = rss_config_get_int(ctx->cfg, "audio", "dmic_count", 1),
			.dmic_aec_id = rss_config_get_int(ctx->cfg, "audio", "dmic_aec_id", 0),
		};
		int ret = RSS_HAL_CALL(ctx->ops, audio_init, ctx->hal_ctx, &audio_cfg);
		if (ret != RSS_OK)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "audio_init failed");

		RSS_HAL_CALL(ctx->ops, audio_set_volume, ctx->hal_ctx, ctx->ai_dev, 0, ctx->volume);
		RSS_HAL_CALL(ctx->ops, audio_set_gain, ctx->hal_ctx, ctx->ai_dev, 0, ctx->gain);

		/* Re-apply audio effects */
#ifdef RAPTOR_AUDIO_EFFECTS
		if (ctx->ns_enabled) {
			int ns_level =
				rss_config_get_int(ctx->cfg, "audio", "ns_level", RSS_NS_MODERATE);
			RSS_HAL_CALL(ctx->ops, audio_enable_ns, ctx->hal_ctx,
				     (rss_ns_level_t)ns_level);
		}
		if (ctx->hpf_enabled)
			RSS_HAL_CALL(ctx->ops, audio_enable_hpf, ctx->hal_ctx);
		if (ctx->agc_enabled) {
			rss_agc_config_t agc_cfg = {
				.target_level_dbfs = rss_config_get_int(ctx->cfg, "audio",
									"agc_target_dbfs", 10),
				.compression_gain_db = rss_config_get_int(ctx->cfg, "audio",
									  "agc_compression_db", 0),
			};
			RSS_HAL_CALL(ctx->ops, audio_enable_agc, ctx->hal_ctx, &agc_cfg);
		}
		if (ctx->aec_enabled && ctx->ao_enabled)
			RSS_HAL_CALL(ctx->ops, audio_enable_aec, ctx->hal_ctx, ctx->ai_dev, 0, 0,
				     0);
#endif

		/* Reinit codec */
		const rad_codec_ops_t *ops = rad_codec_find(ctx->codec_str);
		if (!ops)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "codec not found");

		ctx->codec_ctx->codec_id = ctx->codec_id;
		if (ops->init(ctx->codec_ctx, ctx->cfg, ctx->sample_rate) != 0) {
			memset(ctx->codec_ctx, 0, sizeof(*ctx->codec_ctx));
			RSS_HAL_CALL(ctx->ops, audio_deinit, ctx->hal_ctx);
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "codec init failed");
		}
		*ctx->codec_ops = ops;

		/* Recreate ring */
		int ring_data_size = (ctx->codec_id == RAD_CODEC_L16) ? 256 * 1024 : 128 * 1024;
		*ctx->ring = rss_ring_create("audio", 32, ring_data_size);
		if (!*ctx->ring) {
			*ctx->ring = rss_ring_create("audio", 32, 128 * 1024);
		}
		if (!*ctx->ring) {
			if (*ctx->codec_ops && (*ctx->codec_ops)->deinit)
				(*ctx->codec_ops)->deinit(ctx->codec_ctx);
			memset(ctx->codec_ctx, 0, sizeof(*ctx->codec_ctx));
			*ctx->codec_ops = NULL;
			RSS_HAL_CALL(ctx->ops, audio_deinit, ctx->hal_ctx);
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ring create failed");
		}
		rss_ring_set_stream_info(*ctx->ring, 0x10, ctx->codec_id,
					 (uint32_t)ctx->codec_ctx->frame_samples, 0,
					 ctx->sample_rate, 1, ctx->codec_ctx->aot, 0);
		ctx->codec_ctx->ring = *ctx->ring;
		extra_start(ctx->extra, ctx->cfg, ctx->sample_rate);

		ctx->ai_disabled = false;
		rad_clock_init(ctx->synth_clock, rss_timestamp_us());
		RSS_INFO("audio input enabled: %s %d Hz", ctx->codec_str, ctx->sample_rate);
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "ao-set-volume") == 0) {
		if (rss_json_get_int(cmd_json, "value", &val) == 0 && ctx->ao_enabled) {
			RSS_HAL_CALL(ctx->ops, ao_set_volume, ctx->hal_ctx, val);
			ctx->ao_volume = val;
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size,
					   ctx->ao_enabled ? "need value" : "ao disabled");
	}

	if (strcmp(cmd, "ao-set-gain") == 0) {
		if (rss_json_get_int(cmd_json, "value", &val) == 0 && ctx->ao_enabled) {
			RSS_HAL_CALL(ctx->ops, ao_set_gain, ctx->hal_ctx, val);
			ctx->ao_gain = val;
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
		}
		return rss_ctrl_resp_error(resp_buf, resp_buf_size,
					   ctx->ao_enabled ? "need value" : "ao disabled");
	}

	if (strcmp(cmd, "ao-mute") == 0) {
		if (!ctx->ao_enabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ao disabled");
		int ret = RSS_HAL_CALL(ctx->ops, ao_soft_mute, ctx->hal_ctx, 0, 0);
		if (ret == 0)
			ctx->ao_muted = true;
		return rad_fmt_result(resp_buf, resp_buf_size, ret);
	}

	if (strcmp(cmd, "ao-unmute") == 0) {
		if (!ctx->ao_enabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ao disabled");
		int ret = RSS_HAL_CALL(ctx->ops, ao_soft_unmute, ctx->hal_ctx, 0, 0);
		if (ret == 0)
			ctx->ao_muted = false;
		return rad_fmt_result(resp_buf, resp_buf_size, ret);
	}

	if (strcmp(cmd, "ao-flush") == 0) {
		if (ctx->ao_flush)
			atomic_store(ctx->ao_flush, 1);
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "ao-drain") == 0) {
		if (!ctx->ao_enabled)
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);

		/* Snapshot how far the producer has published; the AO thread
		 * drains once it has consumed (and played) up to that point. */
		uint64_t target = 0;
		rss_ring_t *speaker = rss_ring_open("speaker");
		if (speaker) {
			const rss_ring_header_t *shdr = rss_ring_get_header(speaker);
			target = atomic_load(&shdr->write_seq);
			rss_ring_close(speaker);
		}

		ao_thread_ctx_t *ao = ctx->ao_ctx;
		pthread_mutex_lock(&ao->drain_mtx);
		ao->drain_done = false;
		atomic_store(&ao->drain_target_seq, target);
		atomic_store(&ao->drain_requested, 1);

		/* Hard 3s cap keeps this under the 5s default ctrl timeout */
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 3;
		int rc = 0;
		while (!ao->drain_done && rc != ETIMEDOUT)
			rc = pthread_cond_timedwait(&ao->drain_cv, &ao->drain_mtx, &deadline);
		bool done = ao->drain_done;
		if (!done)
			atomic_store(&ao->drain_requested, 0);
		pthread_mutex_unlock(&ao->drain_mtx);

		if (!done)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "drain timeout");
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "ao-set-sample-rate") == 0) {
		if (!ctx->ao_enabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ao disabled");
		if (rss_json_get_int(cmd_json, "value", &val) != 0 || val <= 0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value");
		rss_config_set_int(ctx->cfg, "audio", "ao_sample_rate", val);
		atomic_store(ctx->ao_rate_pending, val);
		atomic_store(ctx->ao_flush, 1);
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	/* ── Audio output enable/disable ── */

	if (strcmp(cmd, "ao-disable") == 0) {
		if (!ctx->ao_enabled)
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);

#ifdef RAPTOR_AUDIO_EFFECTS
		if (ctx->aec_enabled) {
			RSS_HAL_CALL(ctx->ops, audio_disable_aec, ctx->hal_ctx);
			ctx->aec_enabled = false;
			rss_config_set_bool(ctx->cfg, "audio", "aec_enabled", false);
			RSS_INFO("AEC disabled (ao going down)");
		}
#endif
		/* Signal AO thread to stop and wait */
		atomic_store(&ctx->ao_ctx->stop, true);
		pthread_join(*ctx->ao_tid, NULL);
		*ctx->ao_thread_started = false;

		RSS_HAL_CALL(ctx->ops, ao_deinit, ctx->hal_ctx);
		ctx->ao_enabled = false;
		ctx->ao_flush = NULL;
		ctx->ao_rate_pending = NULL;
		ctx->ao_sample_rate = NULL;
		rss_config_set_bool(ctx->cfg, "audio", "ao_enabled", false);
		RSS_INFO("audio output disabled");
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "ao-enable") == 0) {
		if (ctx->ao_enabled)
			return rss_ctrl_resp_ok(resp_buf, resp_buf_size);

		int ao_rate =
			rss_config_get_int(ctx->cfg, "audio", "ao_sample_rate", ctx->sample_rate);
		rss_audio_config_t ao_cfg = {
			.sample_rate = ao_rate,
			.samples_per_frame = ao_rate / 50,
			.chn_count = 1,
			.frame_depth = 20,
		};
		int ret = RSS_HAL_CALL(ctx->ops, ao_init, ctx->hal_ctx, &ao_cfg);
		if (ret != RSS_OK)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ao_init failed");

		RSS_HAL_CALL(ctx->ops, ao_set_volume, ctx->hal_ctx, ctx->ao_volume);
		RSS_HAL_CALL(ctx->ops, ao_set_gain, ctx->hal_ctx, ctx->ao_gain);

		/* Reset and start AO thread */
		atomic_store(&ctx->ao_ctx->stop, false);
		atomic_store(&ctx->ao_ctx->flush, 0);
		atomic_store(&ctx->ao_ctx->rate_pending, 0);
		atomic_store(&ctx->ao_ctx->sample_rate, ao_rate);
		atomic_store(&ctx->ao_ctx->drain_requested, 0);

		if (pthread_create(ctx->ao_tid, NULL, ao_playback_thread, ctx->ao_ctx) != 0) {
			RSS_HAL_CALL(ctx->ops, ao_deinit, ctx->hal_ctx);
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "thread create failed");
		}
		*ctx->ao_thread_started = true;
		ctx->ao_enabled = true;
		ctx->ao_flush = &ctx->ao_ctx->flush;
		ctx->ao_rate_pending = &ctx->ao_ctx->rate_pending;
		ctx->ao_sample_rate = &ctx->ao_ctx->sample_rate;
		ctx->ao_muted = false;
		rss_config_set_bool(ctx->cfg, "audio", "ao_enabled", true);
		RSS_INFO("audio output enabled: %d Hz", ao_rate);
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

#ifdef RAPTOR_AUDIO_EFFECTS
	if (strcmp(cmd, "set-aec") == 0) {
		if (rss_json_get_int(cmd_json, "value", &val) != 0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value (0/1)");
		if (ctx->ai_disabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");
		if (!ctx->ao_enabled)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ao disabled");
		int ret = RSS_OK;
		if (val && !ctx->aec_enabled) {
			ret = RSS_HAL_CALL(ctx->ops, audio_enable_aec, ctx->hal_ctx, ctx->ai_dev, 0,
					   0, 0);
			if (ret == RSS_OK) {
				ctx->aec_enabled = true;
				rss_config_set_bool(ctx->cfg, "audio", "aec_enabled", true);
				RSS_INFO("AEC enabled");
			}
		} else if (!val && ctx->aec_enabled) {
			ret = RSS_HAL_CALL(ctx->ops, audio_disable_aec, ctx->hal_ctx);
			if (ret == RSS_OK) {
				ctx->aec_enabled = false;
				rss_config_set_bool(ctx->cfg, "audio", "aec_enabled", false);
				RSS_INFO("AEC disabled");
			}
		}
		return rad_fmt_result(resp_buf, resp_buf_size, ret);
	}
#endif

	/* ── Input sample rate change (validates, then falls through to restart) ── */

	if (ctx->ai_disabled &&
	    (strcmp(cmd, "set-sample-rate") == 0 || strcmp(cmd, "set-codec") == 0 ||
	     strcmp(cmd, "audio-restart") == 0))
		return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ai disabled");

	int requested_sample_rate = 0;
	if (strcmp(cmd, "set-sample-rate") == 0) {
		if (rss_json_get_int(cmd_json, "value", &val) != 0 || val <= 0)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "need value");
		if (ctx->codec_id == RAD_CODEC_PCMU || ctx->codec_id == RAD_CODEC_PCMA)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   "G.711 is fixed at 8000 Hz");
		requested_sample_rate = val;
	}

	/* ── Audio pipeline restart (codec/sample-rate change) ── */

	if (strcmp(cmd, "set-codec") == 0 || strcmp(cmd, "audio-restart") == 0 ||
	    strcmp(cmd, "set-sample-rate") == 0) {
		char new_codec_str[16] = "";
		rss_json_get_str(cmd_json, "value", new_codec_str, sizeof(new_codec_str));

		/* If no codec specified, restart with current codec */
		const char *target_codec = new_codec_str[0] ? new_codec_str : ctx->codec_str;

		const rad_codec_ops_t *new_ops = rad_codec_find(target_codec);
		if (!new_ops) {
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "unknown codec");
		}

		int new_codec_id = new_ops->codec_id;
		int new_sample_rate = ctx->sample_rate;

		/* G.711 forces 8kHz; other codecs use requested or configured rate */
		if (new_codec_id == RAD_CODEC_PCMU || new_codec_id == RAD_CODEC_PCMA)
			new_sample_rate = 8000;
		else if (requested_sample_rate > 0)
			new_sample_rate = requested_sample_rate;
		else
			new_sample_rate =
				rss_config_get_int(ctx->cfg, "audio", "sample_rate", 16000);

		/* Save old state for rollback */
		const rad_codec_ops_t *old_ops = *ctx->codec_ops;
		const char *old_codec_str = ctx->codec_str;
		int old_codec_id = ctx->codec_id;
		int old_sample_rate = ctx->sample_rate;

		RSS_INFO("audio-restart: %s %dHz → %s %dHz", ctx->codec_str, ctx->sample_rate,
			 target_codec, new_sample_rate);

		/* 1. Tear down codec */
		if (*ctx->codec_ops && (*ctx->codec_ops)->deinit)
			(*ctx->codec_ops)->deinit(ctx->codec_ctx);
		memset(ctx->codec_ctx, 0, sizeof(*ctx->codec_ctx));

		/* 2. Destroy rings (consumers will detect and reconnect) */
		if (*ctx->ring) {
			rss_ring_destroy(*ctx->ring);
			*ctx->ring = NULL;
		}
		extra_stop(ctx->extra);

		/* 3. Reinit HAL audio (sample rate may have changed) */
		RSS_HAL_CALL(ctx->ops, audio_deinit, ctx->hal_ctx);

		rss_audio_config_t audio_cfg = {
			.sample_rate = new_sample_rate,
			.samples_per_frame = new_sample_rate / 50,
			.chn_count = 1,
			.frame_depth = 20,
			.ai_vol = ctx->volume,
			.ai_gain = ctx->gain,
			.input_type = ctx->input_type,
			.dmic_count = rss_config_get_int(ctx->cfg, "audio", "dmic_count", 1),
			.dmic_aec_id = rss_config_get_int(ctx->cfg, "audio", "dmic_aec_id", 0),
		};
		int ret = RSS_HAL_CALL(ctx->ops, audio_init, ctx->hal_ctx, &audio_cfg);
		if (ret != RSS_OK) {
			RSS_ERROR("audio-restart: audio_init at %dHz failed: %d, restoring %dHz",
				  new_sample_rate, ret, old_sample_rate);
			audio_cfg.sample_rate = old_sample_rate;
			audio_cfg.samples_per_frame = old_sample_rate / 50;
			ret = RSS_HAL_CALL(ctx->ops, audio_init, ctx->hal_ctx, &audio_cfg);
			if (ret != RSS_OK)
				RSS_FATAL("audio-restart: HAL restore at %dHz also failed: %d",
					  old_sample_rate, ret);
			*ctx->codec_ops = NULL;
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "audio_init failed");
		}

		RSS_HAL_CALL(ctx->ops, audio_set_volume, ctx->hal_ctx, ctx->ai_dev, 0, ctx->volume);
		RSS_HAL_CALL(ctx->ops, audio_set_gain, ctx->hal_ctx, ctx->ai_dev, 0, ctx->gain);

		/* 4. Re-apply audio effects */
#ifdef RAPTOR_AUDIO_EFFECTS
		if (ctx->ns_enabled) {
			int ns_level =
				rss_config_get_int(ctx->cfg, "audio", "ns_level", RSS_NS_MODERATE);
			RSS_HAL_CALL(ctx->ops, audio_enable_ns, ctx->hal_ctx,
				     (rss_ns_level_t)ns_level);
		}
		if (ctx->hpf_enabled)
			RSS_HAL_CALL(ctx->ops, audio_enable_hpf, ctx->hal_ctx);
		if (ctx->agc_enabled) {
			rss_agc_config_t agc_cfg = {
				.target_level_dbfs = rss_config_get_int(ctx->cfg, "audio",
									"agc_target_dbfs", 10),
				.compression_gain_db = rss_config_get_int(ctx->cfg, "audio",
									  "agc_compression_db", 0),
			};
			RSS_HAL_CALL(ctx->ops, audio_enable_agc, ctx->hal_ctx, &agc_cfg);
		}
		if (ctx->aec_enabled && ctx->ao_enabled)
			RSS_HAL_CALL(ctx->ops, audio_enable_aec, ctx->hal_ctx, ctx->ai_dev, 0, 0,
				     0);
#endif

		/* 5. Init new codec — restore old on failure */
		bool codec_switched = true;
		ctx->codec_ctx->codec_id = new_codec_id;
		if (new_ops->init(ctx->codec_ctx, ctx->cfg, new_sample_rate) != 0) {
			RSS_ERROR("audio-restart: codec %s init failed, restoring %s", target_codec,
				  old_codec_str);

			/* Restore HAL to old sample rate before restoring codec */
			if (new_sample_rate != old_sample_rate) {
				RSS_HAL_CALL(ctx->ops, audio_deinit, ctx->hal_ctx);
				rss_audio_config_t restore_cfg = {
					.sample_rate = old_sample_rate,
					.samples_per_frame = old_sample_rate / 50,
					.chn_count = 1,
					.frame_depth = 20,
					.ai_vol = ctx->volume,
					.ai_gain = ctx->gain,
					.input_type = ctx->input_type,
				};
				if (RSS_HAL_CALL(ctx->ops, audio_init, ctx->hal_ctx,
						 &restore_cfg) != RSS_OK) {
					RSS_FATAL("audio-restart: HAL restore to %dHz failed",
						  old_sample_rate);
					*ctx->codec_ops = NULL;
					return rss_ctrl_resp_error(
						resp_buf, resp_buf_size,
						"HAL restore failed, audio disabled");
				}
				RSS_HAL_CALL(ctx->ops, audio_set_volume, ctx->hal_ctx, ctx->ai_dev,
					     0, ctx->volume);
				RSS_HAL_CALL(ctx->ops, audio_set_gain, ctx->hal_ctx, ctx->ai_dev, 0,
					     ctx->gain);
			}

			memset(ctx->codec_ctx, 0, sizeof(*ctx->codec_ctx));
			ctx->codec_ctx->codec_id = old_codec_id;
			if (old_ops->init(ctx->codec_ctx, ctx->cfg, old_sample_rate) != 0) {
				RSS_FATAL("audio-restart: old codec %s restore also failed",
					  old_codec_str);
				*ctx->codec_ops = NULL;
				return rss_ctrl_resp_error(resp_buf, resp_buf_size,
							   "codec init failed, audio disabled");
			}
			new_ops = old_ops;
			new_codec_id = old_codec_id;
			new_sample_rate = old_sample_rate;
			codec_switched = false;
		}

		/* Update ops immediately so early-return paths don't leave
		 * codec_ctx->priv typed for the new codec with old ops. */
		*ctx->codec_ops = new_ops;
		ctx->codec_id = new_codec_id;
		ctx->codec_str = new_ops->name;
		ctx->sample_rate = new_sample_rate;

		/* 6. Create new ring */
		int ring_data_size = (new_codec_id == RAD_CODEC_L16) ? 256 * 1024 : 128 * 1024;
		*ctx->ring = rss_ring_create("audio", 32, ring_data_size);
		if (!*ctx->ring) {
			RSS_ERROR("audio-restart: ring create failed, retrying with 128KB");
			*ctx->ring = rss_ring_create("audio", 32, 128 * 1024);
		}
		if (!*ctx->ring) {
			RSS_FATAL("audio-restart: ring create failed");
			return rss_ctrl_resp_error(resp_buf, resp_buf_size, "ring create failed");
		}
		rss_ring_set_stream_info(*ctx->ring, 0x10, new_codec_id,
					 (uint32_t)ctx->codec_ctx->frame_samples, 0,
					 new_sample_rate, 1, ctx->codec_ctx->aot, 0);
		ctx->codec_ctx->ring = *ctx->ring;

		/* 7. Resize encode buffer if needed */
		int new_buf_size = ctx->codec_ctx->encode_buf_size;
		if (new_buf_size < new_sample_rate / 50 * 2)
			new_buf_size = new_sample_rate / 50 * 2;
		if (new_buf_size > *ctx->encode_buf_size) {
			uint8_t *new_buf = malloc(new_buf_size);
			if (!new_buf) {
				RSS_ERROR("audio-restart: encode buf alloc failed");
				return rss_ctrl_resp_error(resp_buf, resp_buf_size, "alloc failed");
			}
			free(*ctx->encode_buf);
			*ctx->encode_buf = new_buf;
			*ctx->encode_buf_size = new_buf_size;
		}

		/* 7b. Second output follows the (possibly new) capture rate */
		extra_start(ctx->extra, ctx->cfg, new_sample_rate);

		/* 8. Persist config only after successful switch */
		if (codec_switched)
			rss_config_set_str(ctx->cfg, "audio", "codec", target_codec);
		if (requested_sample_rate > 0)
			rss_config_set_int(ctx->cfg, "audio", "sample_rate", new_sample_rate);

		RSS_INFO("audio-restart: %s %dHz ready", new_ops->name, new_sample_rate);
		if (!codec_switched)
			return rss_ctrl_resp_error(resp_buf, resp_buf_size,
						   "codec init failed, restored old codec");
		return rss_ctrl_resp_ok(resp_buf, resp_buf_size);
	}

	if (strcmp(cmd, "config-show") == 0) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON *config = cJSON_AddObjectToObject(r, "config");
		cJSON_AddStringToObject(config, "codec", ctx->codec_str);
		extra_json(ctx->extra, config);
		cJSON_AddNumberToObject(config, "sample_rate", ctx->sample_rate);
		cJSON_AddNumberToObject(config, "volume", ctx->volume);
		cJSON_AddNumberToObject(config, "gain", ctx->gain);
		cJSON_AddNumberToObject(config, "device", ctx->ai_dev);
		if (ctx->ao_enabled && ctx->ao_sample_rate)
			cJSON_AddNumberToObject(config, "ao_sample_rate",
						atomic_load(ctx->ao_sample_rate));
		cJSON_AddStringToObject(config, "config_path", ctx->config_path);
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	if (strcmp(cmd, "status") == 0) {
		cJSON *r = cJSON_CreateObject();
		cJSON_AddStringToObject(r, "status", "ok");
		cJSON_AddBoolToObject(r, "ai_enabled", !ctx->ai_disabled);
		cJSON_AddStringToObject(r, "codec", ctx->codec_str);
		extra_json(ctx->extra, r);
		cJSON_AddNumberToObject(r, "sample_rate", ctx->sample_rate);
		cJSON_AddNumberToObject(r, "volume", ctx->volume);
		cJSON_AddNumberToObject(r, "gain", ctx->gain);
		cJSON_AddBoolToObject(r, "muted", ctx->muted);
		cJSON_AddBoolToObject(r, "ao_enabled", ctx->ao_enabled);
		if (ctx->ao_enabled) {
			cJSON_AddNumberToObject(r, "ao_volume", ctx->ao_volume);
			cJSON_AddNumberToObject(r, "ao_gain", ctx->ao_gain);
			if (ctx->ao_sample_rate)
				cJSON_AddNumberToObject(r, "ao_sample_rate",
							atomic_load(ctx->ao_sample_rate));
			cJSON_AddBoolToObject(r, "ao_muted", ctx->ao_muted);
#ifdef RAPTOR_AUDIO_EFFECTS
			cJSON_AddBoolToObject(r, "aec", ctx->aec_enabled);
#endif
		}
#ifdef RAPTOR_AUDIO_EFFECTS
		cJSON_AddBoolToObject(r, "ns", ctx->ns_enabled);
		cJSON_AddBoolToObject(r, "hpf", ctx->hpf_enabled);
		cJSON_AddBoolToObject(r, "agc", ctx->agc_enabled);
#endif
		return rss_ctrl_resp_json(resp_buf, resp_buf_size, r);
	}

	return rss_ctrl_resp_error(resp_buf, resp_buf_size, "unknown command");
}

/* ── AO playback thread: reads from speaker ring, sends to hardware ── */

static void ao_apply_rate_change(ao_thread_ctx_t *ctx)
{
	int pending_rate = atomic_exchange(&ctx->rate_pending, 0);
	if (pending_rate <= 0)
		return;

	RSS_HAL_CALL(ctx->ops, ao_deinit, ctx->hal_ctx);
	rss_audio_config_t ao_cfg = {
		.sample_rate = pending_rate,
		.samples_per_frame = pending_rate / 50,
		.chn_count = 1,
		.frame_depth = 20,
	};
	int ret = RSS_HAL_CALL(ctx->ops, ao_init, ctx->hal_ctx, &ao_cfg);
	if (ret == RSS_OK) {
		atomic_store(&ctx->sample_rate, pending_rate);
		RSS_INFO("ao: sample rate changed to %d Hz", pending_rate);
	} else {
		int old_rate = atomic_load(&ctx->sample_rate);
		RSS_ERROR("ao: rate change to %d failed (%d), restoring %d", pending_rate, ret,
			  old_rate);
		ao_cfg.sample_rate = old_rate;
		ao_cfg.samples_per_frame = old_rate / 50;
		RSS_HAL_CALL(ctx->ops, ao_init, ctx->hal_ctx, &ao_cfg);
	}
}

/* Complete a pending ao-drain once the ring is consumed up to the target.
 * ao_flush_buf blocks until the hardware has played everything queued, so
 * it must run here, in the thread that owns the AO channel. */
static void ao_check_drain(ao_thread_ctx_t *ctx, bool ring_attached, uint64_t read_seq)
{
	if (!atomic_load(&ctx->drain_requested))
		return;
	if (ring_attached && read_seq < atomic_load(&ctx->drain_target_seq))
		return;

	int ret = RSS_HAL_CALL(ctx->ops, ao_flush_buf, ctx->hal_ctx);
	if (ret != 0)
		RSS_DEBUG("ao_flush_buf: %d", ret);

	pthread_mutex_lock(&ctx->drain_mtx);
	if (atomic_exchange(&ctx->drain_requested, 0))
		ctx->drain_done = true;
	pthread_cond_broadcast(&ctx->drain_cv);
	pthread_mutex_unlock(&ctx->drain_mtx);
}

static void *ao_playback_thread(void *arg)
{
	ao_thread_ctx_t *ctx = arg;
	rss_ring_t *ring = NULL;
	uint8_t *buf = NULL;

	RSS_DEBUG("ao playback thread started");

	while (rss_running(ctx->running) && !atomic_load(&ctx->stop)) {
		ao_apply_rate_change(ctx);

		/* ── Phase 1: wait for speaker ring ── */
		while (rss_running(ctx->running) && !atomic_load(&ctx->stop) && !ring) {
			ao_apply_rate_change(ctx);
			if (atomic_exchange(&ctx->flush, 0)) {
				RSS_HAL_CALL(ctx->ops, ao_clear_buf, ctx->hal_ctx);
				RSS_DEBUG("ao: flushed hardware buffer");
			}
			ao_check_drain(ctx, false, 0);
			ring = rss_ring_open("speaker");
			if (ring) {
				rss_ring_check_version(ring, "speaker");
			} else {
				usleep(50000);
			}
		}
		if (!ring)
			break;

		/* Clear hardware buffer — prevents stale audio from previous
		 * playback bleeding into the new file */
		RSS_HAL_CALL(ctx->ops, ao_clear_buf, ctx->hal_ctx);
		rss_ring_acquire(ring);

		const rss_ring_header_t *hdr = rss_ring_get_header(ring);
		buf = malloc(hdr->data_size);
		if (!buf) {
			RSS_FATAL("ao thread: malloc failed");
			rss_ring_release(ring);
			rss_ring_close(ring);
			ring = NULL;
			break;
		}

		/* Start after the newest frame: a ring that is attached late holds a
		 * frame that was already played, or the last of a finished one, and
		 * reading it from 0 parks on that newest frame and plays it again. */
		uint64_t last_write_seq = atomic_load(&hdr->write_seq);
		uint64_t read_seq = last_write_seq + 1;
		int idle_count = 0;
		RSS_DEBUG("speaker ring connected");

		/* ── Phase 2: read and play frames ── */
		while (rss_running(ctx->running) && !atomic_load(&ctx->stop)) {
			if (atomic_exchange(&ctx->flush, 0)) {
				RSS_HAL_CALL(ctx->ops, ao_clear_buf, ctx->hal_ctx);
				RSS_DEBUG("ao: flush requested, dropping ring");
				break;
			}
			ao_check_drain(ctx, true, read_seq);

			uint32_t length = 0;
			rss_ring_slot_t meta;
			uint64_t pre_seq = read_seq;
			int ret =
				rss_ring_read(ring, &read_seq, buf, hdr->data_size, &length, &meta);
			if (ret == -EAGAIN) {
				ret = rss_ring_wait(ring, 50);
				if (ret != 0) {
					uint64_t ws = atomic_load(&hdr->write_seq);
					if (ws == last_write_seq)
						idle_count++;
					else
						idle_count = 0;
					last_write_seq = ws;

					/* ~500ms idle (10 × 50ms): let go of the ring only when
					 * it is stale (its file was unlinked or replaced), to
					 * wait for a fresh one. A ring that is merely quiet stays
					 * attached: the producer's next frame is played at once,
					 * and closing and reopening it every half second played
					 * its last frame again each time. */
					if (idle_count >= 10) {
						if (rss_ring_stale(ring)) {
							RSS_DEBUG("speaker idle, closing ring");
							break;
						}
						idle_count = 0;
					}
					continue;
				}
				ret = rss_ring_read(ring, &read_seq, buf, hdr->data_size, &length,
						    &meta);
			}
			if (ret == RSS_EOVERFLOW && read_seq == pre_seq) {
				/* A reader that fell behind is moved to the newest frame by
				 * the read itself; one that did not move was refused because
				 * the writer replaced the ring (its incarnation changed), and
				 * the old mapping answers EOVERFLOW for good. Reopen it by
				 * name, as rsd does; retrying here spun forever. */
				RSS_DEBUG("speaker ring replaced, reopening");
				break;
			}
			if (ret != 0) {
				if (ret != -EAGAIN)
					RSS_DEBUG("ao ring_read: %d seq=%llu", ret,
						  (unsigned long long)read_seq);
				continue;
			}
			idle_count = 0;

			RSS_HAL_CALL(ctx->ops, ao_send_frame, ctx->hal_ctx, (const int16_t *)buf,
				     length, true);
		}

		/* Cleanup ring before looping back to Phase 1 */
		free(buf);
		buf = NULL;
		rss_ring_release(ring);
		rss_ring_close(ring);
		ring = NULL;
	}

	free(buf);
	if (ring) {
		rss_ring_release(ring);
		rss_ring_close(ring);
	}
	RSS_DEBUG("ao playback thread exiting");
	return NULL;
}

/* Bridge HAL logging into the daemon's syslog-aware logger */
static const rss_log_level_t hal_level_map[] = {
	[0] = RSS_LOG_FATAL, [1] = RSS_LOG_ERROR, [2] = RSS_LOG_WARN,
	[3] = RSS_LOG_INFO,  [4] = RSS_LOG_DEBUG,
};

static void hal_log_bridge(int level, const char *file, int line, const char *fmt, ...)
{
	rss_log_level_t lvl = (level >= 0 && level <= 4) ? hal_level_map[level] : RSS_LOG_DEBUG;
	va_list ap;
	va_start(ap, fmt);
	rss_vlog(lvl, file, line, fmt, ap);
	va_end(ap);
}

void rss_post_banner_hook(const char *name)
{
	rss_hal_check_platform(name);
}

int main(int argc, char **argv)
{
	rss_daemon_ctx_t dctx;
	int ret = rss_daemon_init(&dctx, "rad", argc, argv,
				  ""
#ifdef RAPTOR_AAC
				  " aac"
#endif
#ifdef RAPTOR_OPUS
				  " opus"
#endif
#ifdef RAPTOR_AUDIO_EFFECTS
				  " effects"
#endif
	);
	if (ret != 0)
		return ret < 0 ? 1 : 0;
	rss_hal_set_log_func(hal_log_bridge);

	if (!rss_config_get_bool(dctx.cfg, "audio", "enabled", true)) {
		RSS_INFO("audio disabled in config");
		rss_config_free(dctx.cfg);
		rss_daemon_cleanup("rad");
		return 0;
	}

	rss_ctrl_t *ctrl = NULL;
	rss_ring_t *ring = NULL;
	uint8_t *encode_buf = NULL;
	const rad_codec_ops_t *codec_ops = NULL;
	rad_codec_ctx_t codec_ctx = {0};
	rad_extra_t extra;
	extra_init(&extra);
	bool ao_enabled = false;
	pthread_t ao_tid;
	bool ao_thread_started = false;
	ao_thread_ctx_t ao_ctx = {0};
	const rss_hal_ops_t *ops = NULL;
	/* Declared up here so every `goto cleanup` reads fully-initialized
	 * state. ai_disabled defaults to true so cleanup skips audio_deinit
	 * until audio_init has succeeded; ao_enabled defaults to false. */
	rad_ctrl_ctx_t ctrl_ctx = {.ai_disabled = true};

	pthread_mutex_init(&ao_ctx.drain_mtx, NULL);
	pthread_cond_init(&ao_ctx.drain_cv, NULL);

	rss_hal_ctx_t *hal_ctx = rss_hal_create();
	if (!hal_ctx) {
		RSS_FATAL("rss_hal_create failed");
		goto cleanup;
	}
	ops = rss_hal_get_ops(hal_ctx);

	/* Audio config */
	int sample_rate = rss_config_get_int(dctx.cfg, "audio", "sample_rate", 16000);
	if (sample_rate <= 0)
		sample_rate = 16000;
	int volume = rss_config_get_int(dctx.cfg, "audio", "volume", 80);
	int gain = rss_config_get_int(dctx.cfg, "audio", "gain", 25);
	int ai_dev = rss_config_get_int(dctx.cfg, "audio", "device", 1);
	const char *codec_str = rss_config_get_str(dctx.cfg, "audio", "codec", "l16");
	const char *input_str = rss_config_get_str(dctx.cfg, "audio", "input", "amic");
	rss_audio_input_t input_type = RSS_AUDIO_INPUT_AMIC;
	if (strcmp(input_str, "dmic") == 0)
		input_type = RSS_AUDIO_INPUT_DMIC;

	/* Find codec plugin */
	codec_ops = rad_codec_find(codec_str);
	if (!codec_ops) {
		RSS_FATAL("unknown audio codec: %s", codec_str);
		goto cleanup;
	}
	int codec_id = codec_ops->codec_id;

	/* G.711 is 8kHz only */
	if (codec_id == RAD_CODEC_PCMU || codec_id == RAD_CODEC_PCMA)
		sample_rate = 8000;

	rss_audio_config_t audio_cfg = {
		.sample_rate = sample_rate,
		.samples_per_frame = sample_rate / 50, /* 20ms frames */
		.chn_count = 1,
		.frame_depth = 20,
		.ai_vol = volume,
		.ai_gain = gain,
		.input_type = input_type,
		.dmic_count = rss_config_get_int(dctx.cfg, "audio", "dmic_count", 1),
		.dmic_aec_id = rss_config_get_int(dctx.cfg, "audio", "dmic_aec_id", 0),
	};

	ret = RSS_HAL_CALL(ops, audio_init, hal_ctx, &audio_cfg);
	if (ret != RSS_OK) {
		RSS_FATAL("audio_init failed: %d", ret);
		goto cleanup;
	}
	ctrl_ctx.ai_disabled = false;

	RSS_HAL_CALL(ops, audio_set_volume, hal_ctx, ai_dev, 0, volume);
	RSS_HAL_CALL(ops, audio_set_gain, hal_ctx, ai_dev, 0, gain);

	RSS_INFO("audio: %s %d Hz %s vol=%d gain=%d", input_str, sample_rate, codec_str, volume,
		 gain);
	RSS_DEBUG("  samples/frame=%d (%dms) frame_depth=%d", audio_cfg.samples_per_frame,
		  audio_cfg.samples_per_frame * 1000 / sample_rate, audio_cfg.frame_depth);

	/* ── Codec init ── */
	codec_ctx.codec_id = codec_id;
	if (codec_ops->init(&codec_ctx, dctx.cfg, sample_rate) != 0) {
		RSS_FATAL("codec %s init failed", codec_str);
		goto cleanup;
	}

	/* ── Audio effects (libaudioProcess.so) ── */
#ifdef RAPTOR_AUDIO_EFFECTS
	bool ns_enabled = rss_config_get_bool(dctx.cfg, "audio", "ns_enabled", false);
	if (ns_enabled) {
		int ns_level = rss_config_get_int(dctx.cfg, "audio", "ns_level", RSS_NS_MODERATE);
		if (ns_level < RSS_NS_LOW || ns_level > RSS_NS_VERYHIGH)
			ns_level = RSS_NS_MODERATE;
		ret = RSS_HAL_CALL(ops, audio_enable_ns, hal_ctx, (rss_ns_level_t)ns_level);
		if (ret == RSS_OK)
			RSS_DEBUG("noise suppression: level %d", ns_level);
		else
			RSS_WARN("noise suppression failed: %d", ret);
	}

	bool hpf_enabled = rss_config_get_bool(dctx.cfg, "audio", "hpf_enabled", false);
	if (hpf_enabled) {
		ret = RSS_HAL_CALL(ops, audio_enable_hpf, hal_ctx);
		if (ret == RSS_OK)
			RSS_DEBUG("high-pass filter enabled");
		else
			RSS_WARN("high-pass filter failed: %d", ret);
	}

	bool agc_enabled = rss_config_get_bool(dctx.cfg, "audio", "agc_enabled", false);
	if (agc_enabled) {
		rss_agc_config_t agc_cfg = {
			.target_level_dbfs =
				rss_config_get_int(dctx.cfg, "audio", "agc_target_dbfs", 10),
			.compression_gain_db =
				rss_config_get_int(dctx.cfg, "audio", "agc_compression_db", 0),
		};
		ret = RSS_HAL_CALL(ops, audio_enable_agc, hal_ctx, &agc_cfg);
		if (ret == RSS_OK)
			RSS_DEBUG("agc: target=%d dBfs, compression=%d dB",
				  agc_cfg.target_level_dbfs, agc_cfg.compression_gain_db);
		else
			RSS_WARN("agc failed: %d", ret);
	}
#endif

	/* ── Audio output (speaker) ── */
	ao_ctx.ops = ops;
	ao_ctx.hal_ctx = hal_ctx;
	ao_ctx.running = dctx.running;
	ao_enabled = rss_config_get_bool(dctx.cfg, "audio", "ao_enabled", false);

	if (ao_enabled) {
		int ao_sample_rate =
			rss_config_get_int(dctx.cfg, "audio", "ao_sample_rate", sample_rate);
		rss_audio_config_t ao_cfg = {
			.sample_rate = ao_sample_rate,
			.samples_per_frame = ao_sample_rate / 50,
			.chn_count = 1,
			.frame_depth = 20,
		};
		ret = RSS_HAL_CALL(ops, ao_init, hal_ctx, &ao_cfg);
		if (ret != RSS_OK) {
			RSS_WARN("ao_init failed: %d (speaker disabled)", ret);
			ao_enabled = false;
		} else {
			int ao_vol = rss_config_get_int(dctx.cfg, "audio", "ao_volume", 80);
			int ao_gain_val = rss_config_get_int(dctx.cfg, "audio", "ao_gain", 25);
			RSS_HAL_CALL(ops, ao_set_volume, hal_ctx, ao_vol);
			RSS_HAL_CALL(ops, ao_set_gain, hal_ctx, ao_gain_val);

			atomic_store(&ao_ctx.sample_rate, ao_sample_rate);
			if (pthread_create(&ao_tid, NULL, ao_playback_thread, &ao_ctx) == 0) {
				ao_thread_started = true;
				RSS_DEBUG("audio output: %d Hz vol=%d gain=%d", ao_sample_rate,
					  ao_vol, ao_gain_val);
			} else {
				RSS_WARN("ao thread create failed");
				ao_enabled = false;
			}
		}
	}
	ctrl_ctx.ao_enabled = ao_enabled;

#ifdef RAPTOR_AUDIO_EFFECTS
	bool aec_enabled = false;
	if (ao_enabled && rss_config_get_bool(dctx.cfg, "audio", "aec_enabled", false)) {
		const char *aec_path =
			rss_config_get_str(dctx.cfg, "audio", "aec_profile_path", "/etc");
		RSS_HAL_CALL(ops, audio_set_aec_profile_path, hal_ctx, aec_path);
		ret = RSS_HAL_CALL(ops, audio_enable_aec, hal_ctx, ai_dev, 0, 0, 0);
		if (ret == RSS_OK) {
			aec_enabled = true;
			RSS_INFO("AEC enabled (profile: %s/webrtc_profile.ini)", aec_path);
		} else {
			RSS_WARN("AEC enable failed: %d", ret);
		}
	}
#endif

	/* Ring buffer */
	int ring_data_size = (codec_id == RAD_CODEC_L16) ? 256 * 1024 : 128 * 1024;
	ring = rss_ring_create("audio", 32, ring_data_size);
	if (!ring) {
		RSS_FATAL("failed to create audio ring");
		goto cleanup;
	}
	rss_ring_set_stream_info(ring, 0x10, codec_id, (uint32_t)codec_ctx.frame_samples, 0,
				 sample_rate, 1, codec_ctx.aot, 0);

	/* Encode buffer — sized by codec plugin */
	int encode_buf_size = codec_ctx.encode_buf_size;
	if (encode_buf_size < (int)audio_cfg.samples_per_frame * 2)
		encode_buf_size = audio_cfg.samples_per_frame * 2;
	encode_buf = malloc(encode_buf_size);
	if (!encode_buf) {
		RSS_FATAL("failed to allocate encode buffer");
		goto cleanup;
	}

	/* Give codec access to ring for direct publish (AAC accumulation) */
	codec_ctx.ring = ring;

	/* Optional extra encoders on the same capture */
	extra_start(&extra, dctx.cfg, sample_rate);

	/* Control socket */
	rss_mkdir_p(RSS_RUN_DIR);
	ctrl = rss_ctrl_listen(RSS_RUN_DIR "/rad.sock");
	if (!ctrl)
		RSS_WARN("control socket failed (non-fatal)");

	RSS_DEBUG("audio loop: %d samples/frame (%dms), %s", audio_cfg.samples_per_frame, 1000 / 50,
		  codec_str);

	rad_clock_t synth_clock;
	rad_clock_init(&synth_clock, rss_timestamp_us());
	rad_resync_log_t resync_log = {0};

	ctrl_ctx = (rad_ctrl_ctx_t){
		.cfg = dctx.cfg,
		.config_path = dctx.config_path,
		.ops = ops,
		.hal_ctx = hal_ctx,
		.ai_dev = ai_dev,
		.input_type = input_type,
		.volume = volume,
		.gain = gain,
		.sample_rate = sample_rate,
		.codec_id = codec_id,
		.codec_str = codec_str,
		.ao_enabled = ao_enabled,
		.ao_volume = rss_config_get_int(dctx.cfg, "audio", "ao_volume", 80),
		.ao_gain = rss_config_get_int(dctx.cfg, "audio", "ao_gain", 25),
		.ao_flush = ao_enabled ? &ao_ctx.flush : NULL,
		.ao_rate_pending = ao_enabled ? &ao_ctx.rate_pending : NULL,
		.ao_sample_rate = ao_enabled ? &ao_ctx.sample_rate : NULL,
#ifdef RAPTOR_AUDIO_EFFECTS
		.aec_enabled = aec_enabled,
		.ns_enabled = ns_enabled,
		.hpf_enabled = hpf_enabled,
		.agc_enabled = agc_enabled,
#endif
		/* AO thread lifecycle */
		.ao_ctx = &ao_ctx,
		.ao_tid = &ao_tid,
		.ao_thread_started = &ao_thread_started,
		/* Pipeline state pointers (for audio-restart) */
		.ring = &ring,
		.codec_ops = &codec_ops,
		.codec_ctx = &codec_ctx,
		.encode_buf = &encode_buf,
		.encode_buf_size = &encode_buf_size,
		.synth_clock = &synth_clock,
		.extra = &extra,
	};

	uint64_t frame_count = 0;
	int64_t last_stats = rss_timestamp_us();

	while (*dctx.running) {
		/* Check control socket (non-blocking) */
		if (ctrl) {
			int ctrl_fd = rss_ctrl_get_fd(ctrl);
			if (ctrl_fd >= 0) {
				fd_set fds;
				struct timeval tv = {0, 0};
				FD_ZERO(&fds);
				FD_SET(ctrl_fd, &fds);
				if (select(ctrl_fd + 1, &fds, NULL, NULL, &tv) > 0)
					rss_ctrl_accept_and_handle(ctrl, rad_ctrl_handler,
								   &ctrl_ctx);
			}
		}

		if (ctrl_ctx.ai_disabled) {
			usleep(50000);
			continue;
		}

		rss_audio_frame_t frame;
		ret = RSS_HAL_CALL(ops, audio_read_frame, hal_ctx, ai_dev, 0, &frame, true);
		if (ret != RSS_OK) {
			if (ret == RSS_ERR_TIMEOUT)
				continue;
			RSS_WARN("audio_read_frame failed: %d", ret);
			usleep(10000);
			continue;
		}

		int samples = frame.length / 2;
		int max_samples = ctrl_ctx.sample_rate / 50; /* 20ms */
		if (samples > max_samples)
			samples = max_samples;

		/* Always use synthetic timestamps from the sample counter.
		 * SDK audio timestamps use a different clock than the encoder
		 * on some SoCs (T31), causing A-V sync drift. Synthetic
		 * timestamps share the encoder's clock source; the control
		 * law slewing them toward CLOCK_MONOTONIC lives in
		 * rad_clock.c together with the history that shaped it. */
		int64_t now_us = rss_timestamp_us();
		int64_t ts = rad_clock_stamp(&synth_clock, samples, ctrl_ctx.sample_rate, now_us);
		rad_resync_tick(&resync_log, now_us);
		if (synth_clock.resync_us)
			rad_resync_note(&resync_log, now_us, synth_clock.resync_us);

		const int16_t *pcm = frame.data;
		int out_len = 0;

		if (codec_ops)
			out_len = codec_ops->encode(&codec_ctx, pcm, samples, encode_buf,
						    encode_buf_size, ts);

		if (out_len > 0 && ring)
			rss_ring_publish(ring, encode_buf, out_len, ts, ctrl_ctx.codec_id, 0,
					 RSS_SRC_SEQ_NONE);

		extra_encode(&extra, pcm, samples, ts);

		RSS_HAL_CALL(ops, audio_release_frame, hal_ctx, ai_dev, 0, &frame);

		frame_count++;

		int64_t now = rss_timestamp_us();
		if (now - last_stats >= 30000000) {
			RSS_TRACE("audio frames: %llu", (unsigned long long)frame_count);
			last_stats = now;
		}
	}

	RSS_INFO("rad shutting down");

cleanup:
	if (ao_thread_started) {
		atomic_store(&ao_ctx.stop, true);
		pthread_join(ao_tid, NULL);
	}
	if (ctrl)
		rss_ctrl_destroy(ctrl);
	pthread_mutex_destroy(&ao_ctx.drain_mtx);
	pthread_cond_destroy(&ao_ctx.drain_cv);
	free(encode_buf);
	if (codec_ops && codec_ops->deinit)
		codec_ops->deinit(&codec_ctx);
	if (ring)
		rss_ring_destroy(ring);
	extra_stop(&extra);
	if (hal_ctx) {
		if (ctrl_ctx.ao_enabled)
			RSS_HAL_CALL(ops, ao_deinit, hal_ctx);
		if (!ctrl_ctx.ai_disabled)
			RSS_HAL_CALL(ops, audio_deinit, hal_ctx);
		rss_hal_destroy(hal_ctx);
	}
	rss_config_free(dctx.cfg);
	rss_daemon_cleanup("rad");

	return 0;
}
