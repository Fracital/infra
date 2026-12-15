/*
 * blake2b.c - Zero-dependency RFC 7693 BLAKE2b and rendezvous_score.
 */
#include "edgenetd.h"

#include <string.h>

static const uint64_t BLAKE2B_IV[8] = {
	0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
	0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL
};

static const uint8_t BLAKE2B_SIGMA[12][16] = {
	{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
	{14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
	{11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
	{7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
	{9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
	{2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
	{12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
	{13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
	{6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
	{10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
	{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
	{14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3}
};

static inline uint64_t rotr64(uint64_t x, unsigned n) {
	return (x >> n) | (x << (64u - n));
}

static inline uint64_t load64_le(const uint8_t *p) {
	return ((uint64_t)p[0]) | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
	       ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static inline void store64_le(uint8_t *p, uint64_t v) {
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
	p[4] = (uint8_t)((v >> 32) & 0xffu);
	p[5] = (uint8_t)((v >> 40) & 0xffu);
	p[6] = (uint8_t)((v >> 48) & 0xffu);
	p[7] = (uint8_t)((v >> 56) & 0xffu);
}

#define B2B_G(r, i, a, b, c, d)                                       \
	do {                                                              \
		a = a + b + m[BLAKE2B_SIGMA[r][2 * i + 0]];                   \
		d = rotr64(d ^ a, 32);                                        \
		c = c + d;                                                    \
		b = rotr64(b ^ c, 24);                                        \
		a = a + b + m[BLAKE2B_SIGMA[r][2 * i + 1]];                   \
		d = rotr64(d ^ a, 16);                                        \
		c = c + d;                                                    \
		b = rotr64(b ^ c, 63);                                        \
	} while (0)

typedef struct b2b_ctx {
	uint64_t h[8];
	uint64_t t[2];
	uint8_t buf[128];
	size_t buflen;
	size_t outlen;
} b2b_ctx;

static void b2b_compress(b2b_ctx *ctx, const uint8_t block[128], bool last) {
	uint64_t m[16];
	uint64_t v[16];
	for (size_t i = 0; i < 16; i++) {
		m[i] = load64_le(block + i * 8);
	}
	for (size_t i = 0; i < 8; i++) {
		v[i] = ctx->h[i];
		v[i + 8] = BLAKE2B_IV[i];
	}
	v[12] ^= ctx->t[0];
	v[13] ^= ctx->t[1];
	if (last) {
		v[14] = ~v[14];
	}
	for (int r = 0; r < 12; r++) {
		B2B_G(r, 0, v[0], v[4], v[8], v[12]);
		B2B_G(r, 1, v[1], v[5], v[9], v[13]);
		B2B_G(r, 2, v[2], v[6], v[10], v[14]);
		B2B_G(r, 3, v[3], v[7], v[11], v[15]);
		B2B_G(r, 4, v[0], v[5], v[10], v[15]);
		B2B_G(r, 5, v[1], v[6], v[11], v[12]);
		B2B_G(r, 6, v[2], v[7], v[8], v[13]);
		B2B_G(r, 7, v[3], v[4], v[9], v[14]);
	}
	for (size_t i = 0; i < 8; i++) {
		ctx->h[i] ^= v[i] ^ v[i + 8];
	}
}

static void b2b_init(b2b_ctx *ctx, size_t outlen) {
	memset(ctx, 0, sizeof(*ctx));
	for (size_t i = 0; i < 8; i++) {
		ctx->h[i] = BLAKE2B_IV[i];
	}
	ctx->outlen = outlen;
	ctx->h[0] ^= 0x01010000ULL ^ (uint64_t)outlen;
}

static void b2b_update(b2b_ctx *ctx, const uint8_t *in, size_t inlen) {
	for (size_t i = 0; i < inlen; i++) {
		if (ctx->buflen == 128) {
			ctx->t[0] += 128;
			if (ctx->t[0] < 128) ctx->t[1]++;
			b2b_compress(ctx, ctx->buf, false);
			ctx->buflen = 0;
		}
		ctx->buf[ctx->buflen++] = in[i];
	}
}

static void b2b_final(b2b_ctx *ctx, uint8_t *out) {
	ctx->t[0] += ctx->buflen;
	if (ctx->t[0] < ctx->buflen) ctx->t[1]++;
	while (ctx->buflen < 128) {
		ctx->buf[ctx->buflen++] = 0;
	}
	b2b_compress(ctx, ctx->buf, true);
	uint8_t full[64];
	for (size_t i = 0; i < 8; i++) {
		store64_le(full + i * 8, ctx->h[i]);
	}
	memcpy(out, full, ctx->outlen);
}

void en_blake2b(uint8_t *out, size_t outlen, const void *in, size_t inlen) {
	if (!out || outlen == 0 || outlen > 64) return;
	b2b_ctx ctx;
	b2b_init(&ctx, outlen);
	if (in && inlen > 0) {
		b2b_update(&ctx, (const uint8_t *)in, inlen);
	}
	b2b_final(&ctx, out);
}

uint64_t en_rendezvous_score(const char *key, const char *name) {
	if (!key) key = "";
	if (!name) name = "";
	b2b_ctx ctx;
	b2b_init(&ctx, 8);
	b2b_update(&ctx, (const uint8_t *)key, strlen(key));
	const uint8_t nul = 0;
	b2b_update(&ctx, &nul, 1);
	b2b_update(&ctx, (const uint8_t *)name, strlen(name));
	uint8_t digest[8];
	b2b_final(&ctx, digest);
	return ((uint64_t)digest[0] << 56) | ((uint64_t)digest[1] << 48) | ((uint64_t)digest[2] << 40) |
	       ((uint64_t)digest[3] << 32) | ((uint64_t)digest[4] << 24) | ((uint64_t)digest[5] << 16) |
	       ((uint64_t)digest[6] << 8) | ((uint64_t)digest[7]);
}
