/*
 * rcd_rtsp_conn.h -- one RTSP pull session: a camera's video track over TCP
 *
 * Connects, authenticates (Basic or Digest), takes the first H.264 or
 * H.265 video track with interleaved RTP, and hands over whole access
 * units. Before the first frame it reports the stream: codec and size
 * (from the SDP or the SPS) and frame rate (from the SDP, the SPS's VUI,
 * or the first two frames' RTP timestamps). Keepalives (GET_PARAMETER or
 * OPTIONS, and RTCP receiver reports) are sent from housekeep().
 *
 * No threads and no state outside the conn: the caller polls rtsp_conn_fd(),
 * so a driver can run several in one thread (main and sub). Create conns on
 * one thread before sessions start (rtsp_conn_new fills raptor-common's
 * base64 table, which has no lock).
 */

#ifndef RCD_RTSP_CONN_H
#define RCD_RTSP_CONN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
	/* The stream is known; called once per session before the first frame.
	 * A nonzero return ends the session. codec: RTP_CODEC_H264 / _H265. */
	int (*on_start)(void *ud, int codec, int width, int height, int fps);
	/* One Annex-B access unit, parameter sets in front of keyframes.
	 * cam_us: the camera's RTP clock in microseconds. */
	void (*on_frame)(void *ud, const uint8_t *data, size_t len, uint64_t cam_us, bool key);
	/* A unit lost to packet loss or a malformed packet (after on_start). */
	void (*on_drop)(void *ud, uint64_t cam_us);
} rtsp_conn_cb_t;

typedef struct rtsp_conn rtsp_conn_t;

typedef struct {
	uint32_t lost, malformed, overflow, resyncs, dropped;
	uint32_t renewals; /* logins renewed after a keepalive's 401 (a new nonce) */
} rtsp_conn_stats_t;

/* url may carry credentials (rtsp://user:pass@host/path); au_cap bounds one
 * access unit. Returns NULL on a bad URL or no memory. */
rtsp_conn_t *rtsp_conn_new(const char *url, size_t au_cap, const rtsp_conn_cb_t *cb, void *ud);
void rtsp_conn_free(rtsp_conn_t *c);

/* The URL without credentials, for logs. */
const char *rtsp_conn_url(const rtsp_conn_t *c);
/* Why the last call failed, and whether it was a refused login (a caller
 * backs off rather than retrying a wrong password at once). */
const char *rtsp_conn_error(const rtsp_conn_t *c);
bool rtsp_conn_login_refused(const rtsp_conn_t *c);
void rtsp_conn_stats(const rtsp_conn_t *c, rtsp_conn_stats_t *out);

/* Connect and play. Blocks up to timeout_ms per step. Returns 0 or -1. */
int rtsp_conn_start(rtsp_conn_t *c, int timeout_ms);
/* The socket to poll for input, -1 when closed. */
int rtsp_conn_fd(const rtsp_conn_t *c);
/* Read what is there and deliver complete units. Returns 0, or -1 when the
 * session failed (closed, an error reply, on_start refused). */
int rtsp_conn_read(rtsp_conn_t *c);
/* Keepalives and the silence check; now_us is CLOCK_MONOTONIC. Returns 0,
 * or -1 when nothing came for too long. */
int rtsp_conn_housekeep(rtsp_conn_t *c, int64_t now_us);
/* TEARDOWN (best effort) and close; the conn can be started again. */
void rtsp_conn_stop(rtsp_conn_t *c);

#endif
