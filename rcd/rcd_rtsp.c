/*
 * rcd_rtsp.c -- RTSP client messages for network cameras
 */

#include "rcd_rtsp.h"
#include "rcd_rtp.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <rss_http.h> /* rss_base64_decode */

#define RTSP_MAX_HEADER 8192

/* A decimal number from the camera in s[0..n): spaces or tabs, then digits,
 * clamped to 0..INT_MAX; *used gets the characters taken. Bounded on
 * purpose: strtol and atoi skip any whitespace, CR and LF included, so on a
 * header with an empty value they read past the header's end (and are
 * undefined on overflow). */
static int num_n(const char *s, size_t n, size_t *used)
{
	size_t i = 0;
	while (i < n && (s[i] == ' ' || s[i] == '\t'))
		i++;
	long long v = 0;
	for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
		v = v * 10 + (s[i] - '0');
		if (v > INT_MAX)
			v = INT_MAX;
	}
	if (used)
		*used = i;
	return (int)v;
}

/* The same for a NUL-terminated copy. */
static int num(const char *s)
{
	return num_n(s, strlen(s), NULL);
}

static bool copy(char *dst, size_t cap, const char *src, size_t n)
{
	if (n >= cap)
		return false;
	memcpy(dst, src, n);
	dst[n] = '\0';
	return true;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c = tolower(c);
	return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Percent-decode src[0..n) into dst. */
static bool pct_decode(char *dst, size_t cap, const char *src, size_t n)
{
	size_t o = 0;
	for (size_t i = 0; i < n; i++) {
		int c = (unsigned char)src[i];
		if (c == '%') {
			if (i + 2 >= n)
				return false;
			int h = hexval(src[i + 1]), l = hexval(src[i + 2]);
			if (h < 0 || l < 0)
				return false;
			c = h * 16 + l;
			i += 2;
		}
		/* it goes into a header line: no control characters, no quote */
		if (c < 0x20 || c == 0x7f || c == '"' || c == '\\' || o + 1 >= cap)
			return false;
		dst[o++] = (char)c;
	}
	dst[o] = '\0';
	return true;
}

int rtsp_url_parse(const char *in, rtsp_url_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!in || strncasecmp(in, "rtsp://", 7) != 0)
		return -1;
	for (const char *c = in; *c; c++)
		if ((unsigned char)*c <= ' ' || *c == 0x7f)
			return -1;
	const char *auth = in + 7;
	const char *slash = strchr(auth, '/');
	const char *end = slash ? slash : auth + strlen(auth);
	const char *at = NULL;
	for (const char *c = auth; c < end; c++)
		if (*c == '@')
			at = c;
	const char *host = auth;
	if (at) {
		const char *colon = memchr(auth, ':', (size_t)(at - auth));
		size_t ulen = (size_t)((colon ? colon : at) - auth);
		if (!pct_decode(out->user, sizeof(out->user), auth, ulen))
			return -1;
		if (colon &&
		    !pct_decode(out->pass, sizeof(out->pass), colon + 1, (size_t)(at - colon - 1)))
			return -1;
		host = at + 1;
	}
	const char *hend = end, *port = NULL;
	if (*host == '[') {
		const char *rb = memchr(host, ']', (size_t)(end - host));
		if (!rb)
			return -1;
		if (rb + 1 < end) {
			if (rb[1] != ':')
				return -1;
			port = rb + 2;
		}
		hend = rb + 1;
	} else {
		const char *colon = memchr(host, ':', (size_t)(end - host));
		if (colon) {
			port = colon + 1;
			hend = colon;
		}
	}
	if (hend == host || !copy(out->host, sizeof(out->host), host, (size_t)(hend - host)))
		return -1;
	out->port = RTSP_DEFAULT_PORT;
	if (port) {
		char *e;
		long p = strtol(port, &e, 10);
		if (port == end || e != end || p < 1 || p > 65535)
			return -1;
		out->port = (int)p;
	}
	const char *path = slash ? slash : "/";
	if (!copy(out->path, sizeof(out->path), path, strlen(path)))
		return -1;
	int n = port ? snprintf(out->url, sizeof(out->url), "rtsp://%s:%d%s", out->host, out->port,
				out->path)
		     : snprintf(out->url, sizeof(out->url), "rtsp://%s%s", out->host, out->path);
	return n > 0 && (size_t)n < sizeof(out->url) ? 0 : -1;
}

/* ── Responses ── */

static const char *skip_ws(const char *p, const char *end)
{
	while (p < end && (*p == ' ' || *p == '\t'))
		p++;
	return p;
}

/* Next key=value or key="value" of a comma-separated list. */
static const char *next_param(const char *p, const char *end, char *key, size_t kcap, char *val,
			      size_t vcap)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == ','))
		p++;
	if (p >= end)
		return NULL;
	const char *k = p;
	while (p < end && *p != '=' && *p != ',' && *p != ' ')
		p++;
	if (!copy(key, kcap, k, (size_t)(p - k)))
		return NULL;
	val[0] = '\0';
	p = skip_ws(p, end);
	if (p < end && *p == '=') {
		p = skip_ws(p + 1, end);
		const char *v;
		size_t n;
		if (p < end && *p == '"') {
			v = ++p;
			while (p < end && *p != '"')
				p++;
			if (p >= end)
				return NULL;
			n = (size_t)(p - v);
			p++;
		} else {
			v = p;
			while (p < end && *p != ',' && *p != ' ')
				p++;
			n = (size_t)(p - v);
		}
		if (!copy(val, vcap, v, n))
			return NULL;
	}
	return p;
}

static void parse_digest(rtsp_resp_t *r, const char *p, const char *end)
{
	rtsp_resp_t d = *r;
	char key[32], val[256];
	bool md5 = true;
	d.realm[0] = d.nonce[0] = d.opaque[0] = '\0';
	d.qop_auth = d.stale = false;
	while ((p = next_param(p, end, key, sizeof(key), val, sizeof(val)))) {
		if (!strcasecmp(key, "realm"))
			copy(d.realm, sizeof(d.realm), val, strlen(val));
		else if (!strcasecmp(key, "nonce"))
			copy(d.nonce, sizeof(d.nonce), val, strlen(val));
		else if (!strcasecmp(key, "opaque"))
			copy(d.opaque, sizeof(d.opaque), val, strlen(val));
		else if (!strcasecmp(key, "stale"))
			d.stale = !strcasecmp(val, "true");
		else if (!strcasecmp(key, "algorithm"))
			md5 = !strcasecmp(val, "MD5");
		else if (!strcasecmp(key, "qop")) {
			/* a list: "auth", "auth,auth-int" */
			char *save = NULL;
			for (char *t = strtok_r(val, ", ", &save); t;
			     t = strtok_r(NULL, ", ", &save))
				if (!strcasecmp(t, "auth"))
					d.qop_auth = true;
		}
	}
	if (md5 && d.nonce[0]) {
		d.auth = RTSP_AUTH_DIGEST;
		*r = d;
	}
}

static void parse_header(rtsp_resp_t *r, const char *name, size_t nlen, const char *v,
			 const char *end)
{
#define IS(s) (nlen == sizeof(s) - 1 && !strncasecmp(name, s, nlen))
	size_t vlen = (size_t)(end - v);
	if (IS("CSeq")) {
		r->cseq = num_n(v, vlen, NULL);
	} else if (IS("Content-Length")) {
		r->body_len = (size_t)num_n(v, vlen, NULL);
	} else if (IS("Content-Base")) {
		copy(r->content_base, sizeof(r->content_base), v, vlen);
	} else if (IS("Session")) {
		const char *semi = memchr(v, ';', vlen);
		copy(r->session, sizeof(r->session), v, (size_t)((semi ? semi : end) - v));
		if (semi) {
			const char *t = semi + 1;
			t = skip_ws(t, end);
			if ((size_t)(end - t) > 8 && !strncasecmp(t, "timeout=", 8))
				r->timeout_s = num_n(t + 8, (size_t)(end - t - 8), NULL);
		}
	} else if (IS("Transport")) {
		const char *t = v;
		while ((t = memchr(t, 'i', (size_t)(end - t)))) {
			if ((size_t)(end - t) > 12 && !strncasecmp(t, "interleaved=", 12)) {
				const char *a = t + 12;
				size_t used;
				int c0 = num_n(a, (size_t)(end - a), &used);
				const char *b = a + used;
				int c1 = b < end && *b == '-'
						 ? num_n(b + 1, (size_t)(end - b - 1), NULL)
						 : (c0 < 255 ? c0 + 1 : 256);
				/* a channel is one byte on the wire */
				if (c0 <= 255 && c1 <= 255) {
					r->ch[0] = c0;
					r->ch[1] = c1;
				}
				break;
			}
			t++;
		}
	} else if (IS("WWW-Authenticate")) {
		if (vlen > 7 && !strncasecmp(v, "Digest ", 7))
			parse_digest(r, v + 7, end);
		else if (vlen >= 5 && !strncasecmp(v, "Basic", 5) && r->auth == RTSP_AUTH_NONE)
			r->auth = RTSP_AUTH_BASIC;
	}
#undef IS
}

int rtsp_parse_response(const char *buf, size_t len, rtsp_resp_t *out)
{
	memset(out, 0, sizeof(*out));
	out->ch[0] = out->ch[1] = -1;
	if (len < 9)
		return strncmp(buf, "RTSP/1.0 ", len) == 0 ? 0 : -1;
	if (strncmp(buf, "RTSP/1.0 ", 9) != 0)
		return -1;
	const char *hend = NULL;
	size_t lim = len < RTSP_MAX_HEADER ? len : RTSP_MAX_HEADER;
	for (size_t i = 0; i + 3 < lim; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' &&
		    buf[i + 3] == '\n') {
			hend = buf + i;
			break;
		}
	}
	if (!hend)
		return len >= RTSP_MAX_HEADER ? -1 : 0;
	if (!isdigit((unsigned char)buf[9]))
		return -1;
	out->status = num_n(buf + 9, (size_t)(hend - buf - 9), NULL);
	const char *line = memchr(buf, '\n', (size_t)(hend - buf));
	while (line && line < hend) {
		line++;
		const char *eol = memchr(line, '\r', (size_t)(hend + 2 - line));
		if (!eol)
			break;
		const char *colon = memchr(line, ':', (size_t)(eol - line));
		if (colon) {
			const char *v = skip_ws(colon + 1, eol);
			parse_header(out, line, (size_t)(colon - line), v, eol);
		}
		line = eol + 1;
	}
	size_t hlen = (size_t)(hend - buf) + 4;
	if (out->body_len > len - hlen)
		return out->body_len > (1u << 20) ? -1 : 0;
	out->body = buf + hlen;
	return (int)(hlen + out->body_len);
}

/* ── MD5 (RFC 1321) ── */

typedef struct {
	uint32_t s[4];
	uint64_t n;
	uint8_t b[64];
} md5_t;

static uint32_t rol(uint32_t x, int c)
{
	return (x << c) | (x >> (32 - c));
}

static void md5_block(md5_t *m, const uint8_t *p)
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613,
		0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193,
		0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d,
		0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
		0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
		0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
		0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244,
		0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
		0xeb86d391};
	static const int R[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
	uint32_t w[16];
	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] | ((uint32_t)p[4 * i + 1] << 8) |
		       ((uint32_t)p[4 * i + 2] << 16) | ((uint32_t)p[4 * i + 3] << 24);
	uint32_t a = m->s[0], b = m->s[1], c = m->s[2], d = m->s[3];
	for (int i = 0; i < 64; i++) {
		uint32_t f;
		int g;
		if (i < 16) {
			f = (b & c) | (~b & d);
			g = i;
		} else if (i < 32) {
			f = (d & b) | (~d & c);
			g = (5 * i + 1) & 15;
		} else if (i < 48) {
			f = b ^ c ^ d;
			g = (3 * i + 5) & 15;
		} else {
			f = c ^ (b | ~d);
			g = (7 * i) & 15;
		}
		uint32_t t = d;
		d = c;
		c = b;
		b = b + rol(a + f + K[i] + w[g], R[(i >> 4) * 4 + (i & 3)]);
		a = t;
	}
	m->s[0] += a;
	m->s[1] += b;
	m->s[2] += c;
	m->s[3] += d;
}

static void md5_init(md5_t *m)
{
	m->s[0] = 0x67452301;
	m->s[1] = 0xefcdab89;
	m->s[2] = 0x98badcfe;
	m->s[3] = 0x10325476;
	m->n = 0;
}

static void md5_update(md5_t *m, const void *data, size_t len)
{
	const uint8_t *p = data;
	while (len--) {
		m->b[m->n++ % 64] = *p++;
		if (m->n % 64 == 0)
			md5_block(m, m->b);
	}
}

void rtsp_md5_hex(const void *data, size_t len, char out[33])
{
	md5_t m;
	md5_init(&m);
	md5_update(&m, data, len);
	uint64_t bits = m.n * 8;
	uint8_t pad = 0x80;
	md5_update(&m, &pad, 1);
	pad = 0;
	while (m.n % 64 != 56)
		md5_update(&m, &pad, 1);
	for (int i = 0; i < 8; i++) {
		uint8_t b = (uint8_t)(bits >> (8 * i));
		md5_update(&m, &b, 1);
	}
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < 16; i++) {
		uint8_t b = (uint8_t)(m.s[i / 4] >> (8 * (i % 4)));
		out[2 * i] = hex[b >> 4];
		out[2 * i + 1] = hex[b & 15];
	}
	out[32] = '\0';
}

/* ── Requests ── */

void rtsp_auth_from(rtsp_auth_t *a, const rtsp_resp_t *r, const char *user, const char *pass,
		    const char *cnonce)
{
	memset(a, 0, sizeof(*a));
	a->scheme = r->auth;
	snprintf(a->user, sizeof(a->user), "%s", user ? user : "");
	snprintf(a->pass, sizeof(a->pass), "%s", pass ? pass : "");
	memcpy(a->realm, r->realm, sizeof(a->realm));
	memcpy(a->nonce, r->nonce, sizeof(a->nonce));
	memcpy(a->opaque, r->opaque, sizeof(a->opaque));
	a->qop_auth = r->qop_auth;
	snprintf(a->cnonce, sizeof(a->cnonce), "%s", cnonce ? cnonce : "0a4f113b");
}

static int b64_encode(char *dst, size_t cap, const uint8_t *src, size_t n)
{
	static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t need = (n + 2) / 3 * 4;
	if (need + 1 > cap)
		return -1;
	size_t o = 0;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)src[i] << 16;
		if (i + 1 < n)
			v |= (uint32_t)src[i + 1] << 8;
		if (i + 2 < n)
			v |= src[i + 2];
		dst[o++] = T[(v >> 18) & 63];
		dst[o++] = T[(v >> 12) & 63];
		dst[o++] = i + 1 < n ? T[(v >> 6) & 63] : '=';
		dst[o++] = i + 2 < n ? T[v & 63] : '=';
	}
	dst[o] = '\0';
	return (int)o;
}

static int auth_line(char *dst, size_t cap, rtsp_auth_t *a, const char *method, const char *uri)
{
	if (!a || a->scheme == RTSP_AUTH_NONE)
		return 0;
	char tmp[400];
	if (a->scheme == RTSP_AUTH_BASIC) {
		char enc[180];
		int n = snprintf(tmp, sizeof(tmp), "%s:%s", a->user, a->pass);
		if (n < 0 || (size_t)n >= sizeof(tmp) ||
		    b64_encode(enc, sizeof(enc), (const uint8_t *)tmp, (size_t)n) < 0)
			return -1;
		n = snprintf(dst, cap, "Authorization: Basic %s\r\n", enc);
		return n > 0 && (size_t)n < cap ? n : -1;
	}
	char ha1[33], ha2[33], resp[33];
	int n = snprintf(tmp, sizeof(tmp), "%s:%s:%s", a->user, a->realm, a->pass);
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return -1;
	rtsp_md5_hex(tmp, (size_t)n, ha1);
	n = snprintf(tmp, sizeof(tmp), "%s:%s", method, uri);
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return -1;
	rtsp_md5_hex(tmp, (size_t)n, ha2);
	char nc[9] = "";
	if (a->qop_auth) {
		a->nc++;
		snprintf(nc, sizeof(nc), "%08x", a->nc);
		n = snprintf(tmp, sizeof(tmp), "%s:%s:%s:%s:auth:%s", ha1, a->nonce, nc, a->cnonce,
			     ha2);
	} else {
		n = snprintf(tmp, sizeof(tmp), "%s:%s:%s", ha1, a->nonce, ha2);
	}
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return -1;
	rtsp_md5_hex(tmp, (size_t)n, resp);
	size_t o = 0;
	n = snprintf(dst, cap,
		     "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
		     "uri=\"%s\", response=\"%s\"",
		     a->user, a->realm, a->nonce, uri, resp);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	o = (size_t)n;
	if (a->opaque[0]) {
		n = snprintf(dst + o, cap - o, ", opaque=\"%s\"", a->opaque);
		if (n < 0 || (size_t)n >= cap - o)
			return -1;
		o += (size_t)n;
	}
	if (a->qop_auth) {
		n = snprintf(dst + o, cap - o, ", qop=auth, nc=%s, cnonce=\"%s\"", nc, a->cnonce);
		if (n < 0 || (size_t)n >= cap - o)
			return -1;
		o += (size_t)n;
	}
	n = snprintf(dst + o, cap - o, "\r\n");
	if (n < 0 || (size_t)n >= cap - o)
		return -1;
	return (int)(o + (size_t)n);
}

int rtsp_build_request(char *dst, size_t cap, const char *method, const char *uri, int cseq,
		       const char *session, rtsp_auth_t *auth, const char *extra)
{
	int n = snprintf(dst, cap, "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: raptor-rcd\r\n",
			 method, uri, cseq);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	size_t o = (size_t)n;
	if (session && session[0]) {
		n = snprintf(dst + o, cap - o, "Session: %s\r\n", session);
		if (n < 0 || (size_t)n >= cap - o)
			return -1;
		o += (size_t)n;
	}
	n = auth_line(dst + o, cap - o, auth, method, uri);
	if (n < 0)
		return -1;
	o += (size_t)n;
	n = snprintf(dst + o, cap - o, "%s\r\n", extra ? extra : "");
	if (n < 0 || (size_t)n >= cap - o)
		return -1;
	return (int)(o + (size_t)n);
}

/* ── SDP ── */

static void add_param_b64(rtsp_sdp_video_t *v, const char *s, size_t n)
{
	while (n && v->nparams < RTSP_SDP_PARAMS) {
		const char *comma = memchr(s, ',', n);
		size_t len = comma ? (size_t)(comma - s) : n;
		int dl =
			rss_base64_decode(s, len, (char *)v->param[v->nparams], RTSP_SDP_PARAM_MAX);
		if (dl > 0)
			v->param_len[v->nparams++] = (uint16_t)dl;
		if (!comma)
			break;
		n -= len + 1;
		s = comma + 1;
	}
}

static bool parse_fmtp(rtsp_sdp_video_t *v, const char *p, const char *end)
{
	char key[40], val[512];
	while (p < end) {
		while (p < end && (*p == ' ' || *p == ';'))
			p++;
		const char *k = p;
		while (p < end && *p != '=' && *p != ';')
			p++;
		if (!copy(key, sizeof(key), k, (size_t)(p - k)))
			key[0] = '\0';
		val[0] = '\0';
		if (p < end && *p == '=') {
			const char *vs = ++p;
			while (p < end && *p != ';')
				p++;
			if (!copy(val, sizeof(val), vs, (size_t)(p - vs)))
				val[0] = '\0';
		}
		if (!strcasecmp(key, "packetization-mode") && num(val) == 2)
			return false;
		if (!strcasecmp(key, "sprop-max-don-diff") && num(val) > 0)
			return false;
		if (!strcasecmp(key, "sprop-parameter-sets") || !strcasecmp(key, "sprop-vps") ||
		    !strcasecmp(key, "sprop-sps") || !strcasecmp(key, "sprop-pps"))
			add_param_b64(v, val, strlen(val));
	}
	return true;
}

/* "W<sep>H" from a NUL-terminated copy; a size outside 16..8192 is left out. */
static void parse_size(const char *v, char sep, rtsp_sdp_video_t *out)
{
	char *e;
	long w = strtol(v, &e, 10);
	if (*e != sep)
		return;
	long h = strtol(e + 1, NULL, 10);
	if (w < 16 || w > 8192 || h < 16 || h > 8192)
		return;
	out->width = (int)w;
	out->height = (int)h;
}

/* "<pt> <encoding>[/<rate>[/...]]" from a NUL-terminated copy. */
static int parse_rtpmap(const char *line, int *pt, char *enc, size_t cap, unsigned *rate)
{
	if (!isdigit((unsigned char)line[0]))
		return -1;
	const char *sp = strchr(line, ' ');
	if (!sp || sp - line > 3)
		return -1;
	*pt = num(line);
	if (*pt > 127)
		return -1;
	const char *e = sp + 1, *sl = strchr(e, '/');
	if (!copy(enc, cap, e, sl ? (size_t)(sl - e) : strlen(e)))
		return -1;
	*rate = sl ? (unsigned)num(sl + 1) : 0;
	return 0;
}

int rtsp_sdp_video(const char *sdp, size_t len, rtsp_sdp_video_t *out)
{
	memset(out, 0, sizeof(*out));
	const char *p = sdp, *end = sdp + len;
	bool in_video = false, found = false, ok = true;
	char fmtp[1024] = "";
	char control[RTSP_URL_MAX] = "";
	int pt = -1;
	while (p < end) {
		const char *eol = memchr(p, '\n', (size_t)(end - p));
		const char *le = eol ? eol : end;
		const char *lt = le;
		if (lt > p && lt[-1] == '\r')
			lt--;
		size_t n = (size_t)(lt - p);
		if (n >= 2 && p[0] == 'm' && p[1] == '=') {
			if (found)
				break; /* the next track: ours is complete */
			in_video = n > 8 && !strncmp(p, "m=video ", 8);
			control[0] = fmtp[0] = '\0';
			pt = -1;
		} else if (in_video && n > 9 && !strncmp(p, "a=rtpmap:", 9) && !found) {
			char enc[16];
			unsigned rate = 0;
			int mpt = -1;
			char line[128];
			if (copy(line, sizeof(line), p + 9, n - 9) &&
			    parse_rtpmap(line, &mpt, enc, sizeof(enc), &rate) == 0) {
				if (!strcasecmp(enc, "H264"))
					out->codec = RTP_CODEC_H264;
				else if (!strcasecmp(enc, "H265") || !strcasecmp(enc, "HEVC"))
					out->codec = RTP_CODEC_H265;
				else
					mpt = -1;
				if (mpt >= 0) {
					found = true;
					pt = mpt;
					out->pt = mpt;
					out->rate = rate >= 1000 && rate <= 1000000 ? rate : 90000;
				}
			}
		} else if (in_video && n > 10 && !strncmp(p, "a=control:", 10)) {
			copy(control, sizeof(control), p + 10, n - 10);
		} else if (in_video && n > 7 && !strncmp(p, "a=fmtp:", 7)) {
			copy(fmtp, sizeof(fmtp), p + 7, n - 7);
		} else if (in_video && n > 12 && !strncmp(p, "a=framerate:", 12)) {
			char v[32];
			if (copy(v, sizeof(v), p + 12, n - 12)) {
				double f = strtod(v, NULL);
				if (f >= 1 && f <= 240)
					out->fps = (int)(f + 0.5);
			}
		} else if (in_video && n > 15 && !strncmp(p, "a=x-dimensions:", 15)) {
			char v[48];
			if (copy(v, sizeof(v), p + 15, n - 15))
				parse_size(v, ',', out);
		} else if (in_video && n > 12 && !strncmp(p, "a=framesize:", 12)) {
			char v[48];
			const char *sp;
			if (copy(v, sizeof(v), p + 12, n - 12) && (sp = strchr(v, ' ')))
				parse_size(sp + 1, '-', out);
		}
		p = eol ? eol + 1 : end;
	}
	if (!found)
		return -1;
	memcpy(out->control, control, sizeof(control));
	if (fmtp[0]) {
		char *sp = strchr(fmtp, ' ');
		if (sp && num(fmtp) == pt)
			ok = parse_fmtp(out, sp + 1, fmtp + strlen(fmtp));
	}
	return ok ? 0 : -1;
}

int rtsp_control_url(char *dst, size_t cap, const char *base, const char *control)
{
	int n;
	if (!control || !control[0] || !strcmp(control, "*"))
		n = snprintf(dst, cap, "%s", base);
	else if (!strncasecmp(control, "rtsp://", 7))
		n = snprintf(dst, cap, "%s", control);
	else {
		size_t bl = strlen(base);
		bool slash = bl && base[bl - 1] == '/';
		n = snprintf(dst, cap, "%s%s%s", base, slash ? "" : "/", control);
	}
	return n > 0 && (size_t)n < cap ? 0 : -1;
}

/* ── Interleaved ── */

int rtsp_interleaved(const uint8_t *buf, size_t len, int *channel, const uint8_t **data,
		     size_t *dlen)
{
	if (len == 0)
		return 0;
	if (buf[0] != '$')
		return -1;
	if (len < 4)
		return 0;
	size_t n = ((size_t)buf[2] << 8) | buf[3];
	if (len < 4 + n)
		return 0;
	*channel = buf[1];
	*data = buf + 4;
	*dlen = n;
	return (int)(4 + n);
}
