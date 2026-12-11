/*
 * Unit tests for rwd_sdp_parse_offer — the WebRTC SDP offer parser.
 * Highest-value untested attack surface: parses untrusted browser input.
 */

#include "greatest.h"
/* rwd_sdp_offer_t and rwd_sdp_parse_offer provided by fuzz_rwd_shim.h
 * (injected via -include in Makefile to avoid pulling in full rwd.h) */

#include <string.h>

/* ── Minimal valid SDP offer (Chrome-like) ── */

#define VALID_SDP                                                                                  \
	"v=0\r\n"                                                                                  \
	"o=- 1234 1 IN IP4 0.0.0.0\r\n"                                                            \
	"s=-\r\n"                                                                                  \
	"t=0 0\r\n"                                                                                \
	"a=ice-ufrag:abcd\r\n"                                                                     \
	"a=ice-pwd:efghijklmnopqrstuvwxyz1234\r\n"                                                 \
	"a=fingerprint:sha-256 "                                                                   \
	"AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:"  \
	"77:88:99\r\n"                                                                             \
	"a=setup:actpass\r\n"                                                                      \
	"m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"                                                    \
	"a=mid:0\r\n"                                                                              \
	"a=rtpmap:96 H264/90000\r\n"                                                               \
	"a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"     \
	"a=rtpmap:97 VP8/90000\r\n"                                                                \
	"m=audio 9 UDP/TLS/RTP/SAVPF 111 0 8\r\n"                                                  \
	"a=mid:1\r\n"                                                                              \
	"a=rtpmap:111 opus/48000/2\r\n"                                                            \
	"a=rtpmap:0 PCMU/8000\r\n"                                                                 \
	"a=rtpmap:8 PCMA/8000\r\n"

TEST sdp_valid_offer(void)
{
	rwd_sdp_offer_t offer;
	int ret = rwd_sdp_parse_offer(VALID_SDP, &offer);
	ASSERT_EQ(0, ret);
	ASSERT_STR_EQ("abcd", offer.ice_ufrag);
	ASSERT_STR_EQ("efghijklmnopqrstuvwxyz1234", offer.ice_pwd);
	ASSERT_STR_EQ("actpass", offer.setup);
	ASSERT(offer.has_video);
	ASSERT(offer.has_audio);
	ASSERT_EQ(96, offer.video_pt);
	ASSERT_EQ(111, offer.audio_pt);
	ASSERT(offer.has_pcmu);
	ASSERT(offer.has_pcma);
	ASSERT_STR_EQ("0", offer.mid_video);
	ASSERT_STR_EQ("1", offer.mid_audio);
	PASS();
}

TEST sdp_video_fmtp(void)
{
	rwd_sdp_offer_t offer;
	rwd_sdp_parse_offer(VALID_SDP, &offer);
	ASSERT(strstr(offer.video_fmtp, "profile-level-id=42e01f"));
	ASSERT(strstr(offer.video_fmtp, "packetization-mode=1"));
	PASS();
}

TEST sdp_fingerprint(void)
{
	rwd_sdp_offer_t offer;
	rwd_sdp_parse_offer(VALID_SDP, &offer);
	ASSERT(strstr(offer.fingerprint, "sha-256"));
	ASSERT(strlen(offer.fingerprint) > 20);
	PASS();
}

TEST sdp_no_ice_ufrag(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-pwd:somepassword1234567890\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT(rwd_sdp_parse_offer(sdp, &offer) != 0);
	PASS();
}

TEST sdp_no_fingerprint(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:abcd\r\n"
			  "a=ice-pwd:somepassword1234567890\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT(rwd_sdp_parse_offer(sdp, &offer) != 0);
	PASS();
}

TEST sdp_no_h264(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:abcd\r\n"
			  "a=ice-pwd:somepassword1234567890\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 97\r\n"
			  "a=rtpmap:97 VP8/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT(rwd_sdp_parse_offer(sdp, &offer) != 0);
	PASS();
}

TEST sdp_video_only(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:test\r\n"
			  "a=ice-pwd:password1234567890abcdef\r\n"
			  "a=fingerprint:sha-256 FF:FF\r\n"
			  "a=setup:active\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT(offer.has_video);
	ASSERT_FALSE(offer.has_audio);
	ASSERT_EQ(96, offer.video_pt);
	ASSERT_EQ(-1, offer.audio_pt);
	PASS();
}

TEST sdp_empty_string(void)
{
	rwd_sdp_offer_t offer;
	ASSERT(rwd_sdp_parse_offer("", &offer) != 0);
	PASS();
}

TEST sdp_garbage(void)
{
	rwd_sdp_offer_t offer;
	ASSERT(rwd_sdp_parse_offer("not an sdp at all\r\ngarbage\r\n", &offer) != 0);
	PASS();
}

TEST sdp_no_crlf(void)
{
	/* SDP with plain \n line endings. The parser accepts both \r\n and
	 * bare \n (see sdp_next_line in rwd_sdp.c), so this should parse
	 * successfully — same fields extracted as a CRLF variant. */
	const char *sdp = "v=0\n"
			  "a=ice-ufrag:abcd\n"
			  "a=ice-pwd:somepassword1234567890\n"
			  "a=fingerprint:sha-256 AA:BB\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\n"
			  "a=rtpmap:96 H264/90000\n";
	rwd_sdp_offer_t offer;
	ASSERT(rwd_sdp_parse_offer(sdp, &offer) == 0);
	ASSERT(offer.has_video);
	PASS();
}

TEST sdp_long_line(void)
{
	/* Line longer than 512-byte internal buffer */
	char sdp[2048];
	int off = 0;
	off += snprintf(sdp + off, sizeof(sdp) - off,
			"v=0\r\n"
			"a=ice-ufrag:abcd\r\n"
			"a=ice-pwd:somepassword1234567890\r\n"
			"a=fingerprint:sha-256 AA:BB\r\n"
			"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			"a=rtpmap:96 H264/90000\r\n"
			"a=fmtp:96 ");
	/* Fill with 600 chars of fmtp data */
	for (int i = 0; i < 600 && off < (int)sizeof(sdp) - 3; i++)
		sdp[off++] = 'x';
	sdp[off++] = '\r';
	sdp[off++] = '\n';
	sdp[off] = '\0';

	rwd_sdp_offer_t offer;
	/* Should not crash — line gets truncated to 511 chars */
	int ret = rwd_sdp_parse_offer(sdp, &offer);
	ASSERT_EQ(0, ret);
	ASSERT_EQ(96, offer.video_pt);
	PASS();
}

TEST sdp_candidate_parsing(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:cand\r\n"
			  "a=ice-pwd:candidatepassword12345678\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n"
			  "a=candidate:1 1 UDP 2122260223 192.168.1.100 54321 typ host\r\n"
			  "a=candidate:2 1 UDP 1686052607 203.0.113.5 12345 typ srflx\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(2, offer.candidate_count);
	ASSERT_STR_EQ("192.168.1.100", offer.candidates[0].ip);
	ASSERT_EQ(54321, offer.candidates[0].port);
	ASSERT_STR_EQ("203.0.113.5", offer.candidates[1].ip);
	ASSERT_EQ(12345, offer.candidates[1].port);
	PASS();
}

TEST sdp_candidates_cannot_aim_the_camera_at_itself(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:cand\r\n"
			  "a=ice-pwd:candidatepassword12345678\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n"
			  "a=candidate:1 1 UDP 1 127.0.0.1 4000 typ host\r\n"
			  "a=candidate:2 1 UDP 1 0.0.0.0 4000 typ host\r\n"
			  "a=candidate:3 1 UDP 1 224.0.0.251 5353 typ host\r\n"
			  "a=candidate:4 1 UDP 1 255.255.255.255 4000 typ host\r\n"
			  "a=candidate:5 1 UDP 1 169.254.1.1 4000 typ host\r\n"
			  "a=candidate:6 1 UDP 1 ::1 4000 typ host\r\n"
			  "a=candidate:7 1 UDP 1 fe80::1 4000 typ host\r\n"
			  "a=candidate:8 1 UDP 1 ff02::fb 5353 typ host\r\n"
			  "a=candidate:9 1 UDP 1 ::ffff:127.0.0.1 4000 typ host\r\n"
			  "a=candidate:10 1 UDP 1 ::ffff:10.0.0.1 4000 typ host\r\n"
			  "a=candidate:11 1 UDP 1 abcd.local 4000 typ host\r\n"
			  "a=candidate:12 1 UDP 1 10.1.2.3 4000 typ host\r\n"
			  "a=candidate:13 1 UDP 1 2001:db8::1 4000 typ host\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(3, offer.candidate_count);
	ASSERT_STR_EQ("::ffff:10.0.0.1", offer.candidates[0].ip);
	ASSERT_STR_EQ("10.1.2.3", offer.candidates[1].ip);
	ASSERT_STR_EQ("2001:db8::1", offer.candidates[2].ip);
	PASS();
}

TEST sdp_max_candidates(void)
{
	char sdp[4096];
	int off = 0;
	off += snprintf(sdp + off, sizeof(sdp) - off,
			"v=0\r\n"
			"a=ice-ufrag:maxc\r\n"
			"a=ice-pwd:maxcandidatepassword1234\r\n"
			"a=fingerprint:sha-256 AA:BB\r\n"
			"m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			"a=rtpmap:96 H264/90000\r\n");
	/* 12 candidates — exceeds RWD_MAX_CANDIDATES (8) */
	for (int i = 0; i < 12; i++)
		off += snprintf(sdp + off, sizeof(sdp) - off,
				"a=candidate:%d 1 UDP %u 10.0.0.%d %d typ host\r\n", i,
				2000000000u - i * 100, i + 1, 50000 + i);

	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(RWD_MAX_CANDIDATES, offer.candidate_count);
	PASS();
}

TEST sdp_extmap_sdes_mid(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:ext1\r\n"
			  "a=ice-pwd:extmappassword1234567890\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 H264/90000\r\n"
			  "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(4, offer.mid_ext_id);
	PASS();
}

TEST sdp_multiple_video_codecs(void)
{
	/* Browser offers VP8 before H264 — parser should find H264 */
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:multi\r\n"
			  "a=ice-pwd:multicodecpassword123456\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 97 96 98\r\n"
			  "a=rtpmap:97 VP8/90000\r\n"
			  "a=rtpmap:96 H264/90000\r\n"
			  "a=rtpmap:98 VP9/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(96, offer.video_pt);
	PASS();
}

TEST sdp_case_insensitive_codec(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:case\r\n"
			  "a=ice-pwd:caseinsensitivepassword1\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			  "a=rtpmap:96 h264/90000\r\n"
			  "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
			  "a=rtpmap:111 OPUS/48000/2\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(96, offer.video_pt);
	ASSERT_EQ(111, offer.audio_pt);
	PASS();
}

TEST sdp_invalid_pt_range(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:ptbad\r\n"
			  "a=ice-pwd:ptrangepassword123456789\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 200\r\n"
			  "a=rtpmap:200 H264/90000\r\n";
	rwd_sdp_offer_t offer;
	/* PT 200 > 127, parser should reject it */
	ASSERT(rwd_sdp_parse_offer(sdp, &offer) != 0);
	PASS();
}

TEST sdp_h265_only_offer(void)
{
	/* Firefox-style offer: H265 but no H264. Parser must accept it and
	 * flag the session as H265 so the answer/reader use RFC 7798. */
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:h265o\r\n"
			  "a=ice-pwd:h265onlypassword12345678\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 101\r\n"
			  "a=rtpmap:101 H265/90000\r\n"
			  "a=fmtp:101 level-id=156;profile-id=1\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(101, offer.video_pt);
	ASSERT(offer.video_h265);
	PASS();
}

TEST sdp_h264_h265_priority(void)
{
	/* Both offered (Chrome-like): H264 must win — it works on every
	 * browser, H265 is only the fallback when H264 is absent. */
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:prio\r\n"
			  "a=ice-pwd:prioritypassword1234567890\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 106 96\r\n"
			  "a=rtpmap:106 H265/90000\r\n"
			  "a=rtpmap:96 H264/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(96, offer.video_pt);
	ASSERT_EQ(106, offer.video_h265_pt);
	ASSERT(!offer.video_h265);
	PASS();
}

TEST sdp_mixed_offer_fmtp_per_pt(void)
{
	/* Mixed offer with distinct fmtp per codec: H264 keeps its
	 * profile-level-id parameters, H265 its profile-id/tier/tx-mode —
	 * the answer echoes the pair matching the PT it answers with. */
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:fmtp\r\n"
			  "a=ice-pwd:fmtpmixpassword1234567890\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 96 106\r\n"
			  "a=rtpmap:96 H264/90000\r\n"
			  "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;"
			  "profile-level-id=42e01f\r\n"
			  "a=rtpmap:106 H265/90000\r\n"
			  "a=fmtp:106 profile-id=1;tier-flag=0;tx-mode=SSST\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT(strstr(offer.video_fmtp, "profile-level-id=42e01f"));
	ASSERT(strstr(offer.video_h265_fmtp, "profile-id=1"));
	ASSERT(strstr(offer.video_h265_fmtp, "tx-mode=SSST"));
	/* Selecting the H265 PT must not have disturbed the H264 fmtp and
	 * vice versa. */
	rwd_sdp_offer_t offer2;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer2));
	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_select_codec(&offer2, RSS_CODEC_H265));
	ASSERT_STR_EQ("profile-id=1;tier-flag=0;tx-mode=SSST", offer2.video_h265_fmtp);
	ASSERT(strstr(offer2.video_fmtp, "profile-level-id=42e01f"));
	PASS();
}

/* ── rwd_sdp_offer_accepts_codec: the reader's per-frame gate ── */

static void fill_offer_h264(rwd_sdp_offer_t *o)
{
	memset(o, 0, sizeof(*o));
	o->video_pt = 96;
	o->video_h265_pt = 106;
	o->video_h265 = false;
}

TEST accepts_codec_negotiated_h264(void)
{
	/* Offer-time default: H264 accepted, HEVC must not slip through
	 * under the H264 payload type. */
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT(rwd_sdp_offer_accepts_codec(&o, RSS_CODEC_H264));
	ASSERT(!rwd_sdp_offer_accepts_codec(&o, RSS_CODEC_H265));
	ASSERT(!rwd_sdp_offer_accepts_codec(&o, RSS_CODEC_MJPEG));
	PASS();
}

TEST accepts_codec_negotiated_h265(void)
{
	/* Client negotiated H265 via select_codec (H265 ring, mixed offer):
	 * the same gate must now reject an H264 frame that arrives before
	 * the reader's codec-change teardown observes the switch. */
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_select_codec(&o, RSS_CODEC_H265));
	ASSERT(rwd_sdp_offer_accepts_codec(&o, RSS_CODEC_H265));
	ASSERT(!rwd_sdp_offer_accepts_codec(&o, RSS_CODEC_H264));
	PASS();
}

TEST sdp_h265_case_insensitive(void)
{
	const char *sdp = "v=0\r\n"
			  "a=ice-ufrag:h265c\r\n"
			  "a=ice-pwd:h265casepassword123456789\r\n"
			  "a=fingerprint:sha-256 AA:BB\r\n"
			  "m=video 9 UDP/TLS/RTP/SAVPF 101\r\n"
			  "a=rtpmap:101 h265/90000\r\n";
	rwd_sdp_offer_t offer;
	ASSERT_EQ(0, rwd_sdp_parse_offer(sdp, &offer));
	ASSERT_EQ(101, offer.video_pt);
	ASSERT(offer.video_h265);
	PASS();
}

/* ── rwd_sdp_select_codec: ring codec is authoritative ── */

TEST select_codec_h264_ring_h264_offered(void)
{
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_select_codec(&o, RSS_CODEC_H264));
	ASSERT_EQ(96, o.video_pt);
	ASSERT(!o.video_h265);
	PASS();
}

TEST select_codec_h264_ring_mixed_offer_prefers_h264(void)
{
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_select_codec(&o, RSS_CODEC_H264));
	ASSERT_EQ(96, o.video_pt);
	ASSERT(!o.video_h265);
	PASS();
}

TEST select_codec_h265_ring_mixed_offer_flips_to_h265(void)
{
	/* The regression case: camera streams H265, browser (Chrome)
	 * offers both. Answer MUST be H265 — answering the H264 PT while
	 * the ring ships HEVC is exactly the black-preview bug. */
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_select_codec(&o, RSS_CODEC_H265));
	ASSERT_EQ(106, o.video_pt);
	ASSERT(o.video_h265);
	PASS();
}

TEST select_codec_h265_ring_h264_only_rejects(void)
{
	/* Browser without HEVC support (pre-novice Firefox, older Safari):
	 * no overlap → reject with the precise reason instead of black
	 * video. */
	rwd_sdp_offer_t o;
	memset(&o, 0, sizeof(o));
	o.video_pt = 96;
	o.video_h265_pt = -1;
	o.video_h265 = false;
	ASSERT_EQ(RWD_SDP_ERR_CODEC_MISMATCH, rwd_sdp_select_codec(&o, RSS_CODEC_H265));
	PASS();
}

TEST select_codec_unknown_ring_keeps_offer(void)
{
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_select_codec(&o, RWD_RING_CODEC_UNKNOWN));
	ASSERT_EQ(96, o.video_pt);
	ASSERT(!o.video_h265);
	PASS();
}

TEST select_codec_jpeg_ring_rejects(void)
{
	rwd_sdp_offer_t o;
	fill_offer_h264(&o);
	ASSERT_EQ(RWD_SDP_ERR_CODEC_MISMATCH, rwd_sdp_select_codec(&o, RSS_CODEC_MJPEG));
	PASS();
}

TEST sdp_reject_reasons(void)
{
	/* The _r variant must classify each reject cause so rwd can put a
	 * human-readable reason in the WHIP error body. */
	rwd_sdp_offer_t offer;

	const char *no_h264 = "v=0\r\n"
			      "a=ice-ufrag:rsn1\r\n"
			      "a=ice-pwd:reasonpassword1234567890\r\n"
			      "a=fingerprint:sha-256 AA:BB\r\n"
			      "m=video 9 UDP/TLS/RTP/SAVPF 97\r\n"
			      "a=rtpmap:97 VP8/90000\r\n";
	ASSERT_EQ(RWD_SDP_ERR_NO_VIDEO_CODEC, rwd_sdp_parse_offer_r(no_h264, &offer));
	ASSERT_EQ(RWD_SDP_ERR_NO_VIDEO_CODEC, rwd_sdp_parse_offer(no_h264, &offer));

	const char *no_fingerprint = "v=0\r\n"
				     "a=ice-ufrag:rsn2\r\n"
				     "a=ice-pwd:reasonpassword1234567890\r\n"
				     "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
				     "a=rtpmap:96 H264/90000\r\n";
	ASSERT_EQ(RWD_SDP_ERR_NO_FINGERPRINT, rwd_sdp_parse_offer_r(no_fingerprint, &offer));

	const char *no_ice = "v=0\r\n"
			     "a=ice-pwd:reasonpassword1234567890\r\n"
			     "a=fingerprint:sha-256 AA:BB\r\n"
			     "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
			     "a=rtpmap:96 H264/90000\r\n";
	ASSERT_EQ(RWD_SDP_ERR_ICE_CREDENTIALS, rwd_sdp_parse_offer_r(no_ice, &offer));

	/* No syntax gate in the parser: empty or garbage input falls through to
	 * the first missing-field check (ICE credentials). */
	ASSERT_EQ(RWD_SDP_ERR_ICE_CREDENTIALS, rwd_sdp_parse_offer_r("", &offer));
	ASSERT_EQ(RWD_SDP_ERR_ICE_CREDENTIALS,
		  rwd_sdp_parse_offer_r("not an sdp at all\r\n", &offer));

	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_parse_offer_r(VALID_SDP, &offer));
	PASS();
}

TEST sdp_reject_no_stale_fields(void)
{
	/* parse_offer memsets the offer on entry: a rejected parse must never
	 * leave fields from a previous successful parse behind. Fields the
	 * rejected offer actually carried stay populated (by design). */
	rwd_sdp_offer_t offer;

	ASSERT_EQ(RWD_SDP_OK, rwd_sdp_parse_offer_r(VALID_SDP, &offer));
	ASSERT_EQ(1, offer.has_video);

	const char *no_h264 = "v=0\r\n"
			      "a=ice-ufrag:zero\r\n"
			      "a=ice-pwd:zeropassword12345678901\r\n"
			      "a=fingerprint:sha-256 AA:BB\r\n"
			      "m=video 9 UDP/TLS/RTP/SAVPF 97\r\n"
			      "a=rtpmap:97 VP8/90000\r\n";
	ASSERT_EQ(RWD_SDP_ERR_NO_VIDEO_CODEC, rwd_sdp_parse_offer_r(no_h264, &offer));

	/* Nothing from the valid offer survives; only this round's fields. */
	ASSERT_STR_EQ("sha-256 AA:BB", offer.fingerprint);
	ASSERT_EQ(-1, offer.video_pt);
	ASSERT_STR_EQ("zero", offer.ice_ufrag);
	PASS();
}

SUITE(sdp_suite)
{
	RUN_TEST(sdp_valid_offer);
	RUN_TEST(sdp_video_fmtp);
	RUN_TEST(sdp_fingerprint);
	RUN_TEST(sdp_no_ice_ufrag);
	RUN_TEST(sdp_no_fingerprint);
	RUN_TEST(sdp_no_h264);
	RUN_TEST(sdp_video_only);
	RUN_TEST(sdp_empty_string);
	RUN_TEST(sdp_garbage);
	RUN_TEST(sdp_no_crlf);
	RUN_TEST(sdp_long_line);
	RUN_TEST(sdp_candidate_parsing);
	RUN_TEST(sdp_candidates_cannot_aim_the_camera_at_itself);
	RUN_TEST(sdp_max_candidates);
	RUN_TEST(sdp_extmap_sdes_mid);
	RUN_TEST(sdp_multiple_video_codecs);
	RUN_TEST(sdp_case_insensitive_codec);
	RUN_TEST(sdp_invalid_pt_range);
	RUN_TEST(sdp_h265_only_offer);
	RUN_TEST(sdp_h264_h265_priority);
	RUN_TEST(sdp_mixed_offer_fmtp_per_pt);
	RUN_TEST(accepts_codec_negotiated_h264);
	RUN_TEST(accepts_codec_negotiated_h265);
	RUN_TEST(sdp_h265_case_insensitive);
	RUN_TEST(select_codec_h264_ring_h264_offered);
	RUN_TEST(select_codec_h264_ring_mixed_offer_prefers_h264);
	RUN_TEST(select_codec_h265_ring_mixed_offer_flips_to_h265);
	RUN_TEST(select_codec_h265_ring_h264_only_rejects);
	RUN_TEST(select_codec_unknown_ring_keeps_offer);
	RUN_TEST(select_codec_jpeg_ring_rejects);
	RUN_TEST(sdp_reject_reasons);
	RUN_TEST(sdp_reject_no_stale_fields);
}
