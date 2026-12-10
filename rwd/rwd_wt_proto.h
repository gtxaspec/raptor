/*
 * rwd_wt_proto.h -- WebTorrent tracker wire forms
 *
 * Trackers take info_hash, peer_id, to_peer_id and offer_id as 20-byte
 * binary strings: one JSON character per byte, U+0000..U+00FF. Those
 * bypass cJSON both ways (wt_bin_json_literal, wt_json_get_bin): its
 * strings end at a NUL, and a 0x00 byte is common in 20 random bytes. They relay only "type" and
 * "sdp" of an offer or answer, so anything else raptor sends rides in the SDP as an attribute.
 */

#ifndef RWD_WT_PROTO_H
#define RWD_WT_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WT_ID_LEN 20

/* A binary string's JSON literal (quotes included) needs at most 6 bytes a
 * byte ("\u00XX"), 2 quotes and a NUL. */
#define WT_ID_JSON_MAX (WT_ID_LEN * 6 + 3)

/*
 * Bytes to a JSON string literal of a binary string, quotes included: one
 * character a byte, U+0000..U+00FF, as UTF-8. Built here, not by cJSON,
 * because a byte 0x00 must travel as \u0000 and cJSON strings end at the
 * first NUL (a 20-byte id holds one 7.5 % of the time). Returns the
 * length, or 0 when out is smaller than n * 6 + 3.
 */
static inline size_t wt_bin_json_literal(const uint8_t *in, size_t n, char *out, size_t cap)
{
	static const char hex[] = "0123456789abcdef";
	size_t o = 0;

	if (cap < n * 6 + 3)
		return 0;
	out[o++] = '"';
	for (size_t i = 0; i < n; i++) {
		uint8_t b = in[i];
		if (b == '"' || b == '\\') {
			out[o++] = '\\';
			out[o++] = (char)b;
		} else if (b < 0x20) {
			memcpy(out + o, "\\u00", 4);
			o += 4;
			out[o++] = hex[b >> 4];
			out[o++] = hex[b & 15];
		} else if (b < 0x80) {
			out[o++] = (char)b;
		} else {
			out[o++] = (char)(0xc0 | (b >> 6));
			out[o++] = (char)(0x80 | (b & 0x3f));
		}
	}
	out[o++] = '"';
	out[o] = '\0';
	return o;
}

/* p at a string's opening quote: just past its closing quote, NULL if none */
static inline const char *wt_json_skip_string(const char *p)
{
	for (p++; *p; p++) {
		if (*p == '\\') {
			if (!*++p)
				return NULL;
		} else if (*p == '"') {
			return p + 1;
		}
	}
	return NULL;
}

/* p at a string's opening quote: its bytes as a binary string, -1 if it
 * holds a character above U+00FF, a raw control character or more than cap
 * bytes */
static inline int wt_json_decode_bin(const char *p, uint8_t *out, size_t cap)
{
	const unsigned char *q = (const unsigned char *)p + 1;
	size_t i = 0;

	for (;;) {
		unsigned c = *q;
		uint8_t b;
		if (c == '"')
			return (int)i;
		if (c < 0x20)
			return -1;
		if (c == '\\') {
			switch (*++q) {
			case '"':
				b = '"';
				break;
			case '\\':
				b = '\\';
				break;
			case '/':
				b = '/';
				break;
			case 'b':
				b = 8;
				break;
			case 'f':
				b = 12;
				break;
			case 'n':
				b = 10;
				break;
			case 'r':
				b = 13;
				break;
			case 't':
				b = 9;
				break;
			case 'u': {
				unsigned v = 0;
				for (int k = 1; k <= 4; k++) {
					unsigned h = q[k] | 0x20;
					v <<= 4;
					if (q[k] >= '0' && q[k] <= '9')
						v |= q[k] - '0';
					else if (h >= 'a' && h <= 'f')
						v |= h - 'a' + 10;
					else
						return -1;
				}
				if (v > 0xff)
					return -1;
				b = (uint8_t)v;
				q += 4;
				break;
			}
			default:
				return -1;
			}
			q++;
		} else if (c < 0x80) {
			b = (uint8_t)c;
			q++;
		} else if ((c & 0xfe) == 0xc2 && (q[1] & 0xc0) == 0x80) {
			b = (uint8_t)((c & 0x03) << 6 | (q[1] & 0x3f));
			q += 2;
		} else {
			return -1;
		}
		if (i == cap)
			return -1;
		out[i++] = b;
	}
}

/*
 * The binary string under the top-level key of a JSON object, read from the
 * message text: cJSON's valuestring ends at a \u0000. Returns its length, or
 * -1 when the key is missing, its value is not a binary string, or it holds
 * more than cap bytes. Keys inside nested objects and text inside other
 * strings (an SDP mentioning "offer_id") are not matched.
 */
static inline int wt_json_get_bin(const char *json, const char *key, uint8_t *out, size_t cap)
{
	size_t klen = strlen(key);
	int depth = 0;
	const char *p = json;

	while (*p) {
		if (*p == '"') {
			const char *s = p, *e = wt_json_skip_string(p);
			if (!e)
				return -1;
			if (depth == 1) {
				const char *q = e;
				while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
					q++;
				if (*q == ':') {
					bool match = (size_t)(e - s - 2) == klen &&
						     memcmp(s + 1, key, klen) == 0;
					q++;
					while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
						q++;
					if (match)
						return *q == '"' ? wt_json_decode_bin(q, out, cap)
								 : -1;
					p = q;
					continue;
				}
			}
			p = e;
			continue;
		}
		if (*p == '{' || *p == '[')
			depth++;
		else if (*p == '}' || *p == ']')
			depth--;
		p++;
	}
	return -1;
}

/*
 * Find the attribute line "a=<name>:<value>" in an SDP, copy its value and
 * remove the line, CRLF or LF included. Returns false (SDP untouched) when
 * the line is missing or its value does not fit.
 */
static inline bool wt_sdp_take_attr(char *sdp, const char *name, char *val, size_t val_size)
{
	size_t nlen = strlen(name);
	char *line = sdp;
	while (line && *line) {
		if (line[0] == 'a' && line[1] == '=' && strncmp(line + 2, name, nlen) == 0 &&
		    line[2 + nlen] == ':') {
			const char *v = line + 3 + nlen;
			size_t vlen = strcspn(v, "\r\n");
			if (vlen >= val_size)
				return false;
			memcpy(val, v, vlen);
			val[vlen] = '\0';
			const char *end = v + vlen;
			if (*end == '\r')
				end++;
			if (*end == '\n')
				end++;
			memmove(line, end, strlen(end) + 1);
			return true;
		}
		line = strchr(line, '\n');
		if (line)
			line++;
	}
	return false;
}

#endif
