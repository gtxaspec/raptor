/*
 * hashbench.c -- span-hash candidates on the target CPU
 *
 * Build: cc -O2 -I../../raptor-common/third_party/monocypher hashbench.c \
 *          ../../raptor-common/third_party/monocypher/monocypher*.c -o hashbench
 * Usage: hashbench [MB]    (default 32)
 *
 * Times SHA-512, SHA-256 and BLAKE2s through the kernel (AF_ALG, as rmr
 * does), monocypher's portable SHA-512 and a portable BLAKE2s-256, over MB
 * megabytes; the kernel ones in 16 KB to 1 MB sends, to see what the
 * send size costs. Prints MB/s and cycles per byte when the CPU MHz is
 * given in HZ_MHZ.
 */
#include <linux/if_alg.h>
#include <monocypher-ed25519.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_ALG
#define AF_ALG 38
#endif

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double cpu_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* BLAKE2s-256, unkeyed (RFC 7693) */
typedef struct {
	uint32_t h[8], t[2];
	uint8_t buf[64];
	uint32_t fill;
} b2s_t;

static const uint32_t b2s_iv[8] = {0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
				   0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19};
static const uint8_t sigma[10][16] = {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
				      {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
				      {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
				      {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
				      {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
				      {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
				      {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
				      {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
				      {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
				      {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0}};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define G(a, b, c, d, x, y)                                                                        \
	do {                                                                                       \
		a = a + b + x;                                                                     \
		d = ROR32(d ^ a, 16);                                                              \
		c = c + d;                                                                         \
		b = ROR32(b ^ c, 12);                                                              \
		a = a + b + y;                                                                     \
		d = ROR32(d ^ a, 8);                                                               \
		c = c + d;                                                                         \
		b = ROR32(b ^ c, 7);                                                               \
	} while (0)

static void b2s_block(b2s_t *c, const uint8_t *blk, int last)
{
	uint32_t m[16], v[16];
	for (int i = 0; i < 16; i++)
		m[i] = (uint32_t)blk[4 * i] | (uint32_t)blk[4 * i + 1] << 8 |
		       (uint32_t)blk[4 * i + 2] << 16 | (uint32_t)blk[4 * i + 3] << 24;
	for (int i = 0; i < 8; i++) {
		v[i] = c->h[i];
		v[i + 8] = b2s_iv[i];
	}
	v[12] ^= c->t[0];
	v[13] ^= c->t[1];
	if (last)
		v[14] = ~v[14];
	for (int r = 0; r < 10; r++) {
		const uint8_t *s = sigma[r];
		G(v[0], v[4], v[8], v[12], m[s[0]], m[s[1]]);
		G(v[1], v[5], v[9], v[13], m[s[2]], m[s[3]]);
		G(v[2], v[6], v[10], v[14], m[s[4]], m[s[5]]);
		G(v[3], v[7], v[11], v[15], m[s[6]], m[s[7]]);
		G(v[0], v[5], v[10], v[15], m[s[8]], m[s[9]]);
		G(v[1], v[6], v[11], v[12], m[s[10]], m[s[11]]);
		G(v[2], v[7], v[8], v[13], m[s[12]], m[s[13]]);
		G(v[3], v[4], v[9], v[14], m[s[14]], m[s[15]]);
	}
	for (int i = 0; i < 8; i++)
		c->h[i] ^= v[i] ^ v[i + 8];
}

static void b2s_init(b2s_t *c)
{
	memset(c, 0, sizeof(*c));
	memcpy(c->h, b2s_iv, sizeof(b2s_iv));
	c->h[0] ^= 0x01010020;
}

static void b2s_update(b2s_t *c, const uint8_t *p, size_t n)
{
	while (n) {
		/* the last block is held back: it must be compressed with the final flag */
		if (c->fill == 64) {
			c->t[0] += 64;
			c->t[1] += c->t[0] < 64;
			b2s_block(c, c->buf, 0);
			c->fill = 0;
		}
		size_t k = 64 - c->fill < n ? 64 - c->fill : n;
		memcpy(c->buf + c->fill, p, k);
		c->fill += (uint32_t)k;
		p += k;
		n -= k;
	}
}

static void b2s_final(b2s_t *c, uint8_t out[32])
{
	c->t[0] += c->fill;
	c->t[1] += c->t[0] < c->fill;
	memset(c->buf + c->fill, 0, 64 - c->fill);
	b2s_block(c, c->buf, 1);
	for (int i = 0; i < 32; i++)
		out[i] = (uint8_t)(c->h[i / 4] >> (8 * (i % 4)));
}

static int alg_open(const char *name)
{
	struct sockaddr_alg sa = {.salg_family = AF_ALG, .salg_type = "hash"};
	strncpy((char *)sa.salg_name, name, sizeof(sa.salg_name) - 1);
	int s = socket(AF_ALG, SOCK_SEQPACKET, 0);
	if (s < 0 || bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		return -1;
	return accept(s, NULL, NULL);
}

static double mhz;
static void report(const char *name, double wall, double cpu, size_t bytes)
{
	double mbs = (double)bytes / 1e6 / wall;
	if (mhz > 0)
		printf("%-28s %8.1f MB/s  %6.1f cycles/byte (cpu %.0f%%)\n", name, mbs,
		       mhz * 1e6 * cpu / (double)bytes, 100.0 * cpu / wall);
	else
		printf("%-28s %8.1f MB/s (cpu %.0f%%)\n", name, mbs, 100.0 * cpu / wall);
}

int main(int argc, char **argv)
{
	size_t mb = argc > 1 ? (size_t)atoi(argv[1]) : 32;
	if (getenv("HZ_MHZ"))
		mhz = atof(getenv("HZ_MHZ"));
	enum { CHUNK = 1048576 };
	uint8_t *buf = malloc(CHUNK);
	for (size_t i = 0; i < CHUNK; i++)
		buf[i] = (uint8_t)(i * 31 + 7);
	size_t total = mb << 20;
	uint8_t d[64];
	double t, c;

	/* self-check: BLAKE2s-256("abc") */
	b2s_t b;
	b2s_init(&b);
	b2s_update(&b, (const uint8_t *)"abc", 3);
	b2s_final(&b, d);
	static const uint8_t want[4] = {0x50, 0x8c, 0x5e, 0x8c};
	if (memcmp(d, want, 4)) {
		puts("blake2s self-check failed");
		return 1;
	}

	static const char *kalg[] = {"sha512", "sha256", "blake2s-256"};
	static const size_t chunks[] = {16384, 65536, 262144, 1048576};
	for (int a = 0; a < 3; a++) {
		int fd = alg_open(kalg[a]);
		if (fd < 0) {
			printf("%-28s unavailable (AF_ALG)\n", kalg[a]);
			continue;
		}
		for (size_t k = 0; k < sizeof(chunks) / sizeof(chunks[0]); k++) {
			size_t chunk = chunks[k] < CHUNK ? chunks[k] : CHUNK;
			t = now();
			c = cpu_now();
			size_t sent = 0;
			for (; sent < total; sent += chunk)
				if (send(fd, buf, chunk, MSG_MORE) != (ssize_t)chunk)
					break;
			send(fd, NULL, 0, 0);
			if (read(fd, d, 64) <= 0)
				puts("read failed");
			char nm[48];
			snprintf(nm, sizeof(nm), "%s kernel, %zu KB sends", kalg[a], chunk >> 10);
			report(nm, now() - t, cpu_now() - c, sent);
		}
		close(fd);
	}

	crypto_sha512_ctx m;
	crypto_sha512_init(&m);
	t = now();
	c = cpu_now();
	for (size_t off = 0; off < total; off += 65536)
		crypto_sha512_update(&m, buf, 65536);
	crypto_sha512_final(&m, d);
	report("sha512 monocypher (C)", now() - t, cpu_now() - c, total);

	b2s_init(&b);
	t = now();
	c = cpu_now();
	for (size_t off = 0; off < total; off += 65536)
		b2s_update(&b, buf, 65536);
	b2s_final(&b, d);
	report("blake2s-256 (C)", now() - t, cpu_now() - c, total);
	return 0;
}
