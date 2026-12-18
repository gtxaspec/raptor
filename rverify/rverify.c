/*
 * rverify -- verify signed raptor recordings
 *
 * Walks the top-level boxes of an fMP4 file produced by RMR with
 * [recording] sign enabled. Every raptor signature uuid box covers
 * the SHA-512 of all bytes since the previous signature box, chained
 * to the previous Ed25519 signature (see rmr/rmr_sign.h). Any edit,
 * removal, or reordering of signed bytes breaks the chain.
 *
 * With a public key (-k) each signature is verified; without one the
 * tool still checks hash consistency and reports the key fingerprint
 * needed. -t additionally dumps embedded ST 0604 timecodes. -g lists
 * the GPS/g-sensor records (rmr/rmr_gps.h) with the verdict of the span
 * that signs each one.
 *
 * JPEG input (RHD signed snapshots) verifies the trailing APP15
 * signature segment and reports the EXIF capture time instead.
 *
 * Exit codes: 0 verified clean, 1 verification failure, 2 usage or
 * file has no signatures.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <monocypher-ed25519.h>
#include <rss_jpeg.h>

#include "../rmr/rmr_sign.h"

static const uint8_t sign_uuid[16] = RMR_SIGN_UUID;
static const uint8_t misp_uuid_h264[16] = {'M', 'I', 'S', 'P', 'm', 'i', 'c', 'r',
					   'o', 's', 'e', 'c', 't', 'i', 'm', 'e'};
static const uint8_t misp_uuid_h265[16] = {0xa8, 0x68, 0x7d, 0xd4, 0xd7, 0x59, 0x37, 0x58,
					   0xa5, 0xce, 0xf0, 0x33, 0x8b, 0x65, 0x45, 0xf1};

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int parse_pubkey(const char *arg, uint8_t pub[32])
{
	char hex[65];

	/* Accept a 64-char hex string or a file containing one */
	if (strlen(arg) == 64) {
		memcpy(hex, arg, 64);
	} else {
		FILE *f = fopen(arg, "r");
		if (!f) {
			fprintf(stderr, "rverify: %s: %s\n", arg, strerror(errno));
			return -1;
		}
		size_t n = fread(hex, 1, 64, f);
		fclose(f);
		if (n != 64) {
			fprintf(stderr, "rverify: %s: expected 64 hex chars\n", arg);
			return -1;
		}
	}
	hex[64] = '\0';

	for (int i = 0; i < 32; i++) {
		int hi = hex_nibble(hex[i * 2]);
		int lo = hex_nibble(hex[i * 2 + 1]);
		if (hi < 0 || lo < 0) {
			fprintf(stderr, "rverify: invalid hex in public key\n");
			return -1;
		}
		pub[i] = (uint8_t)((hi << 4) | lo);
	}
	return 0;
}

static void fmt_utc(uint64_t utc_us, char *buf, size_t cap)
{
	time_t sec = (time_t)(utc_us / 1000000);
	struct tm tm;
	gmtime_r(&sec, &tm);
	size_t n = strftime(buf, cap, "%Y-%m-%dT%H:%M:%S", &tm);
	snprintf(buf + n, cap - n, ".%06uZ", (unsigned)(utc_us % 1000000));
}

/*
 * Scan the file for embedded ST 0604 timecode SEIs. Structural match
 * (SEI header + identifier) rather than a full moof/trun parse —
 * sufficient for reporting, the signature chain covers the bytes.
 */
static void dump_timecodes(const uint8_t *data, size_t len, bool verbose)
{
	uint64_t first = 0, last = 0, prev = 0;
	unsigned count = 0, backwards = 0;

	for (size_t i = 0; i + 16 + 12 <= len; i++) {
		bool h264 = !memcmp(data + i, misp_uuid_h264, 16);
		bool h265 = !h264 && !memcmp(data + i, misp_uuid_h265, 16);
		if (!h264 && !h265)
			continue;
		/* preceding bytes must be the SEI header: 06 05 1c (H.264)
		 * or 4e 01 05 1c (H.265) */
		if (h264 && (i < 3 || memcmp(data + i - 3, "\x06\x05\x1c", 3) != 0))
			continue;
		if (h265 && (i < 4 || memcmp(data + i - 4, "\x4e\x01\x05\x1c", 4) != 0))
			continue;

		const uint8_t *d = data + i + 16;
		if (d[3] != 0xff || d[6] != 0xff || d[9] != 0xff)
			continue;
		uint64_t utc = ((uint64_t)d[1] << 56) | ((uint64_t)d[2] << 48) |
			       ((uint64_t)d[4] << 40) | ((uint64_t)d[5] << 32) |
			       ((uint64_t)d[7] << 24) | ((uint64_t)d[8] << 16) |
			       ((uint64_t)d[10] << 8) | (uint64_t)d[11];

		if (count == 0)
			first = utc;
		else if (utc < prev)
			backwards++;
		prev = utc;
		last = utc;
		count++;

		if (verbose) {
			char ts[40];
			fmt_utc(utc, ts, sizeof(ts));
			printf("  frame %5u  %s  status 0x%02x %s\n", count, ts, d[0],
			       (d[0] & 0x80) ? "(lock unknown)" : "(locked)");
		}
	}

	if (count == 0) {
		printf("timecodes: none\n");
		return;
	}
	char f[40], l[40];
	fmt_utc(first, f, sizeof(f));
	fmt_utc(last, l, sizeof(l));
	printf("timecodes: %u frames, %s .. %s%s\n", count, f, l,
	       backwards ? " (WARNING: non-monotonic)" : "");
}

/* Signed JPEG snapshot (RHD): EXIF capture time + APP15 signature */
static int verify_jpeg(const uint8_t *data, size_t len, const uint8_t *pub)
{
	uint64_t utc;
	if (rss_jpeg_get_exif_time(data, len, &utc) == 0) {
		char ts[40];
		fmt_utc(utc, ts, sizeof(ts));
		printf("capture time: %s (EXIF)\n", ts);
	}

	uint8_t fp[8];
	int rc = rss_jpeg_verify(data, len, pub, fp);
	if (rc == -ENOENT) {
		printf("no raptor signature segment found\n");
		return 2;
	}
	if (rc == 0 || rc == 1)
		printf("key fingerprint: %02x%02x%02x%02x%02x%02x%02x%02x\n", fp[0], fp[1], fp[2],
		       fp[3], fp[4], fp[5], fp[6], fp[7]);
	if (rc == 1) {
		printf("RESULT: SIGNED (supply -k to verify)\n");
		return 0;
	}
	if (rc == 0) {
		printf("RESULT: VERIFIED\n");
		return 0;
	}
	printf("RESULT: TAMPERED\n");
	return 1;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static float lef32(const uint8_t *p)
{
	uint32_t v = le32(p);
	float f;
	memcpy(&f, &v, sizeof(f));
	return f;
}

static double lef64(const uint8_t *p)
{
	uint64_t v = le32(p) | (uint64_t)le32(p + 4) << 32;
	double d;
	memcpy(&d, &v, sizeof(d));
	return d;
}

/* ── GPS records (-g) ── */

enum { GPS_UNSIGNED, GPS_SIGNED, GPS_HASH_OK, GPS_FAILED };

typedef struct {
	size_t off;
	uint32_t size;
} gps_rec_t;

typedef struct {
	size_t start, end;
	int status;
} span_t;

/* Records come from the index (raptor and stock files) and from the
 * top-level walk (raptor files whose index was never filled), so the
 * list can hold duplicates until dump_gps sorts it. */
static gps_rec_t *gps_recs;
static size_t gps_n, gps_cap;
static span_t *spans;
static size_t span_n, span_cap;

static void gps_add(size_t off, uint32_t size)
{
	if (gps_n == gps_cap) {
		size_t cap = gps_cap ? gps_cap * 2 : 256;
		gps_rec_t *p = realloc(gps_recs, cap * sizeof(*p));
		if (!p)
			return;
		gps_recs = p;
		gps_cap = cap;
	}
	gps_recs[gps_n++] = (gps_rec_t){.off = off, .size = size};
}

static void span_add(size_t start, size_t end, int status)
{
	if (span_n == span_cap) {
		size_t cap = span_cap ? span_cap * 2 : 64;
		span_t *p = realloc(spans, cap * sizeof(*p));
		if (!p)
			return;
		spans = p;
		span_cap = cap;
	}
	spans[span_n++] = (span_t){.start = start, .end = end, .status = status};
}

static int span_status(size_t off)
{
	for (size_t i = 0; i < span_n; i++)
		if (off >= spans[i].start && off < spans[i].end)
			return spans[i].status;
	return GPS_UNSIGNED;
}

static int rec_cmp(const void *a, const void *b)
{
	size_t x = ((const gps_rec_t *)a)->off, y = ((const gps_rec_t *)b)->off;
	return x < y ? -1 : x > y;
}

/* NMEA ddmm.mmmm with hemisphere letter to signed degrees */
static double nmea_deg(float v, uint8_t hemi)
{
	int d = (int)(v / 100.0f);
	double deg = d + (v - d * 100.0) / 60.0;
	return (hemi == 'S' || hemi == 'W') ? -deg : deg;
}

static void dump_gps(const uint8_t *data)
{
	static const char *const verdict[] = {"unsigned", "signed", "hash ok", "FAILED"};

	qsort(gps_recs, gps_n, sizeof(*gps_recs), rec_cmp);
	size_t n = 0;
	for (size_t i = 0; i < gps_n; i++)
		if (n == 0 || gps_recs[i].off != gps_recs[n - 1].off)
			gps_recs[n++] = gps_recs[i];
	gps_n = n;

	printf("gps track: %zu record%s\n", gps_n, gps_n == 1 ? "" : "s");
	printf("  %-20s %11s %12s %6s %4s %4s %20s  %s\n", "time (UTC)", "latitude", "longitude",
	       "km/h", "crs", "sats", "accel g (x y z)", "span");
	for (size_t i = 0; i < gps_n; i++) {
		const uint8_t *b = data + gps_recs[i].off;
		const uint8_t *x = b + 0x80;
		bool ext = gps_recs[i].size >= 0xc0 && !memcmp(x, "RTDx", 4) && x[4] == 1;
		char when[24] = "-", lat[16] = "-", lon[16] = "-", acc[24] = "-";
		double speed = 0, course = 0;
		int sats = -1;
		bool fix, impact = false;

		if (ext) {
			uint8_t flags = x[5];
			fix = flags & 0x02;
			impact = flags & 0x10;
			sats = x[6];
			int64_t utc = (int64_t)(le32(x + 8) | (uint64_t)le32(x + 12) << 32);
			if (flags & 0x04) {
				time_t t = (time_t)(utc / 1000000);
				struct tm tm;
				gmtime_r(&t, &tm);
				strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
			}
			if (fix) {
				snprintf(lat, sizeof(lat), "%.6f", lef64(x + 0x10));
				snprintf(lon, sizeof(lon), "%.6f", lef64(x + 0x18));
				speed = lef32(x + 0x24) * 1.852;
				course = lef32(x + 0x28);
			}
			if (flags & 0x08)
				snprintf(acc, sizeof(acc), "%+.2f %+.2f %+.2f", lef32(x + 0x30),
					 lef32(x + 0x34), lef32(x + 0x38));
		} else {
			fix = b[0x28] == 'A';
			if (le32(b + 0x1c) || le32(b + 0x20))
				snprintf(when, sizeof(when), "%04u-%02u-%02u %02u:%02u:%02u",
					 2000 + le32(b + 0x1c), le32(b + 0x20), le32(b + 0x24),
					 le32(b + 0x10), le32(b + 0x14), le32(b + 0x18));
			if (fix) {
				snprintf(lat, sizeof(lat), "%.6f",
					 nmea_deg(lef32(b + 0x2c), b[0x29]));
				snprintf(lon, sizeof(lon), "%.6f",
					 nmea_deg(lef32(b + 0x30), b[0x2a]));
				speed = lef32(b + 0x34) * 1.852;
				course = lef32(b + 0x38);
			}
			if (le32(b + 0x3c) || le32(b + 0x40) || le32(b + 0x44))
				snprintf(acc, sizeof(acc), "%+.2f %+.2f %+.2f",
					 (int32_t)le32(b + 0x3c) / 256.0,
					 (int32_t)le32(b + 0x40) / 256.0,
					 (int32_t)le32(b + 0x44) / 256.0);
		}
		char sat[8] = "-";
		if (sats >= 0)
			snprintf(sat, sizeof(sat), "%d", sats);
		if (fix)
			printf("  %-20s %11s %12s %6.1f %4.0f %4s %20s  %s%s\n", when, lat, lon,
			       speed, course, sat, acc, verdict[span_status(gps_recs[i].off)],
			       impact ? "  IMPACT" : "");
		else
			printf("  %-20s %11s %12s %6s %4s %4s %20s  %s%s\n", when, "no fix", "", "",
			       "", sat, acc, verdict[span_status(gps_recs[i].off)],
			       impact ? "  IMPACT" : "");
	}
}

/* rmr fills the 'gps ' index in moov after signing (rmr_gps.h): check
 * that every entry names a GPS record box, in file order, then zero the
 * payload so the genesis span hashes as signed. The records carry the
 * signatures. Returns 1 for a bad index. */
static int gps_index(uint8_t *data, size_t len, bool collect)
{
	size_t pos = 0;
	while (pos + 8 <= len) {
		uint32_t size = be32(data + pos);
		if (size < 8 || size > len - pos)
			return 0;
		if (!memcmp(data + pos + 4, "moov", 4))
			break;
		pos += size;
	}
	if (pos + 8 > len)
		return 0;
	size_t end = pos + be32(data + pos);
	for (size_t c = pos + 8; c + 8 <= end;) {
		uint32_t size = be32(data + c);
		if (size < 8 || size > end - c)
			return 0;
		if (!memcmp(data + c + 4, "gps ", 4) && size >= 16) {
			uint32_t count = be32(data + c + 12);
			uint32_t room = (size - 16) / 8, bad = 0, past = 0, prev = 0;
			if (count > room)
				count = room, bad++;
			for (uint32_t i = 0; i < count; i++) {
				uint32_t off = be32(data + c + 16 + 8 * i);
				uint32_t rsz = be32(data + c + 20 + 8 * i);
				if (rsz >= 16 && off > prev && (off > len || rsz > len - off)) {
					past++; /* truncated file: the record never landed */
				} else if (rsz < 16 || off <= prev ||
					   memcmp(data + off + 4, "freeGPS ", 8) != 0) {
					bad++;
				} else if (collect) {
					gps_add(off, rsz);
				}
				prev = off;
			}
			printf("gps records: %u%s\n", count,
			       bad ? "  FAIL - index entries not pointing at records" : "");
			if (past)
				printf("note: %u indexed gps record%s past the end of the file "
				       "(truncated)\n",
				       past, past == 1 ? "" : "s");
			memset(data + c + 8, 0, size - 8);
			return bad ? 1 : 0;
		}
		c += size;
	}
	return 0;
}

/* rmr patches the mehd duration into moov after signing (rmr_mux_mehd_index),
 * as it does the GPS index: zero the payload so the genesis span hashes as
 * signed. */
static void mehd_zero(uint8_t *data, size_t len)
{
	size_t pos = 0;
	while (pos + 8 <= len) {
		uint32_t size = be32(data + pos);
		if (size < 8 || size > len - pos)
			return;
		if (!memcmp(data + pos + 4, "moov", 4))
			break;
		pos += size;
	}
	if (pos + 8 > len)
		return;
	size_t end = pos + be32(data + pos);
	for (size_t c = pos + 8; c + 8 <= end;) {
		uint32_t size = be32(data + c);
		if (size < 8 || size > end - c)
			return;
		if (!memcmp(data + c + 4, "mvex", 4)) {
			size_t mend = c + size;
			for (size_t m = c + 8; m + 8 <= mend;) {
				uint32_t msz = be32(data + m);
				if (msz < 8 || msz > mend - m)
					return;
				if (!memcmp(data + m + 4, "mehd", 4) && msz >= 12)
					memset(data + m + 12, 0, msz - 12);
				m += msz;
			}
			return;
		}
		c += size;
	}
}

/* An mfra that starts at `after`. Its size field decides the length, so
 * bytes after that box stay outside the hash. */
static size_t following_mfra(const uint8_t *data, size_t len, size_t after)
{
	if (after + 8 > len)
		return 0;
	uint32_t tsz = be32(data + after);
	if (tsz < 8 || after + tsz > len || memcmp(data + after + 4, "mfra", 4) != 0)
		return 0;
	return tsz;
}

static void hash_span(uint8_t out[64], const uint8_t *data, size_t start, size_t end,
		      size_t trailer, size_t tlen)
{
	if (tlen == 0) {
		crypto_sha512(out, data + start, end - start);
		return;
	}
	size_t n = (end - start) + tlen;
	uint8_t *buf = malloc(n);
	if (!buf) {
		memset(out, 0, 64);
		return;
	}
	memcpy(buf, data + start, end - start);
	memcpy(buf + (end - start), data + trailer, tlen);
	crypto_sha512(out, buf, n);
	free(buf);
}

/* A count is kept only when the signature box that follows it checks out.
 * The span of that box does not include the sidx, so the hash is taken on
 * the buffer before sidx_zero. With a key, the Ed25519 signature has to
 * pass too: a forged trailing box must not widen the window. The final
 * signature's hash also covers the trailing mfra. */
static int sidx_signed_count(const uint8_t *data, size_t len, const uint8_t *pub, bool have_key,
			     bool *closed)
{
	*closed = false;
	size_t pos = 0;
	size_t span_start = 0;
	int pending = -1;
	int signed_count = -1;
	uint8_t prev_sig[64] = {0};
	while (pos + 8 <= len) {
		uint32_t size = be32(data + pos);
		if (size < 8 || size > len - pos)
			break;
		if (!memcmp(data + pos + 4, "free", 4) && size >= 16 &&
		    !memcmp(data + pos + 8, "RMR1", 4))
			pending = (data[pos + 12] << 8) | data[pos + 13];
		else if (!memcmp(data + pos + 4, "uuid", 4) && size == RMR_SIGN_BOX_SIZE &&
			 pos + RMR_SIGN_BOX_SIZE <= len && !memcmp(data + pos + 8, sign_uuid, 16)) {
			const uint8_t *box = data + pos;
			size_t after = pos + size;
			size_t tlen = following_mfra(data, len, after);
			uint8_t hash_bare[64], hash_ext[64];
			hash_span(hash_bare, data, span_start, pos, 0, 0);
			bool hash_ok = false;
			if (tlen) {
				hash_span(hash_ext, data, span_start, pos, after, tlen);
				hash_ok = !memcmp(hash_ext, box + 36, 64);
			}
			if (!hash_ok)
				hash_ok = !memcmp(hash_bare, box + 36, 64);
			bool sig_ok = true;
			if (have_key) {
				uint8_t chain[128];
				memcpy(chain, box + 36, 64);
				memcpy(chain + 64, prev_sig, 64);
				sig_ok = crypto_ed25519_check(box + 100, pub, chain,
							      sizeof(chain)) == 0;
			}
			if (pending >= 0 && hash_ok && sig_ok)
				signed_count = pending;
			/* Only a final box or mfra that checks out closes the
			 * file: the flag is not signed, and a closed file whose
			 * mfra was cut must still read as incomplete. */
			if ((tlen || (box[25] & RMR_SIGN_FLAG_FINAL)) && hash_ok && sig_ok)
				*closed = true;
			pending = -1;
			memcpy(prev_sig, box + 100, 64);
			span_start = pos + size;
		}
		pos += size;
	}
	return signed_count;
}

/* rmr patches the sidx after the signature that covers its count. Zero the
 * header and the references that signed count names (version 1: 40 bytes
 * plus 12 each). The reserved slots stay as written. With no signed count
 * the whole box was zeros when it was signed, so zero it all and say the
 * index is not authorized. One byte either side of a box boundary is the
 * same case: the count is missing, and the references are not checked.
 *
 * A file with no final box and no mfra that checks out is not closed: it
 * was cut, or is still being written. Cut from a file that was closed
 * later, its slots past the last count that survived hold the references
 * rmr patched afterwards, whose count was in the part cut off.
 * Those slots are zeroed and reported as not signed, as the unsigned bytes
 * after the signed tail are: a note, not a failure. In a closed file they
 * stay as written and must be zero. */
static void sidx_zero(uint8_t *data, size_t len, const uint8_t *pub, bool have_key)
{
	bool closed;
	int authed = sidx_signed_count(data, len, pub, have_key, &closed);
	size_t pos = 0;
	while (pos + 8 <= len) {
		uint32_t size = be32(data + pos);
		if (size < 8 || size > len - pos)
			return;
		if (!memcmp(data + pos + 4, "sidx", 4)) {
			size_t used = size >= 40 ? 40 : size;
			if (authed >= 0 && size >= 40) {
				size_t refs = (size_t)authed;
				if (40 + 12 * refs < size)
					used = 40 + 12 * refs;
				else
					used = size;
			} else if (authed < 0)
				used = size;
			if (authed >= 0 && !closed && used < size) {
				size_t past = 0;
				for (size_t i = used; i < size; i++)
					past += data[pos + i] != 0;
				if (past)
					printf("note: sidx slots past the %d signed references are "
					       "not signed (no close checks out)\n",
					       authed);
				used = size;
			}
			if (used > 8)
				memset(data + pos + 8, 0, used - 8);
			if (authed < 0)
				printf("note: no signed count, sidx not authorized\n");
			return;
		}
		pos += size;
	}
}

int main(int argc, char **argv)
{
	const char *key_arg = NULL;
	const char *path = NULL;
	bool dump_tc = false;
	bool verbose_tc = false;
	bool show_gps = false;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-k") && i + 1 < argc)
			key_arg = argv[++i];
		else if (!strcmp(argv[i], "-t"))
			dump_tc = true;
		else if (!strcmp(argv[i], "-T"))
			dump_tc = verbose_tc = true;
		else if (!strcmp(argv[i], "-g"))
			show_gps = true;
		else if (argv[i][0] == '-')
			goto usage;
		else
			path = argv[i];
	}
	if (!path) {
	usage:
		fprintf(stderr,
			"usage: rverify [-k pubkey_hex|pubkey_file] [-t|-T] [-g] file.{mp4,jpg}\n"
			"  -k  verify signatures against this Ed25519 public key\n"
			"  -t  summarize embedded ST 0604 timecodes (mp4)\n"
			"  -T  dump every timecode (mp4)\n"
			"  -g  list GPS/g-sensor records and the verdict of their span (mp4)\n"
			"JPEG input: verifies the RHD snapshot signature and\n"
			"reports the EXIF capture time.\n");
		return 2;
	}

	uint8_t pub[32];
	bool have_key = false;
	if (key_arg) {
		if (parse_pubkey(key_arg, pub) < 0)
			return 2;
		have_key = true;
	}

	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "rverify: %s: %s\n", path, strerror(errno));
		return 2;
	}
	fseek(f, 0, SEEK_END);
	long fsize = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (fsize <= 0) {
		fclose(f);
		fprintf(stderr, "rverify: %s: empty file\n", path);
		return 2;
	}
	uint8_t *data = malloc((size_t)fsize);
	if (!data || fread(data, 1, (size_t)fsize, f) != (size_t)fsize) {
		fprintf(stderr, "rverify: %s: read failed\n", path);
		free(data);
		fclose(f);
		return 2;
	}
	fclose(f);
	size_t len = (size_t)fsize;

	/* JPEG snapshot? Verify the APP15 signature instead of a box walk */
	if (len >= 4 && data[0] == 0xff && data[1] == 0xd8) {
		int rc = verify_jpeg(data, len, have_key ? pub : NULL);
		free(data);
		return rc;
	}

	unsigned gps_bad = (unsigned)gps_index(data, len, show_gps);
	mehd_zero(data, len);
	sidx_zero(data, len, have_key ? pub : NULL, have_key);

	/* Walk top-level boxes, verifying each signed span */
	uint8_t prev_sig[64] = {0};
	size_t span_start = 0;
	size_t pos = 0;
	unsigned box_count = 0, failures = gps_bad;
	bool saw_final = false;
	bool saw_incomplete = false;
	bool saw_mfra = false;

	while (pos + 8 <= len) {
		uint64_t box_size = ((uint64_t)data[pos] << 24) | ((uint64_t)data[pos + 1] << 16) |
				    ((uint64_t)data[pos + 2] << 8) | (uint64_t)data[pos + 3];
		const uint8_t *type = data + pos + 4;
		uint64_t hdr = 8;

		if (box_size == 1) { /* 64-bit largesize */
			if (pos + 16 > len)
				break;
			box_size = 0;
			for (int i = 0; i < 8; i++)
				box_size = (box_size << 8) | data[pos + 8 + i];
			hdr = 16;
		} else if (box_size == 0) { /* extends to EOF */
			box_size = len - pos;
		}
		if (box_size < hdr || box_size > len - pos)
			break; /* truncated/corrupt box — trailing data */

		if (show_gps && !memcmp(type, "free", 4) && box_size >= 0x48 &&
		    !memcmp(data + pos + 8, "GPS ", 4))
			gps_add(pos, (uint32_t)box_size);

		if (!memcmp(type, "uuid", 4) && box_size == RMR_SIGN_BOX_SIZE &&
		    pos + RMR_SIGN_BOX_SIZE <= len && !memcmp(data + pos + 8, sign_uuid, 16)) {
			const uint8_t *box = data + pos;
			uint8_t version = box[24];
			uint8_t flags = box[25];
			const uint8_t *fp = box + 28;
			const uint8_t *stored_hash = box + 36;
			const uint8_t *sig = box + 100;
			box_count++;

			if (saw_final) {
				printf("box %2u @ %8zu: FAIL — data after final box\n", box_count,
				       pos);
				failures++;
			}

			if (box_count == 1)
				printf("key fingerprint: "
				       "%02x%02x%02x%02x%02x%02x%02x%02x\n",
				       fp[0], fp[1], fp[2], fp[3], fp[4], fp[5], fp[6], fp[7]);

			size_t after = pos + (size_t)box_size;
			size_t tlen = following_mfra(data, len, after);
			uint8_t hash_bare[64], hash_ext[64];
			hash_span(hash_bare, data, span_start, pos, 0, 0);
			bool used_mfra = false;
			if (tlen) {
				hash_span(hash_ext, data, span_start, pos, after, tlen);
				used_mfra = !memcmp(hash_ext, stored_hash, 64);
			}
			bool hash_ok = used_mfra || !memcmp(hash_bare, stored_hash, 64);
			bool sig_ok = true;
			if (have_key) {
				uint8_t chain[128];
				memcpy(chain, stored_hash, 64);
				memcpy(chain + 64, prev_sig, 64);
				sig_ok = crypto_ed25519_check(sig, pub, chain, sizeof(chain)) == 0;
			}
			/* The flag is not signed. A final box that ends the file
			 * and whose span does not match is not a verified close:
			 * a missing mfra and a rewritten span look the same. A
			 * signature that does not check is still a failure. */
			bool incomplete =
				!hash_ok && sig_ok && (flags & RMR_SIGN_FLAG_FINAL) && after == len;
			const char *verdict = incomplete   ? "note — final box has no mfra"
					      : (!hash_ok) ? "FAIL — span hash mismatch"
					      : (!sig_ok)  ? "FAIL — bad signature"
					      : (have_key) ? "OK"
							   : "hash ok (no key)";
			printf("box %2u @ %8zu: span %8zu bytes  v%u%s  %s\n", box_count, pos,
			       (pos - span_start) + (used_mfra ? tlen : 0), version,
			       (flags & RMR_SIGN_FLAG_FINAL) ? " final" : "", verdict);
			if (!incomplete && (!hash_ok || !sig_ok))
				failures++;
			span_add(span_start, pos,
				 incomplete	       ? GPS_UNSIGNED
				 : !hash_ok || !sig_ok ? GPS_FAILED
				 : have_key	       ? GPS_SIGNED
						       : GPS_HASH_OK);
			if (used_mfra)
				saw_mfra = true;
			if (incomplete)
				saw_incomplete = true;
			else if (flags & RMR_SIGN_FLAG_FINAL)
				saw_final = true;

			memcpy(prev_sig, sig, 64);
			span_start = after + (used_mfra ? tlen : 0);
		}

		pos += box_size;
	}

	if (show_gps)
		dump_gps(data);
	free(gps_recs);
	free(spans);

	if (box_count == 0) {
		printf("no raptor signature boxes found\n");
		if (dump_tc)
			dump_timecodes(data, len, verbose_tc);
		free(data);
		return 2;
	}

	size_t trailing = len - span_start;
	if (trailing > 0) {
		/* The flag byte is not signed. A consumed mfra is what ends the
		 * chain, so bytes after it fail whether or not the flag is set. */
		if (saw_final || saw_mfra) {
			printf("FAIL — %zu unsigned bytes after final box\n", trailing);
			failures++;
		} else {
			printf("note: %zu unsigned bytes after the signed tail\n", trailing);
		}
	}
	if (!saw_final && !saw_incomplete && !saw_mfra)
		printf("note: no final box — file was not cleanly closed\n");

	if (dump_tc)
		dump_timecodes(data, len, verbose_tc);

	if (failures) {
		printf("RESULT: TAMPERED (%u failure%s, %u box%s)\n", failures,
		       failures == 1 ? "" : "s", box_count, box_count == 1 ? "" : "es");
		free(data);
		return 1;
	}
	if (saw_incomplete) {
		printf("RESULT: INCOMPLETE (final box has no mfra)\n");
		free(data);
		return 1;
	}
	printf("RESULT: %s (%u box%s%s)\n",
	       have_key ? "VERIFIED" : "CONSISTENT (supply -k to verify)", box_count,
	       box_count == 1 ? "" : "es", saw_final ? ", cleanly closed" : "");
	free(data);
	return 0;
}
