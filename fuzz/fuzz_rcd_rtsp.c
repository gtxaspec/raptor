/*
 * Fuzz target for rcd's RTSP client parsers: what a network camera sends
 * before and after login.
 *
 * The first byte picks the parser, the rest is its input:
 *   0  rtsp_parse_response (a reply, headers and body)
 *   1  rtsp_sdp_video (an SDP body, not NUL-terminated)
 *   2  rtp_sps_info, H.264      3  rtp_sps_info, H.265
 *   4  rtp_depack_push, H.264   5  rtp_depack_push, H.265
 *      ([u16 big-endian length][RTP packet] records)
 *   6  rtsp_url_parse and rtsp_interleaved
 *
 * Build:  make -C fuzz
 * Run:    ./fuzz/fuzz_rcd_rtsp corpus/rcd_rtsp/
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "rcd_rtp.h"
#include "rcd_rtsp.h"

static uint8_t au[1 << 16];

static void emit(void *ud, const rtp_au_t *a)
{
	/* touch every byte a consumer would read */
	volatile uint8_t x = 0;
	for (size_t i = 0; i < a->len; i++)
		x ^= a->data[i];
	(void)ud;
	(void)x;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size < 1)
		return 0;
	int which = data[0] % 7;
	const uint8_t *in = data + 1;
	size_t n = size - 1;
	/* a heap copy of exactly n bytes, so ASan sees any read past the end */
	uint8_t *buf = malloc(n ? n : 1);
	if (!buf)
		return 0;
	memcpy(buf, in, n);

	switch (which) {
	case 0: {
		rtsp_resp_t r;
		(void)rtsp_parse_response((const char *)buf, n, &r);
		break;
	}
	case 1: {
		rtsp_sdp_video_t v;
		(void)rtsp_sdp_video((const char *)buf, n, &v);
		break;
	}
	case 2:
	case 3: {
		int w, h, f;
		(void)rtp_sps_info(which == 2 ? RTP_CODEC_H264 : RTP_CODEC_H265, buf, n, &w, &h,
				   &f);
		break;
	}
	case 4:
	case 5: {
		rtp_depack_t d;
		rtp_depack_init(&d, which == 4 ? RTP_CODEC_H264 : RTP_CODEC_H265, au, sizeof(au));
		for (size_t o = 0; o + 2 <= n;) {
			size_t len = ((size_t)buf[o] << 8) | buf[o + 1];
			o += 2;
			if (len > n - o)
				len = n - o;
			rtp_pkt_t p;
			if (rtp_parse(buf + o, len, &p) == 0)
				rtp_depack_push(&d, &p, emit, NULL);
			o += len;
		}
		break;
	}
	case 6: {
		char *s = malloc(n + 1);
		if (s) {
			memcpy(s, buf, n);
			s[n] = '\0';
			rtsp_url_t u;
			(void)rtsp_url_parse(s, &u);
			free(s);
		}
		int ch;
		const uint8_t *d;
		size_t dl;
		(void)rtsp_interleaved(buf, n, &ch, &d, &dl);
		break;
	}
	}
	free(buf);
	return 0;
}
