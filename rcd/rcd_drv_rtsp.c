/*
 * rcd_drv_rtsp.c -- network cameras over RTSP (any camera that serves
 * H.264 or H.265 RTSP: other raptor cameras, ONVIF cameras, NVRs)
 *
 * Config, per [cameraN] with type = rtsp:
 *   url            rtsp://[user:pass@]host[:port]/path   main stream (required)
 *   sub_url        the same for the sub stream (optional; used when sub = true)
 *   main_frame_kb  largest access unit taken on main (default 1024)
 *   sub_frame_kb   the same on sub (default 256)
 *
 * The camera's RTP clock is its own clock for rcd_tsmap; size and frame
 * rate come from the SDP or the stream (rcd_rtsp_conn.c). RTSP has no
 * keyframe request, so consumers' requests are taken and dropped.
 */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <raptor_hal.h> /* RSS_CODEC_* */
#include <rss_common.h>

#include "rcd.h"
#include "rcd_rtp.h"
#include "rcd_rtsp_conn.h"

#define START_TIMEOUT_MS     5000
#define FIRST_FRAME_US	     (10 * 1000000LL) /* a keyframe must come within this */
#define TICK_US		     1000000LL
#define LOGIN_BACKOFF_US     (2 * 1000000LL)
#define LOGIN_BACKOFF_MAX_US (60 * 1000000LL)

typedef struct {
	rcd_cam_t *c;
	int idx;
} sink_t;

typedef struct {
	char url[2][512];
	int frame_kb[2];
	rtsp_conn_t *conn[2];
	sink_t sink[2];
	bool streaming;	 /* every configured stream is open this session */
	int login_fails; /* refused logins in a row: the next try backs off */
	uint32_t renewals[2];
} priv_t;

static const char *const which[2] = {"main", "sub"};

static int on_start(void *ud, int codec, int width, int height, int fps)
{
	sink_t *s = ud;
	rcd_cam_t *c = s->c;
	priv_t *p = c->priv;
	int rc = codec == RTP_CODEC_H265 ? RSS_CODEC_H265 : RSS_CODEC_H264;
	if (rcd_stream_open(c, s->idx, rc, width, height, fps) < 0)
		return -1;
	if (s->idx == RCD_MAIN) {
		/* the status reports the stream's codec, not a configured one */
		pthread_mutex_lock(&c->info_lock);
		c->codec = rc;
		pthread_mutex_unlock(&c->info_lock);
	}
	bool all = true;
	for (int i = 0; i < 2; i++)
		if (p->conn[i] && !c->st[i].open)
			all = false;
	if (all && !p->streaming) {
		p->streaming = true;
		p->login_fails = 0;
		rcd_streaming(c);
	}
	return 0;
}

static void on_frame(void *ud, const uint8_t *data, size_t len, uint64_t cam_us, bool key)
{
	sink_t *s = ud;
	rss_iov_t iov = {.data = data, .length = (uint32_t)len};
	rcd_publish(s->c, s->idx, &iov, 1, cam_us, key);
}

static void on_drop(void *ud, uint64_t cam_us)
{
	sink_t *s = ud;
	rcd_drop(s->c, s->idx, cam_us);
}

static const rtsp_conn_cb_t callbacks = {
	.on_start = on_start,
	.on_frame = on_frame,
	.on_drop = on_drop,
};

static int drv_init(rcd_cam_t *c, rss_config_t *cfg, const char *sec)
{
	priv_t *p = calloc(1, sizeof(*p));
	if (!p)
		return -1;
	rss_strlcpy(p->url[0], rss_config_get_str(cfg, sec, "url", ""), sizeof(p->url[0]));
	rss_strlcpy(p->url[1], rss_config_get_str(cfg, sec, "sub_url", ""), sizeof(p->url[1]));
	p->frame_kb[0] = rss_config_get_int(cfg, sec, "main_frame_kb", 1024);
	p->frame_kb[1] = rss_config_get_int(cfg, sec, "sub_frame_kb", 256);
	if (!p->url[0][0]) {
		RSS_ERROR("%s: rtsp camera needs url", sec);
		free(p);
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		if (i == RCD_SUB && (!c->want_sub || !p->url[1][0]))
			continue;
		if (p->frame_kb[i] < 16 || p->frame_kb[i] > 8192) {
			RSS_ERROR("%s: %s_frame_kb must be 16..8192", sec, which[i]);
			goto bad;
		}
		p->sink[i] = (sink_t){.c = c, .idx = i};
		p->conn[i] = rtsp_conn_new(p->url[i], (size_t)p->frame_kb[i] * 1024, &callbacks,
					   &p->sink[i]);
		if (!p->conn[i]) {
			RSS_ERROR("%s: bad %s url", sec, i ? "sub_url" : "url");
			goto bad;
		}
		RSS_INFO("%s: %s %s", sec, which[i], rtsp_conn_url(p->conn[i]));
	}
	/* the URLs may carry credentials: keep only the conns' copies */
	memset(p->url, 0, sizeof(p->url));
	c->priv = p;
	return 0;
bad:
	for (int i = 0; i < 2; i++)
		rtsp_conn_free(p->conn[i]);
	memset(p, 0, sizeof(*p));
	free(p);
	return -1;
}

static void stop_all(priv_t *p)
{
	for (int i = 0; i < 2; i++)
		if (p->conn[i])
			rtsp_conn_stop(p->conn[i]);
}

static int drv_session(rcd_cam_t *c)
{
	priv_t *p = c->priv;
	p->streaming = false;
	/* after a refused login, wait 2 s, 4 s, 8 s ... up to a minute: many
	 * cameras lock an account or an address that keeps failing */
	if (p->login_fails > 0) {
		int64_t wait = LOGIN_BACKOFF_US << (p->login_fails < 5 ? p->login_fails - 1 : 5);
		if (wait > LOGIN_BACKOFF_MAX_US)
			wait = LOGIN_BACKOFF_MAX_US;
		int64_t until = rss_timestamp_us() + wait;
		while (rcd_should_run(c) && rss_timestamp_us() < until)
			usleep(100000);
	}
	for (int i = 0; i < 2; i++) {
		if (!p->conn[i])
			continue;
		if (!rcd_should_run(c)) {
			stop_all(p);
			return 0;
		}
		if (rtsp_conn_start(p->conn[i], START_TIMEOUT_MS) < 0) {
			rcd_error(c, "%s: %s", which[i], rtsp_conn_error(p->conn[i]));
			if (rtsp_conn_login_refused(p->conn[i]))
				p->login_fails++;
			stop_all(p);
			return -1;
		}
	}
	int64_t started = rss_timestamp_us(), next_tick = started + TICK_US;
	int ret = 0;
	while (rcd_should_run(c)) {
		struct pollfd pf[2];
		int map[2], n = 0;
		for (int i = 0; i < 2; i++) {
			if (!p->conn[i])
				continue;
			pf[n] = (struct pollfd){.fd = rtsp_conn_fd(p->conn[i]), .events = POLLIN};
			map[n++] = i;
		}
		int r = poll(pf, (nfds_t)n, 200);
		if (r < 0 && errno != EINTR) {
			rcd_error(c, "poll: %s", strerror(errno));
			ret = -1;
			break;
		}
		for (int k = 0; k < n && r > 0; k++) {
			if (!(pf[k].revents & (POLLIN | POLLERR | POLLHUP)))
				continue;
			if (rtsp_conn_read(p->conn[map[k]]) < 0) {
				rcd_error(c, "%s: %s", which[map[k]],
					  rtsp_conn_error(p->conn[map[k]]));
				if (rtsp_conn_login_refused(p->conn[map[k]]))
					p->login_fails++;
				ret = -1;
				goto out;
			}
		}
		int64_t now = rss_timestamp_us();
		for (int i = 0; i < 2; i++) {
			if (!p->conn[i])
				continue;
			if (rtsp_conn_housekeep(p->conn[i], now) < 0) {
				rcd_error(c, "%s: %s", which[i], rtsp_conn_error(p->conn[i]));
				ret = -1;
				goto out;
			}
			rtsp_conn_stats_t st;
			rtsp_conn_stats(p->conn[i], &st);
			if (st.renewals != p->renewals[i]) {
				p->renewals[i] = st.renewals;
				RSS_INFO("camera%d: %s: login renewed (a new nonce)", c->index,
					 which[i]);
			}
			(void)rcd_keyframe_wanted(c, i); /* RTSP has no way to ask */
			if (!c->st[i].open && now - started > FIRST_FRAME_US) {
				rcd_error(c, "%s: no usable keyframe in %d s", which[i],
					  (int)(FIRST_FRAME_US / 1000000));
				ret = -1;
				goto out;
			}
		}
		if (now >= next_tick) {
			next_tick = now + TICK_US;
			if (rcd_tick(c) < 0) {
				ret = -1;
				break;
			}
		}
	}
out:
	stop_all(p);
	return ret;
}

static void drv_cleanup(rcd_cam_t *c)
{
	priv_t *p = c->priv;
	if (!p)
		return;
	for (int i = 0; i < 2; i++)
		rtsp_conn_free(p->conn[i]);
	free(p);
	c->priv = NULL;
}

const rcd_driver_t rcd_drv_rtsp = {
	.name = "rtsp",
	.init = drv_init,
	.session = drv_session,
	.cleanup = drv_cleanup,
	.network = true,
	.session_clock = true,
};
