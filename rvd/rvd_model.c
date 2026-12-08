/*
 * rvd_model.c -- see rvd_model.h
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rss_common.h>

#include "rvd_model.h"

/* ── SHA-256 (FIPS 180-4) ── */

typedef struct {
	uint32_t h[8];
	uint8_t buf[64];
	size_t fill;
	uint64_t bytes;
} sha256_ctx_t;

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
	0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
	0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
	0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
	0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
	0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
	0xc67178f2,
};

static uint32_t ror32(uint32_t x, int n)
{
	return (x >> n) | (x << (32 - n));
}

static void sha256_block(sha256_ctx_t *c, const uint8_t *p)
{
	uint32_t w[64], s[8];

	for (int i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
		       (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	memcpy(s, c->h, sizeof(s));
	for (int i = 0; i < 64; i++) {
		uint32_t e1 = ror32(s[4], 6) ^ ror32(s[4], 11) ^ ror32(s[4], 25);
		uint32_t ch = (s[4] & s[5]) ^ (~s[4] & s[6]);
		uint32_t t1 = s[7] + e1 + ch + sha256_k[i] + w[i];
		uint32_t e0 = ror32(s[0], 2) ^ ror32(s[0], 13) ^ ror32(s[0], 22);
		uint32_t maj = (s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]);

		memmove(s + 1, s, 7 * sizeof(s[0]));
		s[4] += t1;
		s[0] = t1 + e0 + maj;
	}
	for (int i = 0; i < 8; i++)
		c->h[i] += s[i];
}

static void sha256_init(sha256_ctx_t *c)
{
	static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
				       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

	memcpy(c->h, h0, sizeof(h0));
	c->fill = 0;
	c->bytes = 0;
}

static void sha256_update(sha256_ctx_t *c, const void *data, size_t len)
{
	const uint8_t *p = data;

	c->bytes += len;
	while (len > 0) {
		size_t n = 64 - c->fill;

		if (n > len)
			n = len;
		memcpy(c->buf + c->fill, p, n);
		c->fill += n;
		p += n;
		len -= n;
		if (c->fill == 64) {
			sha256_block(c, c->buf);
			c->fill = 0;
		}
	}
}

static void sha256_final(sha256_ctx_t *c, uint8_t out[32])
{
	uint64_t bits = c->bytes * 8;
	uint8_t pad[72] = {0x80};
	size_t n = (c->fill < 56 ? 56 : 120) - c->fill;

	for (size_t i = 0; i < 8; i++)
		pad[n + i] = (uint8_t)(bits >> (56 - 8 * i));
	sha256_update(c, pad, n + 8);
	for (int i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(c->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)c->h[i];
	}
}

void rvd_model_sha256(const void *data, size_t len, uint8_t out[32])
{
	sha256_ctx_t c;

	sha256_init(&c);
	sha256_update(&c, data, len);
	sha256_final(&c, out);
}

/* why a model could not be hashed */
enum { HASH_OK = 0, HASH_NOT_FILE = -1, HASH_TOO_BIG = -2, HASH_READ = -3, HASH_NOMEM = -4 };

static const char *hash_error(int e)
{
	switch (e) {
	case HASH_NOT_FILE:
		return "is not a regular file";
	case HASH_TOO_BIG:
		return "is over " RVD_MODEL_MAX_TEXT;
	case HASH_NOMEM:
		return "cannot be checked: out of memory";
	default:
		return "cannot be read";
	}
}

/*
 * SHA-256 of the regular file at path, read from the one descriptor it opens:
 * never a FIFO or a device (O_NONBLOCK keeps the open from waiting on one),
 * never over RVD_MODEL_MAX_BYTES, and with nofollow not through a symlink.
 */
static int hash_path(const char *path, bool nofollow, uint8_t out[32])
{
	enum { CHUNK = 64 * 1024 };
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
	struct stat sb;
	sha256_ctx_t c;
	uint8_t *buf;
	ssize_t n;
	int ret = HASH_OK;

	if (fd < 0)
		return errno == ELOOP ? HASH_NOT_FILE : HASH_READ;
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		close(fd);
		return HASH_NOT_FILE;
	}
	if (sb.st_size > RVD_MODEL_MAX_BYTES) {
		close(fd);
		return HASH_TOO_BIG;
	}
	buf = malloc(CHUNK);
	if (!buf) {
		close(fd);
		return HASH_NOMEM;
	}
	sha256_init(&c);
	while ((n = read(fd, buf, CHUNK)) != 0) {
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 || c.bytes + (uint64_t)n > RVD_MODEL_MAX_BYTES) {
			ret = n < 0 ? HASH_READ : HASH_TOO_BIG;
			break;
		}
		sha256_update(&c, buf, (size_t)n);
	}
	if (ret == HASH_OK)
		sha256_final(&c, out);
	free(buf);
	close(fd);
	return ret;
}

int rvd_model_sha256_file(const char *path, uint8_t out[32])
{
	return hash_path(path, false, out) == HASH_OK ? 0 : -1;
}

/* ── the model's place ── */

int rvd_model_search_parse(const char *s, rvd_model_search_t *out)
{
	if (!s || !*s || strcmp(s, "image") == 0)
		*out = RVD_MODEL_SEARCH_IMAGE;
	else if (strcmp(s, "card") == 0)
		*out = RVD_MODEL_SEARCH_CARD;
	else if (strcmp(s, "card-any") == 0)
		*out = RVD_MODEL_SEARCH_CARD_ANY;
	else
		return -1;
	return 0;
}

static int is_file(const char *path)
{
	struct stat sb;

	return stat(path, &sb) == 0 && S_ISREG(sb.st_mode);
}

/* a card's candidate: a regular file itself (not a symlink), within the size cap */
static int is_card_file(const char *path)
{
	struct stat sb;

	return lstat(path, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_size <= RVD_MODEL_MAX_BYTES;
}

/* 64 hex digits into 32 bytes; -1 if s is anything else */
static int parse_sha256(const char *s, uint8_t out[32])
{
	if (strlen(s) != 64)
		return -1;
	for (int i = 0; i < 32; i++) {
		char hex[3] = {s[2 * i], s[2 * i + 1], 0};

		if (!isxdigit((unsigned char)hex[0]) || !isxdigit((unsigned char)hex[1]))
			return -1;
		out[i] = (uint8_t)strtoul(hex, NULL, 16);
	}
	return 0;
}

/*
 * Whether the file at path matches the pin: 1, or 0 with the reason logged.
 * nofollow for a card's file.
 */
static int matches(const char *path, bool nofollow, const uint8_t want[32])
{
	uint8_t got[32];
	char hex[65];
	int e = hash_path(path, nofollow, got);

	if (e != HASH_OK) {
		RSS_WARN("IVS: model %s %s: refused", path, hash_error(e));
		return 0;
	}
	if (memcmp(got, want, sizeof(got)) != 0) {
		for (int i = 0; i < 32; i++)
			snprintf(hex + 2 * i, 3, "%02x", got[i]);
		RSS_WARN("IVS: model %s has SHA-256 %s, not [motion] model_sha256: refused", path,
			 hex);
		return 0;
	}
	return 1;
}

int rvd_model_resolve(const char *model, rvd_model_search_t search, const char *sha256,
		      const char *image_dir, const char *card_dirs, char *out, size_t size)
{
	const char *name = strrchr(model, '/');
	bool pin = sha256 && *sha256;
	bool seen = false, on_card = false, found = false;
	uint8_t want[32];
	char path[512];

	name = name ? name + 1 : model;
	if (!*name) {
		RSS_WARN("IVS: [motion] model \"%s\" names no file: detection off", model);
		return -1;
	}
	if (pin && parse_sha256(sha256, want) != 0) {
		RSS_WARN("IVS: [motion] model_sha256 is not 64 hex digits: model not loaded, "
			 "detection off");
		return -1;
	}

	/* the configured path; a file name alone is the image's */
	if ((size_t)(name == model ? snprintf(path, sizeof(path), "%s/%s", image_dir, model)
				   : snprintf(path, sizeof(path), "%s", model)) >= sizeof(path)) {
		RSS_WARN("IVS: [motion] model %s is too long a path: detection off", model);
		return -1;
	}
	if (is_file(path)) {
		seen = true;
		found = !pin || matches(path, false, want);
	}

	/* a card, when the config allows one; glob characters in the name: only as it is */
	if (!found && search != RVD_MODEL_SEARCH_IMAGE && !strpbrk(name, "*?[\\")) {
		char pat[512];
		glob_t g;
		int gr;

		if ((size_t)snprintf(pat, sizeof(pat), "%s/%s", card_dirs, name) < sizeof(pat)) {
			gr = glob(pat, 0, NULL, &g);
			for (size_t i = 0; gr == 0 && i < g.gl_pathc && !found; i++) {
				const char *p = g.gl_pathv[i];

				if (!is_card_file(p) || strlen(p) >= sizeof(path))
					continue;
				seen = true;
				if (pin) {
					if (!matches(p, true, want))
						continue;
				} else if (search != RVD_MODEL_SEARCH_CARD_ANY) {
					RSS_WARN("IVS: model %s found on a card at %s; "
						 "a card's model loads only with "
						 "[motion] model_sha256 set to its "
						 "SHA-256 (or [rai] model_search = "
						 "card-any): refused, detection off",
						 model, p);
					break;
				} else {
					RSS_WARN("IVS: model %s loads unchecked from "
						 "a card ([rai] model_search = "
						 "card-any): whoever can write to %s, "
						 "a card or a share mounted there, "
						 "chooses the model rvd parses",
						 p, card_dirs);
				}
				snprintf(path, sizeof(path), "%s", p);
				on_card = found = true;
			}
			globfree(&g);
		}
	}

	if (!found) {
		/* a copy seen and refused without a pin is logged above */
		if (seen && pin)
			RSS_WARN("IVS: model %s: no copy matches [motion] model_sha256: "
				 "detection off",
				 model);
		else if (!seen && search != RVD_MODEL_SEARCH_IMAGE)
			RSS_WARN("IVS: model %s not found, nor a file of its name in %s: "
				 "detection off",
				 model, card_dirs);
		else if (!seen)
			RSS_WARN("IVS: model %s not found: detection off (a card is searched only "
				 "with [rai] model_search = card)",
				 model);
		return -1;
	}
	if ((size_t)snprintf(out, size, "%s", path) >= size) {
		RSS_WARN("IVS: model path %s is too long: detection off", path);
		return -1;
	}
	if (on_card)
		RSS_INFO("IVS: model %s: loading %s, found on a card%s", model, path,
			 pin ? " (SHA-256 checked)" : "");
	else if (pin)
		RSS_INFO("IVS: model %s (SHA-256 checked)", path);
	return 0;
}
