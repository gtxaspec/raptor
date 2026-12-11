#include "greatest.h"
#include "rcd_rtp.h"

#include <string.h>

/* ── helpers ── */

static uint8_t pkt[2048];

static size_t mk(uint16_t seq, uint32_t ts, bool marker, const uint8_t *pl, size_t n)
{
	pkt[0] = 0x80;
	pkt[1] = (uint8_t)((marker ? 0x80 : 0) | 96);
	pkt[2] = (uint8_t)(seq >> 8);
	pkt[3] = (uint8_t)seq;
	pkt[4] = (uint8_t)(ts >> 24);
	pkt[5] = (uint8_t)(ts >> 16);
	pkt[6] = (uint8_t)(ts >> 8);
	pkt[7] = (uint8_t)ts;
	pkt[8] = 0x11;
	pkt[9] = 0x22;
	pkt[10] = 0x33;
	pkt[11] = 0x44;
	memcpy(pkt + 12, pl, n);
	return 12 + n;
}

#define MAX_AU 8
typedef struct {
	int n;
	uint8_t data[MAX_AU][4096];
	size_t len[MAX_AU];
	uint32_t ts[MAX_AU];
	bool key[MAX_AU], damaged[MAX_AU];
} sink_t;

static void emit(void *ud, const rtp_au_t *au)
{
	sink_t *s = ud;
	if (s->n >= MAX_AU)
		return;
	memcpy(s->data[s->n], au->data, au->len);
	s->len[s->n] = au->len;
	s->ts[s->n] = au->rtp_ts;
	s->key[s->n] = au->key;
	s->damaged[s->n] = au->damaged;
	s->n++;
}

static uint8_t aubuf[4096];
static sink_t sink;

static void push(rtp_depack_t *d, uint16_t seq, uint32_t ts, bool m, const uint8_t *pl, size_t n)
{
	rtp_pkt_t p;
	size_t len = mk(seq, ts, m, pl, n);
	if (rtp_parse(pkt, len, &p) == 0)
		rtp_depack_push(d, &p, emit, &sink);
}

static const uint8_t SPS4[] = {0x67, 0x64, 0x00, 0x1f, 0xac};
static const uint8_t PPS4[] = {0x68, 0xee, 0x3c, 0x80};
static const uint8_t SC[] = {0, 0, 0, 1};

/* ── RTP header ── */

TEST rtp_parse_plain(void)
{
	const uint8_t pl[] = {0x41, 1, 2, 3};
	rtp_pkt_t p;
	ASSERT_EQ(0, rtp_parse(pkt, mk(0xfffe, 0xdeadbeef, true, pl, sizeof(pl)), &p));
	ASSERT_EQ(96, p.pt);
	ASSERT(p.marker);
	ASSERT_EQ(0xfffe, p.seq);
	ASSERT_EQ(0xdeadbeefu, p.ts);
	ASSERT_EQ(0x11223344u, p.ssrc);
	ASSERT_EQ(sizeof(pl), p.payload_len);
	ASSERT_MEM_EQ(pl, p.payload, sizeof(pl));
	PASS();
}

TEST rtp_parse_csrc_ext_padding(void)
{
	uint8_t b[64] = {0};
	b[0] = 0x80 | 0x20 | 0x10 | 2; /* padding, extension, 2 CSRCs */
	b[1] = 96;
	size_t o = 12 + 8; /* CSRCs */
	b[o + 2] = 0;
	b[o + 3] = 1; /* one extension word */
	o += 4 + 4;
	b[o] = 0x65;
	b[o + 1] = 0xaa;
	b[o + 2] = 0; /* padding */
	b[o + 3] = 2;
	rtp_pkt_t p;
	ASSERT_EQ(0, rtp_parse(b, o + 4, &p));
	ASSERT_EQ(2, p.payload_len);
	ASSERT_EQ(0x65, p.payload[0]);
	PASS();
}

TEST rtp_parse_rejects(void)
{
	uint8_t b[16] = {0x40, 96}; /* version 1 */
	rtp_pkt_t p;
	ASSERT_EQ(-1, rtp_parse(b, sizeof(b), &p));
	ASSERT_EQ(-1, rtp_parse(b, 11, &p));
	b[0] = 0x80 | 0x0f; /* 15 CSRCs in a 16-byte packet */
	ASSERT_EQ(-1, rtp_parse(b, sizeof(b), &p));
	b[0] = 0x80 | 0x20; /* padding longer than the payload */
	b[15] = 9;
	ASSERT_EQ(-1, rtp_parse(b, sizeof(b), &p));
	b[15] = 0;
	ASSERT_EQ(-1, rtp_parse(b, sizeof(b), &p));
	b[0] = 0x80 | 0x10; /* extension running past the end */
	b[14] = 0xff;
	ASSERT_EQ(-1, rtp_parse(b, sizeof(b), &p));
	PASS();
}

/* ── H.264 ── */

TEST h264_single_nal_params_prepended(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	ASSERT_EQ(0, rtp_depack_set_param(&d, SPS4, sizeof(SPS4)));
	ASSERT_EQ(0, rtp_depack_set_param(&d, PPS4, sizeof(PPS4)));
	ASSERT_EQ(-1, rtp_depack_set_param(&d, (const uint8_t[]){0x65, 0}, 2)); /* not a param */

	const uint8_t idr[] = {0x65, 0x88, 0x80, 0x10};
	push(&d, 1, 9000, true, idr, sizeof(idr));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_FALSE(sink.damaged[0]);
	uint8_t want[64];
	size_t o = 0;
	memcpy(want + o, SC, 4), o += 4;
	memcpy(want + o, SPS4, sizeof(SPS4)), o += sizeof(SPS4);
	memcpy(want + o, SC, 4), o += 4;
	memcpy(want + o, PPS4, sizeof(PPS4)), o += sizeof(PPS4);
	memcpy(want + o, SC, 4), o += 4;
	memcpy(want + o, idr, sizeof(idr)), o += sizeof(idr);
	ASSERT_EQ(o, sink.len[0]);
	ASSERT_MEM_EQ(want, sink.data[0], o);

	const uint8_t p[] = {0x41, 0x9a, 0x01};
	push(&d, 2, 12000, true, p, sizeof(p));
	ASSERT_EQ(2, sink.n);
	ASSERT_FALSE(sink.key[1]);
	ASSERT_EQ(4 + sizeof(p), sink.len[1]); /* no params before a P frame */
	PASS();
}

TEST h264_params_after_aud(void)
{
	/* an access unit delimiter stays first; the sets go after it */
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	ASSERT_EQ(0, rtp_depack_set_param(&d, SPS4, sizeof(SPS4)));
	ASSERT_EQ(0, rtp_depack_set_param(&d, PPS4, sizeof(PPS4)));
	const uint8_t aud[] = {0x09, 0x10};
	const uint8_t idr[] = {0x65, 0x88, 0x80};
	push(&d, 1, 9000, false, aud, sizeof(aud));
	push(&d, 2, 9000, true, idr, sizeof(idr));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	const uint8_t *b = sink.data[0];
	ASSERT_MEM_EQ(SC, b, 4);
	ASSERT_EQ(0x09, b[4]);
	ASSERT_EQ(0x67, b[4 + sizeof(aud) + 4]); /* SPS right after the AUD */
	ASSERT_EQ(16 + sizeof(aud) + sizeof(SPS4) + sizeof(PPS4) + sizeof(idr), sink.len[0]);
	PASS();
}

TEST h264_stap_a_inband_params_not_doubled(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	uint8_t stap[64];
	size_t o = 0;
	stap[o++] = 0x78; /* STAP-A */
	stap[o++] = 0;
	stap[o++] = sizeof(SPS4);
	memcpy(stap + o, SPS4, sizeof(SPS4)), o += sizeof(SPS4);
	stap[o++] = 0;
	stap[o++] = sizeof(PPS4);
	memcpy(stap + o, PPS4, sizeof(PPS4)), o += sizeof(PPS4);
	push(&d, 10, 0, false, stap, o);
	const uint8_t idr[] = {0x65, 1, 2, 3};
	push(&d, 11, 0, true, idr, sizeof(idr));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_EQ(3 * 4 + sizeof(SPS4) + sizeof(PPS4) + sizeof(idr), sink.len[0]);
	ASSERT_EQ(sizeof(PPS4), d.param_len[2]); /* PPS stored from in-band */
	ASSERT_MEM_EQ(SPS4, d.param[1], sizeof(SPS4));
	PASS();
}

TEST h264_stap_a_malformed(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	const uint8_t stap[] = {0x78, 0x00, 0x09, 0x41, 0x01}; /* size past the end */
	push(&d, 1, 0, true, stap, sizeof(stap));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.damaged[0]);
	ASSERT_EQ(1, d.malformed);
	PASS();
}

static size_t fu_a(uint8_t *b, bool s, bool e, int type, const uint8_t *p, size_t n)
{
	b[0] = 0x60 | 28; /* NRI 3 */
	b[1] = (uint8_t)((s ? 0x80 : 0) | (e ? 0x40 : 0) | type);
	memcpy(b + 2, p, n);
	return n + 2;
}

TEST h264_fu_a_reassembles(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	uint8_t body[300];
	for (size_t i = 0; i < sizeof(body); i++)
		body[i] = (uint8_t)(i * 7 + 1);
	uint8_t b[256];
	push(&d, 100, 3000, false, b, fu_a(b, true, false, 5, body, 100));
	push(&d, 101, 3000, false, b, fu_a(b, false, false, 5, body + 100, 100));
	push(&d, 102, 3000, true, b, fu_a(b, false, true, 5, body + 200, 100));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_FALSE(sink.damaged[0]);
	ASSERT_EQ(4 + 1 + sizeof(body), sink.len[0]);
	ASSERT_MEM_EQ(SC, sink.data[0], 4);
	ASSERT_EQ(0x65, sink.data[0][4]); /* F=0, NRI 3, type 5 */
	ASSERT_MEM_EQ(body, sink.data[0] + 5, sizeof(body));
	PASS();
}

TEST h264_composite_nal_scanned(void)
{
	/* one FU whose header says PPS but carries PPS, 00 00 01, IDR inside */
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	const uint8_t inner[] = {0xee, 0x3c, 0x80, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21};
	uint8_t b[64];
	push(&d, 1, 9000, false, b, fu_a(b, true, false, 8, inner, 5));
	push(&d, 2, 9000, true, b, fu_a(b, false, true, 8, inner + 5, sizeof(inner) - 5));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_FALSE(sink.damaged[0]);
	ASSERT_EQ(4, d.param_len[2]); /* the PPS, cut at the inner start code */
	PASS();
}

TEST h264_unit_without_picture_not_emitted(void)
{
	/* SPS and SEI alone at their own timestamp: the SPS is learned, nothing
	 * is emitted, and the next IDR gets it in front */
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	push(&d, 1, 1000, false, SPS4, sizeof(SPS4));
	const uint8_t sei[] = {0x06, 0x05, 0x01, 0x80};
	push(&d, 2, 1000, true, sei, sizeof(sei));
	ASSERT_EQ(0, sink.n);
	ASSERT_EQ(1, d.nonvcl);
	ASSERT_EQ(sizeof(SPS4), d.param_len[1]);
	push(&d, 3, 2000, true, PPS4, sizeof(PPS4)); /* PPS alone too */
	const uint8_t idr[] = {0x65, 0x88, 0x10};
	push(&d, 4, 3000, true, idr, sizeof(idr));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_EQ(12 + sizeof(SPS4) + sizeof(PPS4) + sizeof(idr), sink.len[0]);
	PASS();
}

TEST h264_lost_fragment_damages(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	uint8_t body[30] = {0};
	uint8_t b[64];
	push(&d, 1, 3000, false, b, fu_a(b, true, false, 1, body, 10));
	/* seq 2 lost */
	push(&d, 3, 3000, true, b, fu_a(b, false, true, 1, body, 10));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.damaged[0]);
	ASSERT_EQ(1, d.lost);
	/* the next unit is clean again */
	const uint8_t p[] = {0x41, 5};
	push(&d, 4, 6000, true, p, sizeof(p));
	ASSERT_EQ(2, sink.n);
	ASSERT_FALSE(sink.damaged[1]);
	PASS();
}

TEST h264_fu_without_start_damages(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	uint8_t body[10] = {0};
	uint8_t b[64];
	push(&d, 1, 3000, true, b, fu_a(b, false, true, 1, body, 10));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.damaged[0]);
	PASS();
}

TEST h264_fu_never_ends_damages(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	uint8_t body[10] = {0};
	uint8_t b[64];
	push(&d, 1, 3000, true, b, fu_a(b, true, false, 1, body, 10)); /* marker, no E */
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.damaged[0]);
	PASS();
}

TEST h264_timestamp_change_ends_unit(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	const uint8_t a[] = {0x41, 1}, b2[] = {0x41, 2};
	push(&d, 1, 3000, false, a, sizeof(a)); /* camera that never sets the marker */
	ASSERT_EQ(0, sink.n);
	push(&d, 2, 6000, false, b2, sizeof(b2));
	ASSERT_EQ(1, sink.n);
	ASSERT_EQ(3000u, sink.ts[0]);
	ASSERT_FALSE(sink.damaged[0]);
	PASS();
}

TEST h264_late_and_repeated_ignored(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	const uint8_t a[] = {0x41, 1};
	push(&d, 0xffff, 3000, true, a, sizeof(a));
	push(&d, 0xffff, 3000, true, a, sizeof(a)); /* repeat */
	push(&d, 0, 6000, true, a, sizeof(a));	    /* wraps, no loss */
	push(&d, 0xfffe, 3000, true, a, sizeof(a)); /* late */
	ASSERT_EQ(2, sink.n);
	ASSERT_EQ(0, d.lost);
	ASSERT_FALSE(sink.damaged[1]);
	PASS();
}

TEST h264_sequence_jump_resyncs(void)
{
	/* one stray packet far ahead must not freeze the stream */
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	const uint8_t a[] = {0x41, 1};
	push(&d, 100, 3000, true, a, sizeof(a));
	push(&d, 100 + 20000, 6000, true, a, sizeof(a)); /* stray */
	for (uint16_t i = 0; i < 4; i++)
		push(&d, (uint16_t)(101 + i), 9000 + 3000u * i, true, a, sizeof(a));
	ASSERT_EQ(6, sink.n);
	ASSERT_FALSE(sink.damaged[0]);
	ASSERT(sink.damaged[1]);
	ASSERT(sink.damaged[2]); /* the first after the jump back */
	ASSERT_FALSE(sink.damaged[3]);
	ASSERT_FALSE(sink.damaged[5]);
	ASSERT_EQ(2, d.jumps);
	ASSERT_EQ(0, d.lost);
	PASS();
}

TEST h264_overflow_damages(void)
{
	rtp_depack_t d;
	uint8_t small[16];
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, small, sizeof(small));
	uint8_t big[40];
	memset(big, 0x11, sizeof(big));
	big[0] = 0x41;
	push(&d, 1, 0, true, big, sizeof(big));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.damaged[0]);
	ASSERT_EQ(1, d.overflow);
	PASS();
}

TEST h264_forbidden_and_unsupported(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H264, aubuf, sizeof(aubuf));
	const uint8_t fb[] = {0xc1, 1};	  /* forbidden bit */
	const uint8_t mtap[] = {0x1a, 0}; /* MTAP16 */
	push(&d, 1, 0, true, fb, sizeof(fb));
	push(&d, 2, 1, true, mtap, sizeof(mtap));
	ASSERT_EQ(2, sink.n);
	ASSERT(sink.damaged[0]);
	ASSERT(sink.damaged[1]);
	ASSERT_EQ(2, d.malformed);
	PASS();
}

/* ── H.265 ── */

static const uint8_t VPS5[] = {0x40, 0x01, 0x0c, 0x01};
static const uint8_t SPS5[] = {0x42, 0x01, 0x01, 0x01, 0x60};
static const uint8_t PPS5[] = {0x44, 0x01, 0xc1, 0x72};

TEST h265_fu_rebuilds_header_and_params(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H265, aubuf, sizeof(aubuf));
	ASSERT_EQ(0, rtp_depack_set_param(&d, VPS5, sizeof(VPS5)));
	ASSERT_EQ(0, rtp_depack_set_param(&d, SPS5, sizeof(SPS5)));
	ASSERT_EQ(0, rtp_depack_set_param(&d, PPS5, sizeof(PPS5)));

	uint8_t body[50];
	for (size_t i = 0; i < sizeof(body); i++)
		body[i] = (uint8_t)(0x30 + i);
	uint8_t b[64];
	/* FU of an IDR_W_RADL (19): PayloadHdr type 49, layer 0, tid 1 */
	b[0] = 49 << 1;
	b[1] = 0x01;
	b[2] = 0x80 | 19;
	memcpy(b + 3, body, 25);
	push(&d, 7, 90000, false, b, 28);
	b[2] = 0x40 | 19;
	memcpy(b + 3, body + 25, 25);
	push(&d, 8, 90000, true, b, 28);

	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_FALSE(sink.damaged[0]);
	size_t params = 12 + sizeof(VPS5) + sizeof(SPS5) + sizeof(PPS5);
	ASSERT_EQ(params + 4 + 2 + sizeof(body), sink.len[0]);
	ASSERT_MEM_EQ(VPS5, sink.data[0] + 4, sizeof(VPS5));
	const uint8_t *nal = sink.data[0] + params + 4;
	ASSERT_EQ(19 << 1, nal[0]);
	ASSERT_EQ(0x01, nal[1]);
	ASSERT_MEM_EQ(body, nal + 2, sizeof(body));
	PASS();
}

TEST h265_aggregation(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H265, aubuf, sizeof(aubuf));
	uint8_t ap[64];
	size_t o = 0;
	ap[o++] = 48 << 1;
	ap[o++] = 0x01;
	const uint8_t *ps[] = {VPS5, SPS5, PPS5};
	const size_t pl[] = {sizeof(VPS5), sizeof(SPS5), sizeof(PPS5)};
	for (int i = 0; i < 3; i++) {
		ap[o++] = 0;
		ap[o++] = (uint8_t)pl[i];
		memcpy(ap + o, ps[i], pl[i]);
		o += pl[i];
	}
	push(&d, 1, 0, false, ap, o);
	const uint8_t cra[] = {21 << 1, 0x01, 0xaf};
	push(&d, 2, 0, true, cra, sizeof(cra));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.key[0]);
	ASSERT_EQ(16 + sizeof(VPS5) + sizeof(SPS5) + sizeof(PPS5) + sizeof(cra), sink.len[0]);
	ASSERT_EQ(sizeof(SPS5), d.param_len[1]);
	PASS();
}

TEST h265_paci_rejected(void)
{
	rtp_depack_t d;
	memset(&sink, 0, sizeof(sink));
	rtp_depack_init(&d, RTP_CODEC_H265, aubuf, sizeof(aubuf));
	const uint8_t paci[] = {50 << 1, 0x01, 0, 0};
	push(&d, 1, 0, true, paci, sizeof(paci));
	ASSERT_EQ(1, sink.n);
	ASSERT(sink.damaged[0]);
	PASS();
}

/* ── clock and RTCP ── */

TEST rtp_clock_unwraps(void)
{
	rtp_clock_t c;
	rtp_clock_init(&c, 90000);
	uint64_t t0 = rtp_clock_us(&c, 0xffffff00u);
	ASSERT_EQ(t0 + 1000000u, rtp_clock_us(&c, 0xffffff00u + 90000u)); /* wraps */
	ASSERT_EQ(t0 + 2000000u, rtp_clock_us(&c, 0xffffff00u + 180000u));
	ASSERT_EQ(t0 + 1999000u, rtp_clock_us(&c, 0xffffff00u + 179910u)); /* small step back */
	/* a picture shown before the session's first one */
	rtp_clock_init(&c, 90000);
	t0 = rtp_clock_us(&c, 1000u);
	ASSERT_EQ(t0 - 40000u, rtp_clock_us(&c, 1000u - 3600u));
	PASS();
}

TEST rtcp_receiver_report(void)
{
	uint8_t rr[8];
	ASSERT_EQ(8, rtcp_build_rr(rr, sizeof(rr), 0x01020304));
	ASSERT_EQ(0x80, rr[0]);
	ASSERT_EQ(201, rr[1]);
	ASSERT_EQ(1, rr[3]);
	ASSERT_EQ(0x04, rr[7]);
	ASSERT_EQ(-1, rtcp_build_rr(rr, 4, 1));
	PASS();
}

/* SPS from ffmpeg (libx264, libx265), 2026-12-11 */
static const uint8_t SPS_HIGH_320x240_15[] = {0x67, 0x64, 0x00, 0x0c, 0xac, 0xb2, 0x02, 0x83,
					      0xf6, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20,
					      0x00, 0x00, 0x03, 0x03, 0xc1, 0xe2, 0x85, 0x49};
static const uint8_t SPS_MAIN_1080_25[] = {0x67, 0x4d, 0x40, 0x28, 0xd9, 0x00, 0x78, 0x02, 0x27,
					   0xe5, 0xc0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00,
					   0x00, 0x03, 0x00, 0xc8, 0x3c, 0x60, 0xc9, 0x20};
static const uint8_t SPS_444_320x240_15[] = {0x67, 0xf4, 0x00, 0x0c, 0x91, 0x96, 0x40, 0x50, 0x7e,
					     0xc0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00,
					     0x03, 0x00, 0x78, 0x3c, 0x50, 0xa9, 0x20};
static const uint8_t SPS_HEVC_320x240[] = {
	0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x9e, 0x08, 0x00, 0x00, 0x03, 0x00,
	0x00, 0x3c, 0x90, 0x01, 0x41, 0x01, 0xe2, 0xcb, 0x25, 0x49, 0x26, 0x57, 0x80, 0xb7, 0x02,
	0x02, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0x78, 0x20};
static const uint8_t SPS_HEVC_1080[] = {
	0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x9e, 0x08, 0x00, 0x00, 0x03, 0x00,
	0x00, 0x78, 0x90, 0x00, 0x78, 0x10, 0x02, 0x1c, 0xb2, 0xc9, 0x52, 0x49, 0x95, 0xe0, 0x2d,
	0xc0, 0x80, 0x80, 0x01, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x03, 0x00, 0x14, 0x08};

TEST sps_sizes_and_rates(void)
{
	int w, h, f;
	ASSERT_EQ(0, rtp_sps_info(RTP_CODEC_H264, SPS_HIGH_320x240_15, sizeof(SPS_HIGH_320x240_15),
				  &w, &h, &f));
	ASSERT_EQ(320, w);
	ASSERT_EQ(240, h);
	ASSERT_EQ(15, f);
	ASSERT_EQ(0, rtp_sps_info(RTP_CODEC_H264, SPS_MAIN_1080_25, sizeof(SPS_MAIN_1080_25), &w,
				  &h, &f));
	ASSERT_EQ(1920, w);
	ASSERT_EQ(1080, h); /* 1088 coded, cropped */
	ASSERT_EQ(25, f);
	ASSERT_EQ(0, rtp_sps_info(RTP_CODEC_H264, SPS_444_320x240_15, sizeof(SPS_444_320x240_15),
				  &w, &h, &f));
	ASSERT_EQ(320, w);
	ASSERT_EQ(240, h);
	ASSERT_EQ(0, rtp_sps_info(RTP_CODEC_H265, SPS_HEVC_320x240, sizeof(SPS_HEVC_320x240), &w,
				  &h, &f));
	ASSERT_EQ(320, w);
	ASSERT_EQ(240, h);
	ASSERT_EQ(0,
		  rtp_sps_info(RTP_CODEC_H265, SPS_HEVC_1080, sizeof(SPS_HEVC_1080), &w, &h, &f));
	ASSERT_EQ(1920, w);
	ASSERT_EQ(1080, h);
	PASS();
}

TEST sps_rejects(void)
{
	int w, h, f;
	/* High profile, scaling matrix present, a delta_scale of 2^31: refused
	 * without overflow */
	const uint8_t hostile[] = {0x67, 0x64, 0x00, 0x1f, 0xad, 0x80, 0x00, 0x00,
				   0x03, 0x00, 0xff, 0xff, 0xff, 0xfe, 0x80};
	ASSERT_EQ(-1, rtp_sps_info(RTP_CODEC_H264, hostile, sizeof(hostile), &w, &h, &f));
	/* a width of 2^32 - 1 macroblocks */
	const uint8_t wide[] = {0x67, 0x42, 0x00, 0x1f, 0xdc, 0x00, 0x00, 0x03,
				0x00, 0x03, 0xff, 0xff, 0xff, 0xff, 0x90};
	ASSERT_EQ(-1, rtp_sps_info(RTP_CODEC_H264, wide, sizeof(wide), &w, &h, &f));
	ASSERT_EQ(-1, rtp_sps_info(RTP_CODEC_H264, PPS4, sizeof(PPS4), &w, &h, &f));
	ASSERT_EQ(-1, rtp_sps_info(RTP_CODEC_H264, SPS_MAIN_1080_25, 6, &w, &h, &f)); /* cut */
	ASSERT_EQ(-1, rtp_sps_info(RTP_CODEC_H265, SPS_HEVC_1080, 12, &w, &h, &f));
	const uint8_t zeros[] = {0x67, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
	ASSERT_EQ(-1, rtp_sps_info(RTP_CODEC_H264, zeros, sizeof(zeros), &w, &h, &f));
	PASS();
}

SUITE(rtp_suite)
{
	RUN_TEST(sps_sizes_and_rates);
	RUN_TEST(sps_rejects);
	RUN_TEST(rtp_parse_plain);
	RUN_TEST(rtp_parse_csrc_ext_padding);
	RUN_TEST(rtp_parse_rejects);
	RUN_TEST(h264_single_nal_params_prepended);
	RUN_TEST(h264_params_after_aud);
	RUN_TEST(h264_stap_a_inband_params_not_doubled);
	RUN_TEST(h264_stap_a_malformed);
	RUN_TEST(h264_fu_a_reassembles);
	RUN_TEST(h264_composite_nal_scanned);
	RUN_TEST(h264_unit_without_picture_not_emitted);
	RUN_TEST(h264_lost_fragment_damages);
	RUN_TEST(h264_fu_without_start_damages);
	RUN_TEST(h264_fu_never_ends_damages);
	RUN_TEST(h264_timestamp_change_ends_unit);
	RUN_TEST(h264_late_and_repeated_ignored);
	RUN_TEST(h264_sequence_jump_resyncs);
	RUN_TEST(h264_overflow_damages);
	RUN_TEST(h264_forbidden_and_unsupported);
	RUN_TEST(h265_fu_rebuilds_header_and_params);
	RUN_TEST(h265_aggregation);
	RUN_TEST(h265_paci_rejected);
	RUN_TEST(rtp_clock_unwraps);
	RUN_TEST(rtcp_receiver_report);
}
