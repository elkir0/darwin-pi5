/*
 * The WPA2-PSK supplicant of the CYW43455 driver, for CCMP: the core.
 *
 * See dtv_wpa2.h for the contract and the sources.  This file holds the crypto (SHA-1,
 * HMAC-SHA1, the PRF, AES-128 decryption, the RFC 3394 key unwrap) and the two handshakes (the
 * four-way, M1 to M4, and the group, G1 and G2) as a pure state machine: process() takes one
 * Ethernet frame and answers what the caller should do with it.  It sends nothing and installs
 * nothing itself; the station (dtv_cyw43455.c) does, with the reply and the key of the result.
 *
 * Taken from Project Malum, commit 95b707d (malum-kext/wifi_native_wpa2.cpp and .hpp, MIT, and
 * through it from Pectin, github.com/Cosmo/pectin 60541f9, "ported with permission", MIT):
 * the frame's offsets and the Key Information bits, the PRF's layout, the unwrap's loop, the
 * message types by their bits, the AES sbox.  What was changed: C11 over a struct instead of a
 * C++ class; SNonce from the ops' random source, not HMAC(PMK, a clock) as M/'s arm does; the
 * M3's RSN IE compared with the beacon's (M/ sends it in M2 and never checks it back); the
 * key ids of ours, so that a retransmitted M3 is answered without installing again (M/
 * installs on every M3); the MICs compared in constant time; every length checked before a
 * byte is read.
 *
 * A frame given to process() is hostile input.  No passphrase, PMK, key, nonce or SSID ever
 * reaches a log line: this file does not log at all.
 */

#include "dtv_wpa2.h"

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#error "dtv_wpa2: the protocol structures are little-endian, and this core writes them as such"
#endif

/* ---- Small helpers ------------------------------------------------------------------------- */

static inline uint16_t net_u16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void store_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xffu);
}

static inline void store_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)((v >> 16) & 0xffu);
	p[2] = (uint8_t)((v >> 8) & 0xffu);
	p[3] = (uint8_t)(v & 0xffu);
}

static inline uint32_t load_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

static void copy_b(uint8_t *dst, const uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		dst[i] = src[i];
	}
}

static void zero_b(uint8_t *dst, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		dst[i] = 0;
	}
}

/* Wipes a secret so that the compiler cannot remove the writes (M/ erase_secret). */
static void wipe(void *ptr, uint32_t n)
{
	volatile uint8_t *p = (volatile uint8_t *)ptr;

	while (n-- != 0u) {
		*p++ = 0;
	}
}

static int cmp_b(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (a[i] != b[i]) {
			return a[i] < b[i] ? -1 : 1;
		}
	}
	return 0;
}

static bool same_b(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	return cmp_b(a, b, n) == 0;
}

/* Constant-time equality: the MIC is a secret's fingerprint, and a comparison that stops at
 * the first difference leaks how much of it matched (M/ ct_equal). */
static bool ct_equal(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	uint8_t diff = 0;

	for (uint32_t i = 0; i < n; i++) {
		diff |= (uint8_t)(a[i] ^ b[i]);
	}
	return diff == 0u;
}

static inline uint32_t rotl32(uint32_t v, unsigned s)
{
	return (v << s) | (v >> (32u - s));
}

/* ---- SHA-1 (RFC 3174) ---------------------------------------------------------------------- */

struct sha1_state {
	uint32_t h[5];
	uint8_t buf[64];
	uint64_t total;
	uint32_t fill;
};

static void sha1_compress(struct sha1_state *st, const uint8_t block[64])
{
	uint32_t w[80];
	uint32_t a, b, c, d, e;

	for (unsigned i = 0; i < 16u; i++) {
		w[i] = load_be32(block + i * 4u);
	}
	for (unsigned i = 16; i < 80u; i++) {
		w[i] = rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1);
	}
	a = st->h[0];
	b = st->h[1];
	c = st->h[2];
	d = st->h[3];
	e = st->h[4];
	for (unsigned i = 0; i < 80u; i++) {
		uint32_t f, k, t;

		if (i < 20u) {
			f = (b & c) | ((~b) & d);
			k = 0x5a827999u;
		} else if (i < 40u) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1u;
		} else if (i < 60u) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdcu;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6u;
		}
		t = rotl32(a, 5) + f + e + k + w[i];
		e = d;
		d = c;
		c = rotl32(b, 30);
		b = a;
		a = t;
	}
	st->h[0] += a;
	st->h[1] += b;
	st->h[2] += c;
	st->h[3] += d;
	st->h[4] += e;
	wipe(w, sizeof(w));
}

static void sha1_init(struct sha1_state *st)
{
	st->h[0] = 0x67452301u;
	st->h[1] = 0xefcdab89u;
	st->h[2] = 0x98badcfeu;
	st->h[3] = 0x10325476u;
	st->h[4] = 0xc3d2e1f0u;
	st->total = 0;
	st->fill = 0;
}

static void sha1_update(struct sha1_state *st, const uint8_t *data, uint32_t len)
{
	uint32_t off = 0;

	st->total += len;
	if (st->fill != 0u) {
		uint32_t take = 64u - st->fill;

		if (take > len) {
			take = len;
		}
		copy_b(st->buf + st->fill, data, take);
		st->fill += take;
		off += take;
		if (st->fill == 64u) {
			sha1_compress(st, st->buf);
			st->fill = 0;
		}
	}
	while (off + 64u <= len) {
		sha1_compress(st, data + off);
		off += 64u;
	}
	if (off < len) {
		st->fill = len - off;
		copy_b(st->buf, data + off, st->fill);
	}
}

static void sha1_finish(struct sha1_state *st, uint8_t out[20])
{
	uint64_t bits = st->total * 8u;
	uint8_t pad = 0x80u;
	uint8_t zero = 0;
	uint8_t len_be[8];

	sha1_update(st, &pad, 1);
	while (st->fill != 56u) {
		sha1_update(st, &zero, 1);
	}
	store_be32(len_be, (uint32_t)(bits >> 32));
	store_be32(len_be + 4, (uint32_t)(bits & 0xffffffffu));
	sha1_update(st, len_be, 8);
	for (unsigned i = 0; i < 5u; i++) {
		store_be32(out + i * 4u, st->h[i]);
	}
	wipe(st, sizeof(*st));
}

void dtv_wpa2_sha1(const uint8_t *data, uint32_t len, uint8_t out[20])
{
	struct sha1_state st;

	sha1_init(&st);
	sha1_update(&st, data, len);
	sha1_finish(&st, out);
}

/* ---- HMAC-SHA1 (RFC 2104) ------------------------------------------------------------------ */

void dtv_wpa2_hmac_sha1(const uint8_t *key, uint32_t key_len, const uint8_t *data, uint32_t len,
			uint8_t out[20])
{
	uint8_t kblock[64];
	uint8_t pad[64];
	uint8_t inner_hash[20];
	struct sha1_state inner, outer;

	zero_b(kblock, sizeof(kblock));
	if (key_len > 64u) {
		dtv_wpa2_sha1(key, key_len, kblock);
	} else {
		copy_b(kblock, key, key_len);
	}
	for (uint32_t i = 0; i < 64u; i++) {
		pad[i] = (uint8_t)(kblock[i] ^ 0x36u);
	}
	sha1_init(&inner);
	sha1_update(&inner, pad, 64u);
	sha1_update(&inner, data, len);
	sha1_finish(&inner, inner_hash);
	for (uint32_t i = 0; i < 64u; i++) {
		pad[i] = (uint8_t)(kblock[i] ^ 0x5cu);
	}
	sha1_init(&outer);
	sha1_update(&outer, pad, 64u);
	sha1_update(&outer, inner_hash, 20u);
	sha1_finish(&outer, out);
	wipe(kblock, sizeof(kblock));
	wipe(pad, sizeof(pad));
	wipe(inner_hash, sizeof(inner_hash));
}

/* ---- The PRF of IEEE 802.11-2020 §12.7 ------------------------------------------------------ */

/*
 * PRF-384: the pairwise transient key of a PMK, the two addresses and the two nonces.  The
 * label is "Pairwise key expansion" with its NUL (23 bytes); the data is min(AA,SPA) ||
 * max(AA,SPA) || min(ANonce,SNonce) || max(ANonce,SNonce) (76 bytes); a counter byte follows
 * (M/ derive_ptk, "IEEE 802.11i PRF-384").  Three HMAC-SHA1 blocks give 20+20+8 = 48 bytes:
 * KCK (16) || KEK (16) || TK (16).
 */
void dtv_wpa2_ptk(const uint8_t pmk[DTV_WPA2_PMK_BYTES], const uint8_t aa[6], const uint8_t spa[6],
		  const uint8_t anonce[DTV_WPA2_NONCE_BYTES], const uint8_t snonce[DTV_WPA2_NONCE_BYTES],
		  uint8_t ptk[DTV_WPA2_PTK_BYTES])
{
	static const uint8_t k_label[] = "Pairwise key expansion"; /* 22 chars + NUL = 23 */
	uint8_t msg[23u + 76u + 1u];
	uint8_t block[20];
	bool aa_first = cmp_b(aa, spa, 6) < 0;
	bool an_first = cmp_b(anonce, snonce, DTV_WPA2_NONCE_BYTES) < 0;

	copy_b(msg, k_label, 23u);
	copy_b(msg + 23u, aa_first ? aa : spa, 6u);
	copy_b(msg + 29u, aa_first ? spa : aa, 6u);
	copy_b(msg + 35u, an_first ? anonce : snonce, DTV_WPA2_NONCE_BYTES);
	copy_b(msg + 67u, an_first ? snonce : anonce, DTV_WPA2_NONCE_BYTES);
	for (uint8_t i = 0; i < 3u; i++) {
		uint32_t take = i == 2u ? 8u : 20u;

		msg[99] = i;
		dtv_wpa2_hmac_sha1(pmk, DTV_WPA2_PMK_BYTES, msg, sizeof(msg), block);
		copy_b(ptk + (uint32_t)i * 20u, block, take);
	}
	wipe(block, sizeof(block));
	wipe(msg, sizeof(msg));
}

/* ---- AES-128 decryption (FIPS-197) ---------------------------------------------------------- */

/* The sbox of FIPS-197 Figure 7 (M/ kAesSbox). */
static const uint8_t k_aes_sbox[256] = {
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

static uint8_t aes_inv_sbox(uint8_t v)
{
	for (unsigned i = 0; i < 256u; i++) {
		if (k_aes_sbox[i] == v) {
			return (uint8_t)i;
		}
	}
	return 0; /* unreachable: the sbox is a permutation */
}

static inline uint8_t aes_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80u) != 0u ? 0x1bu : 0x00u));
}

static uint8_t aes_gmul(uint8_t a, uint8_t b)
{
	uint8_t r = 0;

	while (b != 0u) {
		if ((b & 1u) != 0u) {
			r ^= a;
		}
		a = aes_xtime(a);
		b >>= 1;
	}
	return r;
}

/*
 * AES-128 block decryption (FIPS-197 §5.3): the key expansion, then the ten rounds backwards
 * (the inverse sbox and shift rows, the round key, the inverse mix columns but the last).
 * Only decryption is needed: the key unwrap of RFC 3394 decrypts.  The round keys are wiped
 * before the return (M/ aes128_decrypt_block).
 */
bool dtv_wpa2_aes128_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
	uint8_t rk[176];
	uint8_t s[16], t[16];
	uint8_t rcon = 0x01u;

	if (key == NULL || in == NULL || out == NULL) {
		return false;
	}
	copy_b(rk, key, 16u);
	for (unsigned i = 4u; i < 44u; i++) {
		uint8_t tt[4] = {rk[4u * (i - 1u)], rk[4u * (i - 1u) + 1u], rk[4u * (i - 1u) + 2u],
				 rk[4u * (i - 1u) + 3u]};

		if ((i & 3u) == 0u) {
			uint8_t t0 = tt[0];

			tt[0] = (uint8_t)(k_aes_sbox[tt[1]] ^ rcon);
			tt[1] = k_aes_sbox[tt[2]];
			tt[2] = k_aes_sbox[tt[3]];
			tt[3] = k_aes_sbox[t0];
			rcon = aes_xtime(rcon);
		}
		for (unsigned j = 0; j < 4u; j++) {
			rk[4u * i + j] = (uint8_t)(rk[4u * (i - 4u) + j] ^ tt[j]);
		}
	}
	for (unsigned i = 0; i < 16u; i++) {
		s[i] = (uint8_t)(in[i] ^ rk[160u + i]);
	}
	for (unsigned r = 10u; r-- > 0u;) {
		for (unsigned c = 0; c < 4u; c++) {
			for (unsigned row = 0; row < 4u; row++) {
				t[4u * ((c + row) & 3u) + row] = aes_inv_sbox(s[4u * c + row]);
			}
		}
		for (unsigned i = 0; i < 16u; i++) {
			t[i] = (uint8_t)(t[i] ^ rk[16u * r + i]);
		}
		if (r != 0u) {
			for (unsigned c = 0; c < 4u; c++) {
				uint8_t a0 = t[4u * c], a1 = t[4u * c + 1u], a2 = t[4u * c + 2u],
					a3 = t[4u * c + 3u];

				t[4u * c] = (uint8_t)(aes_gmul(a0, 14) ^ aes_gmul(a1, 11) ^
						      aes_gmul(a2, 13) ^ aes_gmul(a3, 9));
				t[4u * c + 1u] = (uint8_t)(aes_gmul(a0, 9) ^ aes_gmul(a1, 14) ^
							   aes_gmul(a2, 11) ^ aes_gmul(a3, 13));
				t[4u * c + 2u] = (uint8_t)(aes_gmul(a0, 13) ^ aes_gmul(a1, 9) ^
							   aes_gmul(a2, 14) ^ aes_gmul(a3, 11));
				t[4u * c + 3u] = (uint8_t)(aes_gmul(a0, 11) ^ aes_gmul(a1, 13) ^
							   aes_gmul(a2, 9) ^ aes_gmul(a3, 14));
			}
		}
		copy_b(s, t, 16u);
	}
	copy_b(out, s, 16u);
	wipe(rk, sizeof(rk));
	wipe(s, sizeof(s));
	wipe(t, sizeof(t));
	return true;
}

/* ---- The AES key unwrap of RFC 3394 ---------------------------------------------------------- */

/*
 * The unwrap of RFC 3394 §2.2.2: six rounds backwards, each XORing the 64-bit block counter
 * t = n*j + i into the A register before the decryption; the integrity check is the A6
 * initial value (M/ aes_key_unwrap).  cipher_len is a multiple of 8, 24 at least (n >= 2) and
 * 256 at most (the KDE buffer of the caller); plain_cap bounds the output.
 */
bool dtv_wpa2_key_unwrap(const uint8_t kek[16], const uint8_t *cipher, uint32_t cipher_len,
			 uint8_t *plain, uint32_t plain_cap, uint32_t *plain_len)
{
	uint8_t a[8];
	uint8_t block[16], dec[16];
	uint32_t n;

	if (kek == NULL || cipher == NULL || plain == NULL || plain_len == NULL ||
	    cipher_len < 24u || (cipher_len & 7u) != 0u || cipher_len > DTV_WPA2_KDE_MAX) {
		return false;
	}
	n = cipher_len / 8u - 1u;
	if (n * 8u > plain_cap) {
		return false;
	}
	copy_b(a, cipher, 8u);
	copy_b(plain, cipher + 8u, n * 8u);
	for (int j = 5; j >= 0; j--) {
		for (uint32_t i = n; i >= 1u; i--) {
			uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;

			copy_b(block, a, 8u);
			for (unsigned b = 0; b < 8u; b++) {
				block[7u - b] ^= (uint8_t)((t >> (b * 8u)) & 0xffu);
			}
			copy_b(block + 8u, plain + (i - 1u) * 8u, 8u);
			if (!dtv_wpa2_aes128_decrypt(kek, block, dec)) {
				wipe(block, sizeof(block));
				wipe(dec, sizeof(dec));
				wipe(a, sizeof(a));
				return false;
			}
			copy_b(a, dec, 8u);
			copy_b(plain + (i - 1u) * 8u, dec + 8u, 8u);
		}
	}
	wipe(block, sizeof(block));
	wipe(dec, sizeof(dec));
	{
		uint8_t check = 0;

		for (unsigned b = 0; b < 8u; b++) {
			check |= (uint8_t)(a[b] ^ 0xa6u);
		}
		wipe(a, sizeof(a));
		if (check != 0u) {
			wipe(plain, n * 8u);
			*plain_len = 0;
			return false;
		}
	}
	*plain_len = n * 8u;
	return true;
}

/* ---- The EAPOL-Key frame -------------------------------------------------------------------- */

/*
 * The parsed EAPOL-Key frame (IEEE 802.11-2020 §11.6.6, Table 12-6; the offsets are the
 * header's, from M/ build_eapol_reply and process_eapol).  Every field points into the frame;
 * nothing is copied until a length has checked.
 */
struct eapol_key {
	const uint8_t *frame;
	uint32_t len;
	uint8_t version;	   /* the EAPOL version, answered in kind */
	uint16_t body_len;	   /* the EAPOL body length (be16 at offset 16) */
	uint16_t key_info;	   /* the Key Information (be16 at offset 19) */
	const uint8_t *replay;	   /* 8 bytes at offset 23 */
	const uint8_t *nonce;	   /* 32 bytes at offset 31 */
	const uint8_t *rsc;	   /* 8 bytes at offset 79 */
	const uint8_t *mic;	   /* 16 bytes at offset 95 */
	const uint8_t *key_data;   /* at offset 113 */
	uint16_t key_data_len;	   /* be16 at offset 111 */
	bool pairwise, install, ack, mic_set, secure, encrypted;
	unsigned desc_ver;
};

/*
 * Parses one Ethernet frame as an EAPOL-Key frame.  Answers false when the frame is not ours
 * (not EAPOL, not an EAPOL-Key, not descriptor type 2, a length that does not fit): the caller
 * drops it.  Every length is checked before the field it bounds is read.
 */
static bool eapol_parse(const uint8_t *frame, uint32_t len, const uint8_t aa[6],
			struct eapol_key *out)
{
	uint32_t need;

	if (frame == NULL || len < DTV_WPA2_OFF_KEY_DATA) {
		return false;
	}
	if (net_u16(frame + 12) != DTV_WPA2_ETH_TYPE_EAPOL) {
		return false;
	}
	/* The frame must come from the authenticator we armed with (M/ "Enforce peer BSSID").
	 */
	if (!same_b(frame + 6, aa, 6u)) {
		return false;
	}
	if (frame[DTV_WPA2_OFF_TYPE] != DTV_WPA2_EAPOL_TYPE_KEY) {
		return false;
	}
	out->body_len = net_u16(frame + DTV_WPA2_OFF_BODY_LEN);
	if (out->body_len < DTV_WPA2_BODY_FIXED) {
		return false;
	}
	need = DTV_WPA2_EAPOL_HDR + out->body_len;
	if (need > len - DTV_WPA2_HDR || need > DTV_WPA2_EAPOL_MAX) {
		return false;
	}
	if (frame[DTV_WPA2_OFF_DESC_TYPE] != DTV_WPA2_DESC_TYPE) {
		return false;
	}
	out->frame = frame;
	out->len = len;
	out->version = frame[DTV_WPA2_OFF_VERSION];
	out->key_info = net_u16(frame + DTV_WPA2_OFF_KEY_INFO);
	out->desc_ver = out->key_info & DTV_WPA2_KI_KEY_DESCRIPTOR_VERSION;
	if (out->desc_ver != DTV_WPA2_KI_DESC_V2) {
		return false; /* only HMAC-SHA1-128 + AES key wrap (WPA2-PSK CCMP) */
	}
	out->pairwise = (out->key_info & DTV_WPA2_KI_PAIRWISE) != 0u;
	out->install = (out->key_info & DTV_WPA2_KI_INSTALL) != 0u;
	out->ack = (out->key_info & DTV_WPA2_KI_ACK) != 0u;
	out->mic_set = (out->key_info & DTV_WPA2_KI_MIC) != 0u;
	out->secure = (out->key_info & DTV_WPA2_KI_SECURE) != 0u;
	out->encrypted = (out->key_info & DTV_WPA2_KI_ENCRYPTED) != 0u;
	out->replay = frame + DTV_WPA2_OFF_REPLAY;
	out->nonce = frame + DTV_WPA2_OFF_NONCE;
	out->rsc = frame + DTV_WPA2_OFF_RSC;
	out->mic = frame + DTV_WPA2_OFF_MIC;
	out->key_data_len = net_u16(frame + DTV_WPA2_OFF_KEY_DATA_LEN);
	if ((uint32_t)DTV_WPA2_BODY_FIXED + out->key_data_len > out->body_len) {
		return false;
	}
	out->key_data = frame + DTV_WPA2_OFF_KEY_DATA;
	return true;
}

/*
 * Builds an EAPOL-Key reply (M/ build_eapol_reply): the Ethernet header to the authenticator,
 * the EAPOL header, the fixed 95-byte body, the key data, and the MIC over the EAPOL frame
 * with the MIC field zeroed, keyed with the KCK.  Answers the total length.
 */
static uint32_t eapol_build_reply(uint8_t *out, const uint8_t aa[6], const uint8_t spa[6],
				  uint8_t eapol_ver, uint16_t key_info, const uint8_t replay[8],
				  const uint8_t *nonce, const uint8_t *key_data,
				  uint32_t key_data_len, const uint8_t kck[16])
{
	uint32_t body_len = DTV_WPA2_BODY_FIXED + key_data_len;
	uint32_t total = DTV_WPA2_HDR + DTV_WPA2_EAPOL_HDR + body_len;
	uint8_t mac[20];

	zero_b(out, total);
	copy_b(out + 0, aa, 6u);
	copy_b(out + 6, spa, 6u);
	out[12] = 0x88u;
	out[13] = 0x8eu;
	out[DTV_WPA2_OFF_VERSION] = eapol_ver != 0u ? eapol_ver : 1u;
	out[DTV_WPA2_OFF_TYPE] = DTV_WPA2_EAPOL_TYPE_KEY;
	store_be16(out + DTV_WPA2_OFF_BODY_LEN, (uint16_t)body_len);
	out[DTV_WPA2_OFF_DESC_TYPE] = DTV_WPA2_DESC_TYPE;
	store_be16(out + DTV_WPA2_OFF_KEY_INFO, key_info);
	store_be16(out + DTV_WPA2_OFF_KEY_LENGTH, 0u); /* 0 in M2/M4/G2 (M/) */
	copy_b(out + DTV_WPA2_OFF_REPLAY, replay, DTV_WPA2_REPLAY_BYTES);
	if (nonce != NULL) {
		copy_b(out + DTV_WPA2_OFF_NONCE, nonce, DTV_WPA2_NONCE_BYTES);
	}
	store_be16(out + DTV_WPA2_OFF_KEY_DATA_LEN, (uint16_t)key_data_len);
	if (key_data != NULL && key_data_len != 0u) {
		copy_b(out + DTV_WPA2_OFF_KEY_DATA, key_data, key_data_len);
	}
	/* The MIC: HMAC-SHA1 over the EAPOL frame (version to the end of the body) with the MIC
	 * field zeroed, its first 16 bytes (M/ build_eapol_reply, "hmac_sha1(kck, 16, out + 14,
	 * 4 + body_len)"). */
	dtv_wpa2_hmac_sha1(kck, 16u, out + DTV_WPA2_HDR, DTV_WPA2_EAPOL_HDR + body_len, mac);
	copy_b(out + DTV_WPA2_OFF_MIC, mac, DTV_WPA2_MIC_BYTES);
	wipe(mac, sizeof(mac));
	return total;
}

/*
 * The two things wanted of an M3's unwrapped key data, a list of elements (M/ parse_gtk_kde; IEEE
 * 802.11-2020 §11.6.2 Table 12-5): the GTK KDE (0xdd, the OUI 00:0f:ac, the type 1, the key id in
 * bits 1:0 of the sixth byte, the key) and the access point's RSN element (48).  A type 0xdd of
 * length 0 is the padding of the key wrap and ends the list.  The GTK of CCMP has 16 bytes: a KDE
 * of another length is another cipher's key and is not cut to fit.  The key id 0 is the pairwise
 * key's: a GTK that claims it is not taken.
 */
static bool gtk_kde_parse(const uint8_t *data, uint32_t len, uint8_t gtk[16], uint8_t *gtk_id)
{
	uint32_t off = 0;

	while (off + 2u <= len) {
		uint8_t tag = data[off];
		uint8_t elen = data[off + 1u];

		if (tag == DTV_WPA2_KDE_TYPE_VENDOR && elen == 0u) {
			break; /* the RFC 3394 padding sentinel */
		}
		if (off + 2u + elen > len) {
			break;
		}
		if (tag == DTV_WPA2_KDE_TYPE_VENDOR && elen == DTV_WPA2_KDE_GTK_BODY &&
		    data[off + 2u] == DTV_WPA2_KDE_GTK_OUI0 &&
		    data[off + 3u] == DTV_WPA2_KDE_GTK_OUI1 &&
		    data[off + 4u] == DTV_WPA2_KDE_GTK_OUI2 &&
		    data[off + 5u] == DTV_WPA2_KDE_GTK_TYPE && (data[off + 6u] & 0x03u) != 0u) {
			*gtk_id = (uint8_t)(data[off + 6u] & 0x03u);
			copy_b(gtk, data + off + 8u, 16u);
			return true;
		}
		off += 2u + elen;
	}
	return false;
}

/* Whether the first RSN element of the list is, byte for byte, the one the beacon had. */
static bool rsn_is_the_beacons(const struct dtv_wpa2 *s, const uint8_t *data, uint32_t len)
{
	uint32_t off = 0;

	while (off + 2u <= len) {
		uint32_t whole = 2u + (uint32_t)data[off + 1u];

		if ((data[off] == DTV_WPA2_KDE_TYPE_VENDOR && whole == 2u) || off + whole > len) {
			break;
		}
		if (data[off] == DTV_WPA2_ELEMENT_RSN) {
			return whole == s->beacon_ie_len && same_b(data + off, s->beacon_ie, whole);
		}
		off += whole;
	}
	return false;
}

/* ---- The handshakes ------------------------------------------------------------------------- */

/*
 * Verifies the MIC of an EAPOL-Key frame: HMAC-SHA1 over the EAPOL frame (version to the end
 * of the body) with the MIC field zeroed, keyed with the KCK, compared in constant time
 * (M/ process_eapol, "Verify HMAC-SHA1-128 MIC"; the comparison is ct_equal here, not
 * same_bytes).  Answers false when the MIC does not check.
 */
static bool mic_verify(const struct eapol_key *k, const uint8_t kck[16])
{
	uint8_t buf[DTV_WPA2_EAPOL_MAX];
	uint8_t expected[20];
	uint32_t eapol_bytes = DTV_WPA2_EAPOL_HDR + k->body_len;
	bool ok;

	if (eapol_bytes > sizeof(buf)) {
		return false;
	}
	copy_b(buf, k->frame + DTV_WPA2_HDR, eapol_bytes);
	zero_b(buf + (DTV_WPA2_OFF_MIC - DTV_WPA2_HDR), DTV_WPA2_MIC_BYTES);
	dtv_wpa2_hmac_sha1(kck, 16u, buf, eapol_bytes, expected);
	ok = ct_equal(expected, k->mic, DTV_WPA2_MIC_BYTES);
	wipe(expected, sizeof(expected));
	wipe(buf, sizeof(buf));
	return ok;
}

static void replay_remember(struct dtv_wpa2 *s, const uint8_t replay[8])
{
	copy_b(s->last_replay, replay, DTV_WPA2_REPLAY_BYTES);
	s->have_replay = true;
}

/* The next key index of ours: never 0, which says "install nothing". */
static uint8_t next_index(struct dtv_wpa2 *s)
{
	s->last_key_index++;
	if (s->last_key_index == 0u) {
		s->last_key_index = 1u;
	}
	return s->last_key_index;
}

/*
 * A GTK to hand out: false when it is the one handed out last, whatever message brings it and
 * whatever its counter (a key set again restarts its receive counter: the KRACK attack on the
 * group key).
 */
static bool gtk_is_new(struct dtv_wpa2 *s, const uint8_t gtk[16], uint8_t gtk_id)
{
	if (s->gtk_handed_out && ct_equal(gtk, s->gtk, DTV_WPA2_KEY_BYTES)) {
		return false;
	}
	copy_b(s->gtk, gtk, DTV_WPA2_KEY_BYTES);
	s->gtk_key_id = gtk_id;
	s->gtk_handed_out = true;
	return true;
}

/*
 * M1: pairwise, ack, no MIC, no install (M/ "Message 1 of 4-Way Handshake").  ANYONE can send one:
 * it has no MIC.  So it changes nothing of the key in use (ptk, anonce, the replay counter): what
 * it starts is kept apart (next_*) until an M3 proves that its sender knows the PMK.
 *
 * Each handshake has an SNonce of its own.  With one SNonce for the whole association, an old M1
 * played back gives the old PTK again, the old M3 checks under it, and the key in use is set a
 * second time.  An M1 sent again while its handshake is under way is answered with the same M2.
 */
static void take_m1(struct dtv_wpa2 *s, const struct eapol_key *k, struct dtv_wpa2_result *result)
{
	if (!s->handshake || !same_b(k->nonce, s->next_anonce, DTV_WPA2_NONCE_BYTES)) {
		if (s->ops->random_bytes(s->ctx, s->snonce, DTV_WPA2_NONCE_BYTES) != 0) {
			s->handshake = false;
			result->action = DTV_WPA2_NO_ENTROPY;
			return;
		}
		copy_b(s->next_anonce, k->nonce, DTV_WPA2_NONCE_BYTES);
		dtv_wpa2_ptk(s->pmk, s->aa, s->spa, s->next_anonce, s->snonce, s->next_ptk);
		s->handshake = true;
	}
	result->reply_len = eapol_build_reply(result->reply, s->aa, s->spa, k->version,
					      DTV_WPA2_KI_M2, k->replay, s->snonce, s->rsn_ie,
					      s->rsn_ie_len, s->next_ptk);
	s->rsn_fixed = true; /* an M2 carries it now: it stays this one */
	result->action = DTV_WPA2_SEND_M2;
}

static void reply_m4(struct dtv_wpa2 *s, const struct eapol_key *k, struct dtv_wpa2_result *result)
{
	result->reply_len = eapol_build_reply(result->reply, s->aa, s->spa, k->version,
					      DTV_WPA2_KI_M4, k->replay, NULL, NULL, 0u, s->ptk);
}

/*
 * M3: pairwise, ack, MIC, install (M/ "Message 3 of 4-Way Handshake").  Either the end of the
 * handshake under way, checked with its key, or the last one again, checked with the key in use:
 * that one is answered, and nothing is installed.
 */
static void take_m3(struct dtv_wpa2 *s, const struct eapol_key *k, struct dtv_wpa2_result *result)
{
	uint8_t plain[DTV_WPA2_KDE_MAX];
	uint8_t gtk[DTV_WPA2_KEY_BYTES];
	uint32_t plain_len = 0;
	uint8_t gtk_id = 0;
	bool have_gtk, same_rsn;
	int age = s->have_replay ? cmp_b(k->replay, s->last_replay, DTV_WPA2_REPLAY_BYTES) : 1;

	if (!s->handshake || !same_b(k->nonce, s->next_anonce, DTV_WPA2_NONCE_BYTES) ||
	    !mic_verify(k, s->next_ptk)) {
		if (s->ptk_handed_out && age >= 0 &&
		    same_b(k->nonce, s->anonce, DTV_WPA2_NONCE_BYTES) && mic_verify(k, s->ptk)) {
			replay_remember(s, k->replay);
			reply_m4(s, k, result);
			result->action = DTV_WPA2_REPLY_ONLY;
		} else if (s->handshake && !s->ptk_handed_out &&
			   same_b(k->nonce, s->next_anonce, DTV_WPA2_NONCE_BYTES)) {
			/* Before any key: the two sides have not the same PMK.  After, a frame
			 * with a bad MIC is somebody else's and says nothing of the passphrase. */
			result->action = DTV_WPA2_MIC_FAILURE;
		}
		return;
	}
	/* The counter goes up for the whole association, from one handshake to the next. */
	if (age <= 0 || !k->encrypted) {
		return;
	}
	zero_b(gtk, sizeof(gtk));
	if (!dtv_wpa2_key_unwrap(s->next_ptk + 16u, k->key_data, k->key_data_len, plain,
				 sizeof(plain), &plain_len)) {
		return;
	}
	same_rsn = rsn_is_the_beacons(s, plain, plain_len);
	have_gtk = gtk_kde_parse(plain, plain_len, gtk, &gtk_id);
	wipe(plain, sizeof(plain));
	if (!same_rsn) {
		/* The beacon is not signed, this element is: they differ when somebody has
		 * rewritten the beacon to have a weaker cipher chosen. */
		result->action = DTV_WPA2_RSN_MISMATCH;
		wipe(gtk, sizeof(gtk));
		return;
	}
	if (!have_gtk) {
		return;
	}
	/* The sender knows the PMK: this handshake's key becomes the one in use. */
	copy_b(s->ptk, s->next_ptk, DTV_WPA2_PTK_BYTES);
	copy_b(s->anonce, s->next_anonce, DTV_WPA2_NONCE_BYTES);
	wipe(s->next_ptk, sizeof(s->next_ptk));
	wipe(s->snonce, sizeof(s->snonce));
	s->handshake = false;
	s->ptk_handed_out = true;
	replay_remember(s, k->replay);

	copy_b(result->key, s->ptk + 32u, DTV_WPA2_KEY_BYTES);
	copy_b(result->rsc, k->rsc, DTV_WPA2_REPLAY_BYTES);
	result->key_index = next_index(s);
	if (gtk_is_new(s, gtk, gtk_id)) {
		copy_b(result->gtk, gtk, DTV_WPA2_KEY_BYTES);
		result->gtk_id = gtk_id;
		result->have_gtk = true;
		result->gtk_index = next_index(s);
	}
	wipe(gtk, sizeof(gtk));
	reply_m4(s, k, result);
	result->action = DTV_WPA2_INSTALL_PAIRWISE;
}

/* G1: no pairwise, ack, MIC, secure, encrypted (M/ "Group Key Message 1"), under the key in use. */
static void take_g1(struct dtv_wpa2 *s, const struct eapol_key *k, struct dtv_wpa2_result *result)
{
	uint8_t plain[DTV_WPA2_KDE_MAX];
	uint8_t gtk[DTV_WPA2_KEY_BYTES];
	uint32_t plain_len = 0;
	uint8_t gtk_id = 0;
	bool got;

	if (!s->ptk_handed_out || !k->secure || !k->encrypted || !mic_verify(k, s->ptk) ||
	    (s->have_replay && cmp_b(k->replay, s->last_replay, DTV_WPA2_REPLAY_BYTES) <= 0)) {
		return;
	}
	if (!dtv_wpa2_key_unwrap(s->ptk + 16u, k->key_data, k->key_data_len, plain, sizeof(plain),
				 &plain_len)) {
		return;
	}
	zero_b(gtk, sizeof(gtk));
	got = gtk_kde_parse(plain, plain_len, gtk, &gtk_id);
	wipe(plain, sizeof(plain));
	if (!got) {
		return;
	}
	replay_remember(s, k->replay);
	if (gtk_is_new(s, gtk, gtk_id)) {
		copy_b(result->key, gtk, DTV_WPA2_KEY_BYTES);
		copy_b(result->rsc, k->rsc, DTV_WPA2_REPLAY_BYTES);
		result->key_id = gtk_id;
		result->key_index = next_index(s);
		result->action = DTV_WPA2_INSTALL_GROUP;
	} else {
		result->action = DTV_WPA2_REPLY_ONLY; /* answered; the key is set already */
	}
	wipe(gtk, sizeof(gtk));
	result->reply_len = eapol_build_reply(result->reply, s->aa, s->spa, k->version,
					      DTV_WPA2_KI_G2, k->replay, NULL, NULL, 0u, s->ptk);
}

/* One Ethernet frame from the authenticator: M1, M3 or G1; anything else is refused. */
int dtv_wpa2_process(struct dtv_wpa2 *s, const uint8_t *frame, uint32_t len,
		     struct dtv_wpa2_result *result)
{
	struct eapol_key k;

	if (s == NULL || result == NULL) {
		return -22; /* EINVAL */
	}
	zero_b((uint8_t *)result, sizeof(*result));
	result->action = DTV_WPA2_NONE;
	if (!s->armed || !eapol_parse(frame, len, s->aa, &k)) {
		return 0;
	}
	result->eapol_version = k.version;
	/* what only a supplicant sends, or a peer link's messages */
	if (!k.ack || (k.key_info & (DTV_WPA2_KI_ERROR | DTV_WPA2_KI_REQUEST |
				     DTV_WPA2_KI_SMK_MESSAGE)) != 0u) {
		return 0;
	}
	if (k.pairwise && !k.mic_set && !k.install) {
		take_m1(s, &k, result);
	} else if (k.pairwise && k.mic_set && k.install) {
		take_m3(s, &k, result);
	} else if (!k.pairwise && k.mic_set) {
		take_g1(s, &k, result);
	}
	return 0;
}

/* ---- The API ---------------------------------------------------------------------------------- */

int dtv_wpa2_init(struct dtv_wpa2 *s, const struct dtv_wpa2_ops *ops, void *ctx)
{
	if (s == NULL || ops == NULL || ops->random_bytes == NULL) {
		return -22; /* EINVAL */
	}
	s->ops = ops;
	s->ctx = ctx;
	return 0;
}

int dtv_wpa2_arm(struct dtv_wpa2 *s, const uint8_t pmk[DTV_WPA2_PMK_BYTES], const uint8_t aa[6],
		 const uint8_t spa[6], const uint8_t *rsn_ie, uint32_t rsn_ie_len,
		 const uint8_t *beacon_ie, uint32_t beacon_ie_len)
{
	if (s == NULL || s->ops == NULL || pmk == NULL || aa == NULL || spa == NULL ||
	    rsn_ie == NULL || rsn_ie_len == 0u || rsn_ie_len > DTV_WPA2_RSN_IE_MAX ||
	    beacon_ie == NULL || beacon_ie_len < 2u || beacon_ie_len > DTV_WPA2_RSN_IE_MAX ||
	    beacon_ie[0] != DTV_WPA2_ELEMENT_RSN || beacon_ie_len != 2u + (uint32_t)beacon_ie[1]) {
		return -22; /* EINVAL */
	}
	dtv_wpa2_reset(s);
	/* The random source is tried here, so that an association without one is not begun; each
	 * handshake then draws its own SNonce from it, never from a clock (M/'s arm derives it
	 * from HMAC(PMK, a seed), which is not ours). */
	if (s->ops->random_bytes(s->ctx, s->snonce, DTV_WPA2_NONCE_BYTES) != 0) {
		dtv_wpa2_reset(s);
		return -19; /* ENODEV: no entropy, the supplicant stays unarmed */
	}
	copy_b(s->pmk, pmk, DTV_WPA2_PMK_BYTES);
	copy_b(s->aa, aa, 6u);
	copy_b(s->spa, spa, 6u);
	copy_b(s->rsn_ie, rsn_ie, rsn_ie_len);
	s->rsn_ie_len = (uint16_t)rsn_ie_len;
	copy_b(s->beacon_ie, beacon_ie, beacon_ie_len);
	s->beacon_ie_len = (uint16_t)beacon_ie_len;
	s->armed = true;
	return 0;
}

int dtv_wpa2_set_rsn(struct dtv_wpa2 *s, const uint8_t *rsn_ie, uint32_t rsn_ie_len)
{
	if (s == NULL || rsn_ie == NULL || rsn_ie_len == 0u || rsn_ie_len > DTV_WPA2_RSN_IE_MAX ||
	    !s->armed || s->rsn_fixed) {
		return -22; /* EINVAL: an argument, or too late */
	}
	copy_b(s->rsn_ie, rsn_ie, rsn_ie_len);
	s->rsn_ie_len = (uint16_t)rsn_ie_len;
	return 0;
}

void dtv_wpa2_reset(struct dtv_wpa2 *s)
{
	if (s == NULL) {
		return;
	}
	wipe(s->pmk, sizeof(s->pmk));
	wipe(s->snonce, sizeof(s->snonce));
	wipe(s->anonce, sizeof(s->anonce));
	wipe(s->next_anonce, sizeof(s->next_anonce));
	wipe(s->ptk, sizeof(s->ptk));
	wipe(s->next_ptk, sizeof(s->next_ptk));
	wipe(s->gtk, sizeof(s->gtk));
	wipe(s->last_replay, sizeof(s->last_replay));
	wipe(s->rsn_ie, sizeof(s->rsn_ie));
	wipe(s->beacon_ie, sizeof(s->beacon_ie));
	wipe(s->pending_tk, sizeof(s->pending_tk));
	wipe(s->pending_gtk, sizeof(s->pending_gtk));
	wipe(s->pending_rsc, sizeof(s->pending_rsc));
	wipe(s->installed_tk, sizeof(s->installed_tk));
	wipe(s->installed_gtk, sizeof(s->installed_gtk));
	zero_b(s->aa, sizeof(s->aa));
	zero_b(s->spa, sizeof(s->spa));
	s->armed = false;
	s->handshake = false;
	s->ptk_handed_out = false;
	s->gtk_handed_out = false;
	s->have_replay = false;
	s->rsn_ie_len = 0;
	s->rsn_fixed = false;
	s->beacon_ie_len = 0;
	s->gtk_key_id = 0;
	s->keys_pending = false;
	s->keys_started_us = 0;
	s->keys_deadline_us = 0;
	s->pending_key_index = 0;
	s->pending_gtk_id = 0;
	s->pending_gtk_index = 0;
	s->pending_have_gtk = false;
	s->tk_installed = false;
	s->gtk_installed = false;
	/* last_key_index survives a reset: a key id is never reused inside one association,
	 * so that a late frame of an old handshake cannot pass for a new key. */
}

void dtv_wpa2_result_wipe(struct dtv_wpa2_result *r)
{
	if (r == NULL) {
		return;
	}
	wipe(r, sizeof(*r));
}

/*
 * Delayed key installation after M4 leaves (Project Malum, commit 0f63300, MIT): the radio
 * encrypts a frame when it goes on the air, not when handed over, so installing the new keys
 * right after M4 can encrypt M4 itself.  The keys wait DTV_WPA2_KEY_DELAY_US (150 ms) from
 * the last M4 sent.
 */
bool dtv_wpa2_schedule_keys(struct dtv_wpa2 *s, const struct dtv_wpa2_result *r, uint64_t now_us)
{
	if (s == NULL || r == NULL || !s->armed || r->action != DTV_WPA2_INSTALL_PAIRWISE ||
	    r->key_index == 0u) {
		return false;
	}
	if (s->tk_installed && ct_equal(s->installed_tk, r->key, DTV_WPA2_KEY_BYTES)) {
		return false; /* KRACK: never install a pairwise key already in use */
	}
	copy_b(s->pending_tk, r->key, DTV_WPA2_KEY_BYTES);
	s->pending_key_index = r->key_index;
	if (r->have_gtk && r->gtk_index != 0u &&
	    (!s->gtk_installed || !ct_equal(s->installed_gtk, r->gtk, DTV_WPA2_KEY_BYTES))) {
		copy_b(s->pending_gtk, r->gtk, DTV_WPA2_KEY_BYTES);
		copy_b(s->pending_rsc, r->rsc, DTV_WPA2_REPLAY_BYTES);
		s->pending_gtk_id = r->gtk_id;
		s->pending_gtk_index = r->gtk_index;
		s->pending_have_gtk = true;
	} else {
		wipe(s->pending_gtk, sizeof(s->pending_gtk));
		wipe(s->pending_rsc, sizeof(s->pending_rsc));
		s->pending_gtk_id = 0;
		s->pending_gtk_index = 0;
		s->pending_have_gtk = false;
	}
	s->keys_started_us = now_us;
	s->keys_deadline_us = now_us + DTV_WPA2_KEY_DELAY_US;
	s->keys_pending = true;
	return true;
}

void dtv_wpa2_keys_again(struct dtv_wpa2 *s, uint64_t now_us)
{
	uint64_t deadline = now_us + DTV_WPA2_KEY_DELAY_US;

	if (s == NULL || !s->armed || !s->keys_pending) {
		return;
	}
	if (deadline - s->keys_started_us > DTV_WPA2_KEY_WAIT_MAX_US) {
		deadline = s->keys_started_us + DTV_WPA2_KEY_WAIT_MAX_US;
	}
	s->keys_deadline_us = deadline;
}

bool dtv_wpa2_keys_tick(struct dtv_wpa2 *s, uint64_t now_us, struct dtv_wpa2_keys *out)
{
	if (out != NULL) {
		zero_b((uint8_t *)out, sizeof(*out));
	}
	if (s == NULL || out == NULL || !s->armed || !s->keys_pending) {
		return false;
	}
	if (now_us < s->keys_deadline_us) {
		return false;
	}
	if (!s->tk_installed || !ct_equal(s->installed_tk, s->pending_tk, DTV_WPA2_KEY_BYTES)) {
		copy_b(out->tk, s->pending_tk, DTV_WPA2_KEY_BYTES);
		out->key_index = s->pending_key_index;
		out->have_tk = true;
		copy_b(s->installed_tk, s->pending_tk, DTV_WPA2_KEY_BYTES);
		s->tk_installed = true;
	}
	if (s->pending_have_gtk &&
	    (!s->gtk_installed || !ct_equal(s->installed_gtk, s->pending_gtk, DTV_WPA2_KEY_BYTES))) {
		copy_b(out->gtk, s->pending_gtk, DTV_WPA2_KEY_BYTES);
		copy_b(out->rsc, s->pending_rsc, DTV_WPA2_REPLAY_BYTES);
		out->gtk_id = s->pending_gtk_id;
		out->gtk_index = s->pending_gtk_index;
		out->have_gtk = true;
		copy_b(s->installed_gtk, s->pending_gtk, DTV_WPA2_KEY_BYTES);
		s->gtk_installed = true;
	}
	wipe(s->pending_tk, sizeof(s->pending_tk));
	wipe(s->pending_gtk, sizeof(s->pending_gtk));
	wipe(s->pending_rsc, sizeof(s->pending_rsc));
	s->pending_key_index = 0;
	s->pending_gtk_id = 0;
	s->pending_gtk_index = 0;
	s->pending_have_gtk = false;
	s->keys_pending = false;
	s->keys_started_us = 0;
	s->keys_deadline_us = 0;
	return out->have_tk || out->have_gtk;
}

void dtv_wpa2_note_gtk_installed(struct dtv_wpa2 *s, const uint8_t gtk[DTV_WPA2_KEY_BYTES])
{
	if (s == NULL || gtk == NULL || !s->armed) {
		return;
	}
	copy_b(s->installed_gtk, gtk, DTV_WPA2_KEY_BYTES);
	s->gtk_installed = true;
}

bool dtv_wpa2_keys_pending(const struct dtv_wpa2 *s)
{
	return s != NULL && s->armed && s->keys_pending;
}

uint64_t dtv_wpa2_keys_deadline(const struct dtv_wpa2 *s)
{
	return dtv_wpa2_keys_pending(s) ? s->keys_deadline_us : 0u;
}

void dtv_wpa2_keys_wipe(struct dtv_wpa2_keys *k)
{
	if (k == NULL) {
		return;
	}
	wipe(k, sizeof(*k));
}

bool dtv_wpa2_armed(const struct dtv_wpa2 *s)
{
	return s != NULL && s->armed;
}

bool dtv_wpa2_in_handshake(const struct dtv_wpa2 *s)
{
	return s != NULL && s->armed && s->handshake;
}
