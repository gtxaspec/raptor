/*
 * rcd_rtp.c -- RTP video to Annex-B access units, for network cameras
 */

#include "rcd_rtp.h"

#include <string.h>

static uint16_t be16(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int rtp_parse(const uint8_t *buf, size_t len, rtp_pkt_t *out)
{
	if (!buf || len < 12 || (buf[0] >> 6) != 2)
		return -1;
	size_t off = 12 + 4u * (buf[0] & 0x0f);
	if (off > len)
		return -1;
	if (buf[0] & 0x10) {
		if (off + 4 > len)
			return -1;
		off += 4 + 4u * be16(buf + off + 2);
		if (off > len)
			return -1;
	}
	if (buf[0] & 0x20) {
		uint8_t pad = buf[len - 1];
		if (pad == 0 || pad > len - off)
			return -1;
		len -= pad;
	}
	out->pt = buf[1] & 0x7f;
	out->marker = (buf[1] & 0x80) != 0;
	out->seq = be16(buf + 2);
	out->ts = be32(buf + 4);
	out->ssrc = be32(buf + 8);
	out->payload = buf + off;
	out->payload_len = len - off;
	return 0;
}

/* ── NAL helpers ── */

int rtp_nal_type(int codec, uint8_t b0)
{
	return codec == RTP_CODEC_H265 ? (b0 >> 1) & 0x3f : b0 & 0x1f;
}

bool rtp_nal_is_key(int codec, int type)
{
	if (codec == RTP_CODEC_H265)
		return type >= 16 && type <= 21; /* BLA, IDR, CRA */
	return type == 5;
}

int rtp_nal_param_index(int codec, int type)
{
	if (codec == RTP_CODEC_H265)
		return type >= 32 && type <= 34 ? type - 32 : -1;
	return type == 7 ? 1 : type == 8 ? 2 : -1;
}

static uint8_t params_needed(int codec)
{
	return codec == RTP_CODEC_H265 ? 0x7 : 0x6;
}

/* ── Depacketizer ── */

void rtp_depack_init(rtp_depack_t *d, int codec, uint8_t *buf, size_t cap)
{
	memset(d, 0, sizeof(*d));
	d->codec = codec;
	d->buf = buf;
	d->cap = cap;
}

int rtp_depack_set_param(rtp_depack_t *d, const uint8_t *nal, size_t len)
{
	if (!nal || len < 2 || len > RTP_MAX_PARAM)
		return -1;
	int i = rtp_nal_param_index(d->codec, rtp_nal_type(d->codec, nal[0]));
	if (i < 0)
		return -1;
	memcpy(d->param[i], nal, len);
	d->param_len[i] = (uint16_t)len;
	return 0;
}

static void reset_au(rtp_depack_t *d)
{
	d->have = false;
	d->len = 0;
	d->key = false;
	d->damaged = false;
	d->au_params = 0;
	d->au_vcl = false;
	d->in_fu = false;
}

static void bad(rtp_depack_t *d)
{
	d->malformed++;
	d->damaged = true;
}

static bool put(rtp_depack_t *d, const uint8_t *p, size_t n)
{
	if (n > d->cap - d->len) {
		if (!d->damaged)
			d->overflow++;
		d->damaged = true;
		return false;
	}
	memcpy(d->buf + d->len, p, n);
	d->len += n;
	return true;
}

static const uint8_t START[4] = {0, 0, 0, 1};

static bool nal_is_vcl(int codec, int type)
{
	return codec == RTP_CODEC_H265 ? type <= 31 : type >= 1 && type <= 5;
}

/* One NAL of a finished unit. */
static void nal_found(rtp_depack_t *d, const uint8_t *nal, size_t n)
{
	if (n < 1)
		return;
	int type = rtp_nal_type(d->codec, nal[0]);
	if (nal_is_vcl(d->codec, type))
		d->au_vcl = true;
	if (rtp_nal_is_key(d->codec, type))
		d->key = true;
	int pi = rtp_nal_param_index(d->codec, type);
	if (pi >= 0 && rtp_depack_set_param(d, nal, n) == 0)
		d->au_params |= (uint8_t)(1u << pi);
}

/* Walk every NAL of the unit by its start codes. A server may pack
 * several NALs into one RTP NAL (3-byte start codes left inside it), so
 * the packets' NAL headers alone can miss an IDR or a parameter set. */
static void scan_au(rtp_depack_t *d)
{
	const uint8_t *b = d->buf;
	size_t n = d->len, start = 0;
	bool open = false;
	/* a start code ends in 01 after two zeros: look for the 01 */
	for (size_t i = 2; i < n;) {
		const uint8_t *one = memchr(b + i, 1, n - i);
		if (!one)
			break;
		i = (size_t)(one - b);
		if (b[i - 1] == 0 && b[i - 2] == 0) {
			if (open) {
				size_t end = i - 2;
				while (end > start && b[end - 1] == 0)
					end--;
				nal_found(d, b + start, end - start);
			}
			start = i + 1;
			open = true;
		}
		i++;
	}
	if (open && start < n)
		nal_found(d, b + start, n - start);
}

static void add_nal(rtp_depack_t *d, const uint8_t *nal, size_t n)
{
	size_t hdr = d->codec == RTP_CODEC_H265 ? 2 : 1;
	if (n < hdr || (nal[0] & 0x80)) { /* forbidden_zero_bit */
		bad(d);
		return;
	}
	if (put(d, START, 4))
		put(d, nal, n);
}

/* Aggregation packet body: 16-bit size, NAL, repeated (STAP-A, H.265 AP). */
static void add_agg(rtp_depack_t *d, const uint8_t *p, size_t n)
{
	size_t off = 0;
	int count = 0;
	while (off < n) {
		if (off + 2 > n) {
			bad(d);
			return;
		}
		size_t sz = be16(p + off);
		off += 2;
		if (sz == 0 || sz > n - off) {
			bad(d);
			return;
		}
		add_nal(d, p + off, sz);
		off += sz;
		count++;
	}
	if (count == 0)
		bad(d);
}

/* Fragmentation unit: hdr is the rebuilt NAL header (1 or 2 bytes). */
static void add_frag(rtp_depack_t *d, bool s, bool e, const uint8_t *hdr, size_t hdr_len,
		     const uint8_t *p, size_t n)
{
	if (s) {
		if (d->in_fu)
			bad(d); /* the previous fragmented NAL never ended */
		d->in_fu = put(d, START, 4) && put(d, hdr, hdr_len);
		if (!d->in_fu)
			return;
	} else if (!d->in_fu) {
		/* its start was lost */
		d->damaged = true;
		return;
	}
	if (!put(d, p, n)) {
		d->in_fu = false;
		return;
	}
	if (e)
		d->in_fu = false;
}

static void depack_h264(rtp_depack_t *d, const uint8_t *p, size_t n)
{
	int type = p[0] & 0x1f;
	if (type >= 1 && type <= 23) {
		if (d->in_fu) {
			bad(d);
			d->in_fu = false;
		}
		add_nal(d, p, n);
	} else if (type == 24) {
		add_agg(d, p + 1, n - 1);
	} else if (type == 28) {
		if (n < 3) {
			bad(d);
			return;
		}
		uint8_t hdr = (uint8_t)((p[0] & 0xe0) | (p[1] & 0x1f));
		add_frag(d, p[1] & 0x80, p[1] & 0x40, &hdr, 1, p + 2, n - 2);
	} else {
		bad(d); /* STAP-B, MTAP, FU-B: interleaved mode, not negotiated */
	}
}

static void depack_h265(rtp_depack_t *d, const uint8_t *p, size_t n)
{
	if (n < 3) {
		bad(d);
		return;
	}
	int type = (p[0] >> 1) & 0x3f;
	if (type < 48) {
		if (d->in_fu) {
			bad(d);
			d->in_fu = false;
		}
		add_nal(d, p, n);
	} else if (type == 48) {
		add_agg(d, p + 2, n - 2);
	} else if (type == 49) {
		uint8_t hdr[2] = {(uint8_t)((p[0] & 0x81) | ((p[2] & 0x3f) << 1)), p[1]};
		add_frag(d, p[2] & 0x80, p[2] & 0x40, hdr, 2, p + 3, n - 3);
	} else {
		bad(d); /* PACI or unassigned */
	}
}

/* Put the stored parameter sets a keyframe lacks in front of it. */
static void prepend_params(rtp_depack_t *d)
{
	uint8_t missing = (uint8_t)(params_needed(d->codec) & ~d->au_params);
	size_t extra = 0;
	for (int i = 0; i < 3; i++)
		if ((missing & (1u << i)) && d->param_len[i])
			extra += 4 + d->param_len[i];
	if (!extra)
		return;
	if (extra > d->cap - d->len) {
		d->overflow++;
		d->damaged = true;
		return;
	}
	/* after an access unit delimiter, which must come first in the unit */
	size_t at = 0;
	int aud = d->codec == RTP_CODEC_H265 ? 35 : 9;
	if (d->len > 4 && rtp_nal_type(d->codec, d->buf[4]) == aud) {
		const uint8_t *one = d->len > 6 ? memchr(d->buf + 6, 1, d->len - 6) : NULL;
		while (one && (one[-1] || one[-2]))
			one = memchr(one + 1, 1, (size_t)(d->buf + d->len - one - 1));
		at = one ? (size_t)(one - d->buf) - 2 : d->len;
		while (at > 4 && d->buf[at - 1] == 0)
			at--;
	}
	memmove(d->buf + at + extra, d->buf + at, d->len - at);
	size_t o = at;
	for (int i = 0; i < 3; i++) {
		if (!(missing & (1u << i)) || !d->param_len[i])
			continue;
		memcpy(d->buf + o, START, 4);
		memcpy(d->buf + o + 4, d->param[i], d->param_len[i]);
		o += 4 + d->param_len[i];
	}
	d->len += extra;
}

static void finish(rtp_depack_t *d, rtp_emit_fn emit, void *ud)
{
	if (!d->have)
		return;
	if (d->in_fu)
		d->damaged = true; /* its last fragment never came */
	if (d->len || d->damaged) {
		if (!d->damaged) {
			scan_au(d);
			/* parameter sets or SEI alone (a server's trailing SEI after the
			 * marker): their sets are learned, there is no picture to publish */
			if (!d->au_vcl) {
				d->nonvcl++;
				reset_au(d);
				return;
			}
		}
		if (d->key && !d->damaged)
			prepend_params(d);
		rtp_au_t au = {
			.data = d->buf,
			.len = d->len,
			.rtp_ts = d->ts,
			.key = d->key,
			.damaged = d->damaged,
		};
		emit(ud, &au);
	}
	reset_au(d);
}

void rtp_depack_push(rtp_depack_t *d, const rtp_pkt_t *p, rtp_emit_fn emit, void *ud)
{
	bool gap = false;
	if (d->seq_init && p->seq != d->next_seq) {
		uint16_t ahead = (uint16_t)(p->seq - d->next_seq);
		uint16_t behind = (uint16_t)(d->next_seq - p->seq);
		if (behind <= RTP_LATE_WINDOW)
			return; /* late or repeated: the unit it belongs to is gone */
		gap = true;
		if (ahead < RTP_JUMP_MAX) {
			d->lost += ahead;
		} else {
			/* a jump no loss explains (a server restarting its sequence,
			 * a stray packet): take the new numbering from here */
			d->jumps++;
		}
	}
	d->seq_init = true;
	d->next_seq = (uint16_t)(p->seq + 1);

	if (d->have && p->ts != d->ts) {
		if (gap)
			d->damaged = true; /* its tail may be what was lost */
		finish(d, emit, ud);
	}
	if (!d->have) {
		d->have = true;
		d->ts = p->ts;
	}
	if (gap)
		d->damaged = true;

	if (p->payload_len) {
		if (d->codec == RTP_CODEC_H265)
			depack_h265(d, p->payload, p->payload_len);
		else
			depack_h264(d, p->payload, p->payload_len);
	}
	if (p->marker)
		finish(d, emit, ud);
}

/* ── SPS ── */

typedef struct {
	uint8_t b[RTP_MAX_PARAM];
	size_t n, pos; /* in bits */
	bool err;
} bits_t;

static unsigned u(bits_t *r, int n)
{
	unsigned v = 0;
	while (n--) {
		if (r->pos >= r->n * 8) {
			r->err = true;
			return 0;
		}
		v = (v << 1) | ((r->b[r->pos >> 3] >> (7 - (r->pos & 7))) & 1u);
		r->pos++;
	}
	return v;
}

static unsigned ue(bits_t *r)
{
	int zeros = 0;
	while (!r->err && u(r, 1) == 0)
		if (++zeros > 31) {
			r->err = true;
			return 0;
		}
	return zeros ? (1u << zeros) - 1 + u(r, zeros) : 0;
}

static int se(bits_t *r)
{
	unsigned k = ue(r);
	return k & 1 ? (int)((k + 1) / 2) : -(int)(k / 2);
}

/* Copy the RBSP, dropping emulation-prevention bytes. */
static void rbsp(bits_t *r, const uint8_t *nal, size_t len)
{
	memset(r, 0, sizeof(*r));
	int zeros = 0;
	for (size_t i = 0; i < len && r->n < sizeof(r->b); i++) {
		if (zeros >= 2 && nal[i] == 3) {
			zeros = 0;
			continue;
		}
		zeros = nal[i] == 0 ? zeros + 1 : 0;
		r->b[r->n++] = nal[i];
	}
}

static void skip_scaling_list(bits_t *r, int size)
{
	int last = 8, next = 8;
	for (int j = 0; j < size && !r->err; j++) {
		if (next != 0) {
			int delta = se(r);
			if (delta < -128 || delta > 127) { /* delta_scale is -128..127 */
				r->err = true;
				return;
			}
			next = (last + delta + 256) % 256;
		}
		last = next == 0 ? last : next;
	}
}

static int sps_h264(bits_t *r, int *w, int *h, int *fps)
{
	unsigned profile = u(r, 8);
	u(r, 16); /* constraint flags, level */
	ue(r);	  /* sps id */
	unsigned chroma = 1;
	bool separate = false;
	if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
	    profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
	    profile == 139 || profile == 134 || profile == 135) {
		chroma = ue(r);
		if (chroma == 3)
			separate = u(r, 1);
		ue(r);
		ue(r);
		u(r, 1);
		if (u(r, 1))
			for (int i = 0; i < (chroma != 3 ? 8 : 12) && !r->err; i++)
				if (u(r, 1))
					skip_scaling_list(r, i < 6 ? 16 : 64);
	}
	ue(r); /* log2_max_frame_num */
	unsigned poc = ue(r);
	if (poc == 0) {
		ue(r);
	} else if (poc == 1) {
		u(r, 1);
		se(r);
		se(r);
		unsigned n = ue(r);
		for (unsigned i = 0; i < n && i < 256 && !r->err; i++)
			se(r);
	}
	ue(r);
	u(r, 1);
	unsigned wmb = ue(r) + 1, hmap = ue(r) + 1;
	unsigned frame_mbs_only = u(r, 1);
	if (!frame_mbs_only)
		u(r, 1);
	u(r, 1);
	unsigned cl = 0, cr = 0, ct = 0, cb = 0;
	if (u(r, 1)) {
		cl = ue(r);
		cr = ue(r);
		ct = ue(r);
		cb = ue(r);
	}
	if (r->err)
		return -1;
	unsigned cx = 1, cy = 2 - frame_mbs_only;
	if (chroma == 1 && !separate) {
		cx = 2;
		cy *= 2;
	} else if (chroma == 2 && !separate) {
		cx = 2;
	}
	/* 64-bit: ue() reaches 2^32 - 2, and long is 32-bit on MIPS */
	int64_t width = (int64_t)wmb * 16 - (int64_t)cx * ((int64_t)cl + cr);
	int64_t height =
		(int64_t)(2 - frame_mbs_only) * hmap * 16 - (int64_t)cy * ((int64_t)ct + cb);
	if (width < 16 || width > 8192 || height < 16 || height > 8192)
		return -1;
	*w = (int)width;
	*h = (int)height;
	*fps = 0;
	if (u(r, 1)) { /* VUI */
		if (u(r, 1) && u(r, 8) == 255)
			u(r, 32);
		if (u(r, 1))
			u(r, 1);
		if (u(r, 1)) {
			u(r, 4);
			if (u(r, 1))
				u(r, 24);
		}
		if (u(r, 1)) {
			ue(r);
			ue(r);
		}
		if (u(r, 1)) {
			unsigned tick = u(r, 32), scale = u(r, 32);
			if (!r->err && tick)
				*fps = (int)((scale / 2 + tick / 2) / tick);
		}
	}
	return width > 0 && height > 0 ? 0 : -1;
}

static int sps_h265(bits_t *r, int *w, int *h, int *fps)
{
	u(r, 4); /* vps id */
	unsigned sub = u(r, 3);
	u(r, 1);
	/* general profile_tier_level: space, tier, idc (8), compatibility
	 * flags (32), source and constraint flags (48), level (8) */
	u(r, 32);
	u(r, 32);
	u(r, 32);
	bool prof[8] = {0}, lev[8] = {0};
	for (unsigned i = 0; i < sub; i++) {
		prof[i] = u(r, 1);
		lev[i] = u(r, 1);
	}
	if (sub > 0)
		for (unsigned i = sub; i < 8; i++)
			u(r, 2);
	for (unsigned i = 0; i < sub; i++) {
		if (prof[i]) {
			u(r, 32);
			u(r, 32);
			u(r, 24);
		}
		if (lev[i])
			u(r, 8);
	}
	ue(r); /* sps id */
	unsigned chroma = ue(r);
	bool separate = chroma == 3 && u(r, 1);
	int64_t width = ue(r), height = ue(r);
	if (u(r, 1)) {
		int64_t sx = (chroma == 1 || chroma == 2) && !separate ? 2 : 1;
		int64_t sy = chroma == 1 && !separate ? 2 : 1;
		int64_t l = ue(r), rt = ue(r), t = ue(r), b = ue(r);
		width -= sx * (l + rt);
		height -= sy * (t + b);
	}
	if (r->err || width < 16 || width > 8192 || height < 16 || height > 8192)
		return -1;
	*w = (int)width;
	*h = (int)height;
	*fps = 0; /* VUI timing lies past fields this reader does not walk */
	return 0;
}

int rtp_sps_info(int codec, const uint8_t *nal, size_t len, int *width, int *height, int *fps)
{
	size_t hdr = codec == RTP_CODEC_H265 ? 2 : 1;
	if (!nal || len <= hdr || rtp_nal_param_index(codec, rtp_nal_type(codec, nal[0])) != 1)
		return -1;
	bits_t r;
	rbsp(&r, nal + hdr, len - hdr);
	int w = 0, h = 0, f = 0;
	int ret = codec == RTP_CODEC_H265 ? sps_h265(&r, &w, &h, &f) : sps_h264(&r, &w, &h, &f);
	if (ret < 0)
		return -1;
	*width = w;
	*height = h;
	*fps = f;
	return 0;
}

/* ── Clock ── */

void rtp_clock_init(rtp_clock_t *c, uint32_t rate)
{
	memset(c, 0, sizeof(*c));
	c->rate = rate ? rate : 90000;
}

uint64_t rtp_clock_us(rtp_clock_t *c, uint32_t ts)
{
	if (!c->init) {
		c->init = true;
		c->last = ts;
		/* start a wrap-period in: a stamp before the first one is still
		 * a small step back (leading pictures after a keyframe) */
		c->ext = (int64_t)1 << 32;
	} else {
		c->ext += (int32_t)(ts - c->last);
		c->last = ts;
	}
	uint64_t t = (uint64_t)c->ext;
	return t / c->rate * 1000000u + t % c->rate * 1000000u / c->rate;
}

int rtcp_build_rr(uint8_t *dst, size_t cap, uint32_t ssrc)
{
	if (cap < 8)
		return -1;
	dst[0] = 0x80;
	dst[1] = 201;
	dst[2] = 0;
	dst[3] = 1;
	dst[4] = (uint8_t)(ssrc >> 24);
	dst[5] = (uint8_t)(ssrc >> 16);
	dst[6] = (uint8_t)(ssrc >> 8);
	dst[7] = (uint8_t)ssrc;
	return 8;
}
