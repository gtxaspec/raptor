/*
 * rcd_rtp.h -- RTP video to Annex-B access units, for network cameras
 *
 * H.264 (RFC 6184: single NAL, STAP-A, FU-A) and H.265 (RFC 7798: single
 * NAL, AP, FU; no DONL) payloads are put back together into one Annex-B
 * access unit per RTP timestamp, with the stream's parameter sets in front
 * of every keyframe. The RTP clock is unwrapped into microseconds, the
 * camera's own clock for rcd_tsmap; an RTCP receiver report keeps the
 * session alive. Pure functions, no I/O.
 */

#ifndef RCD_RTP_H
#define RCD_RTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RTP_CODEC_H264 = 0, RTP_CODEC_H265 = 1 };

typedef struct {
	int pt;
	bool marker;
	uint16_t seq;
	uint32_t ts;
	uint32_t ssrc;
	const uint8_t *payload;
	size_t payload_len;
} rtp_pkt_t;

/* Parse one RTP packet (CSRCs, header extension and padding handled).
 * Returns 0, or -1 when it is not a valid RTP v2 packet. */
int rtp_parse(const uint8_t *buf, size_t len, rtp_pkt_t *out);

/* ── Depacketizer ── */

#define RTP_MAX_PARAM 256 /* bytes per parameter set kept */

/* A packet up to this far behind the next expected one is late or repeated
 * and dropped; further off either way than RTP_JUMP_MAX (or further behind
 * than this) is a discontinuity: the unit is damaged and the numbering is
 * taken from the new packet. */
#define RTP_LATE_WINDOW 64
#define RTP_JUMP_MAX	3000

typedef struct {
	const uint8_t *data; /* Annex-B, valid until the next push */
	size_t len;
	uint32_t rtp_ts;
	bool key;     /* IDR (H.264) or IRAP (H.265) */
	bool damaged; /* a packet of it was lost or malformed: do not decode */
} rtp_au_t;

typedef void (*rtp_emit_fn)(void *ud, const rtp_au_t *au);

typedef struct {
	int codec;
	uint8_t *buf; /* caller's buffer for one access unit */
	size_t cap, len;
	bool have; /* an access unit is being built */
	uint32_t ts;
	bool key, damaged;
	uint8_t au_params; /* bit i: param[i] came in-band in this unit */
	bool au_vcl;	   /* it holds a picture (a VCL NAL) */
	bool in_fu;	   /* inside a fragmented NAL */
	bool seq_init;
	uint16_t next_seq;
	/* parameter sets, without start codes: [0] VPS (H.265), [1] SPS, [2] PPS */
	uint8_t param[3][RTP_MAX_PARAM];
	uint16_t param_len[3];
	/* counters */
	uint32_t lost, malformed, overflow;
	uint32_t nonvcl; /* units with no picture (sets or SEI alone), not emitted */
	uint32_t jumps;	 /* sequence discontinuities */
} rtp_depack_t;

void rtp_depack_init(rtp_depack_t *d, int codec, uint8_t *buf, size_t cap);

/* Store a parameter set (no start code), e.g. from the SDP's sprop-*.
 * Returns 0, or -1 when it is not one or too large. */
int rtp_depack_set_param(rtp_depack_t *d, const uint8_t *nal, size_t len);

/* Push one RTP packet. Every access unit completed by it (the marker bit,
 * or the next timestamp) goes to emit, damaged ones included. */
void rtp_depack_push(rtp_depack_t *d, const rtp_pkt_t *p, rtp_emit_fn emit, void *ud);

/* Picture size (cropped) and, for H.264 with VUI timing, frame rate from
 * an SPS (NAL header included, no start code). *fps is 0 when the SPS does
 * not say. Returns 0, or -1 when it cannot be read. */
int rtp_sps_info(int codec, const uint8_t *nal, size_t len, int *width, int *height, int *fps);

/* NAL helpers for one NAL header byte (H.265: the first of two). */
int rtp_nal_type(int codec, uint8_t b0);
bool rtp_nal_is_key(int codec, int type);
int rtp_nal_param_index(int codec, int type); /* 0..2, or -1 */

/* ── Clock ── */

/* The 32-bit RTP clock unwrapped into microseconds. The first packet is
 * at one wrap of the clock, not at 0, so stamps before it have room. */
typedef struct {
	bool init;
	uint32_t last;
	int64_t ext; /* extended timestamp of the last packet, in ticks */
	uint32_t rate;
} rtp_clock_t;

void rtp_clock_init(rtp_clock_t *c, uint32_t rate);
uint64_t rtp_clock_us(rtp_clock_t *c, uint32_t ts);

/* A minimal receiver report for keepalive (RFC 3550 6.4.2, no blocks).
 * Returns the byte count, or -1. */
int rtcp_build_rr(uint8_t *dst, size_t cap, uint32_t ssrc);

#endif
