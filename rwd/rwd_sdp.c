/*
 * rwd_sdp.c -- SDP offer parsing and answer generation
 *
 * Parses the browser's SDP offer to extract ICE credentials, DTLS
 * fingerprint, and codec payload types. Generates a minimal SDP
 * answer with ICE-lite candidate and sendonly media.
 *
 * Video: H.264 or H.265, whichever the camera's ring carries and the
 * browser offered. Audio: Opus/G.711. No transcoding.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>

#include "rwd.h"

/* A candidate address becomes a destination for a STUN request from the
 * camera, so an offer must not be able to aim it at the camera itself, at
 * multicast or broadcast, or at a name rather than an address. Private
 * ranges stay: a viewer on the same LAN is a legitimate peer. */
static bool candidate_addr_allowed(const char *addr)
{
	struct in_addr a4;
	struct in6_addr a6;

	if (inet_pton(AF_INET6, addr, &a6) == 1) {
		if (IN6_IS_ADDR_UNSPECIFIED(&a6) || IN6_IS_ADDR_LOOPBACK(&a6) ||
		    IN6_IS_ADDR_LINKLOCAL(&a6) || IN6_IS_ADDR_MULTICAST(&a6))
			return false;
		if (IN6_IS_ADDR_V4MAPPED(&a6)) {
			memcpy(&a4, &a6.s6_addr[12], 4);
			goto v4;
		}
		return true;
	}
	if (inet_pton(AF_INET, addr, &a4) != 1)
		return false;
v4:;
	uint32_t h = ntohl(a4.s_addr);
	if ((h >> 24) == 0 || (h >> 24) == 127 || (h >> 16) == 0xA9FE || h >= 0xE0000000u)
		return false;
	return true;
}

/* ── Line-by-line SDP parser helpers ── */

/* Get next SDP line. Handles both CRLF and bare LF line endings.
 * Returns pointer to line_buf on success, NULL when no more lines. */
static const char *sdp_next_line(const char *p, const char **next, char *line_buf, size_t buf_size)
{
	if (!p || !*p)
		return NULL;

	/* Find earliest line ending: CRLF or bare LF */
	const char *crlf = strstr(p, "\r\n");
	const char *lf = strchr(p, '\n');
	const char *eol;
	int skip;

	if (crlf && (!lf || crlf < lf)) {
		eol = crlf;
		skip = 2;
	} else if (lf) {
		eol = lf;
		skip = 1;
	} else {
		eol = p + strlen(p);
		skip = 0;
	}

	size_t len = (size_t)(eol - p);
	/* Strip trailing CR if present (handles \r\n via bare-LF path) */
	if (len > 0 && p[len - 1] == '\r')
		len--;
	if (len >= buf_size)
		len = buf_size - 1;
	memcpy(line_buf, p, len);
	line_buf[len] = '\0';

	*next = *(eol) ? eol + skip : eol;
	return line_buf;
}

/* Check if SDP attribute line (a=...) matches a key, return value pointer */
static const char *sdp_attr_value(const char *line, const char *key)
{
	if (line[0] != 'a' || line[1] != '=')
		return NULL;
	const char *attr = line + 2;
	size_t klen = strlen(key);
	if (strncmp(attr, key, klen) != 0)
		return NULL;
	if (attr[klen] == ':')
		return attr + klen + 1;
	if (attr[klen] == '\0')
		return attr + klen;
	return NULL;
}

/* ── Parse SDP offer from browser ── */

static rwd_sdp_reject_t parse_offer_internal(const char *sdp, rwd_sdp_offer_t *offer)
{
	memset(offer, 0, sizeof(*offer));
	offer->video_pt = -1;
	offer->video_h265_pt = -1;
	offer->audio_pt = -1;
	offer->mid_ext_id = -1;

	char line[512];
	const char *p = sdp;
	const char *next;
	bool in_video = false;
	bool in_audio = false;

	while (sdp_next_line(p, &next, line, sizeof(line))) {
		p = next;

		/* m= line: detect media section */
		if (strncmp(line, "m=video", 7) == 0) {
			in_video = true;
			in_audio = false;
			offer->has_video = true;
			continue;
		}
		if (strncmp(line, "m=audio", 7) == 0) {
			in_video = false;
			in_audio = true;
			offer->has_audio = true;
			/* Scan PT list in m-line for static PCMU(0) and PCMA(8).
			 * Format: m=audio <port> <proto> <pt> [<pt> ...] */
			const char *pts = line + 7;
			int field = 0;
			while (*pts) {
				while (*pts == ' ')
					pts++;
				if (!*pts)
					break;
				if (field >= 2) {
					int pt = (int)strtol(pts, NULL, 10);
					if (pt == 0)
						offer->has_pcmu = true;
					if (pt == 8)
						offer->has_pcma = true;
				}
				field++;
				while (*pts && *pts != ' ')
					pts++;
			}
			continue;
		}
		if (line[0] == 'm') {
			in_video = false;
			in_audio = false;
			continue;
		}

		const char *val;

		/* ICE credentials (take from first occurrence) */
		val = sdp_attr_value(line, "ice-ufrag");
		if (val && !offer->ice_ufrag[0]) {
			rss_strlcpy(offer->ice_ufrag, val, sizeof(offer->ice_ufrag));
			continue;
		}

		val = sdp_attr_value(line, "ice-pwd");
		if (val && !offer->ice_pwd[0]) {
			rss_strlcpy(offer->ice_pwd, val, sizeof(offer->ice_pwd));
			continue;
		}

		/* DTLS fingerprint */
		val = sdp_attr_value(line, "fingerprint");
		if (val && !offer->fingerprint[0]) {
			rss_strlcpy(offer->fingerprint, val, sizeof(offer->fingerprint));
			continue;
		}

		/* DTLS setup role */
		val = sdp_attr_value(line, "setup");
		if (val && !offer->setup[0]) {
			rss_strlcpy(offer->setup, val, sizeof(offer->setup));
			continue;
		}

		/* MID */
		val = sdp_attr_value(line, "mid");
		if (val) {
			if (in_video && !offer->mid_video[0])
				rss_strlcpy(offer->mid_video, val, sizeof(offer->mid_video));
			else if (in_audio && !offer->mid_audio[0])
				rss_strlcpy(offer->mid_audio, val, sizeof(offer->mid_audio));
			continue;
		}

		/* rtpmap: find H264, H265 and opus payload types */
		val = sdp_attr_value(line, "rtpmap");
		if (val) {
			int pt;
			char codec_name[32];
			if (sscanf(val, "%d %31s", &pt, codec_name) == 2) {
				if (pt < 0 || pt > 127)
					continue;
				if (in_video && strncasecmp(codec_name, "H264/", 5) == 0 &&
				    offer->video_pt < 0) {
					offer->video_pt = pt;
					offer->video_h265 = false;
				}
				if (in_video && strncasecmp(codec_name, "H265/", 5) == 0 &&
				    offer->video_h265_pt < 0) {
					offer->video_h265_pt = pt;
				}
				if (in_audio && strncasecmp(codec_name, "opus/", 5) == 0 &&
				    offer->audio_pt < 0)
					offer->audio_pt = pt;
			}
			continue;
		}

		/* fmtp: capture per video PT. A mixed offer carries one fmtp
		 * per rtpmap (H264's and H265's differ: profile-level-id vs
		 * profile-id/tier-flag/tx-mode), and the answer must echo the
		 * one belonging to the PT we actually answer with. */
		val = sdp_attr_value(line, "fmtp");
		if (val && in_video) {
			int pt;
			if (sscanf(val, "%d ", &pt) == 1) {
				const char *params = strchr(val, ' ');
				if (params && pt == offer->video_pt && !offer->video_fmtp[0])
					rss_strlcpy(offer->video_fmtp, params + 1,
						    sizeof(offer->video_fmtp));
				if (params && pt == offer->video_h265_pt &&
				    !offer->video_h265_fmtp[0])
					rss_strlcpy(offer->video_h265_fmtp, params + 1,
						    sizeof(offer->video_h265_fmtp));
			}
			continue;
		}

		/* extmap: find sdes:mid extension ID */
		val = sdp_attr_value(line, "extmap");
		if (val && offer->mid_ext_id < 0) {
			int eid;
			char ext_uri[128];
			if (sscanf(val, "%d %127s", &eid, ext_uri) == 2) {
				if (strstr(ext_uri, "sdes:mid") && eid >= 1 && eid <= 14)
					offer->mid_ext_id = eid;
			}
			continue;
		}

		/* ICE candidates: parse for NAT hole punching */
		if (strncmp(line, "a=candidate:", 12) == 0 &&
		    offer->candidate_count >= RWD_MAX_CANDIDATES) {
			RSS_WARN("SDP: candidate limit reached (%d), discarding",
				 RWD_MAX_CANDIDATES);
			continue;
		}
		if (strncmp(line, "a=candidate:", 12) == 0) {
			char foundation[32], transport[8], addr[64], ctype[16];
			int component, cport;
			uint32_t prio;
			if (sscanf(line + 12, "%31s %d %7s %u %63s %d typ %15s", foundation,
				   &component, transport, &prio, addr, &cport, ctype) == 7 &&
			    strcasecmp(transport, "UDP") == 0 && cport > 0 && cport <= 65535 &&
			    candidate_addr_allowed(addr)) {
				rss_strlcpy(offer->candidates[offer->candidate_count].ip, addr,
					    sizeof(offer->candidates[0].ip));
				offer->candidates[offer->candidate_count].port = (uint16_t)cport;
				offer->candidate_count++;
			}
			continue;
		}
	}

	if (!offer->ice_ufrag[0] || !offer->ice_pwd[0]) {
		RSS_WARN("SDP: missing ICE credentials");
		return RWD_SDP_ERR_ICE_CREDENTIALS;
	}
	if (!offer->fingerprint[0]) {
		RSS_WARN("SDP: missing DTLS fingerprint");
		return RWD_SDP_ERR_NO_FINGERPRINT;
	}
	/* Prefer H264 when the browser offered it: it works everywhere
	 * (including browsers without HEVC-WebRTC support). Only fall back
	 * to H265 when H264 is absent — e.g. Firefox, which offers H265
	 * but no H264 encoder. This is only the OFFER-TIME preference:
	 * rwd_sdp_select_codec() overrules it from the ring's actual codec,
	 * and rwd_sdp_offer_accepts_codec() gates every frame afterwards so
	 * a codec the client never negotiated is never packetized into its
	 * payload type. */
	if (offer->video_pt < 0 && offer->video_h265_pt >= 0) {
		offer->video_pt = offer->video_h265_pt;
		offer->video_h265 = true;
	}

	if (!offer->has_video || offer->video_pt < 0) {
		RSS_WARN("SDP: no H264/H265 video offered");
		return RWD_SDP_ERR_NO_VIDEO_CODEC;
	}

	return RWD_SDP_OK;
}

/* Accept/reject wrapper for callers that only need a verdict; kept so the
 * fuzz shim (and any future caller) can use the bare-int signature. */
rwd_sdp_reject_t rwd_sdp_parse_offer_r(const char *sdp, rwd_sdp_offer_t *offer)
{
	rwd_sdp_reject_t r = parse_offer_internal(sdp, offer);
	if (r != RWD_SDP_OK)
		return r;
	RSS_DEBUG("SDP offer: ufrag=%s video_pt=%d audio_pt=%d mid_v=%s mid_a=%s", offer->ice_ufrag,
		  offer->video_pt, offer->audio_pt, offer->mid_video, offer->mid_audio);
	return RWD_SDP_OK;
}

/* Bare-int signature kept for the fuzz target and existing callers:
 * 0 = accepted, nonzero = a rwd_sdp_reject_t code. */
int rwd_sdp_parse_offer(const char *sdp, rwd_sdp_offer_t *offer)
{
	return (int)rwd_sdp_parse_offer_r(sdp, offer);
}

/* ── Codec selection ── */

/* rwd transcodes nothing: the answer codec must be the codec the camera's
 * ring actually carries, intersected with what the browser offered.
 * H264 always wins a tie (works on every browser); H265 is only chosen
 * when the ring is H265 and the browser offered it. */
rwd_sdp_reject_t rwd_sdp_select_codec(rwd_sdp_offer_t *offer, uint32_t ring_codec)
{
	/* Unknown ring (not open yet / non-video ring): keep the offer-time
	 * preference (H264 first) — the reader's codec-change guard covers
	 * any later mismatch by disconnecting the client. */
	if (ring_codec == RWD_RING_CODEC_UNKNOWN)
		return RWD_SDP_OK;

	bool ring_h264 = (ring_codec == RSS_CODEC_H264);
	bool ring_h265 = (ring_codec == RSS_CODEC_H265);

	if (ring_h264 && offer->video_pt >= 0 && !offer->video_h265)
		return RWD_SDP_OK; /* H264 ring + browser offered H264 */
	if (ring_h265 && offer->video_h265_pt >= 0) {
		offer->video_pt = offer->video_h265_pt;
		offer->video_h265 = true;
		return RWD_SDP_OK;
	}

	return RWD_SDP_ERR_CODEC_MISMATCH;
}

bool rwd_sdp_offer_accepts_codec(const rwd_sdp_offer_t *offer, uint32_t codec)
{
	if (offer->video_h265)
		return codec == RSS_CODEC_H265;
	return codec == RSS_CODEC_H264;
}

/* ── Generate SDP answer ── */

int rwd_sdp_generate_answer(rwd_client_t *c, const rwd_server_t *srv, char *buf, size_t buf_size)
{
	int off = 0;
	int ret;

	(void)srv; /* video_ring not needed — we echo the browser's fmtp */

	/*
	 * Without a local address there is nothing valid to answer with: RFC 4566
	 * requires a connection-address in c=, and RFC 8839 requires one in each
	 * candidate. Emitting "c=IN IP4 " leaves the peer with a session that
	 * completes signalling and never connects, which is far harder to
	 * diagnose than a failed request.
	 */
	if (srv->local_ip[0] == '\0')
		return -1;

	uint32_t session_id = (uint32_t)rss_timestamp_us();

#define APPEND(fmt, ...)                                                                           \
	do {                                                                                       \
		ret = snprintf(buf + off, buf_size - off, fmt "\r\n", ##__VA_ARGS__);              \
		if (ret < 0 || (size_t)ret >= buf_size - off)                                      \
			return -1;                                                                 \
		off += ret;                                                                        \
	} while (0)

	/* Session description */
	const char *ip_ver = strchr(srv->local_ip, ':') ? "IP6" : "IP4";
	APPEND("v=0");
	APPEND("o=- %u 1 IN %s %s", session_id, ip_ver, srv->local_ip);
	APPEND("s=Raptor");
	APPEND("t=0 0");

	/* Session-level attributes */
	APPEND("a=ice-lite");
	if (c->offer.has_audio && c->offer.audio_pt >= 0)
		APPEND("a=group:BUNDLE %s %s", c->offer.mid_video[0] ? c->offer.mid_video : "0",
		       c->offer.mid_audio[0] ? c->offer.mid_audio : "1");
	else
		APPEND("a=group:BUNDLE %s", c->offer.mid_video[0] ? c->offer.mid_video : "0");

	/* Video m-line */
	APPEND("m=video %d UDP/TLS/RTP/SAVPF %d", srv->udp_port, c->offer.video_pt);
	APPEND("c=IN %s %s", ip_ver, srv->local_ip);
	APPEND("a=rtcp-mux");
	APPEND("a=rtcp-rsize");
	APPEND("a=ice-ufrag:%s", c->local_ufrag);
	APPEND("a=ice-pwd:%s", c->local_pwd);
	APPEND("a=fingerprint:%s", srv->dtls->fingerprint);
	APPEND("a=setup:passive");
	APPEND("a=mid:%s", c->offer.mid_video[0] ? c->offer.mid_video : "0");
	APPEND("a=sendonly");
	/* NOTE: sdes:mid extmap intentionally omitted — pion requires
	 * HandleUndeclaredSSRCWithoutAnswer for PT-based track matching.
	 * go2rtc sets this internally for webrtc: sources. */
	if (c->offer.video_h265) {
		APPEND("a=rtpmap:%d H265/90000", c->offer.video_pt);
		if (c->offer.video_h265_fmtp[0])
			APPEND("a=fmtp:%d %s", c->offer.video_pt, c->offer.video_h265_fmtp);
	} else {
		APPEND("a=rtpmap:%d H264/90000", c->offer.video_pt);
		if (c->offer.video_fmtp[0])
			APPEND("a=fmtp:%d %s", c->offer.video_pt, c->offer.video_fmtp);
		else
			APPEND("a=fmtp:%d "
			       "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id="
			       "42e01f",
			       c->offer.video_pt);
	}
	APPEND("a=rtcp-fb:%d nack", c->offer.video_pt);
	APPEND("a=rtcp-fb:%d nack pli", c->offer.video_pt);
	APPEND("a=rtcp-fb:%d ccm fir", c->offer.video_pt);
	APPEND("a=ssrc:%u cname:raptor", c->video_ssrc);
	APPEND("a=candidate:1 1 UDP 2130706431 %s %d typ host", srv->local_ip, srv->udp_port);
	if (srv->has_srflx)
		APPEND("a=candidate:2 1 UDP %u %s %u typ srflx raddr %s rport %d",
		       ICE_PRIORITY_SRFLX, srv->srflx_ip, srv->srflx_port, srv->local_ip,
		       srv->udp_port);

	/* Audio m-line — use wire_codec, but only if the browser offered it.
	 * Fall back to Opus (always offered by WebRTC clients) if not. */
	if (c->offer.has_audio && c->offer.audio_pt >= 0) {
		int wc = srv->wire_codec;
		int wpt = srv->wire_pt;
		/* Verify browser offered our wire codec — all WebRTC browsers
		 * offer PCMU (mandatory per RFC 7874), but check anyway. If
		 * not offered, fall back to Opus in SDP. Note: the audio
		 * reader still sends wire_codec to all clients, so a mismatch
		 * here means this client gets no audio. */
		if ((wc == RWD_CODEC_PCMU && !c->offer.has_pcmu) ||
		    (wc == RWD_CODEC_PCMA && !c->offer.has_pcma)) {
#ifdef RAPTOR_OPUS
			RSS_WARN("sdp: browser didn't offer %s, falling back to Opus",
				 wc == RWD_CODEC_PCMU ? "PCMU" : "PCMA");
			wc = RWD_CODEC_OPUS;
			wpt = c->offer.audio_pt;
#else
			RSS_WARN("sdp: browser didn't offer %s and this build has no Opus",
				 wc == RWD_CODEC_PCMU ? "PCMU" : "PCMA");
#endif
		}
		APPEND("m=audio %d UDP/TLS/RTP/SAVPF %d", srv->udp_port, wpt);
		APPEND("c=IN %s %s", ip_ver, srv->local_ip);
		APPEND("a=rtcp-mux");
		APPEND("a=rtcp-rsize");
		APPEND("a=ice-ufrag:%s", c->local_ufrag);
		APPEND("a=ice-pwd:%s", c->local_pwd);
		APPEND("a=fingerprint:%s", srv->dtls->fingerprint);
		APPEND("a=setup:passive");
		APPEND("a=mid:%s", c->offer.mid_audio[0] ? c->offer.mid_audio : "1");
		/* Direction states what we will actually do (RFC 3264 §6.1):
		 * with no audio ring the media layer never creates an audio
		 * sender for this client, so promising sendrecv advertises a
		 * stream that never flows. recvonly keeps the backchannel
		 * (browser mic → speaker) fully functional. */
		APPEND("a=%s", srv->audio_ring ? "sendrecv" : "recvonly");
		if (wc == RWD_CODEC_PCMU)
			APPEND("a=rtpmap:0 PCMU/8000");
		else if (wc == RWD_CODEC_PCMA)
			APPEND("a=rtpmap:8 PCMA/8000");
		else {
			APPEND("a=rtpmap:%d opus/48000/2", wpt);
			APPEND("a=fmtp:%d minptime=10;useinbandfec=1", wpt);
		}
		APPEND("a=ssrc:%u cname:raptor", c->audio_ssrc);
		APPEND("a=candidate:1 1 UDP 2130706431 %s %d typ host", srv->local_ip,
		       srv->udp_port);
		if (srv->has_srflx)
			APPEND("a=candidate:2 1 UDP %u %s %u typ srflx raddr %s rport %d",
			       ICE_PRIORITY_SRFLX, srv->srflx_ip, srv->srflx_port, srv->local_ip,
			       srv->udp_port);
	}

#undef APPEND

	return off;
}
