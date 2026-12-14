/*
 * rcd_rtsp.h -- RTSP client messages for network cameras
 *
 * What an RTSP 1.0 client needs to pull one video stream over TCP with
 * interleaved RTP (RFC 2326): the camera URL, requests, responses, Basic
 * and Digest auth (RFC 2617, MD5, qop=auth), the SDP's video track and
 * its parameter sets, and the interleaved frames that carry RTP and RTCP.
 * Pure functions, no I/O. Credentials never appear in rtsp_url_t.url,
 * which is what may be logged.
 */

#ifndef RCD_RTSP_H
#define RCD_RTSP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RTSP_DEFAULT_PORT 554
#define RTSP_URL_MAX	  384

typedef struct {
	char user[64], pass[64];
	char host[128];
	int port;
	char path[256];		/* "/..." */
	char url[RTSP_URL_MAX]; /* rtsp://host[:port]/path, no credentials */
} rtsp_url_t;

/* rtsp://[user[:pass]@]host[:port][/path]; user and pass are
 * percent-decoded. Returns 0, or -1. */
int rtsp_url_parse(const char *in, rtsp_url_t *out);

/* ── Responses ── */

enum { RTSP_AUTH_NONE = 0, RTSP_AUTH_BASIC, RTSP_AUTH_DIGEST };

typedef struct {
	int status;
	int cseq;
	char session[96]; /* without ";timeout=" */
	int timeout_s;	  /* 0 when the camera gave none */
	const char *body; /* points into the parsed buffer */
	size_t body_len;
	char content_base[RTSP_URL_MAX];
	/* WWW-Authenticate: Digest preferred over Basic */
	int auth;
	char realm[128], nonce[128], opaque[128];
	bool qop_auth, stale;
	int ch[2]; /* Transport interleaved=a-b, -1 when absent */
} rtsp_resp_t;

/* Parse one response at the start of buf. Returns the bytes it takes
 * (headers and body), 0 if more data is needed, -1 if it is not one. */
int rtsp_parse_response(const char *buf, size_t len, rtsp_resp_t *out);

/* ── Requests ── */

typedef struct {
	int scheme; /* RTSP_AUTH_* of the challenge answered */
	char user[64], pass[64];
	char realm[128], nonce[128], opaque[128];
	bool qop_auth;
	uint32_t nc;
	char cnonce[17];
} rtsp_auth_t;

/* Take a 401's challenge. cnonce: 16 hex digits the caller makes. */
void rtsp_auth_from(rtsp_auth_t *a, const rtsp_resp_t *r, const char *user, const char *pass,
		    const char *cnonce);

/* Build a request. auth may be NULL or carry RTSP_AUTH_NONE; session and
 * extra (whole header lines, each ending in CRLF) may be NULL. Returns
 * the length, or -1 when cap is too small. */
int rtsp_build_request(char *dst, size_t cap, const char *method, const char *uri, int cseq,
		       const char *session, rtsp_auth_t *auth, const char *extra);

/* MD5 of data as 32 lower-case hex digits (Digest auth). */
void rtsp_md5_hex(const void *data, size_t len, char out[33]);

/* ── SDP ── */

#define RTSP_SDP_PARAMS	   4
#define RTSP_SDP_PARAM_MAX 256

typedef struct {
	int codec; /* RTP_CODEC_H264 / RTP_CODEC_H265 */
	int pt;
	uint32_t rate;
	char control[RTSP_URL_MAX];
	int width, height; /* a=x-dimensions or a=framesize, 0 if absent */
	int fps;	   /* a=framerate, 0 if absent */
	/* sprop-parameter-sets (H.264) or sprop-vps/sps/pps (H.265), decoded */
	uint8_t param[RTSP_SDP_PARAMS][RTSP_SDP_PARAM_MAX];
	uint16_t param_len[RTSP_SDP_PARAMS];
	int nparams;
} rtsp_sdp_video_t;

/* The first H.264 or H.265 video track. Returns 0, or -1 when there is
 * none (or it uses interleaved packetization / DONL, which are not
 * supported). */
int rtsp_sdp_video(const char *sdp, size_t len, rtsp_sdp_video_t *out);

/* The track's URL: an absolute control as is, "*" or empty as the base,
 * otherwise base + "/" + control. Returns 0, or -1. */
int rtsp_control_url(char *dst, size_t cap, const char *base, const char *control);

/* ── Interleaved frames ── */

/* An interleaved frame ($, channel, 16-bit length, data) at the start of
 * buf. Returns the bytes it takes, 0 if more data is needed, -1 if buf
 * does not start with one (an RTSP message does). */
int rtsp_interleaved(const uint8_t *buf, size_t len, int *channel, const uint8_t **data,
		     size_t *dlen);

#endif
