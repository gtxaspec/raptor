#include "greatest.h"
#include "rcd_rtp.h"
#include "rcd_rtsp.h"

#include <stdlib.h>
#include <string.h>

/* ── URL ── */

TEST url_with_credentials(void)
{
	rtsp_url_t u;
	ASSERT_EQ(0, rtsp_url_parse("rtsp://admin:p%40ss:w@192.0.2.10:8554/ch0/main?x=1", &u));
	ASSERT_STR_EQ("admin", u.user);
	ASSERT_STR_EQ("p@ss:w", u.pass);
	ASSERT_STR_EQ("192.0.2.10", u.host);
	ASSERT_EQ(8554, u.port);
	ASSERT_STR_EQ("/ch0/main?x=1", u.path);
	ASSERT_STR_EQ("rtsp://192.0.2.10:8554/ch0/main?x=1", u.url); /* no credentials */
	PASS();
}

TEST url_plain_and_ipv6(void)
{
	rtsp_url_t u;
	ASSERT_EQ(0, rtsp_url_parse("RTSP://cam.local", &u));
	ASSERT_STR_EQ("cam.local", u.host);
	ASSERT_EQ(554, u.port);
	ASSERT_STR_EQ("/", u.path);
	ASSERT_STR_EQ("", u.user);
	ASSERT_STR_EQ("rtsp://cam.local/", u.url);
	ASSERT_EQ(0, rtsp_url_parse("rtsp://u@[2001:db8::1]:554/s", &u));
	ASSERT_STR_EQ("[2001:db8::1]", u.host);
	ASSERT_STR_EQ("u", u.user);
	ASSERT_STR_EQ("", u.pass);
	PASS();
}

TEST url_rejects(void)
{
	rtsp_url_t u;
	ASSERT_EQ(-1, rtsp_url_parse("http://cam/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://cam:0/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://cam:70000/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://cam:x/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://a:%zz@cam/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://a:%4@cam/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://a:%00@cam/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://a%0d%0aX:p@cam/", &u)); /* header injection */
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://a%22b:p@cam/", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://cam/a b", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://cam/a\r\nX: y", &u));
	ASSERT_EQ(-1, rtsp_url_parse("rtsp://[::1/", &u));
	PASS();
}

/* ── MD5 and auth ── */

TEST md5_rfc1321_vectors(void)
{
	char h[33];
	rtsp_md5_hex("", 0, h);
	ASSERT_STR_EQ("d41d8cd98f00b204e9800998ecf8427e", h);
	rtsp_md5_hex("abc", 3, h);
	ASSERT_STR_EQ("900150983cd24fb0d6963f7d28e17f72", h);
	rtsp_md5_hex("message digest", 14, h);
	ASSERT_STR_EQ("f96b697d7cb7938d525a2f31aaf161d0", h);
	const char *l =
		"12345678901234567890123456789012345678901234567890123456789012345678901234567890";
	rtsp_md5_hex(l, strlen(l), h);
	ASSERT_STR_EQ("57edf4a22be3c955ac49da2e2107b67a", h);
	PASS();
}

TEST digest_rfc2617_example(void)
{
	const char *r401 =
		"RTSP/1.0 401 Unauthorized\r\n"
		"CSeq: 2\r\n"
		"WWW-Authenticate: Basic realm=\"x\"\r\n"
		"WWW-Authenticate: Digest realm=\"testrealm@host.com\", qop=\"auth,auth-int\", "
		"nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", "
		"opaque=\"5ccc069c403ebaf9f0171e9517f40e41\"\r\n\r\n";
	rtsp_resp_t r;
	ASSERT_EQ((int)strlen(r401), rtsp_parse_response(r401, strlen(r401), &r));
	ASSERT_EQ(401, r.status);
	ASSERT_EQ(RTSP_AUTH_DIGEST, r.auth);
	ASSERT(r.qop_auth);
	rtsp_auth_t a;
	rtsp_auth_from(&a, &r, "Mufasa", "Circle Of Life", "0a4f113b");
	char req[1024];
	int n = rtsp_build_request(req, sizeof(req), "GET", "/dir/index.html", 3, NULL, &a, NULL);
	ASSERT(n > 0);
	ASSERT(strstr(req, "response=\"6629fae49393a05397450978507c4ef1\""));
	ASSERT(strstr(req, "qop=auth, nc=00000001, cnonce=\"0a4f113b\""));
	ASSERT(strstr(req, "opaque=\"5ccc069c403ebaf9f0171e9517f40e41\""));
	n = rtsp_build_request(req, sizeof(req), "GET", "/dir/index.html", 4, NULL, &a, NULL);
	ASSERT(strstr(req, "nc=00000002"));
	PASS();
}

TEST digest_without_qop_and_basic(void)
{
	const char *r401 = "RTSP/1.0 401 Unauthorized\r\nCSeq: 1\r\n"
			   "WWW-Authenticate: Digest realm=\"cam\", nonce=\"abc\"\r\n\r\n";
	rtsp_resp_t r;
	ASSERT(rtsp_parse_response(r401, strlen(r401), &r) > 0);
	ASSERT_EQ(RTSP_AUTH_DIGEST, r.auth);
	ASSERT_FALSE(r.qop_auth);
	rtsp_auth_t a;
	rtsp_auth_from(&a, &r, "u", "p", NULL);
	char req[1024], ha1[33], ha2[33], want[33], tmp[200];
	rtsp_build_request(req, sizeof(req), "DESCRIBE", "rtsp://cam/", 2, NULL, &a, NULL);
	rtsp_md5_hex("u:cam:p", 7, ha1);
	rtsp_md5_hex("DESCRIBE:rtsp://cam/", 20, ha2);
	int n = snprintf(tmp, sizeof(tmp), "%s:abc:%s", ha1, ha2);
	rtsp_md5_hex(tmp, (size_t)n, want);
	ASSERT(strstr(req, want));
	ASSERT_FALSE(strstr(req, "qop="));

	const char *rb = "RTSP/1.0 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"c\"\r\n\r\n";
	ASSERT(rtsp_parse_response(rb, strlen(rb), &r) > 0);
	ASSERT_EQ(RTSP_AUTH_BASIC, r.auth);
	rtsp_auth_from(&a, &r, "Aladdin", "open sesame", NULL);
	rtsp_build_request(req, sizeof(req), "OPTIONS", "*", 1, NULL, &a, NULL);
	ASSERT(strstr(req, "Authorization: Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==\r\n"));
	PASS();
}

TEST digest_sha256_only_ignored(void)
{
	const char *r401 =
		"RTSP/1.0 401 Unauthorized\r\n"
		"WWW-Authenticate: Digest realm=\"c\", nonce=\"n\", algorithm=SHA-256\r\n\r\n";
	rtsp_resp_t r;
	ASSERT(rtsp_parse_response(r401, strlen(r401), &r) > 0);
	ASSERT_EQ(RTSP_AUTH_NONE, r.auth);
	PASS();
}

/* ── responses ── */

TEST response_setup(void)
{
	const char *s = "RTSP/1.0 200 OK\r\n"
			"CSeq: 4\r\n"
			"Session: 66334873;timeout=60\r\n"
			"Transport: RTP/AVP/TCP;unicast;interleaved=2-3;ssrc=1234\r\n\r\n$";
	rtsp_resp_t r;
	ASSERT_EQ((int)strlen(s) - 1, rtsp_parse_response(s, strlen(s), &r));
	ASSERT_EQ(200, r.status);
	ASSERT_EQ(4, r.cseq);
	ASSERT_STR_EQ("66334873", r.session);
	ASSERT_EQ(60, r.timeout_s);
	ASSERT_EQ(2, r.ch[0]);
	ASSERT_EQ(3, r.ch[1]);
	PASS();
}

TEST response_partial_and_body(void)
{
	const char *s = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nContent-Base: rtsp://cam/s/\r\n"
			"Content-Length: 5\r\n\r\nv=0\r\n";
	rtsp_resp_t r;
	size_t full = strlen(s);
	ASSERT_EQ(0, rtsp_parse_response(s, 5, &r));
	ASSERT_EQ(0, rtsp_parse_response(s, full - 3, &r)); /* body not all there */
	ASSERT_EQ((int)full, rtsp_parse_response(s, full, &r));
	ASSERT_EQ(5, r.body_len);
	ASSERT_MEM_EQ("v=0\r\n", r.body, 5);
	ASSERT_STR_EQ("rtsp://cam/s/", r.content_base);
	ASSERT_EQ(-1, rtsp_parse_response("HTTP/1.1 200 OK\r\n\r\n", 19, &r));
	ASSERT_EQ(-1, rtsp_parse_response("RTSP/1.0 abc\r\n\r\n", 16, &r));
	PASS();
}

TEST response_empty_values_bounded(void)
{
	/* empty values at the end of the headers: the number readers must stop
	 * at the header's end (strtol would skip the CR LF and read on) */
	const char *s = "RTSP/1.0 200 OK\r\nCSeq:\r\nContent-Length:\r\n"
			"Transport: RTP/AVP/TCP;interleaved=\r\nSession: x;timeout=\r\n\r\n";
	size_t n = strlen(s);
	char *b = malloc(n); /* exactly n bytes, no NUL */
	ASSERT(b != NULL);
	memcpy(b, s, n);
	rtsp_resp_t r;
	ASSERT_EQ((int)n, rtsp_parse_response(b, n, &r));
	ASSERT_EQ(0, r.cseq);
	ASSERT_EQ(0, r.body_len);
	ASSERT_EQ(0, r.timeout_s);
	free(b);
	const char *big = "RTSP/1.0 200 OK\r\nCSeq: 99999999999999999999\r\n"
			  "Transport: RTP/AVP/TCP;interleaved=300-301\r\n\r\n";
	ASSERT(rtsp_parse_response(big, strlen(big), &r) > 0);
	ASSERT_EQ(2147483647, r.cseq);
	ASSERT_EQ(-1, r.ch[0]);
	PASS();
}

TEST response_header_too_long(void)
{
	static char big[9000];
	memcpy(big, "RTSP/1.0 200 OK\r\n", 17);
	memset(big + 17, 'a', sizeof(big) - 17);
	rtsp_resp_t r;
	ASSERT_EQ(-1, rtsp_parse_response(big, sizeof(big), &r));
	PASS();
}

/* ── SDP ── */

TEST sdp_h264_after_audio(void)
{
	const char *sdp = "v=0\r\n"
			  "o=- 0 0 IN IP4 127.0.0.1\r\n"
			  "s=cam\r\n"
			  "a=control:*\r\n"
			  "m=audio 0 RTP/AVP 0\r\n"
			  "a=rtpmap:0 PCMU/8000\r\n"
			  "a=control:track2\r\n"
			  "m=video 0 RTP/AVP 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n"
			  "a=fmtp:96 packetization-mode=1;profile-level-id=64001f;"
			  "sprop-parameter-sets=Z2QAH6w=,aO48gA==\r\n"
			  "a=framerate:25\r\n"
			  "a=x-dimensions:1920,1080\r\n"
			  "a=control:track1\r\n";
	rtsp_sdp_video_t v;
	ASSERT_EQ(0, rtsp_sdp_video(sdp, strlen(sdp), &v));
	ASSERT_EQ(RTP_CODEC_H264, v.codec);
	ASSERT_EQ(96, v.pt);
	ASSERT_EQ(90000u, v.rate);
	ASSERT_STR_EQ("track1", v.control);
	ASSERT_EQ(25, v.fps);
	ASSERT_EQ(1920, v.width);
	ASSERT_EQ(1080, v.height);
	ASSERT_EQ(2, v.nparams);
	const uint8_t sps[] = {0x67, 0x64, 0x00, 0x1f, 0xac};
	const uint8_t pps[] = {0x68, 0xee, 0x3c, 0x80};
	ASSERT_EQ(sizeof(sps), v.param_len[0]);
	ASSERT_MEM_EQ(sps, v.param[0], sizeof(sps));
	ASSERT_MEM_EQ(pps, v.param[1], sizeof(pps));
	PASS();
}

TEST sdp_h265_params_lf_only(void)
{
	const char *sdp = "v=0\n"
			  "m=video 0 RTP/AVP 97\n"
			  "a=rtpmap:97 H265/90000\n"
			  "a=fmtp:97 sprop-vps=QAEMAQ==; sprop-sps=QgEBAWA=; sprop-pps=RAHBcg==\n"
			  "a=control:rtsp://cam/s/trackID=0\n"
			  "m=audio 0 RTP/AVP 8\n"
			  "a=control:trackID=1\n";
	rtsp_sdp_video_t v;
	ASSERT_EQ(0, rtsp_sdp_video(sdp, strlen(sdp), &v));
	ASSERT_EQ(RTP_CODEC_H265, v.codec);
	ASSERT_EQ(3, v.nparams);
	ASSERT_EQ(0x40, v.param[0][0]);
	ASSERT_EQ(0x42, v.param[1][0]);
	ASSERT_EQ(0x44, v.param[2][0]);
	ASSERT_STR_EQ("rtsp://cam/s/trackID=0", v.control);
	PASS();
}

TEST sdp_rejects(void)
{
	rtsp_sdp_video_t v;
	const char *mjpeg = "v=0\r\nm=video 0 RTP/AVP 26\r\na=rtpmap:26 JPEG/90000\r\n";
	ASSERT_EQ(-1, rtsp_sdp_video(mjpeg, strlen(mjpeg), &v));
	const char *inter = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
			    "a=fmtp:96 packetization-mode=2\r\n";
	ASSERT_EQ(-1, rtsp_sdp_video(inter, strlen(inter), &v));
	const char *don = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H265/90000\r\n"
			  "a=fmtp:96 sprop-max-don-diff=2\r\n";
	ASSERT_EQ(-1, rtsp_sdp_video(don, strlen(don), &v));
	ASSERT_EQ(-1, rtsp_sdp_video("", 0, &v));
	PASS();
}

TEST sdp_attributes_bounded(void)
{
	/* the body is not NUL-terminated: nothing past len may be read, and
	 * values out of range are left out */
	char buf[256];
	const char *sdp = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
			  "a=framerate:1e30\r\na=x-dimensions:320,2";
	size_t n = strlen(sdp);
	memcpy(buf, sdp, n);
	memcpy(buf + n, "40\r\n", 5); /* bytes past len: must not be read */
	rtsp_sdp_video_t v;
	ASSERT_EQ(0, rtsp_sdp_video(buf, n, &v));
	ASSERT_EQ(0, v.fps);
	ASSERT_EQ(0, v.width); /* "320,2": a height of 2 is refused */
	const char *big = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/99999999999\r\n"
			  "a=framesize:96 99999999999-1080\r\n";
	ASSERT_EQ(0, rtsp_sdp_video(big, strlen(big), &v));
	ASSERT_EQ(90000u, v.rate);
	ASSERT_EQ(0, v.width);
	const char *badpt = "m=video 0 RTP/AVP 96\r\na=rtpmap:x H264/90000\r\n";
	ASSERT_EQ(-1, rtsp_sdp_video(badpt, strlen(badpt), &v));
	PASS();
}

TEST control_urls(void)
{
	char u[RTSP_URL_MAX];
	ASSERT_EQ(0, rtsp_control_url(u, sizeof(u), "rtsp://cam/s", "track1"));
	ASSERT_STR_EQ("rtsp://cam/s/track1", u);
	ASSERT_EQ(0, rtsp_control_url(u, sizeof(u), "rtsp://cam/s/", "track1"));
	ASSERT_STR_EQ("rtsp://cam/s/track1", u);
	ASSERT_EQ(0, rtsp_control_url(u, sizeof(u), "rtsp://cam/s/", "*"));
	ASSERT_STR_EQ("rtsp://cam/s/", u);
	ASSERT_EQ(0, rtsp_control_url(u, sizeof(u), "rtsp://cam/s/", "rtsp://other/t"));
	ASSERT_STR_EQ("rtsp://other/t", u);
	ASSERT_EQ(-1, rtsp_control_url(u, 8, "rtsp://cam/s/", "track1"));
	PASS();
}

/* ── interleaved ── */

TEST interleaved_frames(void)
{
	const uint8_t b[] = {'$', 1, 0, 3, 0xa, 0xb, 0xc, 'R'};
	int ch;
	const uint8_t *d;
	size_t n;
	ASSERT_EQ(7, rtsp_interleaved(b, sizeof(b), &ch, &d, &n));
	ASSERT_EQ(1, ch);
	ASSERT_EQ(3, n);
	ASSERT_EQ(0xa, d[0]);
	ASSERT_EQ(0, rtsp_interleaved(b, 5, &ch, &d, &n));
	ASSERT_EQ(0, rtsp_interleaved(b, 2, &ch, &d, &n));
	ASSERT_EQ(-1, rtsp_interleaved(b + 7, 1, &ch, &d, &n));
	PASS();
}

TEST request_with_session(void)
{
	char req[512];
	int n = rtsp_build_request(req, sizeof(req), "PLAY", "rtsp://cam/s/", 5, "abc", NULL,
				   "Range: npt=0.000-\r\n");
	ASSERT(n > 0);
	ASSERT_STR_EQ("PLAY rtsp://cam/s/ RTSP/1.0\r\nCSeq: 5\r\nUser-Agent: raptor-rcd\r\n"
		      "Session: abc\r\nRange: npt=0.000-\r\n\r\n",
		      req);
	ASSERT_EQ(-1, rtsp_build_request(req, 20, "PLAY", "rtsp://cam/s/", 5, "abc", NULL, NULL));
	PASS();
}

SUITE(rtsp_client_suite)
{
	RUN_TEST(url_with_credentials);
	RUN_TEST(url_plain_and_ipv6);
	RUN_TEST(url_rejects);
	RUN_TEST(md5_rfc1321_vectors);
	RUN_TEST(digest_rfc2617_example);
	RUN_TEST(digest_without_qop_and_basic);
	RUN_TEST(digest_sha256_only_ignored);
	RUN_TEST(response_setup);
	RUN_TEST(response_partial_and_body);
	RUN_TEST(response_empty_values_bounded);
	RUN_TEST(response_header_too_long);
	RUN_TEST(sdp_h264_after_audio);
	RUN_TEST(sdp_h265_params_lf_only);
	RUN_TEST(sdp_rejects);
	RUN_TEST(sdp_attributes_bounded);
	RUN_TEST(control_urls);
	RUN_TEST(interleaved_frames);
	RUN_TEST(request_with_session);
}
