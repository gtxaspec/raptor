/*
 * rcd_rtsp_conn.c -- one RTSP pull session: a camera's video track over TCP
 */

#include "rcd_rtsp_conn.h"
#include "rcd_rtp.h"
#include "rcd_rtsp.h"

#include <rss_http.h> /* rss_base64_init */

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>

#define RX_CAP		(128 * 1024) /* holds the largest interleaved frame twice */
#define SILENCE_US	(5 * 1000000LL)
#define RR_EVERY_US	(5 * 1000000LL)
#define MIN_KEEPALIVE_S 5

struct rtsp_conn {
	rtsp_url_t url;
	rtsp_conn_cb_t cb;
	void *ud;
	int fd;
	int cseq;
	char session[96];
	int timeout_s;
	rtsp_auth_t auth;
	rtsp_sdp_video_t sdp;
	char base[RTSP_URL_MAX];
	int ch_rtp, ch_rtcp;
	uint32_t ssrc; /* ours, for receiver reports */

	uint8_t *rx;
	size_t rx_len;

	rtp_depack_t dp;
	uint8_t *au;
	size_t au_cap;
	rtp_clock_t clk;

	/* before the stream is reported: the first keyframe, held for the next
	 * frame's timestamp when nothing else gives the frame rate */
	bool started, failed;
	uint8_t *held;
	size_t held_len;
	uint32_t held_ts;
	uint64_t held_us;

	int64_t last_rx, last_rr, last_keepalive;
	bool keepalive_options; /* the camera refused GET_PARAMETER */
	int keepalive_cseq;
	int reauths; /* 401s to keepalives in a row: a new nonce each time */
	bool login_refused;

	rtsp_conn_stats_t st;
	char err[128];
};

static int64_t mono_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int fail(rtsp_conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int fail(rtsp_conn_t *c, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->err, sizeof(c->err), fmt, ap);
	va_end(ap);
	return -1;
}

rtsp_conn_t *rtsp_conn_new(const char *url, size_t au_cap, const rtsp_conn_cb_t *cb, void *ud)
{
	/* raptor-common's base64 table fills itself on first use without a lock:
	 * fill it here, before any session runs on a camera thread */
	rss_base64_init();
	rtsp_conn_t *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	if (rtsp_url_parse(url, &c->url) < 0 || au_cap < 4096) {
		free(c);
		return NULL;
	}
	c->cb = *cb;
	c->ud = ud;
	c->fd = -1;
	c->au_cap = au_cap;
	c->rx = malloc(RX_CAP);
	c->au = malloc(au_cap);
	if (!c->rx || !c->au) {
		rtsp_conn_free(c);
		return NULL;
	}
	return c;
}

void rtsp_conn_free(rtsp_conn_t *c)
{
	if (!c)
		return;
	rtsp_conn_stop(c);
	free(c->rx);
	free(c->au);
	free(c->held);
	memset(&c->url, 0, sizeof(c->url)); /* credentials */
	memset(&c->auth, 0, sizeof(c->auth));
	free(c);
}

const char *rtsp_conn_url(const rtsp_conn_t *c)
{
	return c->url.url;
}

const char *rtsp_conn_error(const rtsp_conn_t *c)
{
	return c->err;
}

bool rtsp_conn_login_refused(const rtsp_conn_t *c)
{
	return c->login_refused;
}

void rtsp_conn_stats(const rtsp_conn_t *c, rtsp_conn_stats_t *out)
{
	*out = c->st;
	out->lost += c->dp.lost;
	out->malformed += c->dp.malformed;
	out->overflow += c->dp.overflow;
}

int rtsp_conn_fd(const rtsp_conn_t *c)
{
	return c->fd;
}

/* ── socket ── */

static int tcp_connect(rtsp_conn_t *c, int timeout_ms)
{
	char host[128], port[8];
	snprintf(port, sizeof(port), "%d", c->url.port);
	const char *h = c->url.host;
	size_t hl = strlen(h);
	if (h[0] == '[' && hl > 2) { /* IPv6 literal */
		memcpy(host, h + 1, hl - 2);
		host[hl - 2] = '\0';
	} else {
		snprintf(host, sizeof(host), "%s", h);
	}
	struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *res = NULL;
	int r = getaddrinfo(host, port, &hints, &res);
	if (r != 0)
		return fail(c, "cannot resolve %s: %s", c->url.host, gai_strerror(r));
	int fd = -1;
	for (struct addrinfo *a = res; a; a = a->ai_next) {
		fd = socket(a->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (fd < 0)
			continue;
		if (connect(fd, a->ai_addr, a->ai_addrlen) == 0)
			break;
		if (errno == EINPROGRESS) {
			struct pollfd p = {.fd = fd, .events = POLLOUT};
			int e = 0;
			socklen_t el = sizeof(e);
			if (poll(&p, 1, timeout_ms) == 1 &&
			    getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && e == 0)
				break;
		}
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd < 0)
		return fail(c, "cannot connect to %s:%d", c->url.host, c->url.port);
	c->fd = fd;
	return 0;
}

static int send_all(rtsp_conn_t *c, const void *data, size_t len, int timeout_ms)
{
	const uint8_t *p = data;
	while (len) {
		ssize_t n = send(c->fd, p, len, MSG_NOSIGNAL);
		if (n > 0) {
			p += n;
			len -= (size_t)n;
			continue;
		}
		if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			return fail(c, "send: %s", strerror(errno));
		struct pollfd pf = {.fd = c->fd, .events = POLLOUT};
		if (poll(&pf, 1, timeout_ms) <= 0)
			return fail(c, "send timed out");
	}
	return 0;
}

/* Read more into rx. Returns bytes read, 0 if none yet, -1 closed or error. */
static int rx_fill(rtsp_conn_t *c)
{
	if (c->rx_len == RX_CAP)
		return fail(c, "receive buffer full");
	ssize_t n = recv(c->fd, c->rx + c->rx_len, RX_CAP - c->rx_len, 0);
	if (n > 0) {
		c->rx_len += (size_t)n;
		c->last_rx = mono_us();
		return (int)n;
	}
	if (n == 0)
		return fail(c, "camera closed the connection");
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
		return 0;
	return fail(c, "recv: %s", strerror(errno));
}

static void rx_consume(rtsp_conn_t *c, size_t n)
{
	memmove(c->rx, c->rx + n, c->rx_len - n);
	c->rx_len -= n;
}

/* ── frames ── */

static void deliver_start(rtsp_conn_t *c, int fps)
{
	int w = c->sdp.width, h = c->sdp.height, f = 0;
	if (w <= 0 || h <= 0)
		rtp_sps_info(c->sdp.codec, c->dp.param[1], c->dp.param_len[1], &w, &h, &f);
	if (c->cb.on_start && c->cb.on_start(c->ud, c->sdp.codec, w, h, fps) != 0) {
		c->failed = true;
		fail(c, "stream refused (%dx%d@%d)", w, h, fps);
		return;
	}
	c->started = true;
}

static int known_fps(rtsp_conn_t *c)
{
	if (c->sdp.fps > 0)
		return c->sdp.fps;
	int w, h, f = 0;
	if (rtp_sps_info(c->sdp.codec, c->dp.param[1], c->dp.param_len[1], &w, &h, &f) == 0)
		return f;
	return 0;
}

static bool size_known(rtsp_conn_t *c)
{
	int w, h, f;
	return (c->sdp.width > 0 && c->sdp.height > 0) ||
	       rtp_sps_info(c->sdp.codec, c->dp.param[1], c->dp.param_len[1], &w, &h, &f) == 0;
}

static void on_au(void *ud, const rtp_au_t *au)
{
	rtsp_conn_t *c = ud;
	uint64_t cam_us = rtp_clock_us(&c->clk, au->rtp_ts);
	if (c->failed)
		return;
	if (au->damaged) {
		c->st.dropped++;
		if (c->started && c->cb.on_drop)
			c->cb.on_drop(c->ud, cam_us);
		return;
	}
	if (c->started) {
		c->cb.on_frame(c->ud, au->data, au->len, cam_us, au->key);
		return;
	}
	if (c->held_len) {
		uint32_t d = au->rtp_ts - c->held_ts;
		if (d == 0 || d >= 0x80000000u) /* the same picture, or one earlier */
			return;
		/* a camera below 1 fps is taken as 1 fps */
		int fps = d > c->clk.rate ? 1 : (int)((c->clk.rate + d / 2) / d);
		deliver_start(c, fps);
		if (!c->started)
			return;
		c->cb.on_frame(c->ud, c->held, c->held_len, c->held_us, true);
		c->held_len = 0;
		free(c->held);
		c->held = NULL;
		c->cb.on_frame(c->ud, au->data, au->len, cam_us, au->key);
		return;
	}
	if (!au->key || !size_known(c))
		return; /* wait for a keyframe the stream can be described from */
	int fps = known_fps(c);
	if (fps > 0) {
		deliver_start(c, fps);
		if (c->started)
			c->cb.on_frame(c->ud, au->data, au->len, cam_us, true);
		return;
	}
	if (!c->held)
		c->held = malloc(c->au_cap);
	if (!c->held)
		return;
	memcpy(c->held, au->data, au->len);
	c->held_len = au->len;
	c->held_ts = au->rtp_ts;
	c->held_us = cam_us;
}

/* Handle one complete thing at the start of rx. Returns bytes taken, 0 if
 * more data is needed, -1 on a fatal reply. */
static int rx_one(rtsp_conn_t *c, const uint8_t *b, size_t len)
{
	if (b[0] == '$') {
		int ch;
		const uint8_t *d;
		size_t n;
		int took = rtsp_interleaved(b, len, &ch, &d, &n);
		if (took <= 0)
			return took;
		if (ch == c->ch_rtp) {
			rtp_pkt_t p;
			if (rtp_parse(d, n, &p) == 0)
				rtp_depack_push(&c->dp, &p, on_au, c);
			else
				c->st.malformed++;
		}
		/* other channels (the camera's RTCP) are skipped */
		return took;
	}
	if (b[0] == 'R') {
		rtsp_resp_t r;
		int took = rtsp_parse_response((const char *)b, len, &r);
		if (took > 0) {
			bool ka = r.cseq == c->keepalive_cseq;
			if (ka && (r.status == 405 || r.status == 501)) {
				c->keepalive_options = true;
			} else if (ka && r.status == 401 && r.auth != RTSP_AUTH_NONE &&
				   c->reauths++ < 2) {
				/* the login's nonce aged out (Digest servers rotate
				 * them): answer the new challenge at once */
				char cnonce[sizeof(c->auth.cnonce)];
				memcpy(cnonce, c->auth.cnonce, sizeof(cnonce));
				rtsp_auth_from(&c->auth, &r, c->url.user, c->url.pass, cnonce);
				c->last_keepalive = 0;
				c->st.renewals++;
			} else if (r.status == 401 || r.status == 454) {
				c->login_refused = r.status == 401;
				return fail(c, "keepalive refused: %d", r.status);
			} else if (ka) {
				c->reauths = 0;
			}
			return took;
		}
		if (took == 0)
			return 0;
	}
	/* out of step: skip to the next frame marker */
	c->st.resyncs++;
	size_t i = 1;
	while (i < len && b[i] != '$')
		i++;
	return (int)i;
}

int rtsp_conn_read(rtsp_conn_t *c)
{
	if (c->fd < 0)
		return fail(c, "not connected");
	/* one fill a call, consumed by offset with one move at the end: a camera
	 * that keeps the socket readable cannot hold the caller's thread */
	int n = rx_fill(c);
	if (n < 0)
		return -1;
	size_t off = 0;
	while (off < c->rx_len) {
		int took = rx_one(c, c->rx + off, c->rx_len - off);
		if (took < 0)
			return -1;
		if (took == 0)
			break;
		off += (size_t)took;
		if (c->failed)
			return -1;
	}
	rx_consume(c, off);
	return 0;
}

/* ── requests ── */

static int request(rtsp_conn_t *c, const char *method, const char *uri, const char *extra,
		   rtsp_resp_t *r, int timeout_ms, bool with_session)
{
	char req[2048];
	for (int attempt = 0; attempt < 3; attempt++) {
		int n = rtsp_build_request(req, sizeof(req), method, uri, ++c->cseq,
					   with_session ? c->session : NULL, &c->auth, extra);
		if (n < 0)
			return fail(c, "%s request too long", method);
		if (send_all(c, req, (size_t)n, timeout_ms) < 0)
			return -1;
		int64_t deadline = mono_us() + (int64_t)timeout_ms * 1000;
		for (;;) {
			int took = 0;
			if (c->rx_len && c->rx[0] == '$') {
				int ch;
				const uint8_t *d;
				size_t dl;
				took = rtsp_interleaved(c->rx, c->rx_len, &ch, &d, &dl);
			} else if (c->rx_len) {
				took = rtsp_parse_response((const char *)c->rx, c->rx_len, r);
				if (took < 0)
					return fail(c, "%s: not an RTSP reply", method);
				if (took > 0 && r->cseq != c->cseq) {
					rx_consume(c, (size_t)took); /* a late reply */
					continue;
				}
				if (took > 0)
					break;
			}
			if (took > 0) {
				rx_consume(c, (size_t)took); /* media before the reply */
				continue;
			}
			int64_t left = (deadline - mono_us()) / 1000;
			struct pollfd p = {.fd = c->fd, .events = POLLIN};
			if (left <= 0 || poll(&p, 1, (int)left) <= 0)
				return fail(c, "%s: no reply", method);
			if (rx_fill(c) < 0)
				return -1;
		}
		/* r->body points into rx: the caller uses it before the next read */
		if (r->status != 401)
			return 0;
		if (!c->url.user[0])
			return fail(c, "%s: camera wants a login, the URL has none", method);
		if (c->auth.scheme != RTSP_AUTH_NONE && !r->stale && attempt > 0) {
			c->login_refused = true;
			return fail(c, "%s: login refused", method);
		}
		if (r->auth == RTSP_AUTH_NONE)
			return fail(c, "%s: unsupported login scheme", method);
		char cnonce[17];
		uint8_t rnd[8] = {0};
		int ufd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
		if (ufd >= 0) {
			if (read(ufd, rnd, sizeof(rnd)) < 0)
				memset(rnd, 0x5a, sizeof(rnd));
			close(ufd);
		}
		for (int i = 0; i < 8; i++)
			snprintf(cnonce + 2 * i, 3, "%02x", rnd[i]);
		rtsp_auth_from(&c->auth, r, c->url.user, c->url.pass, cnonce);
		rx_consume(c, (size_t)(r->body - (const char *)c->rx) + r->body_len);
	}
	c->login_refused = true;
	return fail(c, "%s: login refused", method);
}

/* Take the reply out of rx once its fields are used. */
static void done(rtsp_conn_t *c, const rtsp_resp_t *r)
{
	rx_consume(c, (size_t)(r->body - (const char *)c->rx) + r->body_len);
}

int rtsp_conn_start(rtsp_conn_t *c, int timeout_ms)
{
	rtsp_conn_stop(c);
	c->rx_len = 0;
	c->cseq = 0;
	c->session[0] = '\0';
	c->started = c->failed = false;
	c->held_len = 0;
	c->keepalive_options = false;
	c->reauths = 0;
	c->login_refused = false;
	c->err[0] = '\0';
	memset(&c->auth, 0, sizeof(c->auth));
	if (tcp_connect(c, timeout_ms) < 0)
		return -1;
	c->last_rx = c->last_rr = c->last_keepalive = mono_us();

	rtsp_resp_t r;
	if (request(c, "DESCRIBE", c->url.url, "Accept: application/sdp\r\n", &r, timeout_ms,
		    false) < 0)
		goto out;
	if (r.status != 200) {
		fail(c, "DESCRIBE: %d", r.status);
		goto out;
	}
	if (rtsp_sdp_video(r.body, r.body_len, &c->sdp) < 0) {
		fail(c, "no H.264 or H.265 video track");
		goto out;
	}
	snprintf(c->base, sizeof(c->base), "%s", r.content_base[0] ? r.content_base : c->url.url);
	done(c, &r);

	rtp_depack_init(&c->dp, c->sdp.codec, c->au, c->au_cap);
	for (int i = 0; i < c->sdp.nparams; i++)
		rtp_depack_set_param(&c->dp, c->sdp.param[i], c->sdp.param_len[i]);
	rtp_clock_init(&c->clk, c->sdp.rate);

	char track[RTSP_URL_MAX];
	if (rtsp_control_url(track, sizeof(track), c->base, c->sdp.control) < 0) {
		fail(c, "track URL too long");
		goto out;
	}
	if (request(c, "SETUP", track, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n", &r,
		    timeout_ms, false) < 0)
		goto out;
	if (r.status != 200 || !r.session[0]) {
		fail(c, "SETUP: %d%s", r.status, r.session[0] ? "" : " (no session)");
		goto out;
	}
	snprintf(c->session, sizeof(c->session), "%s", r.session);
	c->timeout_s = r.timeout_s > 0 ? r.timeout_s : 60;
	c->ch_rtp = r.ch[0] >= 0 ? r.ch[0] : 0;
	c->ch_rtcp = r.ch[1] >= 0 ? r.ch[1] : c->ch_rtp + 1;
	done(c, &r);

	if (request(c, "PLAY", c->base, "Range: npt=0.000-\r\n", &r, timeout_ms, true) < 0)
		goto out;
	if (r.status != 200) {
		fail(c, "PLAY: %d", r.status);
		goto out;
	}
	done(c, &r);
	uint8_t rnd[4] = {0};
	int ufd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (ufd >= 0) {
		if (read(ufd, rnd, sizeof(rnd)) < 0)
			memset(rnd, 0x3c, sizeof(rnd));
		close(ufd);
	}
	c->ssrc = ((uint32_t)rnd[0] << 24) | ((uint32_t)rnd[1] << 16) | ((uint32_t)rnd[2] << 8) |
		  rnd[3];
	c->last_rx = c->last_rr = c->last_keepalive = mono_us();
	return 0;
out:
	close(c->fd);
	c->fd = -1;
	return -1;
}

int rtsp_conn_housekeep(rtsp_conn_t *c, int64_t now_us)
{
	if (c->fd < 0)
		return -1;
	if (now_us - c->last_rx > SILENCE_US)
		return fail(c, "no data for %lld s", (long long)(SILENCE_US / 1000000));
	if (now_us - c->last_rr >= RR_EVERY_US) {
		uint8_t pkt[4 + 8];
		int n = rtcp_build_rr(pkt + 4, sizeof(pkt) - 4, c->ssrc);
		pkt[0] = '$';
		pkt[1] = (uint8_t)c->ch_rtcp;
		pkt[2] = 0;
		pkt[3] = (uint8_t)n;
		if (send_all(c, pkt, (size_t)(4 + n), 1000) < 0)
			return -1;
		c->last_rr = now_us;
	}
	int every = c->timeout_s / 2 > MIN_KEEPALIVE_S ? c->timeout_s / 2 : MIN_KEEPALIVE_S;
	if (now_us - c->last_keepalive >= (int64_t)every * 1000000) {
		char req[2048];
		const char *m = c->keepalive_options ? "OPTIONS" : "GET_PARAMETER";
		int n = rtsp_build_request(req, sizeof(req), m, c->base, ++c->cseq, c->session,
					   &c->auth, NULL);
		if (n < 0)
			return fail(c, "%s request too long", m);
		if (send_all(c, req, (size_t)n, 1000) < 0)
			return -1;
		c->keepalive_cseq = c->cseq;
		c->last_keepalive = now_us;
	}
	return 0;
}

void rtsp_conn_stop(rtsp_conn_t *c)
{
	if (c->fd < 0)
		return;
	if (c->session[0]) {
		char req[2048];
		int n = rtsp_build_request(req, sizeof(req), "TEARDOWN", c->base, ++c->cseq,
					   c->session, &c->auth, NULL);
		if (n > 0)
			(void)send(c->fd, req, (size_t)n, MSG_NOSIGNAL | MSG_DONTWAIT);
	}
	close(c->fd);
	c->fd = -1;
	c->session[0] = '\0';
	free(c->held);
	c->held = NULL;
	c->held_len = 0;
}
