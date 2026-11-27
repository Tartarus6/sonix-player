#define _GNU_SOURCE 1

#include "airplay_hap.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// SHA-512 (FIPS 180-4)
// ---------------------------------------------------------------------------

typedef struct {
	uint64_t state[8];
	uint64_t count_lo;
	uint64_t count_hi;
	uint8_t buf[128];
	size_t buf_len;
} sha512_ctx_t;

static const uint64_t SHA512_K[80] = {
	0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
	0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
	0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
	0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
	0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
	0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
	0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
	0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
	0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
	0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
	0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
	0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
	0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
	0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
	0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
	0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
	0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
	0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
	0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
	0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static inline uint64_t ror64(uint64_t v, int n) { return (v >> n) | (v << (64 - n)); }

static inline uint64_t load_be64(const uint8_t *p) {
	return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
		   ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) | ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static inline void store_be64(uint8_t *p, uint64_t v) {
	p[0] = (uint8_t)(v >> 56);
	p[1] = (uint8_t)(v >> 48);
	p[2] = (uint8_t)(v >> 40);
	p[3] = (uint8_t)(v >> 32);
	p[4] = (uint8_t)(v >> 24);
	p[5] = (uint8_t)(v >> 16);
	p[6] = (uint8_t)(v >> 8);
	p[7] = (uint8_t)(v);
}

static inline uint32_t load_le32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xFF);
	p[1] = (uint8_t)((v >> 8) & 0xFF);
	p[2] = (uint8_t)((v >> 16) & 0xFF);
	p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void sha512_transform(uint64_t state[8], const uint8_t block[128]) {
	uint64_t w[80];
	for (int i = 0; i < 16; i++) {
		w[i] = load_be64(block + i * 8);
	}
	for (int i = 16; i < 80; i++) {
		uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
		uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint64_t a = state[0], b = state[1], c = state[2], d = state[3];
	uint64_t e = state[4], f = state[5], g = state[6], h = state[7];
	for (int i = 0; i < 80; i++) {
		uint64_t S1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
		uint64_t ch = (e & f) ^ ((~e) & g);
		uint64_t temp1 = h + S1 + ch + SHA512_K[i] + w[i];
		uint64_t S0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
		uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint64_t temp2 = S0 + maj;
		h = g;
		g = f;
		f = e;
		e = d + temp1;
		d = c;
		c = b;
		b = a;
		a = temp1 + temp2;
	}
	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
	state[5] += f;
	state[6] += g;
	state[7] += h;
}

static void sha512_init(sha512_ctx_t *ctx) {
	ctx->state[0] = 0x6a09e667f3bcc908ULL;
	ctx->state[1] = 0xbb67ae8584caa73bULL;
	ctx->state[2] = 0x3c6ef372fe94f82bULL;
	ctx->state[3] = 0xa54ff53a5f1d36f1ULL;
	ctx->state[4] = 0x510e527fade682d1ULL;
	ctx->state[5] = 0x9b05688c2b3e6c1fULL;
	ctx->state[6] = 0x1f83d9abfb41bd6bULL;
	ctx->state[7] = 0x5be0cd19137e2179ULL;
	ctx->count_lo = 0;
	ctx->count_hi = 0;
	ctx->buf_len = 0;
}

static void sha512_update(sha512_ctx_t *ctx, const uint8_t *data, size_t len) {
	uint64_t bits = (uint64_t)len << 3;
	uint64_t prev = ctx->count_lo;
	ctx->count_lo += bits;
	if (ctx->count_lo < prev) {
		ctx->count_hi++;
	}
	ctx->count_hi += (uint64_t)len >> 61;

	while (len > 0) {
		size_t take = 128 - ctx->buf_len;
		if (take > len) {
			take = len;
		}
		memcpy(ctx->buf + ctx->buf_len, data, take);
		ctx->buf_len += take;
		data += take;
		len -= take;
		if (ctx->buf_len == 128) {
			sha512_transform(ctx->state, ctx->buf);
			ctx->buf_len = 0;
		}
	}
}

static void sha512_final(sha512_ctx_t *ctx, uint8_t out[64]) {
	uint64_t hi = ctx->count_hi;
	uint64_t lo = ctx->count_lo;
	ctx->buf[ctx->buf_len++] = 0x80;
	if (ctx->buf_len > 112) {
		memset(ctx->buf + ctx->buf_len, 0, 128 - ctx->buf_len);
		sha512_transform(ctx->state, ctx->buf);
		ctx->buf_len = 0;
	}
	memset(ctx->buf + ctx->buf_len, 0, 112 - ctx->buf_len);
	store_be64(ctx->buf + 112, hi);
	store_be64(ctx->buf + 120, lo);
	sha512_transform(ctx->state, ctx->buf);
	for (int i = 0; i < 8; i++) {
		store_be64(out + i * 8, ctx->state[i]);
	}
}

void ap_sha512(const uint8_t *data, size_t len, uint8_t out[64]) {
	sha512_ctx_t ctx;
	sha512_init(&ctx);
	if (data && len > 0) {
		sha512_update(&ctx, data, len);
	}
	sha512_final(&ctx, out);
}

void ap_hmac_sha512(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[64]) {
	uint8_t kblock[128];
	memset(kblock, 0, sizeof(kblock));
	if (key_len > 128) {
		ap_sha512(key, key_len, kblock);
	} else if (key && key_len > 0) {
		memcpy(kblock, key, key_len);
	}
	uint8_t ipad[128], opad[128];
	for (int i = 0; i < 128; i++) {
		ipad[i] = kblock[i] ^ 0x36;
		opad[i] = kblock[i] ^ 0x5c;
	}
	uint8_t inner[64];
	sha512_ctx_t ctx;
	sha512_init(&ctx);
	sha512_update(&ctx, ipad, sizeof(ipad));
	if (data && data_len > 0) {
		sha512_update(&ctx, data, data_len);
	}
	sha512_final(&ctx, inner);

	sha512_init(&ctx);
	sha512_update(&ctx, opad, sizeof(opad));
	sha512_update(&ctx, inner, sizeof(inner));
	sha512_final(&ctx, out);
}

bool ap_hkdf_sha512(const uint8_t *ikm, size_t ikm_len, const uint8_t *salt, size_t salt_len, const uint8_t *info,
					size_t info_len, uint8_t *out, size_t out_len) {
	if (!out || out_len == 0 || out_len > 255 * 64) {
		return false;
	}
	uint8_t zeros[64];
	memset(zeros, 0, sizeof(zeros));
	const uint8_t *s = (salt && salt_len > 0) ? salt : zeros;
	size_t slen = (salt && salt_len > 0) ? salt_len : sizeof(zeros);

	uint8_t prk[64];
	ap_hmac_sha512(s, slen, ikm, ikm_len, prk);

	uint8_t t[64];
	size_t t_len = 0;
	size_t pos = 0;
	uint8_t counter = 1;
	while (pos < out_len) {
		uint8_t buf[64 + 256 + 1];
		if (info_len > 256) {
			return false;
		}
		size_t blen = 0;
		if (t_len > 0) {
			memcpy(buf + blen, t, t_len);
			blen += t_len;
		}
		if (info && info_len > 0) {
			memcpy(buf + blen, info, info_len);
			blen += info_len;
		}
		buf[blen++] = counter++;
		ap_hmac_sha512(prk, sizeof(prk), buf, blen, t);
		t_len = 64;
		size_t take = out_len - pos;
		if (take > 64) {
			take = 64;
		}
		memcpy(out + pos, t, take);
		pos += take;
	}
	return true;
}

// ---------------------------------------------------------------------------
// ChaCha20-Poly1305 AEAD (RFC 7539)
// ---------------------------------------------------------------------------

static inline uint32_t rotl32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

#define QR(a, b, c, d)     \
	do {                   \
		a += b;            \
		d ^= a;            \
		d = rotl32(d, 16); \
		c += d;            \
		b ^= c;            \
		b = rotl32(b, 12); \
		a += b;            \
		d ^= a;            \
		d = rotl32(d, 8);  \
		c += d;            \
		b ^= c;            \
		b = rotl32(b, 7);  \
	} while (0)

static void chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
	uint32_t st[16];
	st[0] = 0x61707865u;
	st[1] = 0x3320646eu;
	st[2] = 0x79622d32u;
	st[3] = 0x6b206574u;
	for (int i = 0; i < 8; i++) {
		st[4 + i] = load_le32(key + i * 4);
	}
	st[12] = counter;
	st[13] = load_le32(nonce + 0);
	st[14] = load_le32(nonce + 4);
	st[15] = load_le32(nonce + 8);

	uint32_t x[16];
	memcpy(x, st, sizeof(x));
	for (int i = 0; i < 10; i++) {
		QR(x[0], x[4], x[8], x[12]);
		QR(x[1], x[5], x[9], x[13]);
		QR(x[2], x[6], x[10], x[14]);
		QR(x[3], x[7], x[11], x[15]);
		QR(x[0], x[5], x[10], x[15]);
		QR(x[1], x[6], x[11], x[12]);
		QR(x[2], x[7], x[8], x[13]);
		QR(x[3], x[4], x[9], x[14]);
	}
	for (int i = 0; i < 16; i++) {
		store_le32(out + i * 4, x[i] + st[i]);
	}
}

#undef QR

static void chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], const uint8_t *in,
						 uint8_t *out, size_t len) {
	uint8_t ks[64];
	size_t off = 0;
	while (off < len) {
		chacha20_block(key, counter++, nonce, ks);
		size_t take = len - off;
		if (take > 64) {
			take = 64;
		}
		for (size_t i = 0; i < take; i++) {
			out[off + i] = in[off + i] ^ ks[i];
		}
		off += take;
	}
}

typedef struct {
	uint32_t r[5];
	uint32_t h[5];
	uint32_t pad[4];
	uint8_t buf[16];
	size_t leftover;
} poly1305_ctx_t;

static void poly1305_init(poly1305_ctx_t *st, const uint8_t key[32]) {
	st->r[0] = (load_le32(key + 0)) & 0x03ffffffu;
	st->r[1] = (load_le32(key + 3) >> 2) & 0x03ffff03u;
	st->r[2] = (load_le32(key + 6) >> 4) & 0x03ffc0ffu;
	st->r[3] = (load_le32(key + 9) >> 6) & 0x03f03fffu;
	st->r[4] = (load_le32(key + 12) >> 8) & 0x000fffffu;
	memset(st->h, 0, sizeof(st->h));
	st->pad[0] = load_le32(key + 16);
	st->pad[1] = load_le32(key + 20);
	st->pad[2] = load_le32(key + 24);
	st->pad[3] = load_le32(key + 28);
	st->leftover = 0;
}

static void poly1305_blocks(poly1305_ctx_t *st, const uint8_t *m, size_t bytes, bool final_block) {
	const uint32_t hibit = final_block ? 0u : (1u << 24);
	uint32_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2], r3 = st->r[3], r4 = st->r[4];
	uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
	uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];

	while (bytes >= 16) {
		h0 += (load_le32(m + 0)) & 0x03ffffffu;
		h1 += (load_le32(m + 3) >> 2) & 0x03ffffffu;
		h2 += (load_le32(m + 6) >> 4) & 0x03ffffffu;
		h3 += (load_le32(m + 9) >> 6) & 0x03ffffffu;
		h4 += (load_le32(m + 12) >> 8) | hibit;

		uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 +
					  (uint64_t)h4 * s1;
		uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 +
					  (uint64_t)h4 * s2;
		uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 +
					  (uint64_t)h4 * s3;
		uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 +
					  (uint64_t)h4 * s4;
		uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 +
					  (uint64_t)h4 * r0;

		uint32_t c;
		c = (uint32_t)(d0 >> 26);
		h0 = (uint32_t)d0 & 0x03ffffffu;
		d1 += c;
		c = (uint32_t)(d1 >> 26);
		h1 = (uint32_t)d1 & 0x03ffffffu;
		d2 += c;
		c = (uint32_t)(d2 >> 26);
		h2 = (uint32_t)d2 & 0x03ffffffu;
		d3 += c;
		c = (uint32_t)(d3 >> 26);
		h3 = (uint32_t)d3 & 0x03ffffffu;
		d4 += c;
		c = (uint32_t)(d4 >> 26);
		h4 = (uint32_t)d4 & 0x03ffffffu;
		h0 += c * 5;
		c = h0 >> 26;
		h0 &= 0x03ffffffu;
		h1 += c;

		m += 16;
		bytes -= 16;
	}
	st->h[0] = h0;
	st->h[1] = h1;
	st->h[2] = h2;
	st->h[3] = h3;
	st->h[4] = h4;
}

static void poly1305_update(poly1305_ctx_t *st, const uint8_t *m, size_t bytes) {
	if (st->leftover > 0) {
		size_t want = 16 - st->leftover;
		if (want > bytes) {
			want = bytes;
		}
		memcpy(st->buf + st->leftover, m, want);
		st->leftover += want;
		m += want;
		bytes -= want;
		if (st->leftover == 16) {
			poly1305_blocks(st, st->buf, 16, false);
			st->leftover = 0;
		}
	}
	if (bytes >= 16) {
		size_t full = bytes & ~(size_t)15;
		poly1305_blocks(st, m, full, false);
		m += full;
		bytes -= full;
	}
	if (bytes > 0) {
		memcpy(st->buf, m, bytes);
		st->leftover = bytes;
	}
}

static void poly1305_finish(poly1305_ctx_t *st, uint8_t mac[16]) {
	if (st->leftover > 0) {
		st->buf[st->leftover] = 1;
		for (size_t i = st->leftover + 1; i < 16; i++) {
			st->buf[i] = 0;
		}
		poly1305_blocks(st, st->buf, 16, true);
	}
	uint32_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2], h3 = st->h[3], h4 = st->h[4];
	uint32_t c;
	c = h1 >> 26;
	h1 &= 0x03ffffffu;
	h2 += c;
	c = h2 >> 26;
	h2 &= 0x03ffffffu;
	h3 += c;
	c = h3 >> 26;
	h3 &= 0x03ffffffu;
	h4 += c;
	c = h4 >> 26;
	h4 &= 0x03ffffffu;
	h0 += c * 5;
	c = h0 >> 26;
	h0 &= 0x03ffffffu;
	h1 += c;

	uint32_t g0 = h0 + 5;
	c = g0 >> 26;
	g0 &= 0x03ffffffu;
	uint32_t g1 = h1 + c;
	c = g1 >> 26;
	g1 &= 0x03ffffffu;
	uint32_t g2 = h2 + c;
	c = g2 >> 26;
	g2 &= 0x03ffffffu;
	uint32_t g3 = h3 + c;
	c = g3 >> 26;
	g3 &= 0x03ffffffu;
	uint32_t g4 = h4 + c - (1u << 26);

	uint32_t mask = (g4 >> 31) - 1u;
	g0 &= mask;
	g1 &= mask;
	g2 &= mask;
	g3 &= mask;
	g4 &= mask;
	mask = ~mask;
	h0 = (h0 & mask) | g0;
	h1 = (h1 & mask) | g1;
	h2 = (h2 & mask) | g2;
	h3 = (h3 & mask) | g3;
	h4 = (h4 & mask) | g4;

	h0 = h0 | (h1 << 26);
	h1 = (h1 >> 6) | (h2 << 20);
	h2 = (h2 >> 12) | (h3 << 14);
	h3 = (h3 >> 18) | (h4 << 8);

	uint64_t f;
	f = (uint64_t)h0 + st->pad[0];
	h0 = (uint32_t)f;
	f = (uint64_t)h1 + st->pad[1] + (f >> 32);
	h1 = (uint32_t)f;
	f = (uint64_t)h2 + st->pad[2] + (f >> 32);
	h2 = (uint32_t)f;
	f = (uint64_t)h3 + st->pad[3] + (f >> 32);
	h3 = (uint32_t)f;

	store_le32(mac + 0, h0);
	store_le32(mac + 4, h1);
	store_le32(mac + 8, h2);
	store_le32(mac + 12, h3);
}

static void aead_poly_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
						  const uint8_t *ct, size_t ct_len, uint8_t tag[16]) {
	uint8_t otk[64];
	chacha20_block(key, 0, nonce, otk);
	poly1305_ctx_t pst;
	poly1305_init(&pst, otk);

	static const uint8_t zeros[16] = {0};
	if (aad && aad_len > 0) {
		poly1305_update(&pst, aad, aad_len);
		if (aad_len & 15) {
			poly1305_update(&pst, zeros, 16 - (aad_len & 15));
		}
	}
	if (ct && ct_len > 0) {
		poly1305_update(&pst, ct, ct_len);
		if (ct_len & 15) {
			poly1305_update(&pst, zeros, 16 - (ct_len & 15));
		}
	}
	uint8_t lens[16];
	uint64_t al = (uint64_t)aad_len;
	uint64_t cl = (uint64_t)ct_len;
	for (int i = 0; i < 8; i++) {
		lens[i] = (uint8_t)((al >> (8 * i)) & 0xFF);
		lens[8 + i] = (uint8_t)((cl >> (8 * i)) & 0xFF);
	}
	poly1305_update(&pst, lens, sizeof(lens));
	poly1305_finish(&pst, tag);
}

bool ap_chacha20_poly1305_encrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
								  const uint8_t *pt, size_t len, uint8_t *ct, uint8_t tag[16]) {
	if (len > 0 && (!pt || !ct)) {
		return false;
	}
	if (len > 0) {
		chacha20_xor(key, 1, nonce, pt, ct, len);
	}
	aead_poly_tag(key, nonce, aad, aad_len, ct, len, tag);
	return true;
}

bool ap_chacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_len,
								  const uint8_t *ct, size_t len, const uint8_t tag[16], uint8_t *pt) {
	if (len > 0 && (!pt || !ct)) {
		return false;
	}
	uint8_t expect[16];
	aead_poly_tag(key, nonce, aad, aad_len, ct, len, expect);
	uint8_t diff = 0;
	for (int i = 0; i < 16; i++) {
		diff |= expect[i] ^ tag[i];
	}
	if (diff != 0) {
		return false;
	}
	if (len > 0) {
		chacha20_xor(key, 1, nonce, ct, pt, len);
	}
	return true;
}

// ---------------------------------------------------------------------------
// Curve25519 (X25519 RFC 7748) & Ed25519 (RFC 8032) - TweetNaCl-style gf[16]
// ---------------------------------------------------------------------------

typedef int64_t gf[16];

static const gf GF_0 = {0};
static const gf GF_1 = {1};
static const gf GF_121665 = {0xDB41, 1};
static const gf ED_D2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
						 0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
static const gf ED_X = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
						0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
static const gf ED_Y = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
						0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};

static void gf_set(gf o, const gf a) {
	for (int i = 0; i < 16; i++) {
		o[i] = a[i];
	}
}

static void gf_car(gf o) {
	for (int i = 0; i < 16; i++) {
		o[i] += (1LL << 16);
		int64_t c = o[i] >> 16;
		o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
		o[i] -= c << 16;
	}
}

static void gf_sel(gf p, gf q, int b) {
	int64_t c = ~(b - 1);
	for (int i = 0; i < 16; i++) {
		int64_t t = c & (p[i] ^ q[i]);
		p[i] ^= t;
		q[i] ^= t;
	}
}

static void gf_pack(uint8_t o[32], const gf n) {
	gf m, t;
	gf_set(t, n);
	gf_car(t);
	gf_car(t);
	gf_car(t);
	for (int j = 0; j < 2; j++) {
		m[0] = t[0] - 0xffed;
		for (int i = 1; i < 15; i++) {
			m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
			m[i - 1] &= 0xffff;
		}
		m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
		int b = (int)((m[15] >> 16) & 1);
		m[14] &= 0xffff;
		gf_sel(t, m, 1 - b);
	}
	for (int i = 0; i < 16; i++) {
		o[2 * i] = (uint8_t)(t[i] & 0xff);
		o[2 * i + 1] = (uint8_t)(t[i] >> 8);
	}
}

static void gf_unpack(gf o, const uint8_t n[32]) {
	for (int i = 0; i < 16; i++) {
		o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
	}
	o[15] &= 0x7fff;
}

static void gf_add(gf o, const gf a, const gf b) {
	for (int i = 0; i < 16; i++) {
		o[i] = a[i] + b[i];
	}
}

static void gf_sub(gf o, const gf a, const gf b) {
	for (int i = 0; i < 16; i++) {
		o[i] = a[i] - b[i];
	}
}

static void gf_mul(gf o, const gf a, const gf b) {
	int64_t t[31];
	memset(t, 0, sizeof(t));
	for (int i = 0; i < 16; i++) {
		for (int j = 0; j < 16; j++) {
			t[i + j] += a[i] * b[j];
		}
	}
	for (int i = 0; i < 15; i++) {
		t[i] += 38 * t[i + 16];
	}
	for (int i = 0; i < 16; i++) {
		o[i] = t[i];
	}
	gf_car(o);
	gf_car(o);
}

static void gf_sq(gf o, const gf a) { gf_mul(o, a, a); }

static void gf_inv(gf o, const gf i) {
	gf c;
	gf_set(c, i);
	for (int a = 253; a >= 0; a--) {
		gf_sq(c, c);
		if (a != 2 && a != 4) {
			gf_mul(c, c, i);
		}
	}
	gf_set(o, c);
}

void ap_x25519(uint8_t q[32], const uint8_t n[32], const uint8_t p[32]) {
	uint8_t z[32];
	memcpy(z, n, 32);
	z[31] = (uint8_t)((z[31] & 127) | 64);
	z[0] &= 248;

	gf x, a, b, c, d, e, f;
	gf_unpack(x, p);
	gf_set(a, GF_1);
	gf_set(b, x);
	gf_set(c, GF_0);
	gf_set(d, GF_1);

	for (int i = 254; i >= 0; i--) {
		int r = (z[i >> 3] >> (i & 7)) & 1;
		gf_sel(a, b, r);
		gf_sel(c, d, r);
		gf_add(e, a, c);
		gf_sub(a, a, c);
		gf_add(c, b, d);
		gf_sub(b, b, d);
		gf_sq(d, e);
		gf_sq(f, a);
		gf_mul(a, c, a);
		gf_mul(c, b, e);
		gf_add(e, a, c);
		gf_sub(a, a, c);
		gf_sq(b, a);
		gf_sub(c, d, f);
		gf_mul(a, c, GF_121665);
		gf_add(a, a, d);
		gf_mul(c, c, a);
		gf_mul(a, d, f);
		gf_mul(d, b, x);
		gf_sq(b, e);
		gf_sel(a, b, r);
		gf_sel(c, d, r);
	}
	gf_inv(c, c);
	gf_mul(a, a, c);
	gf_pack(q, a);
}

void ap_x25519_base(uint8_t pk[32], const uint8_t sk[32]) {
	static const uint8_t BASE9[32] = {9};
	ap_x25519(pk, sk, BASE9);
}

static void ed_add(gf p[4], gf q[4]) {
	gf a, b, c, d, t, e, f, g, h;
	gf_sub(a, p[1], p[0]);
	gf_sub(t, q[1], q[0]);
	gf_mul(a, a, t);
	gf_add(b, p[0], p[1]);
	gf_add(t, q[0], q[1]);
	gf_mul(b, b, t);
	gf_mul(c, p[3], q[3]);
	gf_mul(c, c, ED_D2);
	gf_mul(d, p[2], q[2]);
	gf_add(d, d, d);
	gf_sub(e, b, a);
	gf_sub(f, d, c);
	gf_add(g, d, c);
	gf_add(h, b, a);
	gf_mul(p[0], e, f);
	gf_mul(p[1], h, g);
	gf_mul(p[2], g, f);
	gf_mul(p[3], e, h);
}

static void ed_cswap(gf p[4], gf q[4], int b) {
	for (int i = 0; i < 4; i++) {
		gf_sel(p[i], q[i], b);
	}
}

static void ed_pack(uint8_t r[32], gf p[4]) {
	gf tx, ty, zi;
	gf_inv(zi, p[2]);
	gf_mul(tx, p[0], zi);
	gf_mul(ty, p[1], zi);
	gf_pack(r, ty);
	uint8_t xb[32];
	gf_pack(xb, tx);
	r[31] ^= (uint8_t)((xb[0] & 1) << 7);
}

static void ed_scalarmult(gf p[4], gf q[4], const uint8_t s[32]) {
	gf_set(p[0], GF_0);
	gf_set(p[1], GF_1);
	gf_set(p[2], GF_1);
	gf_set(p[3], GF_0);
	for (int i = 255; i >= 0; i--) {
		int b = (s[i / 8] >> (i & 7)) & 1;
		ed_cswap(p, q, b);
		ed_add(q, p);
		ed_add(p, p);
		ed_cswap(p, q, b);
	}
}

static void ed_scalarbase(gf p[4], const uint8_t s[32]) {
	gf q[4];
	gf_set(q[0], ED_X);
	gf_set(q[1], ED_Y);
	gf_set(q[2], GF_1);
	gf_mul(q[3], ED_X, ED_Y);
	ed_scalarmult(p, q, s);
}

static const uint64_t ED_L[32] = {
	0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
	0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10,
};

static void ed_modL(uint8_t r[32], int64_t x[64]) {
	for (int i = 63; i >= 32; i--) {
		int64_t carry = 0;
		int j;
		for (j = i - 32; j < i - 12; j++) {
			x[j] += carry - 16 * x[i] * (int64_t)ED_L[j - (i - 32)];
			carry = (x[j] + 128) >> 8;
			x[j] -= carry << 8;
		}
		x[j] += carry;
		x[i] = 0;
	}
	int64_t carry = 0;
	for (int j = 0; j < 32; j++) {
		x[j] += carry - (x[31] >> 4) * (int64_t)ED_L[j];
		carry = x[j] >> 8;
		x[j] &= 255;
	}
	for (int j = 0; j < 32; j++) {
		x[j] -= carry * (int64_t)ED_L[j];
	}
	for (int i = 0; i < 32; i++) {
		x[i + 1] += x[i] >> 8;
		r[i] = (uint8_t)(x[i] & 255);
	}
}

static void ed_reduce(uint8_t r[64]) {
	int64_t x[64];
	for (int i = 0; i < 64; i++) {
		x[i] = (int64_t)r[i];
	}
	memset(r, 0, 64);
	ed_modL(r, x);
}

void ap_ed25519_publickey(uint8_t pk[32], const uint8_t seed[32]) {
	uint8_t d[64];
	ap_sha512(seed, 32, d);
	d[0] &= 248;
	d[31] &= 63;
	d[31] |= 64;
	gf p[4];
	ed_scalarbase(p, d);
	ed_pack(pk, p);
}

void ap_ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t msg_len, const uint8_t seed[32],
					 const uint8_t pk[32]) {
	uint8_t d[64];
	ap_sha512(seed, 32, d);
	d[0] &= 248;
	d[31] &= 63;
	d[31] |= 64;

	uint8_t r[64];
	sha512_ctx_t ctx;
	sha512_init(&ctx);
	sha512_update(&ctx, d + 32, 32);
	if (msg && msg_len > 0) {
		sha512_update(&ctx, msg, msg_len);
	}
	sha512_final(&ctx, r);
	ed_reduce(r);

	gf p[4];
	ed_scalarbase(p, r);
	ed_pack(sig, p);

	uint8_t h[64];
	sha512_init(&ctx);
	sha512_update(&ctx, sig, 32);
	sha512_update(&ctx, pk, 32);
	if (msg && msg_len > 0) {
		sha512_update(&ctx, msg, msg_len);
	}
	sha512_final(&ctx, h);
	ed_reduce(h);

	int64_t x[64];
	memset(x, 0, sizeof(x));
	for (int i = 0; i < 32; i++) {
		x[i] = (int64_t)r[i];
	}
	for (int i = 0; i < 32; i++) {
		for (int j = 0; j < 32; j++) {
			x[i + j] += (int64_t)h[i] * (int64_t)d[j];
		}
	}
	ed_modL(sig + 32, x);
}

// ---------------------------------------------------------------------------
// HAP TLV8 encode / decode
// ---------------------------------------------------------------------------

bool ap_tlv_append(uint8_t *buf, size_t cap, size_t *pos, uint8_t tag, const uint8_t *val, size_t len) {
	if (!buf || !pos) {
		return false;
	}
	if (len == 0) {
		if (*pos + 2 > cap) {
			return false;
		}
		buf[(*pos)++] = tag;
		buf[(*pos)++] = 0;
		return true;
	}
	size_t off = 0;
	while (off < len) {
		size_t chunk = len - off;
		if (chunk > 255) {
			chunk = 255;
		}
		if (*pos + 2 + chunk > cap) {
			return false;
		}
		buf[(*pos)++] = tag;
		buf[(*pos)++] = (uint8_t)chunk;
		memcpy(buf + *pos, val + off, chunk);
		*pos += chunk;
		off += chunk;
	}
	return true;
}

bool ap_tlv_find(const uint8_t *tlv, size_t tlv_len, uint8_t tag, uint8_t *out, size_t out_cap, size_t *out_len) {
	if (!tlv) {
		return false;
	}
	size_t i = 0;
	bool found = false;
	size_t w = 0;
	while (i + 2 <= tlv_len) {
		uint8_t t = tlv[i];
		uint8_t l = tlv[i + 1];
		i += 2;
		if (i + l > tlv_len) {
			break;
		}
		if (t == tag) {
			found = true;
			if (out && out_cap > 0) {
				if (w + l > out_cap) {
					return false;
				}
				memcpy(out + w, tlv + i, l);
			}
			w += l;
		} else if (found) {
			break;
		}
		i += l;
	}
	if (found && out_len) {
		*out_len = w;
	}
	return found;
}

// ---------------------------------------------------------------------------
// OpenSSL libcrypto BN_* dynamic loader (matches tls.c ABI-stable pattern)
// ---------------------------------------------------------------------------

typedef struct bignum_st BIGNUM;
typedef struct bignum_ctx BN_CTX;

struct bn_api {
	BIGNUM *(*BN_new)(void);
	void (*BN_free)(BIGNUM *);
	BN_CTX *(*BN_CTX_new)(void);
	void (*BN_CTX_free)(BN_CTX *);
	BIGNUM *(*BN_bin2bn)(const unsigned char *s, int len, BIGNUM *ret);
	int (*BN_bn2bin)(const BIGNUM *a, unsigned char *to);
	int (*BN_num_bits)(const BIGNUM *a);
	int (*BN_set_word)(BIGNUM *a, unsigned long w);
	int (*BN_is_zero)(const BIGNUM *a);
	int (*BN_mod_exp)(BIGNUM *r, const BIGNUM *a, const BIGNUM *p, const BIGNUM *m, BN_CTX *ctx);
	int (*BN_mod_mul)(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, const BIGNUM *m, BN_CTX *ctx);
	int (*BN_mod_sub)(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, const BIGNUM *m, BN_CTX *ctx);
	int (*BN_mul)(BIGNUM *r, const BIGNUM *a, const BIGNUM *b, BN_CTX *ctx);
	int (*BN_add)(BIGNUM *r, const BIGNUM *a, const BIGNUM *b);
	int (*BN_div)(BIGNUM *dv, BIGNUM *rem, const BIGNUM *a, const BIGNUM *d, BN_CTX *ctx);
};

static struct bn_api bnapi;
static pthread_mutex_t bn_lock = PTHREAD_MUTEX_INITIALIZER;
static int bn_loaded; // 0=untried, 1=ok, -1=failed

static bool bn_bind(void *lib, const char *name, void *slot) {
	void *sym = dlsym(lib, name);
	if (!sym) {
		fprintf(stderr, "airplay_hap: %s not found in libcrypto\n", name);
		return false;
	}
	memcpy(slot, &sym, sizeof(sym));
	return true;
}

static bool load_bn_api(void) {
	pthread_mutex_lock(&bn_lock);
	if (bn_loaded != 0) {
		bool ok = (bn_loaded == 1);
		pthread_mutex_unlock(&bn_lock);
		return ok;
	}
	static const char *names[] = {"libcrypto.so.1.1", "libcrypto.so.3", "libcrypto.so", NULL};
	void *lib = NULL;
	for (int i = 0; names[i] && !lib; i++) {
		lib = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
	}
	if (!lib) {
		fprintf(stderr, "airplay_hap: libcrypto not loadable (%s)\n", dlerror());
		bn_loaded = -1;
		pthread_mutex_unlock(&bn_lock);
		return false;
	}

	bool ok = bn_bind(lib, "BN_new", &bnapi.BN_new) && bn_bind(lib, "BN_free", &bnapi.BN_free) &&
			  bn_bind(lib, "BN_CTX_new", &bnapi.BN_CTX_new) && bn_bind(lib, "BN_CTX_free", &bnapi.BN_CTX_free) &&
			  bn_bind(lib, "BN_bin2bn", &bnapi.BN_bin2bn) && bn_bind(lib, "BN_bn2bin", &bnapi.BN_bn2bin) &&
			  bn_bind(lib, "BN_num_bits", &bnapi.BN_num_bits) && bn_bind(lib, "BN_set_word", &bnapi.BN_set_word) &&
			  bn_bind(lib, "BN_is_zero", &bnapi.BN_is_zero) && bn_bind(lib, "BN_mod_exp", &bnapi.BN_mod_exp) &&
			  bn_bind(lib, "BN_mod_mul", &bnapi.BN_mod_mul) && bn_bind(lib, "BN_mod_sub", &bnapi.BN_mod_sub) &&
			  bn_bind(lib, "BN_mul", &bnapi.BN_mul) && bn_bind(lib, "BN_add", &bnapi.BN_add) &&
			  bn_bind(lib, "BN_div", &bnapi.BN_div);

	bn_loaded = ok ? 1 : -1;
	pthread_mutex_unlock(&bn_lock);
	return ok;
}

static size_t bn_to_pad384(const BIGNUM *bn, uint8_t out[384]) {
	int nbytes = (bnapi.BN_num_bits(bn) + 7) / 8;
	if (nbytes < 0 || nbytes > 384) {
		return 0;
	}
	memset(out, 0, 384);
	if (nbytes > 0) {
		bnapi.BN_bn2bin(bn, out + (384 - nbytes));
	}
	return (size_t)nbytes;
}

// RFC 5054 / RFC 3526 3072-bit safe prime N (384 bytes, big-endian).
static const uint8_t SRP_N_3072[384] = {
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xc9, 0x0f, 0xda, 0xa2, 0x21, 0x68, 0xc2, 0x34,
	0xc4, 0xc6, 0x62, 0x8b, 0x80, 0xdc, 0x1c, 0xd1, 0x29, 0x02, 0x4e, 0x08, 0x8a, 0x67, 0xcc, 0x74,
	0x02, 0x0b, 0xbe, 0xa6, 0x3b, 0x13, 0x9b, 0x22, 0x51, 0x4a, 0x08, 0x79, 0x8e, 0x34, 0x04, 0xdd,
	0xef, 0x95, 0x19, 0xb3, 0xcd, 0x3a, 0x43, 0x1b, 0x30, 0x2b, 0x0a, 0x6d, 0xf2, 0x5f, 0x14, 0x37,
	0x4f, 0xe1, 0x35, 0x6d, 0x6d, 0x51, 0xc2, 0x45, 0xe4, 0x85, 0xb5, 0x76, 0x62, 0x5e, 0x7e, 0xc6,
	0xf4, 0x4c, 0x42, 0xe9, 0xa6, 0x37, 0xed, 0x6b, 0x0b, 0xff, 0x5c, 0xb6, 0xf4, 0x06, 0xb7, 0xed,
	0xee, 0x38, 0x6b, 0xfb, 0x5a, 0x89, 0x9f, 0xa5, 0xae, 0x9f, 0x24, 0x11, 0x7c, 0x4b, 0x1f, 0xe6,
	0x49, 0x28, 0x66, 0x51, 0xec, 0xe4, 0x5b, 0x3d, 0xc2, 0x00, 0x7c, 0xb8, 0xa1, 0x63, 0xbf, 0x05,
	0x98, 0xda, 0x48, 0x36, 0x1c, 0x55, 0xd3, 0x9a, 0x69, 0x16, 0x3f, 0xa8, 0xfd, 0x24, 0xcf, 0x5f,
	0x83, 0x65, 0x5d, 0x23, 0xdc, 0xa3, 0xad, 0x96, 0x1c, 0x62, 0xf3, 0x56, 0x20, 0x85, 0x52, 0xbb,
	0x9e, 0xd5, 0x29, 0x07, 0x70, 0x96, 0x96, 0x6d, 0x67, 0x0c, 0x35, 0x4e, 0x4a, 0xbc, 0x98, 0x04,
	0xf1, 0x74, 0x6c, 0x08, 0xca, 0x18, 0x21, 0x7c, 0x32, 0x90, 0x5e, 0x46, 0x2e, 0x36, 0xce, 0x3b,
	0xe3, 0x9e, 0x77, 0x2c, 0x18, 0x0e, 0x86, 0x03, 0x9b, 0x27, 0x83, 0xa2, 0xec, 0x07, 0xa2, 0x8f,
	0xb5, 0xc5, 0x5d, 0xf0, 0x6f, 0x4c, 0x52, 0xc9, 0xde, 0x2b, 0xcb, 0xf6, 0x95, 0x58, 0x17, 0x18,
	0x39, 0x95, 0x49, 0x7c, 0xea, 0x95, 0x6a, 0xe5, 0x15, 0xd2, 0x26, 0x18, 0x98, 0xfa, 0x05, 0x10,
	0x15, 0x72, 0x8e, 0x5a, 0x8a, 0xaa, 0xc4, 0x2d, 0xad, 0x33, 0x17, 0x0d, 0x04, 0x50, 0x7a, 0x33,
	0xa8, 0x55, 0x21, 0xab, 0xdf, 0x1c, 0xba, 0x64, 0xec, 0xfb, 0x85, 0x04, 0x58, 0xdb, 0xef, 0x0a,
	0x8a, 0xea, 0x71, 0x57, 0x5d, 0x06, 0x0c, 0x7d, 0xb3, 0x97, 0x0f, 0x85, 0xa6, 0xe1, 0xe4, 0xc7,
	0xab, 0xf5, 0xae, 0x8c, 0xdb, 0x09, 0x33, 0xd7, 0x1e, 0x8c, 0x94, 0xe0, 0x4a, 0x25, 0x61, 0x9d,
	0xce, 0xe3, 0xd2, 0x26, 0x1a, 0xd2, 0xee, 0x6b, 0xf1, 0x2f, 0xfa, 0x06, 0xd9, 0x8a, 0x08, 0x64,
	0xd8, 0x76, 0x02, 0x73, 0x3e, 0xc8, 0x6a, 0x64, 0x52, 0x1f, 0x2b, 0x18, 0x17, 0x7b, 0x20, 0x0c,
	0xbb, 0xe1, 0x17, 0x57, 0x7a, 0x61, 0x5d, 0x6c, 0x77, 0x09, 0x88, 0xc0, 0xba, 0xd9, 0x46, 0xe2,
	0x08, 0xe2, 0x4f, 0xa0, 0x74, 0xe5, 0xab, 0x31, 0x43, 0xdb, 0x5b, 0xfc, 0xe0, 0xfd, 0x10, 0x8e,
	0x4b, 0x82, 0xd1, 0x20, 0xa9, 0x3a, 0xd2, 0xca, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};

static bool fill_random(uint8_t *out, size_t len) {
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0) {
		return false;
	}
	size_t got = 0;
	while (got < len) {
		ssize_t n = read(fd, out + got, len - got);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			close(fd);
			return false;
		}
		got += (size_t)n;
	}
	close(fd);
	return true;
}

void airplay_creds_generate(airplay_hap_creds_t *creds) {
	if (!creds) {
		return;
	}
	memset(creds, 0, sizeof(*creds));
	uint8_t u[16];
	if (!fill_random(u, sizeof(u))) {
		for (int i = 0; i < 16; i++) {
			u[i] = (uint8_t)(i * 29 + 7);
		}
	}
	u[6] = (uint8_t)((u[6] & 0x0F) | 0x40);
	u[8] = (uint8_t)((u[8] & 0x3F) | 0x80);
	snprintf(creds->client_id, sizeof(creds->client_id),
			 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3], u[4], u[5],
			 u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
	if (!fill_random(creds->client_seed, 32)) {
		for (int i = 0; i < 32; i++) {
			creds->client_seed[i] = (uint8_t)(i * 17 + 3);
		}
	}
	ap_ed25519_publickey(creds->client_pk, creds->client_seed);
	creds->valid = true;
}

bool ap_srp_client_compute(const char *pin, const uint8_t *salt, size_t salt_len, const uint8_t *server_B,
						   size_t server_B_len, const uint8_t *priv_a_32, ap_srp_result_t *res) {
	if (!pin || !salt || salt_len == 0 || !server_B || server_B_len == 0 || server_B_len > 384 || !res) {
		return false;
	}
	if (!load_bn_api()) {
		return false;
	}

	uint8_t a_bytes[32];
	if (priv_a_32) {
		memcpy(a_bytes, priv_a_32, 32);
	} else if (!fill_random(a_bytes, sizeof(a_bytes))) {
		return false;
	}

	BN_CTX *ctx = bnapi.BN_CTX_new();
	BIGNUM *bn_N = bnapi.BN_bin2bn(SRP_N_3072, 384, NULL);
	BIGNUM *bn_g = bnapi.BN_new();
	BIGNUM *bn_a = bnapi.BN_bin2bn(a_bytes, 32, NULL);
	BIGNUM *bn_B = bnapi.BN_bin2bn(server_B, (int)server_B_len, NULL);
	BIGNUM *bn_A = bnapi.BN_new();
	BIGNUM *bn_BmodN = bnapi.BN_new();
	BIGNUM *bn_k = NULL, *bn_u = NULL, *bn_x = NULL;
	BIGNUM *bn_gx = bnapi.BN_new();
	BIGNUM *bn_kgx = bnapi.BN_new();
	BIGNUM *bn_base = bnapi.BN_new();
	BIGNUM *bn_ux = bnapi.BN_new();
	BIGNUM *bn_exp = bnapi.BN_new();
	BIGNUM *bn_S = bnapi.BN_new();
	bool ok = false;

	if (!ctx || !bn_N || !bn_g || !bn_a || !bn_B || !bn_A || !bn_BmodN || !bn_gx || !bn_kgx || !bn_base || !bn_ux ||
		!bn_exp || !bn_S) {
		goto cleanup;
	}
	bnapi.BN_set_word(bn_g, 5);

	if (!bnapi.BN_div(NULL, bn_BmodN, bn_B, bn_N, ctx) || bnapi.BN_is_zero(bn_BmodN)) {
		goto cleanup;
	}

	if (!bnapi.BN_mod_exp(bn_A, bn_g, bn_a, bn_N, ctx)) {
		goto cleanup;
	}

	uint8_t A_pad[384], B_pad[384];
	size_t A_min_len = bn_to_pad384(bn_A, A_pad);
	size_t B_min_len = bn_to_pad384(bn_B, B_pad);
	if (A_min_len == 0 || B_min_len == 0) {
		goto cleanup;
	}
	const uint8_t *A_min = A_pad + (384 - A_min_len);
	const uint8_t *B_min = B_pad + (384 - B_min_len);

	// k = SHA512(N_384 || pad384(g))
	uint8_t k_in[768];
	memcpy(k_in, SRP_N_3072, 384);
	memset(k_in + 384, 0, 384);
	k_in[767] = 5;
	uint8_t k_hash[64];
	ap_sha512(k_in, sizeof(k_in), k_hash);
	bn_k = bnapi.BN_bin2bn(k_hash, 64, NULL);

	// u = SHA512(pad384(A) || pad384(B))
	uint8_t u_in[768];
	memcpy(u_in, A_pad, 384);
	memcpy(u_in + 384, B_pad, 384);
	uint8_t u_hash[64];
	ap_sha512(u_in, sizeof(u_in), u_hash);
	bn_u = bnapi.BN_bin2bn(u_hash, 64, NULL);

	// x = SHA512(salt || SHA512("Pair-Setup:" || pin))
	char up[160];
	int upl = snprintf(up, sizeof(up), "Pair-Setup:%s", pin);
	if (upl <= 0 || (size_t)upl >= sizeof(up)) {
		goto cleanup;
	}
	uint8_t inner_up[64];
	ap_sha512((const uint8_t *)up, (size_t)upl, inner_up);
	sha512_ctx_t sctx;
	uint8_t x_hash[64];
	sha512_init(&sctx);
	sha512_update(&sctx, salt, salt_len);
	sha512_update(&sctx, inner_up, sizeof(inner_up));
	sha512_final(&sctx, x_hash);
	bn_x = bnapi.BN_bin2bn(x_hash, 64, NULL);

	if (!bn_k || !bn_u || !bn_x || bnapi.BN_is_zero(bn_u)) {
		goto cleanup;
	}

	// S = (B - (k * g^x mod N))^(a + u * x) mod N
	if (!bnapi.BN_mod_exp(bn_gx, bn_g, bn_x, bn_N, ctx) ||
		!bnapi.BN_mod_mul(bn_kgx, bn_k, bn_gx, bn_N, ctx) ||
		!bnapi.BN_mod_sub(bn_base, bn_B, bn_kgx, bn_N, ctx) ||
		!bnapi.BN_mul(bn_ux, bn_u, bn_x, ctx) ||
		!bnapi.BN_add(bn_exp, bn_a, bn_ux) ||
		!bnapi.BN_mod_exp(bn_S, bn_base, bn_exp, bn_N, ctx)) {
		goto cleanup;
	}

	uint8_t S_min[384];
	int S_len = bnapi.BN_bn2bin(bn_S, S_min);
	if (S_len <= 0 || S_len > 384) {
		goto cleanup;
	}
	ap_sha512(S_min, (size_t)S_len, res->session_key);

	// M1 = SHA512((H(N) XOR H(g)) || H("Pair-Setup") || salt || minimal(A) || minimal(B) || K)
	uint8_t hN[64], hg[64], hNg[64], hI[64];
	uint8_t g_byte = 5;
	ap_sha512(SRP_N_3072, 384, hN);
	ap_sha512(&g_byte, 1, hg);
	for (int i = 0; i < 64; i++) {
		hNg[i] = hN[i] ^ hg[i];
	}
	ap_sha512((const uint8_t *)"Pair-Setup", 10, hI);

	sha512_init(&sctx);
	sha512_update(&sctx, hNg, 64);
	sha512_update(&sctx, hI, 64);
	sha512_update(&sctx, salt, salt_len);
	sha512_update(&sctx, A_min, A_min_len);
	sha512_update(&sctx, B_min, B_min_len);
	sha512_update(&sctx, res->session_key, 64);
	sha512_final(&sctx, res->proof_M1);

	// M2 = SHA512(minimal(A) || M1 || K)
	sha512_init(&sctx);
	sha512_update(&sctx, A_min, A_min_len);
	sha512_update(&sctx, res->proof_M1, 64);
	sha512_update(&sctx, res->session_key, 64);
	sha512_final(&sctx, res->expect_M2);

	memcpy(res->pub_A, A_min, A_min_len);
	res->pub_A_len = A_min_len;
	ok = true;

cleanup:
	bnapi.BN_free(bn_N);
	bnapi.BN_free(bn_g);
	bnapi.BN_free(bn_a);
	bnapi.BN_free(bn_B);
	bnapi.BN_free(bn_A);
	bnapi.BN_free(bn_BmodN);
	if (bn_k) {
		bnapi.BN_free(bn_k);
	}
	if (bn_u) {
		bnapi.BN_free(bn_u);
	}
	if (bn_x) {
		bnapi.BN_free(bn_x);
	}
	bnapi.BN_free(bn_gx);
	bnapi.BN_free(bn_kgx);
	bnapi.BN_free(bn_base);
	bnapi.BN_free(bn_ux);
	bnapi.BN_free(bn_exp);
	bnapi.BN_free(bn_S);
	bnapi.BN_CTX_free(ctx);
	return ok;
}

void ap_hap_derive_control_keys(const uint8_t *secret, size_t secret_len, uint8_t write_key[32], uint8_t read_key[32]) {
	static const uint8_t salt[] = "Control-Salt";
	static const uint8_t winfo[] = "Control-Write-Encryption-Key";
	static const uint8_t rinfo[] = "Control-Read-Encryption-Key";
	ap_hkdf_sha512(secret, secret_len, salt, sizeof(salt) - 1, winfo, sizeof(winfo) - 1, write_key, 32);
	ap_hkdf_sha512(secret, secret_len, salt, sizeof(salt) - 1, rinfo, sizeof(rinfo) - 1, read_key, 32);
}

void ap_hap_derive_event_keys(const uint8_t *secret, size_t secret_len, uint8_t write_key[32], uint8_t read_key[32]) {
	static const uint8_t salt[] = "Events-Salt";
	static const uint8_t winfo[] = "Events-Write-Encryption-Key";
	static const uint8_t rinfo[] = "Events-Read-Encryption-Key";
	ap_hkdf_sha512(secret, secret_len, salt, sizeof(salt) - 1, winfo, sizeof(winfo) - 1, write_key, 32);
	ap_hkdf_sha512(secret, secret_len, salt, sizeof(salt) - 1, rinfo, sizeof(rinfo) - 1, read_key, 32);
}

// ---------------------------------------------------------------------------
// HAP Encrypted Socket Framing + HTTP/1.1 Request/Response
// ---------------------------------------------------------------------------

void airplay_conn_init(airplay_conn_t *c, int fd, const char *ip, uint16_t port, const char *session_id) {
	memset(c, 0, sizeof(*c));
	c->fd = fd;
	c->rtsp_cseq = 1;
	uint8_t r[12];
	if (!fill_random(r, sizeof(r))) {
		for (int i = 0; i < 12; i++) {
			r[i] = (uint8_t)(i * 31 + 11);
		}
	}
	snprintf(c->dacp_id, sizeof(c->dacp_id), "%02X%02X%02X%02X%02X%02X%02X%02X", r[0], r[1], r[2], r[3], r[4], r[5],
			 r[6], r[7]);
	c->active_remote = load_le32(r + 8) | 1u;
	if (ip && ip[0]) {
		snprintf(c->host, sizeof(c->host), "%.48s:%u", ip, (unsigned)port);
	}
	if (session_id) {
		snprintf(c->session_id, sizeof(c->session_id), "%s", session_id);
	}
}

void airplay_conn_enable_encryption(airplay_conn_t *c, const uint8_t write_key[32], const uint8_t read_key[32]) {
	memcpy(c->write_key, write_key, 32);
	memcpy(c->read_key, read_key, 32);
	c->write_ctr = 0;
	c->read_ctr = 0;
	c->rx_head = 0;
	c->rx_tail = 0;
	c->encrypted = true;
}

void airplay_resp_free(airplay_http_resp_t *r) {
	if (!r) {
		return;
	}
	free(r->body);
	memset(r, 0, sizeof(*r));
}

static bool raw_send_all(int fd, const uint8_t *buf, size_t len) {
	while (len > 0) {
		ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		buf += n;
		len -= (size_t)n;
	}
	return true;
}

static bool raw_recv_exact(int fd, uint8_t *buf, size_t len) {
	while (len > 0) {
		ssize_t n = recv(fd, buf, len, 0);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		buf += n;
		len -= (size_t)n;
	}
	return true;
}

static void make_hap_nonce(uint64_t ctr, uint8_t nonce[12]) {
	nonce[0] = 0;
	nonce[1] = 0;
	nonce[2] = 0;
	nonce[3] = 0;
	for (int i = 0; i < 8; i++) {
		nonce[4 + i] = (uint8_t)((ctr >> (8 * i)) & 0xFF);
	}
}

static bool conn_send(airplay_conn_t *c, const uint8_t *data, size_t len) {
	if (!c->encrypted) {
		return raw_send_all(c->fd, data, len);
	}
	uint8_t frame[2 + AIRPLAY_HAP_CHUNK_MAX + 16];
	size_t off = 0;
	while (off < len) {
		size_t chunk = len - off;
		if (chunk > AIRPLAY_HAP_CHUNK_MAX) {
			chunk = AIRPLAY_HAP_CHUNK_MAX;
		}
		frame[0] = (uint8_t)(chunk & 0xFF);
		frame[1] = (uint8_t)((chunk >> 8) & 0xFF);
		uint8_t nonce[12];
		make_hap_nonce(c->write_ctr++, nonce);
		ap_chacha20_poly1305_encrypt(c->write_key, nonce, frame, 2, data + off, chunk, frame + 2, frame + 2 + chunk);
		if (!raw_send_all(c->fd, frame, 2 + chunk + 16)) {
			return false;
		}
		off += chunk;
	}
	return true;
}

static bool conn_fill_rx(airplay_conn_t *c) {
	if (c->rx_head == c->rx_tail) {
		c->rx_head = 0;
		c->rx_tail = 0;
	} else if (c->rx_head > 0) {
		size_t rem = c->rx_tail - c->rx_head;
		memmove(c->rx_buf, c->rx_buf + c->rx_head, rem);
		c->rx_head = 0;
		c->rx_tail = rem;
	}
	size_t space = sizeof(c->rx_buf) - c->rx_tail;
	if (!c->encrypted) {
		if (space == 0) {
			return false;
		}
		for (;;) {
			ssize_t n = recv(c->fd, c->rx_buf + c->rx_tail, space, 0);
			if (n > 0) {
				c->rx_tail += (size_t)n;
				return true;
			}
			if (n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
	}

	uint8_t hdr[2];
	if (!raw_recv_exact(c->fd, hdr, 2)) {
		return false;
	}
	uint16_t plen = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
	if (plen == 0 || plen > AIRPLAY_HAP_CHUNK_MAX || plen > space) {
		return false;
	}
	uint8_t ct[AIRPLAY_HAP_CHUNK_MAX + 16];
	if (!raw_recv_exact(c->fd, ct, (size_t)plen + 16)) {
		return false;
	}
	uint8_t nonce[12];
	make_hap_nonce(c->read_ctr++, nonce);
	if (!ap_chacha20_poly1305_decrypt(c->read_key, nonce, hdr, 2, ct, plen, ct + plen, c->rx_buf + c->rx_tail)) {
		return false;
	}
	c->rx_tail += plen;
	return true;
}

static int conn_read_byte(airplay_conn_t *c) {
	if (c->rx_head >= c->rx_tail) {
		if (!conn_fill_rx(c)) {
			return -1;
		}
	}
	return c->rx_buf[c->rx_head++];
}

static bool conn_read_exact(airplay_conn_t *c, uint8_t *out, size_t len) {
	size_t got = 0;
	while (got < len) {
		if (c->rx_head >= c->rx_tail) {
			if (!conn_fill_rx(c)) {
				return false;
			}
		}
		size_t avail = c->rx_tail - c->rx_head;
		size_t take = len - got;
		if (take > avail) {
			take = avail;
		}
		memcpy(out + got, c->rx_buf + c->rx_head, take);
		c->rx_head += take;
		got += take;
	}
	return true;
}

static bool conn_read_line(airplay_conn_t *c, char *line, size_t cap) {
	size_t w = 0;
	for (;;) {
		int ch = conn_read_byte(c);
		if (ch < 0) {
			return false;
		}
		if (ch == '\n') {
			if (w > 0 && line[w - 1] == '\r') {
				w--;
			}
			line[w] = '\0';
			return true;
		}
		if (w + 1 < cap) {
			line[w++] = (char)ch;
		}
	}
}

static bool conn_read_response(airplay_conn_t *c, airplay_http_resp_t *out) {
	char line[512];
	if (!conn_read_line(c, line, sizeof(line))) {
		return false;
	}
	int status = 0;
	const char *sp = strchr(line, ' ');
	if (sp) {
		status = atoi(sp + 1);
	}
	if (status <= 0) {
		return false;
	}

	long long content_len = -1;
	bool chunked = false;
	char ctype[64] = "";
	for (;;) {
		if (!conn_read_line(c, line, sizeof(line))) {
			return false;
		}
		if (line[0] == '\0') {
			break;
		}
		if (strncasecmp(line, "Content-Length:", 15) == 0) {
			content_len = strtoll(line + 15, NULL, 10);
		} else if (strncasecmp(line, "Content-Type:", 13) == 0) {
			const char *v = line + 13;
			while (*v == ' ' || *v == '\t') {
				v++;
			}
			snprintf(ctype, sizeof(ctype), "%.*s", (int)sizeof(ctype) - 1, v);
		} else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 && strcasestr(line + 18, "chunked")) {
			chunked = true;
		}
	}

	uint8_t *rbuf = NULL;
	size_t rlen = 0;

	if (chunked) {
		size_t cap = 1024;
		rbuf = malloc(cap);
		if (!rbuf) {
			return false;
		}
		for (;;) {
			if (!conn_read_line(c, line, sizeof(line))) {
				free(rbuf);
				return false;
			}
			unsigned long csz = strtoul(line, NULL, 16);
			if (csz == 0) {
				while (conn_read_line(c, line, sizeof(line)) && line[0] != '\0') {
				}
				break;
			}
			if (rlen + csz + 1 > 262144) {
				free(rbuf);
				return false;
			}
			if (rlen + csz + 1 > cap) {
				cap = (rlen + csz + 1) * 2;
				uint8_t *nb = realloc(rbuf, cap);
				if (!nb) {
					free(rbuf);
					return false;
				}
				rbuf = nb;
			}
			if (!conn_read_exact(c, rbuf + rlen, csz)) {
				free(rbuf);
				return false;
			}
			rlen += csz;
			conn_read_line(c, line, sizeof(line));
		}
		rbuf[rlen] = '\0';
	} else if (content_len > 0) {
		if (content_len > 262144) {
			return false;
		}
		rbuf = malloc((size_t)content_len + 1);
		if (!rbuf) {
			return false;
		}
		if (!conn_read_exact(c, rbuf, (size_t)content_len)) {
			free(rbuf);
			return false;
		}
		rlen = (size_t)content_len;
		rbuf[rlen] = '\0';
	}

	if (out) {
		out->status = status;
		snprintf(out->content_type, sizeof(out->content_type), "%s", ctype);
		out->body = rbuf;
		out->body_len = rlen;
	} else {
		free(rbuf);
	}
	return true;
}

bool airplay_http_request(airplay_conn_t *c, const char *method, const char *path, const char *content_type,
						  const char *extra_headers, const uint8_t *body, size_t body_len, airplay_http_resp_t *out) {
	if (!c || c->fd < 0 || !method || !path) {
		return false;
	}
	if (out) {
		memset(out, 0, sizeof(*out));
	}

	bool has_conn_hdr = extra_headers && strcasestr(extra_headers, "Connection:") != NULL;
	bool send_clen = (body_len > 0 || strcasecmp(method, "POST") == 0);
	char clen_hdr[48] = "";
	if (send_clen) {
		snprintf(clen_hdr, sizeof(clen_hdr), "Content-Length: %zu\r\n", body_len);
	}
	char hdr[1024];
	int hl = snprintf(hdr, sizeof(hdr),
					  "%s %s HTTP/1.1\r\n"
					  "%s%s%s"
					  "User-Agent: AirPlay/366.0\r\n"
					  "X-Apple-Client-Name: HiBy\r\n"
					  "%s%s%s"
					  "%s%s%s"
					  "%s"
					  "%s"
					  "%s\r\n",
					  method, path, c->host[0] ? "Host: " : "", c->host[0] ? c->host : "", c->host[0] ? "\r\n" : "",
					  c->session_id[0] ? "X-Apple-Session-ID: " : "", c->session_id[0] ? c->session_id : "",
					  c->session_id[0] ? "\r\n" : "", content_type ? "Content-Type: " : "",
					  content_type ? content_type : "", content_type ? "\r\n" : "", extra_headers ? extra_headers : "",
					  clen_hdr, has_conn_hdr ? "" : "Connection: keep-alive\r\n");
	if (hl <= 0 || (size_t)hl >= sizeof(hdr)) {
		return false;
	}
	if (!conn_send(c, (const uint8_t *)hdr, (size_t)hl)) {
		return false;
	}
	if (body && body_len > 0) {
		if (!conn_send(c, body, body_len)) {
			return false;
		}
	}
	return conn_read_response(c, out);
}

bool airplay_rtsp_request(airplay_conn_t *c, const char *method, const char *uri, const char *content_type,
						  const char *extra_headers, const uint8_t *body, size_t body_len, airplay_http_resp_t *out) {
	if (!c || c->fd < 0 || !method || !uri) {
		return false;
	}
	if (out) {
		memset(out, 0, sizeof(*out));
	}

	char clen_hdr[48] = "";
	if (body_len > 0) {
		snprintf(clen_hdr, sizeof(clen_hdr), "Content-Length: %zu\r\n", body_len);
	}
	char hdr[1024];
	int hl = snprintf(hdr, sizeof(hdr),
					  "%s %s RTSP/1.0\r\n"
					  "CSeq: %u\r\n"
					  "DACP-ID: %s\r\n"
					  "Active-Remote: %u\r\n"
					  "User-Agent: AirPlay/366.0\r\n"
					  "X-Apple-Client-Name: HiBy\r\n"
					  "%s%s%s"
					  "%s%s%s"
					  "%s"
					  "%s\r\n",
					  method, uri, c->rtsp_cseq++, c->dacp_id, c->active_remote,
					  c->session_id[0] ? "X-Apple-Session-ID: " : "", c->session_id[0] ? c->session_id : "",
					  c->session_id[0] ? "\r\n" : "", content_type ? "Content-Type: " : "",
					  content_type ? content_type : "", content_type ? "\r\n" : "", extra_headers ? extra_headers : "",
					  clen_hdr);
	if (hl <= 0 || (size_t)hl >= sizeof(hdr)) {
		return false;
	}
	if (!conn_send(c, (const uint8_t *)hdr, (size_t)hl)) {
		return false;
	}
	if (body && body_len > 0) {
		if (!conn_send(c, body, body_len)) {
			return false;
		}
	}
	return conn_read_response(c, out);
}

bool airplay_start_reverse(airplay_conn_t *c, int *http_status) {
	airplay_http_resp_t r;
	if (!airplay_http_request(c, "POST", "/reverse", NULL,
							  "Upgrade: PTTH/1.0\r\n"
							  "Connection: Upgrade\r\n"
							  "X-Apple-Purpose: event\r\n",
							  NULL, 0, &r)) {
		return false;
	}
	if (http_status) {
		*http_status = r.status;
	}
	bool ok = (r.status == 101 || (r.status >= 200 && r.status < 300));
	airplay_resp_free(&r);
	return ok;
}

bool airplay_handle_reverse_event(airplay_conn_t *c) {
	if (!c || c->fd < 0) {
		return false;
	}
	char line[512];
	if (!conn_read_line(c, line, sizeof(line))) {
		return false;
	}
	long long clen = 0;
	for (;;) {
		if (!conn_read_line(c, line, sizeof(line))) {
			return false;
		}
		if (line[0] == '\0') {
			break;
		}
		if (strncasecmp(line, "Content-Length:", 15) == 0) {
			clen = strtoll(line + 15, NULL, 10);
		}
	}
	if (clen > 0 && clen < 262144) {
		uint8_t *discard = malloc((size_t)clen);
		if (!discard) {
			return false;
		}
		bool ok = conn_read_exact(c, discard, (size_t)clen);
		free(discard);
		if (!ok) {
			return false;
		}
	}
	static const char ACK[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
	return conn_send(c, (const uint8_t *)ACK, sizeof(ACK) - 1);
}

// ---------------------------------------------------------------------------
// HAP Pair-Pin-Start, Transient Pair-Setup, Full Pair-Setup (M1..M6),
// and Pair-Verify (M1..M4)
// ---------------------------------------------------------------------------

bool airplay_pair_pin_start(airplay_conn_t *c, int *http_status) {
	airplay_http_resp_t r;
	if (!airplay_http_request(c, "POST", "/pair-pin-start", NULL, "X-Apple-HKP: 3\r\n", NULL, 0, &r)) {
		return false;
	}
	if (http_status) {
		*http_status = r.status;
	}
	bool ok = (r.status >= 200 && r.status < 300);
	airplay_resp_free(&r);
	return ok;
}

static bool hap_pair_setup_srp(airplay_conn_t *c, const char *pin, bool transient, ap_srp_result_t *srp_out,
							   int *http_status, uint8_t *tlv_error) {
	if (http_status) {
		*http_status = 0;
	}
	if (tlv_error) {
		*tlv_error = 0;
	}
	if (!c || !pin || !pin[0] || !srp_out) {
		return false;
	}

	uint8_t m1[64];
	size_t m1_len = 0;
	uint8_t method = 0x00;
	uint8_t state1 = 0x01;
	ap_tlv_append(m1, sizeof(m1), &m1_len, HAP_TLV_METHOD, &method, 1);
	ap_tlv_append(m1, sizeof(m1), &m1_len, HAP_TLV_STATE, &state1, 1);
	if (transient) {
		uint8_t flags[4] = {0x10, 0x00, 0x00, 0x00};
		ap_tlv_append(m1, sizeof(m1), &m1_len, HAP_TLV_FLAGS, flags, 4);
	}

	airplay_http_resp_t r2;
	if (!airplay_http_request(c, "POST", "/pair-setup", "application/octet-stream", "X-Apple-HKP: 3\r\n", m1, m1_len,
							  &r2)) {
		return false;
	}
	if (http_status) {
		*http_status = r2.status;
	}
	if (r2.status != 200 || !r2.body || r2.body_len == 0) {
		airplay_resp_free(&r2);
		return false;
	}

	uint8_t err_code = 0;
	size_t elen = 0;
	if (ap_tlv_find(r2.body, r2.body_len, HAP_TLV_ERROR, &err_code, 1, &elen) && elen > 0) {
		if (tlv_error) {
			*tlv_error = err_code;
		}
		airplay_resp_free(&r2);
		return false;
	}

	uint8_t salt[64], server_B[384];
	size_t salt_len = 0, B_len = 0;
	if (!ap_tlv_find(r2.body, r2.body_len, HAP_TLV_SALT, salt, sizeof(salt), &salt_len) ||
		!ap_tlv_find(r2.body, r2.body_len, HAP_TLV_PUBLIC_KEY, server_B, sizeof(server_B), &B_len)) {
		airplay_resp_free(&r2);
		return false;
	}
	airplay_resp_free(&r2);

	if (!ap_srp_client_compute(pin, salt, salt_len, server_B, B_len, NULL, srp_out)) {
		return false;
	}

	uint8_t m3[512];
	size_t m3_len = 0;
	uint8_t state3 = 0x03;
	ap_tlv_append(m3, sizeof(m3), &m3_len, HAP_TLV_STATE, &state3, 1);
	ap_tlv_append(m3, sizeof(m3), &m3_len, HAP_TLV_PUBLIC_KEY, srp_out->pub_A, srp_out->pub_A_len);
	ap_tlv_append(m3, sizeof(m3), &m3_len, HAP_TLV_PROOF, srp_out->proof_M1, 64);

	airplay_http_resp_t r4;
	if (!airplay_http_request(c, "POST", "/pair-setup", "application/octet-stream", "X-Apple-HKP: 3\r\n", m3, m3_len,
							  &r4)) {
		return false;
	}
	if (http_status) {
		*http_status = r4.status;
	}
	if (r4.status != 200 || !r4.body || r4.body_len == 0) {
		airplay_resp_free(&r4);
		return false;
	}

	if (ap_tlv_find(r4.body, r4.body_len, HAP_TLV_ERROR, &err_code, 1, &elen) && elen > 0) {
		if (tlv_error) {
			*tlv_error = err_code;
		}
		airplay_resp_free(&r4);
		return false;
	}

	uint8_t server_M2[64];
	size_t m2_len = 0;
	bool has_m2 = ap_tlv_find(r4.body, r4.body_len, HAP_TLV_PROOF, server_M2, sizeof(server_M2), &m2_len);
	airplay_resp_free(&r4);
	if (!has_m2 || m2_len != 64) {
		return false;
	}

	uint8_t diff = 0;
	for (int i = 0; i < 64; i++) {
		diff |= server_M2[i] ^ srp_out->expect_M2[i];
	}
	return diff == 0;
}

bool airplay_hap_pair_transient(airplay_conn_t *c, const char *pin, int *http_status, uint8_t *tlv_error) {
	ap_srp_result_t srp;
	if (!hap_pair_setup_srp(c, pin, true, &srp, http_status, tlv_error)) {
		return false;
	}
	uint8_t wkey[32], rkey[32];
	memcpy(c->shared_secret, srp.session_key, 64);
	c->shared_secret_len = 64;
	ap_hap_derive_control_keys(srp.session_key, 64, wkey, rkey);
	airplay_conn_enable_encryption(c, wkey, rkey);
	return true;
}

bool airplay_hap_pair_setup_full(airplay_conn_t *c, const char *pin, airplay_hap_creds_t *creds, int *http_status,
								 uint8_t *tlv_error) {
	if (!c || !pin || !creds) {
		return false;
	}
	if (!creds->valid) {
		airplay_creds_generate(creds);
	}

	ap_srp_result_t srp;
	if (!hap_pair_setup_srp(c, pin, false, &srp, http_status, tlv_error)) {
		return false;
	}

	// M5: derive EncryptKey & Controller-Sign key from SRP K.
	static const uint8_t enc_salt[] = "Pair-Setup-Encrypt-Salt";
	static const uint8_t enc_info[] = "Pair-Setup-Encrypt-Info";
	static const uint8_t sign_salt[] = "Pair-Setup-Controller-Sign-Salt";
	static const uint8_t sign_info[] = "Pair-Setup-Controller-Sign-Info";

	uint8_t enc_key[32], dev_x[32];
	ap_hkdf_sha512(srp.session_key, 64, enc_salt, sizeof(enc_salt) - 1, enc_info, sizeof(enc_info) - 1, enc_key, 32);
	ap_hkdf_sha512(srp.session_key, 64, sign_salt, sizeof(sign_salt) - 1, sign_info, sizeof(sign_info) - 1, dev_x, 32);

	size_t id_len = strlen(creds->client_id);
	uint8_t dev_info[32 + 64 + 32];
	memcpy(dev_info, dev_x, 32);
	memcpy(dev_info + 32, creds->client_id, id_len);
	memcpy(dev_info + 32 + id_len, creds->client_pk, 32);

	uint8_t sig[64];
	ap_ed25519_sign(sig, dev_info, 32 + id_len + 32, creds->client_seed, creds->client_pk);

	uint8_t sub_tlv[256];
	size_t sub_len = 0;
	ap_tlv_append(sub_tlv, sizeof(sub_tlv), &sub_len, HAP_TLV_IDENTIFIER, (const uint8_t *)creds->client_id, id_len);
	ap_tlv_append(sub_tlv, sizeof(sub_tlv), &sub_len, HAP_TLV_PUBLIC_KEY, creds->client_pk, 32);
	ap_tlv_append(sub_tlv, sizeof(sub_tlv), &sub_len, HAP_TLV_SIGNATURE, sig, 64);

	static const uint8_t nonce_m5[12] = {0, 0, 0, 0, 'P', 'S', '-', 'M', 's', 'g', '0', '5'};
	uint8_t enc_m5[256 + 16];
	ap_chacha20_poly1305_encrypt(enc_key, nonce_m5, NULL, 0, sub_tlv, sub_len, enc_m5, enc_m5 + sub_len);

	uint8_t m5[384];
	size_t m5_len = 0;
	uint8_t state5 = 0x05;
	ap_tlv_append(m5, sizeof(m5), &m5_len, HAP_TLV_STATE, &state5, 1);
	ap_tlv_append(m5, sizeof(m5), &m5_len, HAP_TLV_ENCRYPTED_DATA, enc_m5, sub_len + 16);

	airplay_http_resp_t r6;
	if (!airplay_http_request(c, "POST", "/pair-setup", "application/octet-stream", "X-Apple-HKP: 3\r\n", m5, m5_len,
							  &r6)) {
		return false;
	}
	if (http_status) {
		*http_status = r6.status;
	}
	if (r6.status != 200 || !r6.body || r6.body_len == 0) {
		airplay_resp_free(&r6);
		return false;
	}

	uint8_t err_code = 0;
	size_t elen = 0;
	if (ap_tlv_find(r6.body, r6.body_len, HAP_TLV_ERROR, &err_code, 1, &elen) && elen > 0) {
		if (tlv_error) {
			*tlv_error = err_code;
		}
		airplay_resp_free(&r6);
		return false;
	}

	uint8_t enc_m6[1024];
	size_t enc_m6_len = 0;
	bool has_m6 = ap_tlv_find(r6.body, r6.body_len, HAP_TLV_ENCRYPTED_DATA, enc_m6, sizeof(enc_m6), &enc_m6_len);
	airplay_resp_free(&r6);
	if (!has_m6 || enc_m6_len <= 16) {
		return false;
	}

	static const uint8_t nonce_m6[12] = {0, 0, 0, 0, 'P', 'S', '-', 'M', 's', 'g', '0', '6'};
	uint8_t dec_m6[1024];
	size_t pt_len = enc_m6_len - 16;
	if (!ap_chacha20_poly1305_decrypt(enc_key, nonce_m6, NULL, 0, enc_m6, pt_len, enc_m6 + pt_len, dec_m6)) {
		return false;
	}
	size_t spk_len = 0;
	if (ap_tlv_find(dec_m6, pt_len, HAP_TLV_PUBLIC_KEY, creds->server_pk, 32, &spk_len) && spk_len == 32) {
		creds->valid = true;
	}
	return true;
}

bool airplay_hap_pair_verify(airplay_conn_t *c, const airplay_hap_creds_t *creds, int *http_status,
							 uint8_t *tlv_error) {
	if (http_status) {
		*http_status = 0;
	}
	if (tlv_error) {
		*tlv_error = 0;
	}
	if (!c || !creds || !creds->valid) {
		return false;
	}

	uint8_t eph_sk[32], eph_pk[32];
	if (!fill_random(eph_sk, 32)) {
		return false;
	}
	ap_x25519_base(eph_pk, eph_sk);

	// M1: State=0x01, PublicKey=eph_pk
	uint8_t m1[64];
	size_t m1_len = 0;
	uint8_t state1 = 0x01;
	ap_tlv_append(m1, sizeof(m1), &m1_len, HAP_TLV_STATE, &state1, 1);
	ap_tlv_append(m1, sizeof(m1), &m1_len, HAP_TLV_PUBLIC_KEY, eph_pk, 32);

	airplay_http_resp_t r2;
	if (!airplay_http_request(c, "POST", "/pair-verify", "application/octet-stream", "X-Apple-HKP: 3\r\n", m1, m1_len,
							  &r2)) {
		return false;
	}
	if (http_status) {
		*http_status = r2.status;
	}
	if (r2.status != 200 || !r2.body || r2.body_len == 0) {
		airplay_resp_free(&r2);
		return false;
	}

	uint8_t err_code = 0;
	size_t elen = 0;
	if (ap_tlv_find(r2.body, r2.body_len, HAP_TLV_ERROR, &err_code, 1, &elen) && elen > 0) {
		if (tlv_error) {
			*tlv_error = err_code;
		}
		airplay_resp_free(&r2);
		return false;
	}

	uint8_t srv_eph_pk[32], enc_m2[512];
	size_t srv_pk_len = 0, enc_m2_len = 0;
	bool ok_m2 = ap_tlv_find(r2.body, r2.body_len, HAP_TLV_PUBLIC_KEY, srv_eph_pk, 32, &srv_pk_len) &&
				 srv_pk_len == 32 &&
				 ap_tlv_find(r2.body, r2.body_len, HAP_TLV_ENCRYPTED_DATA, enc_m2, sizeof(enc_m2), &enc_m2_len) &&
				 enc_m2_len > 16;
	airplay_resp_free(&r2);
	if (!ok_m2) {
		return false;
	}

	uint8_t shared[32];
	ap_x25519(shared, eph_sk, srv_eph_pk);

	static const uint8_t pv_salt[] = "Pair-Verify-Encrypt-Salt";
	static const uint8_t pv_info[] = "Pair-Verify-Encrypt-Info";
	uint8_t pv_key[32];
	ap_hkdf_sha512(shared, 32, pv_salt, sizeof(pv_salt) - 1, pv_info, sizeof(pv_info) - 1, pv_key, 32);

	static const uint8_t nonce_m2[12] = {0, 0, 0, 0, 'P', 'V', '-', 'M', 's', 'g', '0', '2'};
	uint8_t dec_m2[512];
	size_t pt_m2_len = enc_m2_len - 16;
	if (!ap_chacha20_poly1305_decrypt(pv_key, nonce_m2, NULL, 0, enc_m2, pt_m2_len, enc_m2 + pt_m2_len, dec_m2)) {
		return false;
	}

	// M3: sign(eph_pk || client_id || srv_eph_pk)
	size_t id_len = strlen(creds->client_id);
	uint8_t sinfo[32 + 64 + 32];
	memcpy(sinfo, eph_pk, 32);
	memcpy(sinfo + 32, creds->client_id, id_len);
	memcpy(sinfo + 32 + id_len, srv_eph_pk, 32);

	uint8_t sig[64];
	ap_ed25519_sign(sig, sinfo, 32 + id_len + 32, creds->client_seed, creds->client_pk);

	uint8_t sub_m3[192];
	size_t sub_m3_len = 0;
	ap_tlv_append(sub_m3, sizeof(sub_m3), &sub_m3_len, HAP_TLV_IDENTIFIER, (const uint8_t *)creds->client_id, id_len);
	ap_tlv_append(sub_m3, sizeof(sub_m3), &sub_m3_len, HAP_TLV_SIGNATURE, sig, 64);

	static const uint8_t nonce_m3[12] = {0, 0, 0, 0, 'P', 'V', '-', 'M', 's', 'g', '0', '3'};
	uint8_t enc_m3[192 + 16];
	ap_chacha20_poly1305_encrypt(pv_key, nonce_m3, NULL, 0, sub_m3, sub_m3_len, enc_m3, enc_m3 + sub_m3_len);

	uint8_t m3[256];
	size_t m3_len = 0;
	uint8_t state3 = 0x03;
	ap_tlv_append(m3, sizeof(m3), &m3_len, HAP_TLV_STATE, &state3, 1);
	ap_tlv_append(m3, sizeof(m3), &m3_len, HAP_TLV_ENCRYPTED_DATA, enc_m3, sub_m3_len + 16);

	airplay_http_resp_t r4;
	if (!airplay_http_request(c, "POST", "/pair-verify", "application/octet-stream", "X-Apple-HKP: 3\r\n", m3, m3_len,
							  &r4)) {
		return false;
	}
	if (http_status) {
		*http_status = r4.status;
	}
	if (r4.status != 200) {
		airplay_resp_free(&r4);
		return false;
	}
	if (r4.body && r4.body_len > 0 && ap_tlv_find(r4.body, r4.body_len, HAP_TLV_ERROR, &err_code, 1, &elen) &&
		elen > 0) {
		if (tlv_error) {
			*tlv_error = err_code;
		}
		airplay_resp_free(&r4);
		return false;
	}
	airplay_resp_free(&r4);

	uint8_t wkey[32], rkey[32];
	memcpy(c->shared_secret, shared, 32);
	c->shared_secret_len = 32;
	ap_hap_derive_control_keys(shared, 32, wkey, rkey);
	airplay_conn_enable_encryption(c, wkey, rkey);
	return true;
}

// ---------------------------------------------------------------------------
// Minimal Binary Plist (bplist00) Builder for POST /play
// ---------------------------------------------------------------------------

static bool bplist_write_ascii(uint8_t *out, size_t cap, size_t *pos, const char *s) {
	size_t len = strlen(s);
	if (len < 15) {
		if (*pos + 1 + len > cap) {
			return false;
		}
		out[(*pos)++] = (uint8_t)(0x50 | len);
	} else if (len < 256) {
		if (*pos + 3 + len > cap) {
			return false;
		}
		out[(*pos)++] = 0x5F;
		out[(*pos)++] = 0x10;
		out[(*pos)++] = (uint8_t)len;
	} else if (len < 65536) {
		if (*pos + 4 + len > cap) {
			return false;
		}
		out[(*pos)++] = 0x5F;
		out[(*pos)++] = 0x11;
		out[(*pos)++] = (uint8_t)(len >> 8);
		out[(*pos)++] = (uint8_t)(len & 0xFF);
	} else {
		return false;
	}
	memcpy(out + *pos, s, len);
	*pos += len;
	return true;
}

static bool bplist_write_double(uint8_t *out, size_t cap, size_t *pos, double val) {
	if (*pos + 9 > cap) {
		return false;
	}
	uint64_t bits = 0;
	memcpy(&bits, &val, sizeof(bits));
	out[(*pos)++] = 0x23;
	store_be64(out + *pos, bits);
	*pos += 8;
	return true;
}

size_t airplay_build_play_bplist(const char *content_location, double start_position, const char *uuid, uint8_t *out,
								 size_t cap) {
	if (!content_location || !out || cap < 128) {
		return 0;
	}
	bool has_uuid = (uuid && uuid[0]);
	uint8_t nkeys = has_uuid ? 3 : 2;
	uint8_t nobjs = (uint8_t)(1 + nkeys * 2);

	uint16_t offsets[10];
	size_t pos = 0;
	memcpy(out, "bplist00", 8);
	pos = 8;

	offsets[0] = (uint16_t)pos;
	out[pos++] = (uint8_t)(0xD0 | nkeys);
	for (uint8_t i = 0; i < nkeys; i++) {
		out[pos++] = (uint8_t)(1 + i);
	}
	for (uint8_t i = 0; i < nkeys; i++) {
		out[pos++] = (uint8_t)(1 + nkeys + i);
	}

	offsets[1] = (uint16_t)pos;
	if (!bplist_write_ascii(out, cap, &pos, "Content-Location")) {
		return 0;
	}
	offsets[2] = (uint16_t)pos;
	if (!bplist_write_ascii(out, cap, &pos, "Start-Position")) {
		return 0;
	}
	if (has_uuid) {
		offsets[3] = (uint16_t)pos;
		if (!bplist_write_ascii(out, cap, &pos, "uuid")) {
			return 0;
		}
	}

	offsets[1 + nkeys] = (uint16_t)pos;
	if (!bplist_write_ascii(out, cap, &pos, content_location)) {
		return 0;
	}
	offsets[2 + nkeys] = (uint16_t)pos;
	if (!bplist_write_double(out, cap, &pos, start_position)) {
		return 0;
	}
	if (has_uuid) {
		offsets[3 + nkeys] = (uint16_t)pos;
		if (!bplist_write_ascii(out, cap, &pos, uuid)) {
			return 0;
		}
	}

	uint64_t off_table_start = (uint64_t)pos;
	if (pos + nobjs * 2 + 32 > cap) {
		return 0;
	}
	for (uint8_t i = 0; i < nobjs; i++) {
		out[pos++] = (uint8_t)(offsets[i] >> 8);
		out[pos++] = (uint8_t)(offsets[i] & 0xFF);
	}

	uint8_t trailer[32];
	memset(trailer, 0, sizeof(trailer));
	trailer[6] = 2;
	trailer[7] = 1;
	store_be64(trailer + 8, nobjs);
	store_be64(trailer + 16, 0);
	store_be64(trailer + 24, off_table_start);
	memcpy(out + pos, trailer, 32);
	pos += 32;
	return pos;
}

// ---------------------------------------------------------------------------
// Playback-info parser (XML plist + binary plist bplist00)
// ---------------------------------------------------------------------------

static bool xml_plist_double(const char *xml, const char *key, double *out) {
	char needle[64];
	snprintf(needle, sizeof(needle), "<key>%s</key>", key);
	const char *p = strstr(xml, needle);
	if (!p) {
		return false;
	}
	p += strlen(needle);
	while (*p && isspace((unsigned char)*p)) {
		p++;
	}
	if (strncmp(p, "<real>", 6) == 0) {
		*out = atof(p + 6);
		return true;
	}
	if (strncmp(p, "<integer>", 9) == 0) {
		*out = atof(p + 9);
		return true;
	}
	return false;
}

static bool xml_plist_bool(const char *xml, const char *key, bool *out) {
	char needle[64];
	snprintf(needle, sizeof(needle), "<key>%s</key>", key);
	const char *p = strstr(xml, needle);
	if (!p) {
		return false;
	}
	p += strlen(needle);
	while (*p && isspace((unsigned char)*p)) {
		p++;
	}
	if (strncmp(p, "<true/>", 7) == 0 || strncmp(p, "<true />", 8) == 0) {
		*out = true;
		return true;
	}
	if (strncmp(p, "<false/>", 8) == 0 || strncmp(p, "<false />", 9) == 0) {
		*out = false;
		return true;
	}
	return false;
}

static uint64_t read_be_uint(const uint8_t *p, uint8_t sz) {
	uint64_t v = 0;
	for (uint8_t i = 0; i < sz; i++) {
		v = (v << 8) | p[i];
	}
	return v;
}

static bool bplist_read_len(const uint8_t *buf, size_t len, size_t *pos, uint8_t low4, size_t *out_len) {
	if (low4 < 0x0F) {
		*out_len = low4;
		return true;
	}
	if (*pos >= len) {
		return false;
	}
	uint8_t m = buf[(*pos)++];
	if ((m & 0xF0) != 0x10) {
		return false;
	}
	uint8_t nbytes = (uint8_t)(1u << (m & 0x0F));
	if (nbytes > 8 || *pos + nbytes > len) {
		return false;
	}
	*out_len = (size_t)read_be_uint(buf + *pos, nbytes);
	*pos += nbytes;
	return true;
}

static bool parse_bplist_playback_info(const uint8_t *buf, size_t len, airplay_playback_info_t *info) {
	if (len < 40 || memcmp(buf, "bplist00", 8) != 0) {
		return false;
	}
	const uint8_t *tr = buf + len - 32;
	uint8_t off_sz = tr[6];
	uint8_t ref_sz = tr[7];
	uint64_t num_objs = load_be64(tr + 8);
	uint64_t top_obj = load_be64(tr + 16);
	uint64_t off_table = load_be64(tr + 24);
	if (off_sz == 0 || off_sz > 8 || ref_sz == 0 || ref_sz > 8 || num_objs == 0 || top_obj >= num_objs) {
		return false;
	}
	if (off_table >= len || off_table + num_objs * off_sz > len - 32) {
		return false;
	}

	uint64_t top_pos = read_be_uint(buf + off_table + top_obj * off_sz, off_sz);
	if (top_pos >= off_table) {
		return false;
	}
	size_t p = (size_t)top_pos;
	uint8_t marker = buf[p++];
	if ((marker & 0xF0) != 0xD0) {
		return false;
	}
	size_t count = 0;
	if (!bplist_read_len(buf, (size_t)off_table, &p, marker & 0x0F, &count)) {
		return false;
	}
	if (p + count * 2 * ref_sz > off_table) {
		return false;
	}

	bool any = false;
	for (size_t i = 0; i < count; i++) {
		uint64_t kref = read_be_uint(buf + p + i * ref_sz, ref_sz);
		uint64_t vref = read_be_uint(buf + p + (count + i) * ref_sz, ref_sz);
		if (kref >= num_objs || vref >= num_objs) {
			continue;
		}
		size_t kp = (size_t)read_be_uint(buf + off_table + kref * off_sz, off_sz);
		size_t vp = (size_t)read_be_uint(buf + off_table + vref * off_sz, off_sz);
		if (kp >= off_table || vp >= off_table) {
			continue;
		}
		uint8_t km = buf[kp++];
		if ((km & 0xF0) != 0x50) {
			continue;
		}
		size_t klen = 0;
		if (!bplist_read_len(buf, (size_t)off_table, &kp, km & 0x0F, &klen) || kp + klen > off_table) {
			continue;
		}
		char key[48];
		if (klen >= sizeof(key)) {
			continue;
		}
		memcpy(key, buf + kp, klen);
		key[klen] = '\0';

		uint8_t vm = buf[vp++];
		double dval = 0.0;
		bool is_num = false;
		bool bval = false;
		bool is_bool = false;
		if (vm == 0x08) {
			bval = false;
			is_bool = true;
		} else if (vm == 0x09) {
			bval = true;
			is_bool = true;
		} else if ((vm & 0xF0) == 0x10) {
			uint8_t nb = (uint8_t)(1u << (vm & 0x0F));
			if (nb <= 8 && vp + nb <= off_table) {
				dval = (double)read_be_uint(buf + vp, nb);
				is_num = true;
			}
		} else if (vm == 0x22 && vp + 4 <= off_table) {
			uint32_t bits = (uint32_t)read_be_uint(buf + vp, 4);
			float fv = 0.0f;
			memcpy(&fv, &bits, 4);
			dval = (double)fv;
			is_num = true;
		} else if (vm == 0x23 && vp + 8 <= off_table) {
			uint64_t bits = load_be64(buf + vp);
			memcpy(&dval, &bits, 8);
			is_num = true;
		}

		if (is_num && strcmp(key, "position") == 0) {
			info->position = dval;
			info->has_position = true;
			any = true;
		} else if (is_num && strcmp(key, "duration") == 0) {
			info->duration = dval;
			info->has_duration = true;
			any = true;
		} else if (is_num && strcmp(key, "rate") == 0) {
			info->rate = dval;
			info->has_rate = true;
			any = true;
		} else if (is_bool && strcmp(key, "readyToPlay") == 0) {
			info->ready_to_play = bval;
			info->has_ready = true;
			any = true;
		}
	}
	return any;
}

bool airplay_parse_playback_info(const uint8_t *body, size_t len, airplay_playback_info_t *info) {
	if (!body || len == 0 || !info) {
		return false;
	}
	memset(info, 0, sizeof(*info));
	if (len >= 8 && memcmp(body, "bplist00", 8) == 0) {
		return parse_bplist_playback_info(body, len, info);
	}
	const char *xml = (const char *)body;
	if (xml_plist_double(xml, "position", &info->position)) {
		info->has_position = true;
	}
	if (xml_plist_double(xml, "duration", &info->duration)) {
		info->has_duration = true;
	}
	if (xml_plist_double(xml, "rate", &info->rate)) {
		info->has_rate = true;
	}
	if (xml_plist_bool(xml, "readyToPlay", &info->ready_to_play)) {
		info->has_ready = true;
	}
	return info->has_position || info->has_duration || info->has_rate || info->has_ready;
}

// ---------------------------------------------------------------------------
// AirPlay 2 Real-Time Audio: SETUP Phase 1 & 2 bplist, response parser,
// ALAC verbatim packer, RTP ChaCha20-Poly1305 packetizer, and RTCP Sync
// ---------------------------------------------------------------------------

typedef struct {
	uint8_t *out;
	size_t cap;
	size_t pos;
	uint16_t offsets[64];
	uint8_t nobjs;
	bool err;
} bpw_t;

static void bpw_init(bpw_t *w, uint8_t *out, size_t cap) {
	memset(w, 0, sizeof(*w));
	w->out = out;
	w->cap = cap;
	if (cap < 64) {
		w->err = true;
		return;
	}
	memcpy(out, "bplist00", 8);
	w->pos = 8;
}

static uint8_t bpw_begin_obj(bpw_t *w) {
	if (w->err || w->nobjs >= 64) {
		w->err = true;
		return 0;
	}
	uint8_t id = w->nobjs++;
	w->offsets[id] = (uint16_t)w->pos;
	return id;
}

static uint8_t bpw_str(bpw_t *w, const char *s) {
	uint8_t id = bpw_begin_obj(w);
	if (w->err || !bplist_write_ascii(w->out, w->cap, &w->pos, s ? s : "")) {
		w->err = true;
	}
	return id;
}

static uint8_t bpw_bool(bpw_t *w, bool v) {
	uint8_t id = bpw_begin_obj(w);
	if (w->err || w->pos + 1 > w->cap) {
		w->err = true;
		return id;
	}
	w->out[w->pos++] = v ? 0x09 : 0x08;
	return id;
}

static uint8_t bpw_uint(bpw_t *w, uint64_t v) {
	uint8_t id = bpw_begin_obj(w);
	if (w->err) {
		return id;
	}
	if (v <= 0xFFu) {
		if (w->pos + 2 > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = 0x10;
		w->out[w->pos++] = (uint8_t)v;
	} else if (v <= 0xFFFFu) {
		if (w->pos + 3 > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = 0x11;
		w->out[w->pos++] = (uint8_t)(v >> 8);
		w->out[w->pos++] = (uint8_t)(v & 0xFF);
	} else if (v <= 0xFFFFFFFFu) {
		if (w->pos + 5 > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = 0x12;
		w->out[w->pos++] = (uint8_t)(v >> 24);
		w->out[w->pos++] = (uint8_t)(v >> 16);
		w->out[w->pos++] = (uint8_t)(v >> 8);
		w->out[w->pos++] = (uint8_t)(v & 0xFF);
	} else {
		if (w->pos + 9 > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = 0x13;
		store_be64(w->out + w->pos, v);
		w->pos += 8;
	}
	return id;
}

static uint8_t bpw_data(bpw_t *w, const uint8_t *data, size_t len) {
	uint8_t id = bpw_begin_obj(w);
	if (w->err || len >= 256) {
		w->err = true;
		return id;
	}
	if (len < 15) {
		if (w->pos + 1 + len > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = (uint8_t)(0x40 | len);
	} else {
		if (w->pos + 3 + len > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = 0x4F;
		w->out[w->pos++] = 0x10;
		w->out[w->pos++] = (uint8_t)len;
	}
	if (len > 0) {
		memcpy(w->out + w->pos, data, len);
		w->pos += len;
	}
	return id;
}

static uint8_t bpw_array(bpw_t *w, const uint8_t *refs, uint8_t count) {
	uint8_t id = bpw_begin_obj(w);
	if (w->err || count >= 15 || w->pos + 1 + count > w->cap) {
		w->err = true;
		return id;
	}
	w->out[w->pos++] = (uint8_t)(0xA0 | count);
	memcpy(w->out + w->pos, refs, count);
	w->pos += count;
	return id;
}

static uint8_t bpw_dict(bpw_t *w, const uint8_t *krefs, const uint8_t *vrefs, uint8_t count) {
	uint8_t id = bpw_begin_obj(w);
	if (w->err) {
		return id;
	}
	if (count < 15) {
		if (w->pos + 1 + count * 2 > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = (uint8_t)(0xD0 | count);
	} else {
		if (w->pos + 3 + count * 2 > w->cap) {
			w->err = true;
			return id;
		}
		w->out[w->pos++] = 0xDF;
		w->out[w->pos++] = 0x10;
		w->out[w->pos++] = count;
	}
	memcpy(w->out + w->pos, krefs, count);
	w->pos += count;
	memcpy(w->out + w->pos, vrefs, count);
	w->pos += count;
	return id;
}

static size_t bpw_finish(bpw_t *w, uint8_t root_id) {
	if (w->err || w->pos + (size_t)w->nobjs * 2 + 32 > w->cap) {
		return 0;
	}
	uint64_t off_start = (uint64_t)w->pos;
	for (uint8_t i = 0; i < w->nobjs; i++) {
		w->out[w->pos++] = (uint8_t)(w->offsets[i] >> 8);
		w->out[w->pos++] = (uint8_t)(w->offsets[i] & 0xFF);
	}
	uint8_t tr[32];
	memset(tr, 0, sizeof(tr));
	tr[6] = 2;
	tr[7] = 1;
	store_be64(tr + 8, w->nobjs);
	store_be64(tr + 16, root_id);
	store_be64(tr + 24, off_start);
	memcpy(w->out + w->pos, tr, 32);
	w->pos += 32;
	return w->pos;
}

size_t airplay_build_setup1_bplist(const char *device_id, const char *session_uuid, const char *timing_proto,
								   uint16_t timing_port, uint8_t *out, size_t cap) {
	bpw_t w;
	bpw_init(&w, out, cap);
	uint8_t kr[12], vr[12];
	uint8_t n = 0;

	kr[n] = bpw_str(&w, "deviceID");
	vr[n] = bpw_str(&w, device_id ? device_id : "AA:BB:CC:DD:EE:FF");
	n++;
	kr[n] = bpw_str(&w, "macAddress");
	vr[n] = bpw_str(&w, device_id ? device_id : "AA:BB:CC:DD:EE:FF");
	n++;
	kr[n] = bpw_str(&w, "model");
	vr[n] = bpw_str(&w, "HiBy");
	n++;
	kr[n] = bpw_str(&w, "name");
	vr[n] = bpw_str(&w, "HiBy");
	n++;
	kr[n] = bpw_str(&w, "osName");
	vr[n] = bpw_str(&w, "Linux");
	n++;
	kr[n] = bpw_str(&w, "osVersion");
	vr[n] = bpw_str(&w, "15.0");
	n++;
	kr[n] = bpw_str(&w, "sourceVersion");
	vr[n] = bpw_str(&w, "366.0");
	n++;
	kr[n] = bpw_str(&w, "sessionUUID");
	vr[n] = bpw_str(&w, session_uuid ? session_uuid : "");
	n++;
	kr[n] = bpw_str(&w, "timingProtocol");
	vr[n] = bpw_str(&w, timing_proto ? timing_proto : "None");
	n++;
	if (timing_port > 0) {
		kr[n] = bpw_str(&w, "timingPort");
		vr[n] = bpw_uint(&w, timing_port);
		n++;
	}
	kr[n] = bpw_str(&w, "isMultiSelectAirPlay");
	vr[n] = bpw_bool(&w, false);
	n++;

	uint8_t root = bpw_dict(&w, kr, vr, n);
	return bpw_finish(&w, root);
}

size_t airplay_build_setup2_bplist(const uint8_t shk[32], uint16_t local_ctrl_port, uint64_t stream_conn_id,
								   uint8_t *out, size_t cap) {
	bpw_t w;
	bpw_init(&w, out, cap);
	uint8_t sk[16], sv[16];
	uint8_t sn = 0;

	sk[sn] = bpw_str(&w, "type");
	sv[sn] = bpw_uint(&w, 96);
	sn++;
	sk[sn] = bpw_str(&w, "ct");
	sv[sn] = bpw_uint(&w, 2); // ALAC
	sn++;
	sk[sn] = bpw_str(&w, "audioFormat");
	sv[sn] = bpw_uint(&w, 0x40000u); // 44100/16/2 ALAC
	sn++;
	sk[sn] = bpw_str(&w, "spf");
	sv[sn] = bpw_uint(&w, 352);
	sn++;
	sk[sn] = bpw_str(&w, "sr");
	sv[sn] = bpw_uint(&w, 44100);
	sn++;
	sk[sn] = bpw_str(&w, "ss");
	sv[sn] = bpw_uint(&w, 16);
	sn++;
	sk[sn] = bpw_str(&w, "ch");
	sv[sn] = bpw_uint(&w, 2);
	sn++;
	sk[sn] = bpw_str(&w, "shk");
	sv[sn] = bpw_data(&w, shk, 32);
	sn++;
	sk[sn] = bpw_str(&w, "controlPort");
	sv[sn] = bpw_uint(&w, local_ctrl_port);
	sn++;
	sk[sn] = bpw_str(&w, "latencyMin");
	sv[sn] = bpw_uint(&w, 11025);
	sn++;
	sk[sn] = bpw_str(&w, "latencyMax");
	sv[sn] = bpw_uint(&w, 88200);
	sn++;
	sk[sn] = bpw_str(&w, "isMedia");
	sv[sn] = bpw_bool(&w, true);
	sn++;
	sk[sn] = bpw_str(&w, "supportsDynamicStreamID");
	sv[sn] = bpw_bool(&w, false);
	sn++;
	sk[sn] = bpw_str(&w, "streamConnectionID");
	sv[sn] = bpw_uint(&w, stream_conn_id ? stream_conn_id : 1);
	sn++;

	uint8_t sdict = bpw_dict(&w, sk, sv, sn);
	uint8_t sarr = bpw_array(&w, &sdict, 1);
	uint8_t rk = bpw_str(&w, "streams");
	uint8_t root = bpw_dict(&w, &rk, &sarr, 1);
	return bpw_finish(&w, root);
}

static bool bplist_dict_find_ref(const uint8_t *buf, uint64_t off_table, uint8_t off_sz, uint8_t ref_sz,
								 uint64_t num_objs, uint64_t dict_ref, const char *want_key, uint64_t *val_ref_out) {
	if (dict_ref >= num_objs) {
		return false;
	}
	size_t p = (size_t)read_be_uint(buf + off_table + dict_ref * off_sz, off_sz);
	if (p >= off_table) {
		return false;
	}
	uint8_t m = buf[p++];
	if ((m & 0xF0) != 0xD0) {
		return false;
	}
	size_t count = 0;
	if (!bplist_read_len(buf, (size_t)off_table, &p, m & 0x0F, &count) || p + count * 2 * ref_sz > off_table) {
		return false;
	}
	size_t wlen = strlen(want_key);
	for (size_t i = 0; i < count; i++) {
		uint64_t kref = read_be_uint(buf + p + i * ref_sz, ref_sz);
		if (kref >= num_objs) {
			continue;
		}
		size_t kp = (size_t)read_be_uint(buf + off_table + kref * off_sz, off_sz);
		if (kp >= off_table) {
			continue;
		}
		uint8_t km = buf[kp++];
		if ((km & 0xF0) != 0x50) {
			continue;
		}
		size_t klen = 0;
		if (!bplist_read_len(buf, (size_t)off_table, &kp, km & 0x0F, &klen) || kp + klen > off_table) {
			continue;
		}
		if (klen == wlen && memcmp(buf + kp, want_key, wlen) == 0) {
			*val_ref_out = read_be_uint(buf + p + (count + i) * ref_sz, ref_sz);
			return true;
		}
	}
	return false;
}

static bool bplist_read_uint_ref(const uint8_t *buf, uint64_t off_table, uint8_t off_sz, uint64_t num_objs,
								 uint64_t ref, uint64_t *out) {
	if (ref >= num_objs) {
		return false;
	}
	size_t p = (size_t)read_be_uint(buf + off_table + ref * off_sz, off_sz);
	if (p >= off_table) {
		return false;
	}
	uint8_t m = buf[p++];
	if ((m & 0xF0) != 0x10) {
		return false;
	}
	uint8_t nb = (uint8_t)(1u << (m & 0x0F));
	if (nb > 8 || p + nb > off_table) {
		return false;
	}
	*out = read_be_uint(buf + p, nb);
	return true;
}

bool airplay_parse_setup_resp(const uint8_t *body, size_t len, airplay_setup_ports_t *ports) {
	if (!body || !ports || len < 40 || memcmp(body, "bplist00", 8) != 0) {
		return false;
	}
	memset(ports, 0, sizeof(*ports));
	const uint8_t *tr = body + len - 32;
	uint8_t off_sz = tr[6];
	uint8_t ref_sz = tr[7];
	uint64_t num_objs = load_be64(tr + 8);
	uint64_t top_obj = load_be64(tr + 16);
	uint64_t off_table = load_be64(tr + 24);
	if (off_sz == 0 || off_sz > 8 || ref_sz == 0 || ref_sz > 8 || num_objs == 0 || top_obj >= num_objs ||
		off_table >= len || off_table + num_objs * off_sz > len - 32) {
		return false;
	}

	uint64_t vref = 0, val = 0;
	if (bplist_dict_find_ref(body, off_table, off_sz, ref_sz, num_objs, top_obj, "eventPort", &vref) &&
		bplist_read_uint_ref(body, off_table, off_sz, num_objs, vref, &val)) {
		ports->event_port = (uint16_t)val;
	}
	if (bplist_dict_find_ref(body, off_table, off_sz, ref_sz, num_objs, top_obj, "timingPort", &vref) &&
		bplist_read_uint_ref(body, off_table, off_sz, num_objs, vref, &val)) {
		ports->timing_port = (uint16_t)val;
	}
	if (bplist_dict_find_ref(body, off_table, off_sz, ref_sz, num_objs, top_obj, "streams", &vref) && vref < num_objs) {
		size_t ap = (size_t)read_be_uint(body + off_table + vref * off_sz, off_sz);
		if (ap < off_table) {
			uint8_t am = body[ap++];
			size_t acnt = 0;
			if ((am & 0xF0) == 0xA0 && bplist_read_len(body, (size_t)off_table, &ap, am & 0x0F, &acnt) && acnt >= 1 &&
				ap + ref_sz <= off_table) {
				uint64_t sref = read_be_uint(body + ap, ref_sz);
				if (bplist_dict_find_ref(body, off_table, off_sz, ref_sz, num_objs, sref, "dataPort", &vref) &&
					bplist_read_uint_ref(body, off_table, off_sz, num_objs, vref, &val)) {
					ports->data_port = (uint16_t)val;
				}
				if (bplist_dict_find_ref(body, off_table, off_sz, ref_sz, num_objs, sref, "controlPort", &vref) &&
					bplist_read_uint_ref(body, off_table, off_sz, num_objs, vref, &val)) {
					ports->control_port = (uint16_t)val;
				}
			}
		}
	}
	return ports->event_port || ports->timing_port || ports->data_port || ports->control_port;
}

typedef struct {
	uint8_t *out;
	size_t cap;
	size_t byte_pos;
	uint8_t bit_pos; // 0..7 bits used in current byte
} bitw_t;

static void bitw_put(bitw_t *bw, uint32_t val, int nbits) {
	for (int i = nbits - 1; i >= 0; i--) {
		if (bw->byte_pos >= bw->cap) {
			return;
		}
		if (bw->bit_pos == 0) {
			bw->out[bw->byte_pos] = 0;
		}
		if ((val >> i) & 1u) {
			bw->out[bw->byte_pos] |= (uint8_t)(1u << (7 - bw->bit_pos));
		}
		bw->bit_pos++;
		if (bw->bit_pos == 8) {
			bw->bit_pos = 0;
			bw->byte_pos++;
		}
	}
}

size_t airplay_pack_alac_verbatim(const int16_t *pcm_stereo, int nframes, uint8_t *out, size_t cap) {
	if (!pcm_stereo || nframes <= 0 || nframes > 352 || !out) {
		return 0;
	}
	bool has_size = (nframes != 352);
	size_t need = (size_t)((23 + (has_size ? 32 : 0) + nframes * 32 + 3 + 7) / 8);
	if (cap < need) {
		return 0;
	}
	bitw_t bw = {.out = out, .cap = cap, .byte_pos = 0, .bit_pos = 0};
	bitw_put(&bw, 1, 3);              // ID_CPE (stereo)
	bitw_put(&bw, 0, 4);              // element instance tag
	bitw_put(&bw, 0, 12);             // unused
	bitw_put(&bw, has_size ? 1 : 0, 1);
	bitw_put(&bw, 0, 2);              // uncompressed_bytes = 0
	bitw_put(&bw, 1, 1);              // isnotcompressed = 1 (verbatim)
	if (has_size) {
		bitw_put(&bw, (uint32_t)nframes, 32);
	}
	for (int i = 0; i < nframes; i++) {
		bitw_put(&bw, (uint16_t)pcm_stereo[i * 2], 16);
		bitw_put(&bw, (uint16_t)pcm_stereo[i * 2 + 1], 16);
	}
	bitw_put(&bw, 7, 3); // ID_END
	return bw.byte_pos + (bw.bit_pos ? 1 : 0);
}

size_t airplay_build_rtp_packet(const uint8_t shk[32], uint16_t seq, uint32_t rtp_ts, uint32_t ssrc, bool marker,
								uint64_t nonce_ctr, const uint8_t *payload, size_t payload_len, uint8_t *out,
								size_t cap) {
	if (!shk || !payload || !out || cap < 12 + payload_len + 16 + 8) {
		return 0;
	}
	out[0] = 0x80;
	out[1] = marker ? 0xE0 : 0x60; // PT=96, optional marker bit
	out[2] = (uint8_t)(seq >> 8);
	out[3] = (uint8_t)(seq & 0xFF);
	out[4] = (uint8_t)(rtp_ts >> 24);
	out[5] = (uint8_t)(rtp_ts >> 16);
	out[6] = (uint8_t)(rtp_ts >> 8);
	out[7] = (uint8_t)(rtp_ts & 0xFF);
	out[8] = (uint8_t)(ssrc >> 24);
	out[9] = (uint8_t)(ssrc >> 16);
	out[10] = (uint8_t)(ssrc >> 8);
	out[11] = (uint8_t)(ssrc & 0xFF);

	uint8_t nonce[12];
	make_hap_nonce(nonce_ctr, nonce);
	ap_chacha20_poly1305_encrypt(shk, nonce, out + 4, 8, payload, payload_len, out + 12, out + 12 + payload_len);
	memcpy(out + 12 + payload_len + 16, nonce + 4, 8);
	return 12 + payload_len + 16 + 8;
}

void airplay_build_rtcp_sync(bool first, uint32_t rtp_now_minus_lat, uint32_t rtp_next, uint8_t out[20]) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint32_t ntp_sec = (uint32_t)((uint64_t)ts.tv_sec + 2208988800ULL);
	uint32_t ntp_frac = (uint32_t)(((uint64_t)ts.tv_nsec << 32) / 1000000000ULL);

	out[0] = first ? 0x90 : 0x80;
	out[1] = 0xD4; // PT = 212 (Sync)
	out[2] = 0x00;
	out[3] = 0x07;
	out[4] = (uint8_t)(rtp_now_minus_lat >> 24);
	out[5] = (uint8_t)(rtp_now_minus_lat >> 16);
	out[6] = (uint8_t)(rtp_now_minus_lat >> 8);
	out[7] = (uint8_t)(rtp_now_minus_lat & 0xFF);
	out[8] = (uint8_t)(ntp_sec >> 24);
	out[9] = (uint8_t)(ntp_sec >> 16);
	out[10] = (uint8_t)(ntp_sec >> 8);
	out[11] = (uint8_t)(ntp_sec & 0xFF);
	out[12] = (uint8_t)(ntp_frac >> 24);
	out[13] = (uint8_t)(ntp_frac >> 16);
	out[14] = (uint8_t)(ntp_frac >> 8);
	out[15] = (uint8_t)(ntp_frac & 0xFF);
	out[16] = (uint8_t)(rtp_next >> 24);
	out[17] = (uint8_t)(rtp_next >> 16);
	out[18] = (uint8_t)(rtp_next >> 8);
	out[19] = (uint8_t)(rtp_next & 0xFF);
}

static bool dmap_append(uint8_t *buf, size_t cap, size_t *pos, const char tag[4], const void *val, size_t len) {
	if (*pos + 8 + len > cap) {
		return false;
	}
	memcpy(buf + *pos, tag, 4);
	uint32_t l = (uint32_t)len;
	buf[*pos + 4] = (uint8_t)(l >> 24);
	buf[*pos + 5] = (uint8_t)(l >> 16);
	buf[*pos + 6] = (uint8_t)(l >> 8);
	buf[*pos + 7] = (uint8_t)(l & 0xFF);
	*pos += 8;
	if (len > 0 && val) {
		memcpy(buf + *pos, val, len);
		*pos += len;
	}
	return true;
}

size_t airplay_build_dmap_metadata(const char *title, const char *artist, const char *album, uint32_t duration_ms,
								   uint8_t *out, size_t cap) {
	if (!out || cap < 32) {
		return 0;
	}
	// Reserve 8 bytes for outer `mlit` container header.
	size_t pos = 8;
	uint8_t mikd = 2; // music item
	uint8_t asdk = 0;
	if (!dmap_append(out, cap, &pos, "mikd", &mikd, 1)) {
		return 0;
	}
	if (title && title[0]) {
		if (!dmap_append(out, cap, &pos, "minm", title, strlen(title))) {
			return 0;
		}
	}
	if (artist && artist[0]) {
		if (!dmap_append(out, cap, &pos, "asar", artist, strlen(artist))) {
			return 0;
		}
	}
	if (album && album[0]) {
		if (!dmap_append(out, cap, &pos, "asal", album, strlen(album))) {
			return 0;
		}
	}
	if (!dmap_append(out, cap, &pos, "asdk", &asdk, 1)) {
		return 0;
	}
	if (duration_ms > 0) {
		uint8_t ms[4] = {
			(uint8_t)(duration_ms >> 24),
			(uint8_t)(duration_ms >> 16),
			(uint8_t)(duration_ms >> 8),
			(uint8_t)(duration_ms & 0xFF),
		};
		if (!dmap_append(out, cap, &pos, "astm", ms, 4)) {
			return 0;
		}
	}

	uint32_t inner = (uint32_t)(pos - 8);
	memcpy(out, "mlit", 4);
	out[4] = (uint8_t)(inner >> 24);
	out[5] = (uint8_t)(inner >> 16);
	out[6] = (uint8_t)(inner >> 8);
	out[7] = (uint8_t)(inner & 0xFF);
	return pos;
}

bool airplay_handle_incoming_event(airplay_conn_t *c, char *path_out, size_t path_cap, uint8_t **body_out,
								   size_t *body_len_out) {
	if (path_out && path_cap > 0) {
		path_out[0] = '\0';
	}
	if (body_out) {
		*body_out = NULL;
	}
	if (body_len_out) {
		*body_len_out = 0;
	}
	if (!c || c->fd < 0) {
		return false;
	}
	char line[512];
	if (!conn_read_line(c, line, sizeof(line))) {
		return false;
	}
	// Request line: "<METHOD> <PATH> <PROTO>"
	char m[24] = "", p[256] = "";
	if (sscanf(line, "%23s %255s", m, p) == 2 && path_out && path_cap > 0) {
		snprintf(path_out, path_cap, "%.*s", (int)path_cap - 1, p);
	}
	long long clen = 0;
	char cseq[32] = "";
	for (;;) {
		if (!conn_read_line(c, line, sizeof(line))) {
			return false;
		}
		if (line[0] == '\0') {
			break;
		}
		if (strncasecmp(line, "Content-Length:", 15) == 0) {
			clen = strtoll(line + 15, NULL, 10);
		} else if (strncasecmp(line, "CSeq:", 5) == 0) {
			const char *v = line + 5;
			while (*v == ' ' || *v == '\t') {
				v++;
			}
			snprintf(cseq, sizeof(cseq), "%.*s", (int)sizeof(cseq) - 1, v);
		}
	}
	uint8_t *body = NULL;
	if (clen > 0 && clen < 262144) {
		body = malloc((size_t)clen + 1);
		if (!body) {
			return false;
		}
		if (!conn_read_exact(c, body, (size_t)clen)) {
			free(body);
			return false;
		}
		body[clen] = '\0';
	}
	char ack[128];
	int al;
	if (cseq[0]) {
		al = snprintf(ack, sizeof(ack), "RTSP/1.0 200 OK\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n", cseq);
	} else {
		al = snprintf(ack, sizeof(ack), "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
	}
	bool sent = (al > 0) && conn_send(c, (const uint8_t *)ack, (size_t)al);
	if (body_out) {
		*body_out = body;
		if (body_len_out) {
			*body_len_out = (size_t)(clen > 0 ? clen : 0);
		}
	} else {
		free(body);
	}
	return sent;
}
