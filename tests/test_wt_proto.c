/*
 * test_wt_proto.c -- WebTorrent tracker wire forms
 */

#include <stdint.h>
#include <string.h>

#include <cJSON.h>
#include <stdio.h>

#include "greatest.h"
#include "../rwd/rwd_wt_proto.h"

/* A binary id in a tracker message: encode, parse the whole message with
 * cJSON (the literal must be valid JSON), read the id back from the text. */
static int id_round_trip(const uint8_t *in, size_t n, uint8_t *back)
{
	char lit[WT_ID_JSON_MAX];
	char msg[2 * WT_ID_JSON_MAX + 64];
	if (!wt_bin_json_literal(in, n, lit, sizeof(lit)))
		return -2;
	snprintf(msg, sizeof(msg), "{\"action\":\"announce\",\"offer_id\":%s}", lit);
	cJSON *root = cJSON_Parse(msg);
	if (!root)
		return -3;
	cJSON_Delete(root);
	return wt_json_get_bin(msg, "offer_id", back, WT_ID_LEN);
}

/* Every byte value at the start, the middle and the end of an id. The old
 * test's sequence (i * 13 + 0x7a) claimed to wrap through 0x00 and never did,
 * which is how a NUL truncating 7.5 % of ids went unseen. */
TEST binary_id_every_byte_every_position(void)
{
	static const int pos[] = {0, WT_ID_LEN / 2, WT_ID_LEN - 1};
	for (int b = 0; b < 256; b++) {
		for (size_t k = 0; k < sizeof(pos) / sizeof(pos[0]); k++) {
			uint8_t in[WT_ID_LEN], back[WT_ID_LEN];
			for (int i = 0; i < WT_ID_LEN; i++)
				in[i] = (uint8_t)(0x41 + i);
			in[pos[k]] = (uint8_t)b;
			int n = id_round_trip(in, WT_ID_LEN, back);
			if (n != WT_ID_LEN || memcmp(in, back, WT_ID_LEN) != 0)
				FAILm("binary id did not round-trip");
		}
	}
	PASS();
}

TEST binary_id_all_zero_and_all_ff(void)
{
	uint8_t z[WT_ID_LEN] = {0}, f[WT_ID_LEN], back[WT_ID_LEN];
	memset(f, 0xff, sizeof(f));
	ASSERT_EQ(WT_ID_LEN, id_round_trip(z, WT_ID_LEN, back));
	ASSERT_MEM_EQ(z, back, WT_ID_LEN);
	ASSERT_EQ(WT_ID_LEN, id_round_trip(f, WT_ID_LEN, back));
	ASSERT_MEM_EQ(f, back, WT_ID_LEN);
	PASS();
}

TEST binary_id_matches_javascript(void)
{
	/* JSON.stringify(String.fromCharCode(0x41, 0xe9, 0xff, 0x80, 0, 0x22)) as UTF-8 */
	const uint8_t in[6] = {0x41, 0xe9, 0xff, 0x80, 0x00, 0x22};
	char lit[WT_ID_JSON_MAX];
	ASSERT(wt_bin_json_literal(in, 6, lit, sizeof(lit)));
	ASSERT_STR_EQ("\"A\xc3\xa9\xc3\xbf\xc2\x80\\u0000\\\"\"", lit);
	PASS();
}

TEST binary_id_from_the_top_level_only(void)
{
	uint8_t out[WT_ID_LEN];
	/* the SDP mentions the key and a nested object carries it: neither counts */
	const char *msg = "{\"offer\":{\"sdp\":\"a=x \\\"offer_id\\\":\\\"zzzz\\\"\","
			  "\"offer_id\":\"nested\"},"
			  "\"offer_id\":\"\\u00000123456789abcdefghi\"}";
	ASSERT_EQ(WT_ID_LEN, wt_json_get_bin(msg, "offer_id", out, WT_ID_LEN));
	ASSERT_EQ(0, out[0]);
	ASSERT_EQ('i', out[19]);
	ASSERT_EQ(-1,
		  wt_json_get_bin("{\"offer\":{\"offer_id\":\"x\"}}", "offer_id", out, WT_ID_LEN));
	PASS();
}

TEST binary_id_rejects_wide_raw_and_long(void)
{
	uint8_t out[WT_ID_LEN];
	/* U+0100, escaped and as UTF-8 */
	ASSERT_EQ(-1, wt_json_get_bin("{\"k\":\"\\u0100\"}", "k", out, WT_ID_LEN));
	ASSERT_EQ(-1, wt_json_get_bin("{\"k\":\"\xc4\x80\"}", "k", out, WT_ID_LEN));
	/* a raw control character and a stray continuation byte */
	ASSERT_EQ(-1, wt_json_get_bin("{\"k\":\"a\x01\"}", "k", out, WT_ID_LEN));
	ASSERT_EQ(-1, wt_json_get_bin("{\"k\":\"a\x80\"}", "k", out, WT_ID_LEN));
	/* longer than the room given, unterminated, not a string */
	ASSERT_EQ(-1,
		  wt_json_get_bin("{\"k\":\"0123456789abcdef0123456789\"}", "k", out, WT_ID_LEN));
	ASSERT_EQ(-1, wt_json_get_bin("{\"k\":\"abc", "k", out, WT_ID_LEN));
	ASSERT_EQ(-1, wt_json_get_bin("{\"k\":5}", "k", out, WT_ID_LEN));
	ASSERT_EQ(13, wt_json_get_bin("{\"k\":\"s1_abcdef1234\"}", "k", out, WT_ID_LEN));
	char small[10];
	ASSERT_EQ(0, (int)wt_bin_json_literal(out, 2, small, sizeof(small)));
	PASS();
}

TEST sdp_attr_taken_and_line_removed(void)
{
	char sdp[] = "v=0\r\na=x-raptor-stream:1\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
		     "a=x-raptor-auth:abcd\r\n";
	char v[80];
	ASSERT(wt_sdp_take_attr(sdp, "x-raptor-auth", v, sizeof(v)));
	ASSERT_STR_EQ("abcd", v);
	ASSERT(wt_sdp_take_attr(sdp, "x-raptor-stream", v, sizeof(v)));
	ASSERT_STR_EQ("1", v);
	ASSERT_STR_EQ("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n", sdp);
	PASS();
}

TEST sdp_attr_missing_prefix_or_too_long(void)
{
	char sdp[] = "v=0\r\na=x-raptor-authx:1\r\na=x-raptor-auth:0123456789\n";
	char before[sizeof(sdp)];
	memcpy(before, sdp, sizeof(sdp));
	char v[8];
	ASSERT_FALSE(wt_sdp_take_attr(sdp, "x-raptor-stream", v, sizeof(v)));
	ASSERT_FALSE(wt_sdp_take_attr(sdp, "x-raptor-auth", v, sizeof(v))); /* value too long */
	ASSERT_STR_EQ(before, sdp);
	char big[16];
	ASSERT(wt_sdp_take_attr(sdp, "x-raptor-auth", big, sizeof(big))); /* LF-only line */
	ASSERT_STR_EQ("0123456789", big);
	ASSERT_STR_EQ("v=0\r\na=x-raptor-authx:1\r\n", sdp);
	PASS();
}

SUITE(wt_proto_suite)
{
	RUN_TEST(binary_id_every_byte_every_position);
	RUN_TEST(binary_id_all_zero_and_all_ff);
	RUN_TEST(binary_id_matches_javascript);
	RUN_TEST(binary_id_from_the_top_level_only);
	RUN_TEST(binary_id_rejects_wide_raw_and_long);
	RUN_TEST(sdp_attr_taken_and_line_removed);
	RUN_TEST(sdp_attr_missing_prefix_or_too_long);
}
