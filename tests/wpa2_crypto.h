/*
 * The crypto of the tests, written for them and not called from the cores: SHA-1 (RFC 3174),
 * HMAC-SHA1 (RFC 2104), AES-128 encryption (FIPS-197) and the AES key wrap (RFC 3394
 * 2.2.1).  The WPA2 supplicant core only decrypts; the authenticators of the tests wrap the
 * GTK, so they encrypt.  Shared by tests/wpa2_host.c and tests/cyw43455_host.c so that the
 * access point of the CYW43455 fake runs the handshake with the same independent crypto.
 *
 * A bug in a core's AES or HMAC would cancel itself out in a test that used the core's
 * functions for both sides; these are deliberately separate implementations.
 */

#ifndef TESTS_WPA2_CRYPTO_H
#define TESTS_WPA2_CRYPTO_H

#include <stdint.h>
#include <string.h>

/* SHA-1, written for this test from RFC 3174. */
struct test_sha1 {
	uint32_t h[5];
	uint8_t buf[64];
	uint64_t total;
	uint32_t fill;
};

static inline uint32_t t_rotl(uint32_t v, unsigned s)
{
	return (v << s) | (v >> (32u - s));
}

static inline void t_sha1_block(struct test_sha1 *st, const uint8_t *block)
{
	uint32_t w[80], a, b, c, d, e;

	for (unsigned i = 0; i < 16u; i++) {
		w[i] = ((uint32_t)block[i * 4u] << 24) | ((uint32_t)block[i * 4u + 1u] << 16) |
		       ((uint32_t)block[i * 4u + 2u] << 8) | (uint32_t)block[i * 4u + 3u];
	}
	for (unsigned i = 16; i < 80u; i++) {
		w[i] = t_rotl(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1);
	}
	a = st->h[0]; b = st->h[1]; c = st->h[2]; d = st->h[3]; e = st->h[4];
	for (unsigned i = 0; i < 80u; i++) {
		uint32_t f, k, t;

		if (i < 20u) { f = (b & c) | ((~b) & d); k = 0x5a827999u; }
		else if (i < 40u) { f = b ^ c ^ d; k = 0x6ed9eba1u; }
		else if (i < 60u) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdcu; }
		else { f = b ^ c ^ d; k = 0xca62c1d6u; }
		t = t_rotl(a, 5) + f + e + k + w[i];
		e = d; d = c; c = t_rotl(b, 30); b = a; a = t;
	}
	st->h[0] += a; st->h[1] += b; st->h[2] += c; st->h[3] += d; st->h[4] += e;
}

static inline void t_sha1_init(struct test_sha1 *st)
{
	st->h[0] = 0x67452301u; st->h[1] = 0xefcdab89u; st->h[2] = 0x98badcfeu;
	st->h[3] = 0x10325476u; st->h[4] = 0xc3d2e1f0u;
	st->total = 0; st->fill = 0;
}

static inline void t_sha1_update(struct test_sha1 *st, const uint8_t *data, uint32_t len)
{
	st->total += len;
	while (len != 0u) {
		uint32_t take = 64u - st->fill;

		if (take > len) take = len;
		memcpy(st->buf + st->fill, data, take);
		st->fill += take; data += take; len -= take;
		if (st->fill == 64u) { t_sha1_block(st, st->buf); st->fill = 0; }
	}
}

static inline void t_sha1_final(struct test_sha1 *st, uint8_t out[20])
{
	uint64_t bits = st->total * 8u;
	uint8_t pad = 0x80u, zero = 0;

	t_sha1_update(st, &pad, 1);
	while (st->fill != 56u) t_sha1_update(st, &zero, 1);
	{
		uint8_t lb[8];

		for (unsigned i = 0; i < 8u; i++) lb[i] = (uint8_t)(bits >> (56u - i * 8u));
		t_sha1_update(st, lb, 8);
	}
	for (unsigned i = 0; i < 5u; i++) {
		out[i * 4u] = (uint8_t)(st->h[i] >> 24);
		out[i * 4u + 1u] = (uint8_t)(st->h[i] >> 16);
		out[i * 4u + 2u] = (uint8_t)(st->h[i] >> 8);
		out[i * 4u + 3u] = (uint8_t)(st->h[i]);
	}
}

static inline void t_sha1(const uint8_t *data, uint32_t len, uint8_t out[20])
{
	struct test_sha1 st;

	t_sha1_init(&st);
	t_sha1_update(&st, data, len);
	t_sha1_final(&st, out);
}

/* HMAC-SHA1, written for this test from RFC 2104. */
static inline void t_hmac_sha1(const uint8_t *key, uint32_t key_len, const uint8_t *data,
			uint32_t data_len, uint8_t out[20])
{
	uint8_t kblock[64] = {0};
	uint8_t ipad[64], opad[64], inner[20];
	struct test_sha1 st;

	if (key_len > 64u) {
		t_sha1(key, key_len, kblock);
	} else {
		memcpy(kblock, key, key_len);
	}
	for (unsigned i = 0; i < 64u; i++) {
		ipad[i] = (uint8_t)(kblock[i] ^ 0x36u);
		opad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
	}
	t_sha1_init(&st);
	t_sha1_update(&st, ipad, 64u);
	t_sha1_update(&st, data, data_len);
	t_sha1_final(&st, inner);
	t_sha1_init(&st);
	t_sha1_update(&st, opad, 64u);
	t_sha1_update(&st, inner, 20u);
	t_sha1_final(&st, out);
}

/* AES-128 encryption, written for this test from FIPS-197 (the core only decrypts; the
 * authenticator wraps the GTK, so it encrypts). */
static const uint8_t t_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static inline uint8_t t_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

static inline uint8_t t_gmul(uint8_t a, uint8_t b)
{
	uint8_t r = 0;

	while (b) {
		if (b & 1u) r ^= a;
		a = t_xtime(a);
		b >>= 1;
	}
	return r;
}

static inline void t_aes128_encrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	uint8_t rk[176];
	uint8_t s[16], t[16];
	uint8_t rcon = 0x01u;

	memcpy(rk, key, 16u);
	for (unsigned i = 4u; i < 44u; i++) {
		uint8_t tt[4] = {rk[4u * (i - 1u)], rk[4u * (i - 1u) + 1u],
				 rk[4u * (i - 1u) + 2u], rk[4u * (i - 1u) + 3u]};

		if ((i & 3u) == 0u) {
			uint8_t t0 = tt[0];

			tt[0] = (uint8_t)(t_sbox[tt[1]] ^ rcon);
			tt[1] = t_sbox[tt[2]];
			tt[2] = t_sbox[tt[3]];
			tt[3] = t_sbox[t0];
			rcon = t_xtime(rcon);
		}
		for (unsigned j = 0; j < 4u; j++) {
			rk[4u * i + j] = (uint8_t)(rk[4u * (i - 4u) + j] ^ tt[j]);
		}
	}
	for (unsigned i = 0; i < 16u; i++) s[i] = (uint8_t)(in[i] ^ rk[i]);
	for (unsigned r = 1; r <= 10u; r++) {
		for (unsigned i = 0; i < 16u; i++) s[i] = t_sbox[s[i]];
		/* shift rows: row r moves left by r */
		for (unsigned row = 1; row < 4u; row++) {
			uint8_t tmp[4];

			for (unsigned c = 0; c < 4u; c++) tmp[c] = s[4u * c + row];
			for (unsigned c = 0; c < 4u; c++) s[4u * c + row] = tmp[(c + row) & 3u];
		}
		if (r != 10u) {
			for (unsigned c = 0; c < 4u; c++) {
				uint8_t a0 = s[4u * c], a1 = s[4u * c + 1u],
					a2 = s[4u * c + 2u], a3 = s[4u * c + 3u];

				t[4u * c] = (uint8_t)(t_gmul(a0, 2) ^ t_gmul(a1, 3) ^ a2 ^ a3);
				t[4u * c + 1u] = (uint8_t)(a0 ^ t_gmul(a1, 2) ^ t_gmul(a2, 3) ^ a3);
				t[4u * c + 2u] = (uint8_t)(a0 ^ a1 ^ t_gmul(a2, 2) ^ t_gmul(a3, 3));
				t[4u * c + 3u] = (uint8_t)(t_gmul(a0, 3) ^ a1 ^ a2 ^ t_gmul(a3, 2));
			}
			memcpy(s, t, 16u);
		}
		for (unsigned i = 0; i < 16u; i++) s[i] = (uint8_t)(s[i] ^ rk[16u * r + i]);
	}
	memcpy(out, s, 16u);
}

/* The AES key wrap of RFC 3394 §2.2.1 (the authenticator wraps the GTK KDE with the KEK). */
static inline uint32_t t_key_wrap(const uint8_t kek[16], const uint8_t *plain, uint32_t plain_len,
			   uint8_t *cipher, uint32_t cipher_cap)
{
	uint8_t a[8];
	uint32_t n = plain_len / 8u;
	uint8_t block[16], enc[16];

	if (plain_len < 16u || (plain_len & 7u) != 0u || n < 2u) {
		return 0;
	}
	if (8u + plain_len > cipher_cap) {
		return 0;
	}
	memset(a, 0xa6, 8u);
	memcpy(cipher + 8u, plain, plain_len);
	for (unsigned j = 0; j <= 5u; j++) {
		for (uint32_t i = 1; i <= n; i++) {
			uint64_t t = (uint64_t)n * j + i;

			memcpy(block, a, 8u);
			memcpy(block + 8u, cipher + i * 8u, 8u);
			t_aes128_encrypt(kek, block, enc);
			memcpy(a, enc, 8u);
			for (unsigned b = 0; b < 8u; b++) {
				a[7u - b] ^= (uint8_t)((t >> (b * 8u)) & 0xffu);
			}
			memcpy(cipher + i * 8u, enc + 8u, 8u);
		}
	}
	memcpy(cipher, a, 8u);
	return 8u + plain_len;
}


#endif /* TESTS_WPA2_CRYPTO_H */
