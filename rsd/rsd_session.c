/*
 * rsd_session.c -- Compy_Controller implementation (RTSP session handling)
 *
 * Each connected client gets an rsd_client_t. This file implements
 * the RTSP method handlers via compy's Controller interface.
 */

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <rss_net.h>
#include <rss_aac.h>

#include "rsd.h"
#include "rsd_conn.h"
#include "rsd_rtp_info.h"

/* Base64 encode for sprop-parameter-sets */
static int b64_encode(const uint8_t *src, int len, char *dst, int dst_size)
{
	static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	int i, o = 0;
	for (i = 0; i + 2 < len && o + 4 < dst_size; i += 3) {
		dst[o++] = t[(src[i] >> 2) & 0x3F];
		dst[o++] = t[((src[i] & 0x3) << 4) | (src[i + 1] >> 4)];
		dst[o++] = t[((src[i + 1] & 0xF) << 2) | (src[i + 2] >> 6)];
		dst[o++] = t[src[i + 2] & 0x3F];
	}
	if (i < len && o + 4 < dst_size) {
		dst[o++] = t[(src[i] >> 2) & 0x3F];
		if (i + 1 < len) {
			dst[o++] = t[((src[i] & 0x3) << 4) | (src[i + 1] >> 4)];
			dst[o++] = t[(src[i + 1] & 0xF) << 2];
		} else {
			dst[o++] = t[(src[i] & 0x3) << 4];
			dst[o++] = '=';
		}
		dst[o++] = '=';
	}
	dst[o] = '\0';
	return o;
}

/* ── Backchannel audio receiver (type lives in rsd.h; decode in
 * rsd_backchannel.c -- this glue only bridges the compy callback) ── */

static void rsd_bc_recv_t_on_audio(VSelf, uint8_t payload_type, uint32_t timestamp, uint32_t ssrc,
				   U8Slice99 payload)
{
	VSELF(rsd_bc_recv_t);
	(void)ssrc;

	rss_ring_t **ring_ptr = self->speaker_ring_ptr;
	if (!*ring_ptr) {
		/* Create, never open: we are the producer of this audio, and
		 * rss_ring_open() hands back a consumer handle that every
		 * publish path rejects with -EINVAL. Opening first meant that
		 * whenever the ring already existed -- rac playing a file, a
		 * second backchannel client -- every frame was silently
		 * discarded. create() reuses the existing shm and takes over
		 * as producer; the previous one learns via -EPIPE rather than
		 * interleaving into the same ring. */
		*ring_ptr = rss_ring_create("speaker", 16, 64 * 1024);
		if (!*ring_ptr) {
			RSS_WARN("backchannel: failed to create speaker ring");
			return;
		}
		rss_ring_set_stream_info(*ring_ptr, 0x11, 0, 0, 0, RSD_BC_RING_RATE, 1, 0, 0);
		RSS_INFO("backchannel: speaker ring ready");
	}

	rsd_bc_handle(&self->dec, *ring_ptr, payload_type, timestamp, payload.ptr, payload.len);
}

static void rsd_bc_recv_t_drop(VSelf)
{
	VSELF(rsd_bc_recv_t);
	(void)self;
}

impl(Compy_AudioReceiver, rsd_bc_recv_t);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-const-variable"
impl(Compy_Droppable, rsd_bc_recv_t);
#pragma GCC diagnostic pop

/* ── Controller method implementations ── */

static void rsd_client_t_options(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);
	(void)self;
	(void)req;

	compy_header(ctx, COMPY_HEADER_PUBLIC,
		     "DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, SET_PARAMETER");
	compy_respond_ok(ctx);
}

/* Check if URI ends with a given path (builds slash-prefixed string) */
static bool uri_ends_with(CharSlice99 uri, const char *path)
{
	if (!path[0])
		return false;
	char buf[72];
	int n = snprintf(buf, sizeof(buf), "/%s", path);
	if (n < 0 || n >= (int)sizeof(buf))
		return false;
	return CharSlice99_primitive_ends_with(uri, CharSlice99_from_str(buf));
}

/* Strip the last path component from URI (e.g. /stream0/audio -> /stream0) */
static CharSlice99 uri_strip_last(CharSlice99 uri)
{
	for (ptrdiff_t i = uri.len - 1; i >= 0; i--) {
		if (uri.ptr[i] == '/') {
			uri.len = i;
			return uri;
		}
	}
	return uri;
}

/* Config keys in stream-index order. Sole authoritative mapping between
 * [rtsp] config names and stream slots — any code that needs to translate
 * between the two should go through this table. */
static const char *const ENDPOINT_KEYS[RSD_STREAM_COUNT] = {
	"endpoint_main",    "endpoint_sub",    "endpoint_s1_main", "endpoint_s1_sub",
	"endpoint_s2_main", "endpoint_s2_sub", "endpoint_jpeg",	   "endpoint_jpeg_sub",
};

/* Allowed alias characters: alphanumerics plus '-', '_', '.'. Restrictive
 * by design — anything more exotic would complicate URI matching without
 * enabling any reasonable identifier. */
static bool alias_chars_ok(const char *s)
{
	for (size_t i = 0; s[i]; i++) {
		if (!isalnum((unsigned char)s[i]) && s[i] != '-' && s[i] != '_' && s[i] != '.')
			return false;
	}
	return true;
}

/* True when the alias has the syntactic shape of a default /streamN path
 * ("stream" followed by decimal digits). Rejecting this shape regardless
 * of the current RSD_STREAM_COUNT prevents a future capacity increase
 * from silently turning a user alias into a shadow of a default path. */
static bool alias_looks_like_default(const char *s)
{
	if (strncmp(s, "stream", 6) != 0)
		return false;
	const char *tail = s + 6;
	if (!*tail)
		return false;
	for (; *tail; tail++) {
		if (*tail < '0' || *tail > '9')
			return false;
	}
	return true;
}

/* Load and validate [rtsp] endpoint aliases into srv->endpoints[]. Any
 * alias that fails a check is cleared (silently disabled at runtime) and
 * logged as a warning, so a misconfigured field never blocks startup but
 * is always visible. Each accepted alias is logged at INFO level. */
void rsd_endpoints_load(rsd_server_t *srv, rss_config_t *cfg)
{
	static const char *const reserved_paths[] = {
		"main", "sub", "jpeg", "jpeg_sub", "audio", "backchannel", ".", "..", NULL,
	};

	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		const char *raw = rss_config_get_str(cfg, "rtsp", ENDPOINT_KEYS[s], "");

		/* Reject over-long input before rss_strlcpy silently truncates. */
		if (strlen(raw) >= sizeof(srv->endpoints[s])) {
			RSS_WARN("rtsp.%s exceeds %zu chars; disabling alias", ENDPOINT_KEYS[s],
				 sizeof(srv->endpoints[s]) - 1);
			srv->endpoints[s][0] = '\0';
			continue;
		}
		rss_strlcpy(srv->endpoints[s], raw, sizeof(srv->endpoints[s]));

		char *alias = srv->endpoints[s];
		if (!alias[0])
			continue;

		if (!alias_chars_ok(alias)) {
			RSS_WARN("rtsp.%s=\"%s\" has disallowed characters "
				 "(allowed: a-z 0-9 - _ .); disabling alias",
				 ENDPOINT_KEYS[s], alias);
			alias[0] = '\0';
			continue;
		}

		if (alias_looks_like_default(alias)) {
			RSS_WARN("rtsp.%s=\"%s\" conflicts with default /streamN "
				 "naming; disabling alias",
				 ENDPOINT_KEYS[s], alias);
			alias[0] = '\0';
			continue;
		}

		bool reject = false;
		for (int r = 0; reserved_paths[r]; r++) {
			if (strcmp(alias, reserved_paths[r]) == 0) {
				RSS_WARN("rtsp.%s=\"%s\" conflicts with a reserved "
					 "path; disabling alias",
					 ENDPOINT_KEYS[s], alias);
				reject = true;
				break;
			}
		}
		if (reject) {
			alias[0] = '\0';
			continue;
		}

		for (int i = 0; i < s; i++) {
			if (srv->endpoints[i][0] && strcmp(srv->endpoints[i], alias) == 0) {
				RSS_WARN("rtsp.%s=\"%s\" duplicates rtsp.%s; "
					 "disabling alias",
					 ENDPOINT_KEYS[s], alias, ENDPOINT_KEYS[i]);
				reject = true;
				break;
			}
		}
		if (reject) {
			alias[0] = '\0';
			continue;
		}

		RSS_INFO("RTSP: stream %d -> /%s (default /stream%d disabled)", s, alias, s);
	}
}

/* Detect stream index from URI. Returns -1 for unknown endpoints.
 *
 * Per-stream security gate: a configured alias disables the default
 * /streamN path for that stream only. Streams with no alias keep all
 * defaults. Resolution order (first match wins):
 *   1. Custom alias (srv->endpoints[s]).
 *   2. /streamN — only for streams with a blank alias.
 *   3. Legacy /main, /sub, / — only if that stream has a blank alias.
 *   4. Bare /audio, /backchannel → main — only if main has a blank alias.
 */
static int resolve_path(const rsd_server_t *srv, CharSlice99 uri)
{
	CharSlice99 base = uri;
	bool is_subresource = false;
	if (CharSlice99_primitive_ends_with(uri, CharSlice99_from_str("/audio")) ||
	    CharSlice99_primitive_ends_with(uri, CharSlice99_from_str("/backchannel"))) {
		base = uri_strip_last(uri);
		is_subresource = true;
	}

	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		if (!srv->jpeg_enabled && s >= RSD_STREAM_JPEG)
			continue;
		if (uri_ends_with(base, srv->endpoints[s]))
			return s;
	}

	static char *const default_paths[RSD_STREAM_COUNT] = {
		"/stream0", "/stream1", "/stream2", "/stream3",
		"/stream4", "/stream5", "/jpeg",    "/jpeg_sub",
	};
	for (int s = 0; s < RSD_STREAM_COUNT; s++) {
		if (!srv->jpeg_enabled && s >= RSD_STREAM_JPEG)
			continue;
		if (srv->endpoints[s][0])
			continue;
		if (CharSlice99_primitive_ends_with(base, CharSlice99_from_str(default_paths[s])))
			return s;
	}

	if (!srv->endpoints[RSD_STREAM_SUB][0] &&
	    CharSlice99_primitive_ends_with(base, CharSlice99_from_str("/sub")))
		return RSD_STREAM_SUB;
	if (!srv->endpoints[RSD_STREAM_MAIN][0] &&
	    (CharSlice99_primitive_ends_with(base, CharSlice99_from_str("/main")) ||
	     CharSlice99_primitive_ends_with(base, CharSlice99_from_str("/"))))
		return RSD_STREAM_MAIN;

	if (is_subresource && !srv->endpoints[RSD_STREAM_MAIN][0])
		return RSD_STREAM_MAIN;

	return -1;
}

/* The stream a request URI names, or -1. DESCRIBE, SETUP and PLAY all go
 * through here, so the alias gate holds whichever request a client opens
 * with. A trailing '/' (the Content-Base form) and the track control a
 * SETUP appends ("/video", "/trackID=0", ...) name the same stream as the
 * bare path. */
static int detect_stream_idx(const rsd_server_t *srv, CharSlice99 uri)
{
	if (uri.len > 1 && uri.ptr[uri.len - 1] == '/') {
		CharSlice99 bare = uri;
		bare.len--;
		int idx = detect_stream_idx(srv, bare);
		if (idx >= 0)
			return idx;
	}
	int idx = resolve_path(srv, uri);
	if (idx < 0)
		idx = resolve_path(srv, uri_strip_last(uri));
	return idx;
}

/* Whether the reader has cached what this codec's SDP fmtp carries. */
static bool rsd_params_cached(rsd_ring_ctx_t *rctx)
{
	switch (atomic_load_explicit(&rctx->last_codec, memory_order_acquire)) {
	case 0: /* H.264: sprop-parameter-sets */
		return atomic_load_explicit(&rctx->sps_len, memory_order_acquire) &&
		       atomic_load_explicit(&rctx->pps_len, memory_order_acquire);
	case 1: /* H.265: sprop-vps/sps/pps */
		return atomic_load_explicit(&rctx->vps_len, memory_order_acquire) &&
		       atomic_load_explicit(&rctx->sps_len, memory_order_acquire) &&
		       atomic_load_explicit(&rctx->pps_len, memory_order_acquire);
	default: /* JPEG: nothing in the SDP to wait for */
		return true;
	}
}

/*
 * Right after rvd or rsd (re)starts the reader has not seen a keyframe, and
 * an SDP without sprop-parameter-sets is worse than a late one: go2rtc builds
 * every MSE init segment from the SDP it connected with, and without
 * parameter sets it uses a 128x96 placeholder SPS. So the DESCRIBE is parked
 * (answered by a later pass of the event loop, which never waits) until the
 * reader has them, or RSD_DESCRIBE_PARAMS_WAIT_US passes and the SDP goes out
 * with whatever is cached. Runs after authentication, so only an
 * authenticated client can make the reader ask for an IDR.
 */
#define RSD_DESCRIBE_PARAMS_WAIT_US 2000000

static bool rsd_describe_park(rsd_client_t *self, rsd_ring_ctx_t *rctx)
{
	if (rsd_params_cached(rctx)) {
		self->describe_deadline_us = 0;
		return false;
	}
	int64_t now = rss_timestamp_us();
	if (!self->describe_deadline_us) {
		self->describe_deadline_us = now + RSD_DESCRIBE_PARAMS_WAIT_US;
		atomic_store_explicit(&rctx->params_wanted, true, memory_order_release);
	}
	if (now < self->describe_deadline_us)
		return true;
	RSS_WARN("DESCRIBE stream %d: no parameter sets after %d ms, SDP without them", rctx->idx,
		 RSD_DESCRIBE_PARAMS_WAIT_US / 1000);
	self->describe_deadline_us = 0;
	return false;
}

static void rsd_client_t_describe(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);

	/* Determine which stream from URI */
	int idx = detect_stream_idx(self->srv, req->start_line.uri);
	if (idx < 0) {
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Unknown stream endpoint");
		return;
	}
	self->stream_idx = idx;

	/* Use cached stream info from rsd_ring_ctx_t — never dereference the
	 * ring pointer here. The reader thread may close the ring (idle timeout)
	 * between our check and any header read, causing a UAF. */
	rsd_ring_ctx_t *rctx = &self->srv->video[self->stream_idx];
	bool has_video = rctx->last_width > 0;
	if (has_video && rsd_describe_park(self, rctx)) {
		self->describe_retry = true; /* unanswered: the request stays buffered */
		return;
	}

	/* RFC 2435 carries dimensions in 8-bit units of 8 pixels: 2040 is
	 * the widest JPEG the payload format can describe, and compy sends
	 * width 0 beyond it, which no receiver can decode. A 4MP camera's
	 * jpeg channel inherits the main stream's width, so refuse the
	 * endpoint honestly instead of serving frames nothing can render.
	 * RHD's HTTP paths carry the same ring at full size. */
	if (idx >= RSD_STREAM_JPEG && rctx->last_width > 2040) {
		RSS_WARN("DESCRIBE %s: %ux%u JPEG exceeds RFC 2435's 2040px "
			 "field; endpoint refused (use RHD, or cap [jpeg] "
			 "width at 2040)",
			 idx == RSD_STREAM_JPEG ? "/jpeg" : "/jpeg_sub", (unsigned)rctx->last_width,
			 (unsigned)rctx->last_height);
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "JPEG wider than RFC 2435 allows");
		return;
	}

	/*
	 * b=AS carries the stream's configured bitrate in kbps (RFC 4566
	 * Section 5.8). A fixed value understates configured-up streams,
	 * and bandwidth-sensitive clients (the live555 family) size
	 * receive buffers from it. Defaults mirror rvd_pipeline.
	 */
	int video_kbps =
		rss_config_get_int(self->srv->cfg, self->stream_idx == 0 ? "stream0" : "stream1",
				   "bitrate", self->stream_idx == 0 ? 3000000 : 1000000) /
		1000;
	if (!has_video && !self->srv->has_audio) {
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Stream not available");
		return;
	}

	/* Worst case stacks H.265 sprop-vps/sps/pps (~600 base64 bytes)
	 * on the AAC fmtp and the multi-codec backchannel block; the
	 * string writer does not bound itself, so the headroom must. */
	char sdp[3072] = {0};
	Compy_Writer sdp_w = compy_string_writer(sdp);
	ssize_t ret = 0;

	/* Derive server IP from the client's connection (same address
	 * the client connected to). Session ID from monotonic clock. */
	char server_ip[INET6_ADDRSTRLEN] = "0.0.0.0";
	{
		struct sockaddr_storage local;
		socklen_t llen = sizeof(local);
		if (getsockname(self->fd, (struct sockaddr *)&local, &llen) == 0)
			rss_addr_str(&local, server_ip, sizeof(server_ip));
	}
	uint64_t sdp_sess_id = (uint64_t)rss_timestamp_us();

	COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_VERSION, "0"),
			   (COMPY_SDP_ORIGIN, "- %llu 1 IN IP4 %s", (unsigned long long)sdp_sess_id,
			    server_ip),
			   (COMPY_SDP_SESSION_NAME, "%s", self->srv->session_name),
			   (COMPY_SDP_TIME, "0 0"), (COMPY_SDP_ATTR, "tool:Raptor RSS"),
			   (COMPY_SDP_ATTR, "type:broadcast"), (COMPY_SDP_ATTR, "control:*"),
			   (COMPY_SDP_ATTR, "range:npt=now-"));

	if (self->srv->session_info[0])
		COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_INFO, "%s", self->srv->session_info));

	if (has_video) {
		self->video_codec = rctx->last_codec;

		if (rctx->last_codec == 2 || rctx->last_codec == 3) {
			/* JPEG / MJPEG (RFC 2435) */
			COMPY_SDP_DESCRIBE(
				ret, sdp_w, (COMPY_SDP_MEDIA, "video 0 RTP/AVP %d", RSD_JPEG_PT),
				(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
				(COMPY_SDP_BANDWIDTH, "AS:%d", video_kbps),
				(COMPY_SDP_ATTR, "rtpmap:%d JPEG/%d", RSD_JPEG_PT, RSD_VIDEO_CLOCK),
				(COMPY_SDP_ATTR, "control:video"),
				(COMPY_SDP_ATTR, "framerate:%u", rctx->last_fps_num));
		} else if (rctx->last_codec == 1) {
			/* H.265 / HEVC (RFC 7798) */
			uint16_t vps_l = atomic_load_explicit(&rctx->vps_len, memory_order_acquire);
			uint16_t sps_l = atomic_load_explicit(&rctx->sps_len, memory_order_acquire);
			uint16_t pps_l = atomic_load_explicit(&rctx->pps_len, memory_order_acquire);

			char fmtp[1024];
			int foff = snprintf(fmtp, sizeof(fmtp), "fmtp:%d", RSD_VIDEO_PT);
			if (vps_l > 0 && sps_l > 0 && pps_l > 0) {
				char vps_b64[256], sps_b64[512], pps_b64[128];
				b64_encode(rctx->vps, vps_l, vps_b64, sizeof(vps_b64));
				b64_encode(rctx->sps, sps_l, sps_b64, sizeof(sps_b64));
				b64_encode(rctx->pps, pps_l, pps_b64, sizeof(pps_b64));
				snprintf(fmtp + foff, sizeof(fmtp) - foff,
					 " sprop-vps=%s;sprop-sps=%s;sprop-pps=%s", vps_b64,
					 sps_b64, pps_b64);
			}

			if (vps_l > 0) {
				COMPY_SDP_DESCRIBE(
					ret, sdp_w,
					(COMPY_SDP_MEDIA, "video 0 RTP/AVP %d", RSD_VIDEO_PT),
					(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
					(COMPY_SDP_BANDWIDTH, "AS:%d", video_kbps),
					(COMPY_SDP_ATTR, "rtpmap:%d H265/%d", RSD_VIDEO_PT,
					 RSD_VIDEO_CLOCK),
					(COMPY_SDP_ATTR, "%s", fmtp),
					(COMPY_SDP_ATTR, "control:video"),
					(COMPY_SDP_ATTR, "framerate:%u", rctx->last_fps_num));
			} else {
				COMPY_SDP_DESCRIBE(
					ret, sdp_w,
					(COMPY_SDP_MEDIA, "video 0 RTP/AVP %d", RSD_VIDEO_PT),
					(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
					(COMPY_SDP_BANDWIDTH, "AS:%d", video_kbps),
					(COMPY_SDP_ATTR, "rtpmap:%d H265/%d", RSD_VIDEO_PT,
					 RSD_VIDEO_CLOCK),
					(COMPY_SDP_ATTR, "control:video"),
					(COMPY_SDP_ATTR, "framerate:%u", rctx->last_fps_num));
			}
		} else {
			/* H.264 / AVC (RFC 6184) */
			uint16_t sps_l = atomic_load_explicit(&rctx->sps_len, memory_order_acquire);
			uint16_t pps_l = atomic_load_explicit(&rctx->pps_len, memory_order_acquire);

			uint8_t profile_idc, constraint_flags, level_idc;
			if (sps_l >= 4) {
				profile_idc = rctx->sps[1];
				constraint_flags = rctx->sps[2];
				level_idc = rctx->sps[3];
			} else {
				profile_idc = rctx->last_profile ? rctx->last_profile : 100;
				constraint_flags = 0;
				level_idc = rctx->last_level ? rctx->last_level : 40;
			}

			char fmtp[1024];
			int foff = snprintf(
				fmtp, sizeof(fmtp),
				"fmtp:%d packetization-mode=1;profile-level-id=%02X%02X%02X",
				RSD_VIDEO_PT, profile_idc, constraint_flags, level_idc);
			if (foff < 0 || foff >= (int)sizeof(fmtp))
				foff = (int)sizeof(fmtp) - 1;
			if (sps_l > 0 && pps_l > 0) {
				char sps_b64[512], pps_b64[128];
				b64_encode(rctx->sps, sps_l, sps_b64, sizeof(sps_b64));
				b64_encode(rctx->pps, pps_l, pps_b64, sizeof(pps_b64));
				snprintf(fmtp + foff, sizeof(fmtp) - foff,
					 ";sprop-parameter-sets=%s,%s", sps_b64, pps_b64);
			}

			COMPY_SDP_DESCRIBE(
				ret, sdp_w, (COMPY_SDP_MEDIA, "video 0 RTP/AVP %d", RSD_VIDEO_PT),
				(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
				(COMPY_SDP_BANDWIDTH, "AS:%d", video_kbps),
				(COMPY_SDP_ATTR, "rtpmap:%d H264/%d", RSD_VIDEO_PT,
				 RSD_VIDEO_CLOCK),
				(COMPY_SDP_ATTR, "%s", fmtp), (COMPY_SDP_ATTR, "control:video"),
				(COMPY_SDP_ATTR, "framerate:%u", rctx->last_fps_num));
		}
	}

	if (self->srv->has_audio) {
		/* Reader-owned ring: use the cached SDP fields, never the
		 * header (a reopen frees it under a racing DESCRIBE). */
		uint32_t codec = atomic_load(&self->srv->audio_sdp_codec);
		int aclk = (int)atomic_load(&self->srv->audio_sdp_clock);

		/* Same contract as video: advertise the configured rate.
		 * Defaults mirror rad's codec plugins. G.711 stays at its
		 * codec-defined 64 kbps; L16 is sample_rate * 16 bits. */
		int audio_kbps = rss_config_get_int(self->srv->cfg, "audio", "bitrate",
						    codec == RSD_CODEC_OPUS ? 32000 : 128000) /
				 1000;

		if (codec == RSD_CODEC_PCMU) {
			COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_MEDIA, "audio 0 RTP/AVP 0"),
					   (COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
					   (COMPY_SDP_BANDWIDTH, "AS:64"),
					   (COMPY_SDP_ATTR, "control:audio"));
		} else if (codec == RSD_CODEC_PCMA) {
			COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_MEDIA, "audio 0 RTP/AVP 8"),
					   (COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
					   (COMPY_SDP_BANDWIDTH, "AS:64"),
					   (COMPY_SDP_ATTR, "control:audio"));
		} else if (codec == RSD_CODEC_AAC) {
			/* AAC-LC or HE-AAC v1 (RFC 3640, AAC-hbr mode). The
			 * producer declares the object type in the ring
			 * header; the RTP clock is the full (extension)
			 * rate either way. */
			int aot = (atomic_load(&self->srv->audio_sdp_aot) == 5) ? RSS_AAC_AOT_SBR
										: RSS_AAC_AOT_LC;
			uint8_t asc[RSS_AAC_ASC_MAX];
			int asc_len = rss_aac_asc(aot, aclk, 1, asc);
			if (asc_len < 0) {
				RSS_WARN("no ASC for aot %d rate %d, signaling LC 44.1k", aot,
					 aclk);
				asc_len = rss_aac_asc(RSS_AAC_AOT_LC, 44100, 1, asc);
			}
			char asc_hex[RSS_AAC_ASC_MAX * 2 + 1];
			asc_hex[0] = '\0';
			for (int i = 0; i < asc_len; i++)
				snprintf(asc_hex + i * 2, 3, "%02X", asc[i]);

			COMPY_SDP_DESCRIBE(
				ret, sdp_w,
				(COMPY_SDP_MEDIA, "audio 0 RTP/AVP %d", RSD_AUDIO_PT_AAC),
				(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
				(COMPY_SDP_BANDWIDTH, "AS:%d", audio_kbps),
				(COMPY_SDP_ATTR, "rtpmap:%d mpeg4-generic/%d/1", RSD_AUDIO_PT_AAC,
				 aclk),
				(COMPY_SDP_ATTR,
				 "fmtp:%d streamtype=5;profile-level-id=1;mode=AAC-hbr;"
				 "sizelength=13;indexlength=3;indexdeltalength=3;config=%s",
				 RSD_AUDIO_PT_AAC, asc_hex),
				(COMPY_SDP_ATTR, "control:audio"));
		} else if (codec == RSD_CODEC_OPUS) {
			COMPY_SDP_DESCRIBE(
				ret, sdp_w,
				(COMPY_SDP_MEDIA, "audio 0 RTP/AVP %d", RSD_AUDIO_PT_OPUS),
				(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
				(COMPY_SDP_BANDWIDTH, "AS:%d", audio_kbps),
				(COMPY_SDP_ATTR, "rtpmap:%d opus/48000/2", RSD_AUDIO_PT_OPUS),
				(COMPY_SDP_ATTR, "control:audio"));
		} else {
			COMPY_SDP_DESCRIBE(
				ret, sdp_w,
				(COMPY_SDP_MEDIA, "audio 0 RTP/AVP %d", RSD_AUDIO_PT_L16),
				(COMPY_SDP_CONNECTION, "IN IP4 0.0.0.0"),
				(COMPY_SDP_BANDWIDTH, "AS:%d", aclk * 16 / 1000),
				(COMPY_SDP_ATTR, "rtpmap:%d L16/%d/1", RSD_AUDIO_PT_L16, aclk),
				(COMPY_SDP_ATTR, "control:audio"));
		}
	}

	/* Backchannel: advertise when client requests it via Require header
	 * (ONVIF Profile T) AND config allows it. Disable with
	 * [rtsp] backchannel = false. */
	if (rss_config_get_bool(self->srv->cfg, "rtsp", "backchannel", false) &&
	    compy_require_has_tag(&req->header_map,
				  CharSlice99_from_str("www.onvif.org/ver20/backchannel"))) {
		/* One m-line, several payload types (RFC 8866 §5.14): RTSP
		 * has no SDP answer, so the client signals its pick by just
		 * sending it and the decoder dispatches on the RTP PT.
		 * PCMU stays first -- it is ONVIF Profile T's baseline.
		 * Which of the compiled codecs get offered is
		 * [rtsp] backchannel_codecs, read per request like the
		 * enable gate above so set-backchannel-codecs applies to
		 * the next session without a restart. */
		uint32_t bc_mask = rsd_bc_enabled_mask(self->srv->cfg);
		char bc_pts[32];
		rsd_bc_offer_pts(bc_mask, bc_pts, sizeof(bc_pts));
		COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_MEDIA, "audio 0 RTP/AVP %s", bc_pts),
				   (COMPY_SDP_ATTR, "control:backchannel"));
		if (bc_mask & RSD_BC_CODEC_PCMU)
			COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_ATTR, "rtpmap:0 PCMU/8000"));
		if (bc_mask & RSD_BC_CODEC_PCMA)
			COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_ATTR, "rtpmap:8 PCMA/8000"));
		if (bc_mask & RSD_BC_CODEC_OPUS) {
			/* RFC 7587 §7: the rtpmap always reads 48000/2 no
			 * matter what is actually coded; the fmtp names what
			 * this side can play so the sender may encode
			 * narrower. */
			COMPY_SDP_DESCRIBE(
				ret, sdp_w,
				(COMPY_SDP_ATTR, "rtpmap:%d opus/48000/2", RSD_BC_PT_OPUS),
				(COMPY_SDP_ATTR, "fmtp:%d maxplaybackrate=16000;stereo=0",
				 RSD_BC_PT_OPUS));
		}
		if (bc_mask & RSD_BC_CODEC_AAC) {
			/* config=1408 is the AudioSpecificConfig for AAC-LC
			 * at the 16 kHz ring rate, mono -- senders must
			 * encode what the raw-block decoder was told to
			 * expect. */
			COMPY_SDP_DESCRIBE(ret, sdp_w,
					   (COMPY_SDP_ATTR, "rtpmap:%d MPEG4-GENERIC/%d/1",
					    RSD_BC_PT_AAC, RSD_BC_RING_RATE),
					   (COMPY_SDP_ATTR,
					    "fmtp:%d streamtype=5; profile-level-id=1; "
					    "mode=AAC-hbr; config=1408; sizeLength=13; "
					    "indexLength=3; indexDeltaLength=3",
					    RSD_BC_PT_AAC));
		}
		if (bc_mask & RSD_BC_CODEC_L16)
			COMPY_SDP_DESCRIBE(ret, sdp_w,
					   (COMPY_SDP_ATTR, "rtpmap:%d L16/%d/1", RSD_BC_PT_L16,
					    RSD_BC_RING_RATE));
		COMPY_SDP_DESCRIBE(ret, sdp_w, (COMPY_SDP_ATTR, "sendonly"));
	}

	(void)ret;

	/* Content-Base: tells clients how to resolve relative control URLs
	 * (RFC 2326 Section 12.5). Must end with '/'. */
	compy_header(ctx, COMPY_HEADER_CONTENT_BASE, "%.*s/", (int)req->start_line.uri.len,
		     req->start_line.uri.ptr);
	compy_header(ctx, COMPY_HEADER_CONTENT_TYPE, "application/sdp");
	compy_body(ctx, CharSlice99_from_str(sdp));
	compy_respond_ok(ctx);
}

static void rsd_client_t_setup(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);

	/* The alias gate lives here as well as in DESCRIBE: a client may open
	 * with SETUP and never describe anything. */
	int idx = detect_stream_idx(self->srv, req->start_line.uri);
	if (idx < 0) {
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Unknown stream endpoint");
		return;
	}
	if (idx != self->stream_idx) {
		if (self->video.rtp || self->audio.rtp || self->backchannel) {
			compy_respond(ctx, COMPY_STATUS_NOT_FOUND,
				      "Stream endpoint differs from the session's");
			return;
		}
		self->stream_idx = idx;
	}

	/* Determine stream type from URI */
	bool is_audio = CharSlice99_primitive_ends_with(req->start_line.uri,
							CharSlice99_from_str("/audio"));
	bool is_backchannel = CharSlice99_primitive_ends_with(req->start_line.uri,
							      CharSlice99_from_str("/backchannel"));

	/* Parse Transport header */
	CharSlice99 transport_val;
	if (!Compy_HeaderMap_find(&req->header_map, COMPY_HEADER_TRANSPORT, &transport_val)) {
		compy_respond(ctx, COMPY_STATUS_BAD_REQUEST, "`Transport' not present");
		return;
	}

	Compy_TransportConfig tcfg;
	if (compy_parse_transport(&tcfg, transport_val) == -1) {
		compy_respond(ctx, COMPY_STATUS_BAD_REQUEST, "Malformed `Transport'");
		return;
	}

	/* Re-SETUP of a playing track would swap transports under the
	 * reader thread; refuse it (RFC 2326 455) instead of racing.
	 * Before PLAY it is transport renegotiation: drop what the first
	 * SETUP built, or the replaced RTCP instance leaks and pins the
	 * SR NTP anchor armed for the daemon's lifetime. */
	if (!is_backchannel &&
	    ((is_audio && self->audio.playing) || (!is_audio && self->video.playing))) {
		bool resetup = is_audio ? (self->audio.rtp != NULL) : (self->video.rtp != NULL);
		if (resetup) {
			compy_respond(ctx, COMPY_STATUS_METHOD_NOT_VALID_IN_THIS_STATE,
				      "SETUP after PLAY not supported");
			return;
		}
	}
	/* Everything that can refuse this SETUP is checked before anything the
	 * client already set up is dropped: a refused request must leave the
	 * session as it was. */
	uint16_t cli_rtp = 0, cli_rtcp = 0;
	if (tcfg.lower != Compy_LowerTransport_TCP) {
		bool have_ports = false;
		match(tcfg.client_port)
		{
			of(Compy_PortPair_Some, pp)
			{
				cli_rtp = pp->rtp_port;
				cli_rtcp = pp->rtcp_port;
				have_ports = true;
			}
			otherwise
			{
			}
		}
		if (!have_ports) {
			compy_respond(ctx, COMPY_STATUS_BAD_REQUEST, "`client_port' not found");
			return;
		}
		if (!compy_sockaddr_ip((const struct sockaddr *)&self->addr)) {
			compy_respond(ctx, COMPY_STATUS_BAD_REQUEST, "Cannot determine client IP");
			return;
		}
	}
	if (is_audio && !is_backchannel && !self->srv->has_audio) {
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Audio not available");
		return;
	}
	if (!is_audio && !is_backchannel && !self->srv->video[self->stream_idx].last_width) {
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Video not available");
		return;
	}

	if (is_backchannel && self->backchannel) {
		VCALL(DYN(Compy_Backchannel, Compy_Droppable, self->backchannel), drop);
		self->backchannel = NULL;
		if (self->bc_recv)
			rsd_bc_dec_deinit(&self->bc_recv->dec);
		free(self->bc_recv);
		self->bc_recv = NULL;
		if (self->bc_has_rtcp_t) {
			VCALL_SUPER(self->bc_rtcp_t, Compy_Droppable, drop);
			self->bc_has_rtcp_t = false;
		}
	} else if (is_audio) {
		if (self->audio.rtp) {
			VCALL(DYN(Compy_RtpTransport, Compy_Droppable, self->audio.rtp), drop);
			self->audio.rtp = NULL;
		}
		if (self->audio.rtcp) {
			VCALL(DYN(Compy_Rtcp, Compy_Droppable, self->audio.rtcp), drop);
			self->audio.rtcp = NULL;
		}
	} else if (!is_backchannel) {
		if (self->video.jpeg) {
			VCALL(DYN(Compy_JpegTransport, Compy_Droppable, self->video.jpeg), drop);
			self->video.jpeg = NULL;
			self->video.rtp = NULL;
		} else if (self->video.nal) {
			VCALL(DYN(Compy_NalTransport, Compy_Droppable, self->video.nal), drop);
			self->video.nal = NULL;
			self->video.rtp = NULL;
		}
		if (self->video.rtcp) {
			VCALL(DYN(Compy_Rtcp, Compy_Droppable, self->video.rtcp), drop);
			self->video.rtcp = NULL;
		}
	}

	Compy_Transport rtp_t, rtcp_t;

	if (tcfg.lower == Compy_LowerTransport_TCP) {
		/* TCP interleaved */
		uint8_t rtp_ch = 0, rtcp_ch = 1;
		ifLet(tcfg.interleaved, Compy_ChannelPair_Some, ch)
		{
			rtp_ch = ch->rtp_channel;
			rtcp_ch = ch->rtcp_channel;
		}

		Compy_Writer conn_writer = Compy_Context_get_writer(ctx);
		rtp_t = compy_transport_tcp(conn_writer, rtp_ch, 0);
		rtcp_t = compy_transport_tcp(conn_writer, rtcp_ch, 0);
		self->is_tcp = true;

		compy_header(ctx, COMPY_HEADER_TRANSPORT,
			     "RTP/AVP/TCP;unicast;interleaved=%" PRIu8 "-%" PRIu8, rtp_ch, rtcp_ch);

		RSS_DEBUG("client SETUP: %s TCP interleaved %u-%u",
			  is_backchannel ? "backchannel"
			  : is_audio	 ? "audio"
					 : "video",
			  rtp_ch, rtcp_ch);

		/* Track RTCP channel for incoming RR routing */
		if (!is_backchannel) {
			if (is_audio)
				self->audio_rtcp_ch = rtcp_ch;
			else
				self->video_rtcp_ch = rtcp_ch;
		}
	} else {
		/* UDP */
		const struct sockaddr *sa = (const struct sockaddr *)&self->addr;
		const void *client_ip = compy_sockaddr_ip(sa);

		/* Each track owns its UDP pair -- the backchannel included,
		 * which once borrowed the video pointers here and clobbered
		 * a playing video transport. A re-SETUP of the same track
		 * replaces the sockets: close the previous pair first,
		 * deregistering any epoll-registered fd. A leaked connected
		 * UDP socket whose peer has vanished sits in permanent
		 * EPOLLERR and spins the epoll loop; closing a pair another
		 * track still uses cross-wires the streams once the fd
		 * numbers get reused. */
		int *rtp_fd = is_backchannel ? &self->bc_udp_rtp_fd
			      : is_audio     ? &self->audio_udp_rtp_fd
					     : &self->udp_rtp_fd;
		int *rtcp_fd = is_backchannel ? &self->bc_udp_rtcp_fd
			       : is_audio     ? &self->audio_udp_rtcp_fd
					      : &self->udp_rtcp_fd;
		bool *rtcp_reg = is_backchannel ? &self->bc_rtcp_in_epoll
				 : is_audio	? &self->audio_rtcp_in_epoll
						: &self->rtcp_in_epoll;
		/* Only the backchannel's RTP fd is a receive path in epoll. */
		bool *rtp_reg = is_backchannel ? &self->bc_rtp_in_epoll : NULL;
		if (*rtcp_fd >= 0) {
			if (*rtcp_reg) {
				epoll_ctl(self->srv->epoll_fd, EPOLL_CTL_DEL, *rtcp_fd, NULL);
				*rtcp_reg = false;
			}
			close(*rtcp_fd);
			*rtcp_fd = -1;
		}
		if (*rtp_fd >= 0) {
			if (rtp_reg && *rtp_reg) {
				epoll_ctl(self->srv->epoll_fd, EPOLL_CTL_DEL, *rtp_fd, NULL);
				*rtp_reg = false;
			}
			close(*rtp_fd);
			*rtp_fd = -1;
		}

		*rtp_fd = compy_dgram_socket(sa->sa_family, client_ip, cli_rtp);
		if (*rtp_fd < 0) {
			compy_respond_internal_error(ctx);
			return;
		}

		*rtcp_fd = compy_dgram_socket(sa->sa_family, client_ip, cli_rtcp);
		if (*rtcp_fd < 0) {
			close(*rtp_fd);
			*rtp_fd = -1;
			compy_respond_internal_error(ctx);
			return;
		}

		rtp_t = compy_transport_udp(*rtp_fd);
		rtcp_t = compy_transport_udp(*rtcp_fd);
		self->is_tcp = false;

		/* Get server-side ports */
		struct sockaddr_storage local;
		socklen_t llen = sizeof(local);
		uint16_t srv_rtp = 0, srv_rtcp = 0;
		if (getsockname(*rtp_fd, (struct sockaddr *)&local, &llen) == 0) {
			if (local.ss_family == AF_INET6)
				srv_rtp = ntohs(((struct sockaddr_in6 *)&local)->sin6_port);
			else
				srv_rtp = ntohs(((struct sockaddr_in *)&local)->sin_port);
		}
		llen = sizeof(local);
		if (getsockname(*rtcp_fd, (struct sockaddr *)&local, &llen) == 0) {
			if (local.ss_family == AF_INET6)
				srv_rtcp = ntohs(((struct sockaddr_in6 *)&local)->sin6_port);
			else
				srv_rtcp = ntohs(((struct sockaddr_in *)&local)->sin_port);
		}

		compy_header(ctx, COMPY_HEADER_TRANSPORT,
			     "RTP/AVP/UDP;unicast;client_port=%" PRIu16 "-%" PRIu16
			     ";server_port=%" PRIu16 "-%" PRIu16,
			     cli_rtp, cli_rtcp, srv_rtp, srv_rtcp);

		RSS_DEBUG("client SETUP: %s UDP client=%u-%u server=%u-%u",
			  is_audio ? "audio" : "video", cli_rtp, cli_rtcp, srv_rtp, srv_rtcp);
	}

	if (is_backchannel) {
		/* Backchannel: receive-only, create Compy_Backchannel */
		Compy_BackchannelConfig bc_cfg = {.payload_type = 0, .clock_rate = 8000};
		rsd_bc_recv_t *recv = calloc(1, sizeof(rsd_bc_recv_t));
		if (!recv) {
			VCALL_SUPER(rtp_t, Compy_Droppable, drop);
			VCALL_SUPER(rtcp_t, Compy_Droppable, drop);
			compy_respond_internal_error(ctx);
			return;
		}
		recv->speaker_ring_ptr = &self->speaker_ring;
		rsd_bc_dec_init(&recv->dec, rsd_bc_enabled_mask(self->srv->cfg));
		self->bc_recv = recv;
		self->backchannel = Compy_Backchannel_new(
			bc_cfg, DYN(rsd_bc_recv_t, Compy_AudioReceiver, recv));
		/* Keep the RTCP transport for the receiver reports we owe
		 * the client's sender; the RTP-direction one has no use on
		 * a receive-only track (both leaked here before). */
		self->bc_rtcp_t = rtcp_t;
		self->bc_has_rtcp_t = true;
		self->bc_last_rr = rss_timestamp_us();
		VCALL_SUPER(rtp_t, Compy_Droppable, drop);
		char bc_names[48];
		RSS_INFO("client SETUP: backchannel ready (%s offered)",
			 rsd_bc_codec_names(recv->dec.enabled, bc_names, sizeof(bc_names)));
	} else if (is_audio) {
		if (!self->srv->has_audio) {
			/* Built above, consumed by nothing on this return --
			 * the wrapper pair leaked here whenever a client
			 * raced rsd's lazy audio-ring attach. */
			VCALL_SUPER(rtp_t, Compy_Droppable, drop);
			VCALL_SUPER(rtcp_t, Compy_Droppable, drop);
			compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Audio not available");
			return;
		}
		/* Determine PT and clock from the reader's cached fields */
		int apt = 0;
		int aclk = 8000;
		{
			uint32_t acodec = atomic_load(&self->srv->audio_sdp_codec);
			if (atomic_load(&self->srv->audio_sdp_clock))
				aclk = (int)atomic_load(&self->srv->audio_sdp_clock);
			switch (acodec) {
			case RSD_CODEC_PCMU:
				apt = 0;
				break;
			case RSD_CODEC_PCMA:
				apt = 8;
				break;
			case RSD_CODEC_AAC:
				apt = RSD_AUDIO_PT_AAC;
				break;
			case RSD_CODEC_OPUS:
				apt = RSD_AUDIO_PT_OPUS;
				aclk = 48000; /* RFC 7587: always 48kHz RTP clock */
				break;
			default:
				apt = RSD_AUDIO_PT_L16;
				break;
			}
		}
		self->audio.rtp = Compy_RtpTransport_new(rtp_t, apt, aclk);
		self->audio_clock = (uint32_t)aclk;
		self->audio.rtcp = Compy_Rtcp_new(self->audio.rtp, rtcp_t, "raptor@camera");
	} else {
		/* Video SETUP — reject if this stream has no video */
		if (!self->srv->video[self->stream_idx].last_width) {
			VCALL_SUPER(rtp_t, Compy_Droppable, drop);
			VCALL_SUPER(rtcp_t, Compy_Droppable, drop);
			compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Video not available");
			return;
		}
		self->video_codec = self->srv->video[self->stream_idx].last_codec;
		if (self->video_codec == 2 || self->video_codec == 3) {
			self->video.rtp =
				Compy_RtpTransport_new(rtp_t, RSD_JPEG_PT, RSD_VIDEO_CLOCK);
			self->video.jpeg = Compy_JpegTransport_new(self->video.rtp);
		} else {
			self->video.rtp =
				Compy_RtpTransport_new(rtp_t, RSD_VIDEO_PT, RSD_VIDEO_CLOCK);
			self->video.nal = Compy_NalTransport_new(self->video.rtp);
		}
		self->video.rtcp = Compy_Rtcp_new(self->video.rtp, rtcp_t, "raptor@camera");
	}

	/* Generate session ID */
	if (!self->session_id) {
		FILE *f = fopen("/dev/urandom", "r");
		if (f) {
			if (fread(&self->session_id, sizeof(self->session_id), 1, f) != 1)
				self->session_id = 0;
			fclose(f);
		}
		if (!self->session_id) {
			compy_respond(ctx, COMPY_STATUS_INTERNAL_SERVER_ERROR, "RNG unavailable");
			return;
		}
	}

	compy_header(ctx, COMPY_HEADER_SESSION, "%" PRIu64 ";timeout=%d", self->session_id,
		     self->srv->session_timeout);
	compy_respond_ok(ctx);
}

static void rsd_client_t_play(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);

	/* A session may carry only the ONVIF backchannel: with the
	 * backchannel Require tag, PLAY also starts the client-to-server
	 * audio, and talk-back clients such as Scrypted's ONVIF intercom
	 * set up nothing else. */
	if (!self->video.nal && !self->video.jpeg && !self->audio.rtp && !self->backchannel) {
		compy_respond(ctx, COMPY_STATUS_METHOD_NOT_VALID_IN_THIS_STATE, "SETUP not done");
		return;
	}

	int idx = detect_stream_idx(self->srv, req->start_line.uri);
	if (idx < 0 || idx != self->stream_idx) {
		compy_respond(ctx, COMPY_STATUS_NOT_FOUND, "Unknown stream endpoint");
		return;
	}

	/* Build and send the PLAY response BEFORE enabling playback.
	 * This ensures the RTP-Info header is on the TCP connection
	 * before any RTP data — otherwise the client can't calibrate
	 * timestamps and reports "No video PTS." */

	/* Build RTP-Info header (RFC 2326 Section 12.33) with the starts
	 * that rsd_play_ts_starts chose. */
	{
		char rtp_info[512];
		rsd_rtp_info_track_t video = {0}, audio = {0};

		if (self->video.rtp) {
			video = (rsd_rtp_info_track_t){true,
						       Compy_RtpTransport_get_seq(self->video.rtp),
						       self->play_video_ts_rand};
		}
		if (self->audio.rtp) {
			audio = (rsd_rtp_info_track_t){true,
						       Compy_RtpTransport_get_seq(self->audio.rtp),
						       self->play_audio_ts_rand};
		}
		int n = rsd_rtp_info_build(rtp_info, sizeof(rtp_info), req->start_line.uri.ptr,
					   req->start_line.uri.len, &video, &audio);
		if (n < 0) {
			RSS_WARN("PLAY refused: a %zu-byte request URI does not fit RTP-Info",
				 req->start_line.uri.len);
			compy_respond(ctx, COMPY_STATUS_REQUEST_URI_TOO_LARGE,
				      "Request-URI Too Large");
			return;
		}
		if (n > 0)
			compy_header(ctx, COMPY_HEADER_RTP_INFO, "%s", rtp_info);
	}

	/* Range for live stream — use npt=0.000- (same as live555) so
	 * clients compute stream position from the RTP-Info rtptime. */
	compy_header(ctx, COMPY_HEADER_RANGE, "npt=0.000-");
	compy_header(ctx, COMPY_HEADER_SESSION, "%" PRIu64, self->session_id);
	compy_respond_ok(ctx);

	/* Backdate last_rtcp so the first SR fires RSD_SR_FIRST_US after
	 * PLAY, not a full interval. Here and not with the deferred flags:
	 * the send thread, which may still be in a frame from before a
	 * PAUSE, reads and writes it under write_lock, which dispatch holds. */
	int64_t sr_base = rss_timestamp_us() - (RSD_SR_INTERVAL_US - RSD_SR_FIRST_US);
	self->video.last_rtcp = sr_base;
	self->audio.last_rtcp = sr_base;

	/* Defer flag-setting until after compy_dispatch returns and
	 * write_lock is released — avoids lock-order inversion with
	 * clients_lock (reader threads hold clients_lock → write_lock). */
	self->play_pending = true;

	RSS_DEBUG("client PLAY%s (pending)",
		  (self->video.nal || self->video.jpeg) ? "" : " (audio only)");
}

static void rsd_client_t_pause_method(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);
	(void)req;

	self->video.playing = false;
	self->audio.playing = false;
	compy_respond_ok(ctx);
}

static void rsd_client_t_teardown(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);
	(void)req;

	self->video.playing = false;
	self->audio.playing = false;

	if (self->video.rtcp)
		(void)!Compy_Rtcp_send_bye(self->video.rtcp);
	if (self->audio.rtcp)
		(void)!Compy_Rtcp_send_bye(self->audio.rtcp);

	/* The RRs made this side a visible RTCP participant on the
	 * backchannel too; announce the leave the way the sending tracks
	 * do, ahead of the 200 where it cannot race the connection
	 * close. Dispatch already holds write_lock. */
	if (self->backchannel && self->bc_has_rtcp_t) {
		Compy_RtpReceiver *rcv = Compy_Backchannel_get_receiver(self->backchannel);
		if (rcv) {
			uint8_t bye_buf[104];
			ssize_t n = Compy_RtpReceiver_write_bye(
				rcv, RSD_BC_REPORTER_SSRC(self->session_id), rss_timestamp_us(),
				RSD_BC_CNAME, bye_buf, sizeof(bye_buf));
			if (n > 0) {
				struct iovec bye_iov[1] = {
					{.iov_base = bye_buf, .iov_len = (size_t)n}};
				VCALL(self->bc_rtcp_t, transmit,
				      (Compy_IoVecSlice)Slice99_typed_from_array(bye_iov));
			}
		}
	}

	compy_respond_ok(ctx);
	RSS_INFO("client TEARDOWN");
}

static void rsd_client_t_get_parameter(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);
	(void)self;
	(void)req;

	/* Keep-alive response */
	compy_respond_ok(ctx);
}

static void rsd_client_t_unknown(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);
	(void)self;

	/* SET_PARAMETER with no body is the standard keepalive; answer it
	 * 200 like GET_PARAMETER, because a 501 here makes strict clients
	 * drop the whole session. Actual parameters are another matter:
	 * none are understood, and RFC 2326 §10.9 wants 451 for that, not
	 * a silent 200 pretending they applied. */
	Compy_Method set_parameter = COMPY_METHOD_SET_PARAMETER;
	if (Compy_Method_eq(&req->start_line.method, &set_parameter)) {
		if (CharSlice99_is_empty(req->body))
			compy_respond_ok(ctx);
		else
			compy_respond(ctx, COMPY_STATUS_PARAMETER_NOT_UNDERSTOOD,
				      "Parameter Not Understood");
		return;
	}

	compy_respond(ctx, COMPY_STATUS_NOT_IMPLEMENTED, "Not implemented");
}

static Compy_ControlFlow rsd_client_t_before(VSelf, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);

	if (self->srv->auth) {
		bool retry =
			self->deferred && self->auth_retry_ok && self->auth_retry_cseq == req->cseq;
		if (!retry && compy_auth_check(self->srv->auth, ctx, req) != 0) {
			self->auth_retry_ok = false;
			return Compy_ControlFlow_Break;
		}
		self->auth_retry_ok = true;
		self->auth_retry_cseq = req->cseq;
	}
	self->authed = true;

	/* RFC 2326 §12.32: a request whose Require names a feature this
	 * server cannot honor MUST draw 551 with the unsupported tags in
	 * an Unsupported header -- silently proceeding tells the client
	 * its required feature is in effect when it is not. The only tag
	 * honored here is the ONVIF backchannel, and only while the
	 * config enables it (an ONVIF client answered 551 re-DESCRIBEs
	 * without the tag, which is the documented fallback). */
	CharSlice99 req_tags;
	if (Compy_HeaderMap_find(&req->header_map, COMPY_HEADER_REQUIRE, &req_tags)) {
		bool bc_on = rss_config_get_bool(self->srv->cfg, "rtsp", "backchannel", false);
		bool have_unsup = false;
		CharSlice99 first_unsup = CharSlice99_from_str("");
		char unsup[256];
		size_t un = 0;
		size_t i = 0;
		while (i < req_tags.len) {
			while (i < req_tags.len &&
			       (req_tags.ptr[i] == ' ' || req_tags.ptr[i] == '\t' ||
				req_tags.ptr[i] == ','))
				i++;
			size_t start = i;
			while (i < req_tags.len && req_tags.ptr[i] != ',')
				i++;
			size_t end = i;
			while (end > start &&
			       (req_tags.ptr[end - 1] == ' ' || req_tags.ptr[end - 1] == '\t'))
				end--;
			if (end == start)
				continue;
			CharSlice99 tag = CharSlice99_new(req_tags.ptr + start, end - start);
			if (bc_on && CharSlice99_primitive_eq(tag, COMPY_REQUIRE_ONVIF_BACKCHANNEL))
				continue;
			if (!have_unsup) {
				have_unsup = true;
				first_unsup = tag;
			}
			/* Append only whole tags: a partial copy would put a
			 * tag on the wire that the client never sent, and the
			 * slice length must never exceed what was written. */
			size_t sep = (un > 0) ? 2 : 0;
			if (sep + tag.len <= sizeof(unsup) - un) {
				if (sep) {
					unsup[un] = ',';
					unsup[un + 1] = ' ';
				}
				memcpy(unsup + un + sep, tag.ptr, tag.len);
				un += sep + tag.len;
			}
		}
		if (have_unsup) {
			if (un == 0) {
				/* Every unsupported tag was longer than the
				 * buffer; name a prefix of the first rather
				 * than sending an empty Unsupported header. */
				un = first_unsup.len < sizeof(unsup) ? first_unsup.len
								     : sizeof(unsup);
				memcpy(unsup, first_unsup.ptr, un);
			}
			compy_respond_option_not_supported(ctx, CharSlice99_new(unsup, un));
			return Compy_ControlFlow_Break;
		}
	}

	return Compy_ControlFlow_Continue;
}

static void rsd_client_t_after(VSelf, ssize_t ret, Compy_Context *ctx, const Compy_Request *req)
{
	VSELF(rsd_client_t);
	(void)self;
	(void)ret;
	(void)ctx;
	(void)req;
}

static void rsd_client_t_drop(VSelf)
{
	VSELF(rsd_client_t);
	(void)self;
	/* Cleanup handled by remove_client in rsd_server.c */
}

/* Register interface implementations (Droppable must come before Controller) */
impl(Compy_Droppable, rsd_client_t);
impl(Compy_Controller, rsd_client_t);

/* ── Connection writer ── */

/* A write that fails or runs out of time leaves the interleaved stream cut
 * mid-packet, so the connection cannot continue: shut it down. Every thread
 * blocked on it wakes, and the event loop sees the EOF and reaps the
 * client. */
void rsd_client_abort(rsd_client_t *client, bool stalled)
{
	if (atomic_exchange(&client->aborted, true))
		return;
	char addrstr[INET6_ADDRSTRLEN];
	const char *who = rss_addr_str(&client->addr, addrstr, sizeof(addrstr));
	if (stalled)
		RSS_WARN("client %s:%u not reading for %ds, disconnecting", who,
			 rss_addr_port(&client->addr), client->srv->send_timeout);
	else
		RSS_DEBUG("client %s:%u write failed, disconnecting", who,
			  rss_addr_port(&client->addr));
	shutdown(client->fd, SHUT_RDWR);
}

/* One write call gets send_timeout seconds in total. SO_SNDTIMEO alone is
 * per syscall, so a peer that opens its window a byte at a time keeps
 * resetting it and the writer never gives up. */
static ssize_t rsd_conn_send(rsd_client_t *c, const char *p, size_t len)
{
	int64_t deadline = rss_timestamp_us() + (int64_t)c->srv->send_timeout * 1000000;
	size_t off = 0;

	while (off < len) {
		ssize_t n = send(c->fd, p + off, len - off, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			int64_t left = deadline - rss_timestamp_us();
			if (left <= 0) {
				errno = EAGAIN;
				return -1;
			}
			struct pollfd pfd = {.fd = c->fd, .events = POLLOUT};
			(void)poll(&pfd, 1, (int)((left + 999) / 1000));
			continue;
		}
		return -1;
	}
	return (ssize_t)off;
}

static void rsd_conn_check(rsd_conn_writer_t *self, bool ok, int err)
{
	if (!ok)
		rsd_client_abort(self->client, err == EAGAIN || err == EWOULDBLOCK);
}

static ssize_t rsd_conn_write(rsd_conn_writer_t *self, const char *p, size_t len)
{
	ssize_t n;
#ifdef COMPY_HAS_TLS
	if (self->client->tls)
		n = VCALL(self->inner, write, CharSlice99_new((char *)p, len));
	else
#endif
		n = rsd_conn_send(self->client, p, len);
	int err = errno;
	rsd_conn_check(self, n == (ssize_t)len, err);
	return n;
}

static bool rsd_conn_batch_flush(rsd_conn_writer_t *self)
{
	size_t len = self->batch_len;

	self->batch_len = 0;
	return len == 0 || rsd_conn_write(self, self->batch, len) == (ssize_t)len;
}

/* From here to rsd_conn_batch_end() the caller holds write_lock. */
void rsd_conn_batch_begin(rsd_client_t *client)
{
	client->cw.batching = true;
}

/* False when a write of this batch failed, the final one or an earlier one:
 * rsd_conn_write has then already shut the connection down, so the caller only
 * stops sending the rest of the frame. */
bool rsd_conn_batch_end(rsd_client_t *client)
{
	client->cw.batching = false;
	return rsd_conn_batch_flush(&client->cw) && !atomic_load(&client->aborted);
}

static ssize_t rsd_conn_writer_t_write(VSelf, CharSlice99 data)
{
	VSELF(rsd_conn_writer_t);

	/* Allocated here, so clients with UDP transports never need it */
	if (self->batching && !self->batch)
		self->batch = malloc(RSD_BATCH_SIZE);
	if (!self->batching || !self->batch)
		return rsd_conn_write(self, data.ptr, data.len);

	if (self->batch_len + data.len > RSD_BATCH_SIZE && !rsd_conn_batch_flush(self))
		return -1;
	if (data.len > RSD_BATCH_SIZE)
		return rsd_conn_write(self, data.ptr, data.len);
	memcpy(self->batch + self->batch_len, data.ptr, data.len);
	self->batch_len += data.len;
	return (ssize_t)data.len;
}

static void rsd_conn_writer_t_lock(VSelf)
{
	VSELF(rsd_conn_writer_t);
#ifdef COMPY_HAS_TLS
	if (self->client->tls)
		VCALL(self->inner, lock);
#else
	(void)self;
#endif
}

static void rsd_conn_writer_t_unlock(VSelf)
{
	VSELF(rsd_conn_writer_t);
#ifdef COMPY_HAS_TLS
	if (self->client->tls)
		VCALL(self->inner, unlock);
#else
	(void)self;
#endif
}

static size_t rsd_conn_writer_t_filled(VSelf)
{
	VSELF(rsd_conn_writer_t);
#ifdef COMPY_HAS_TLS
	if (self->client->tls)
		return VCALL(self->inner, filled);
#else
	(void)self;
#endif
	return 0;
}

static int rsd_conn_vwritef(rsd_conn_writer_t *self, const char *restrict fmt, va_list ap)
{
	char buf[1024];
	va_list ap2;
	va_copy(ap2, ap);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap2);
	va_end(ap2);
	if (n < 0)
		return -1;
	if ((size_t)n < sizeof(buf))
		return rsd_conn_write(self, buf, (size_t)n) == n ? n : -1;

	char *big = malloc((size_t)n + 1);
	if (!big)
		return -1;
	vsnprintf(big, (size_t)n + 1, fmt, ap);
	int rc = rsd_conn_write(self, big, (size_t)n) == n ? n : -1;
	free(big);
	return rc;
}

static int rsd_conn_writer_t_vwritef(VSelf, const char *restrict fmt, va_list ap)
{
	VSELF(rsd_conn_writer_t);
	return rsd_conn_vwritef(self, fmt, ap);
}

static int rsd_conn_writer_t_writef(VSelf, const char *restrict fmt, ...)
{
	VSELF(rsd_conn_writer_t);
	va_list ap;
	va_start(ap, fmt);
	int n = rsd_conn_vwritef(self, fmt, ap);
	va_end(ap);
	return n;
}

impl(Compy_Writer, rsd_conn_writer_t);

/* ── RTSP request parsing and dispatch ── */

void rsd_conn_writer_init(rsd_client_t *client)
{
	client->cw.client = client;
#ifdef COMPY_HAS_TLS
	if (client->tls)
		client->cw.inner = compy_tls_writer(client->tls);
#endif
}

/* Drop n bytes from the front of the receive buffer */
static void recv_consume(rsd_client_t *client, size_t n)
{
	if (n >= client->recv_len) {
		client->recv_len = 0;
		return;
	}
	memmove(client->recv_buf, client->recv_buf + n, client->recv_len - n);
	client->recv_len -= n;
}

/* Handle the complete TCP interleaved frames ($ + channel + 2-byte length +
 * payload) at the front of the buffer; they share the connection with RTSP
 * signaling. */
static void rsd_handle_interleaved(rsd_client_t *client)
{
	size_t off = 0;

	while (client->recv_len - off >= 4 && client->recv_buf[off] == '$') {
		const char *data = client->recv_buf + off;
		uint8_t channel = (uint8_t)data[1];
		uint16_t frame_len = ((uint8_t)data[2] << 8) | (uint8_t)data[3];
		if (4 + (size_t)frame_len > client->recv_len - off)
			break; /* incomplete frame */

		/* Route incoming RTCP to the correct handler for RR parsing */
		if (channel == client->video_rtcp_ch && client->video.rtcp)
			Compy_Rtcp_handle_incoming(client->video.rtcp, (const uint8_t *)data + 4,
						   frame_len);
		else if (channel == client->audio_rtcp_ch && client->audio.rtcp)
			Compy_Rtcp_handle_incoming(client->audio.rtcp, (const uint8_t *)data + 4,
						   frame_len);

		/* Backchannel data. Arrival instants drive the jitter and
		 * DLSR fields of the receiver reports rsd sends back. */
		if (client->backchannel) {
			Compy_RtpReceiver *recv =
				Compy_Backchannel_get_receiver(client->backchannel);
			if (recv) {
				uint8_t ch_type =
					(channel & 1) ? COMPY_CHANNEL_RTCP : COMPY_CHANNEL_RTP;
				Compy_RtpReceiver_feed_at(recv, ch_type, (const uint8_t *)data + 4,
							  frame_len, rss_timestamp_us());
			}
		}

		off += 4 + frame_len;
	}
	recv_consume(client, off);
}

/* A request the parser rejects can never become valid by waiting for more
 * bytes: answer 400 and end the connection instead of keeping it until the
 * buffer fills. */
static void rsd_reject_request(rsd_client_t *client)
{
	static const char resp[] = "RTSP/1.0 400 Bad Request\r\nCSeq: 0\r\n\r\n";

	if (rsd_control_lock(&client->write_lock, client->fd)) {
		(void)!rsd_conn_write(&client->cw, resp, sizeof(resp) - 1);
		pthread_mutex_unlock(&client->write_lock);
	}
	rsd_client_abort(client, false);
	client->recv_len = 0;
}

/* The RTP timestamps a PLAY declares in RTP-Info and then starts from: random
 * the first time (RFC 3550 §5.1), so clients can distinguish "timestamp=0" from
 * "no timestamp". A client that has played goes on after its last frame, as
 * RFC 2326 appendix B wants no jump: the readers never let its timestamps go
 * back, so a start behind them would be declared and not kept. The second in
 * between is ours: it leaves room for the frames a client that is still playing
 * gets until the PLAY is applied. Takes clients_lock, so not from the handler,
 * which holds write_lock. */
static void rsd_play_ts_starts(rsd_client_t *client)
{
	pthread_mutex_lock(&client->srv->clients_lock);
	client->play_video_ts_rand = client->has_last_video_client_ts
					     ? client->last_video_client_ts + RSD_VIDEO_CLOCK
					     : (uint32_t)rand();
	client->play_audio_ts_rand = client->has_last_audio_client_ts
					     ? client->last_audio_client_ts + client->audio_clock
					     : (uint32_t)rand();
	pthread_mutex_unlock(&client->srv->clients_lock);
}

bool rsd_handle_rtsp_data(rsd_client_t *client)
{
	/* Every complete request in the buffer is answered, in order. */
	for (;;) {
		rsd_handle_interleaved(client);
		if (client->recv_len == 0 || client->recv_buf[0] == '$')
			return true; /* nothing, or a frame still arriving */

		Compy_Request req = Compy_Request_uninit();
		CharSlice99 input = CharSlice99_new(client->recv_buf, client->recv_len);
		Compy_ParseResult result = Compy_Request_parse(&req, input);

		if (Compy_ParseResult_is_failure(result)) {
			rsd_reject_request(client);
			return true;
		}
		if (!Compy_ParseResult_is_complete(result))
			return true; /* the rest arrives with the next read */

		size_t consumed = client->recv_len;
		match(result)
		{
			of(Compy_ParseResult_Success, status)
			{
				match(*status)
				{
					of(Compy_ParseStatus_Complete, offset)
					{
						consumed = *offset;
					}
					otherwise
					{
					}
				}
			}
			otherwise
			{
			}
		}

		Compy_Method play = COMPY_METHOD_PLAY;
		if (Compy_Method_eq(&req.start_line.method, &play))
			rsd_play_ts_starts(client);

		Compy_Writer writer = DYN(rsd_conn_writer_t, Compy_Writer, &client->cw);
		Compy_Controller ctrl = DYN(rsd_client_t, Compy_Controller, client);
		if (!rsd_control_lock(&client->write_lock, client->fd)) {
			atomic_store_explicit(&client->ctl_wanted, true, memory_order_relaxed);
			return false;
		}
		atomic_store_explicit(&client->ctl_wanted, false, memory_order_relaxed);
		compy_dispatch(writer, ctrl, &req);
		pthread_mutex_unlock(&client->write_lock);
		if (client->describe_retry) {
			client->describe_retry = false;
			return false;
		}
		/* req points into the buffer: it is dead from here */
		recv_consume(client, consumed);

		/* Apply deferred PLAY — now that write_lock is released,
		 * we can safely take clients_lock (matching the lock order
		 * used by reader threads: clients_lock → write_lock). */
		if (client->play_pending) {
			client->play_pending = false;
			pthread_mutex_lock(&client->srv->clients_lock);
			if (client->video.nal || client->video.jpeg) {
				client->waiting_keyframe = (client->video.jpeg == NULL);
				client->video_ts_base_set = false;
				client->video_ts_rand = client->play_video_ts_rand;
				atomic_store(&client->video.playing, true);
				client->video_read_seq = 0;
			}
			if (client->audio.rtp) {
				client->audio_ts_base_set = false;
				client->audio_ts_rand = client->play_audio_ts_rand;
				atomic_store(&client->audio.playing, true);
			}
			pthread_mutex_unlock(&client->srv->clients_lock);

			if (client->video.nal && client->srv->idr_on_join) {
				/* Fast join: force a keyframe. The out-of-schedule
				 * IDR is a small burst to every connected viewer;
				 * idr_on_join=false trades join latency (up to one
				 * GOP) for undisturbed existing clients. */
				char resp[128];
				rss_ctrl_cmd(RSS_RUN_DIR "/rvd.sock", "request-idr", resp,
					     sizeof(resp), 1000);
				RSS_DEBUG("client PLAY (IDR requested)");
			}
		}
	}
}
