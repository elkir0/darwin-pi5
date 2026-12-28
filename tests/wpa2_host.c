/*
 * The host test of the WPA2-PSK supplicant core kexts/DtvGraphics/dtv_wpa2.c, built and run by
 * tests/test_wpa2.py under ASan and UBSan.
 *
 * The test checks the primitives against the published vectors (RFC 3174 for SHA-1, RFC 2202
 * for HMAC-SHA1, FIPS-197 for AES-128, RFC 3394 for the key unwrap, and the PRF/PMK of IEEE
 * 802.11 with the passphrase "password" and the SSID "IEEE"), then runs a full four-way and
 * group handshake against an authenticator written for this test -- its own AES-128 encrypt,
 * its own HMAC-SHA1, its own key wrap, none of them the core's functions -- and each refusal
 * the brief asks for: a replay counter that goes backward, an M3 whose ANonce differs from
 * M1's, an M3 whose RSN element differs from the beacon's, a bad MIC, a retransmitted M3 (the
 * KRACK: answered, not installed again), a retransmitted G1, and hostile frames (short, long,
 * wrong lengths in the KDEs).  A fuzz loop feeds 200,000 frames from a fixed seed to the
 * parser under the sanitizers.
 *
 * The authenticator's crypto is deliberately written here and not called from the core: a
 * bug in the core's AES or HMAC would cancel itself out in a test that used them both.
 *
 * No passphrase, PMK, key, nonce or SSID appears in a test name or a printed line: the
 * vectors are hex constants, and the check macro prints only the expression.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_wpa2.c"

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                       \
	do {                                                                                   \
		checks++;                                                                      \
		if (!(condition)) {                                                            \
			failures++;                                                            \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);            \
		}                                                                              \
	} while (0)

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* Parses a hex string into bytes; answers the count. */
static uint32_t unhex(const char *hex, uint8_t *out, uint32_t cap)
{
	uint32_t n = 0;

	while (hex[0] != '\0' && hex[1] != '\0' && n < cap) {
		int hi = hex_val(hex[0]), lo = hex_val(hex[1]);

		if (hi < 0 || lo < 0) {
			break;
		}
		out[n++] = (uint8_t)((hi << 4) | lo);
		hex += 2;
	}
	return n;
}

static bool bytes_eq(const uint8_t *a, const char *hex, uint32_t n)
{
	uint8_t want[64];

	if (unhex(hex, want, sizeof(want)) != n) {
		return false;
	}
	return memcmp(a, want, n) == 0;
}

/* ---- The authenticator's own crypto (not the core's) ----------------------------------------
 * The same cryptography tests/wpa2_crypto.h provides to tests/cyw43455_host.c: SHA-1
 * (RFC 3174), HMAC-SHA1 (RFC 2104), AES-128 encryption (FIPS-197) and the AES key wrap
 * (RFC 3394), written for the tests and not called from the core. */
#include "wpa2_crypto.h"

/* ---- The published vectors ------------------------------------------------------------------ */

static void test_sha1_vectors(void)
{
	uint8_t out[20];

	printf("== SHA-1 (RFC 3174)\n");
	dtv_wpa2_sha1((const uint8_t *)"abc", 3, out);
	CHECK(bytes_eq(out, "a9993e364706816aba3e25717850c26c9cd0d89d", 20));
	dtv_wpa2_sha1((const uint8_t *)"", 0, out);
	CHECK(bytes_eq(out, "da39a3ee5e6b4b0d3255bfef95601890afd80709", 20));
	dtv_wpa2_sha1((const uint8_t *)"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
		      56, out);
	CHECK(bytes_eq(out, "84983e441c3bd26ebaae4aa1f95129e5e54670f1", 20));
	/* A million 'a' (RFC 3174's long vector), fed in pieces. */
	{
		struct sha1_state st;
		uint8_t block[64];

		memset(block, 'a', sizeof(block));
		sha1_init(&st);
		for (unsigned i = 0; i < 15625u; i++) {
			sha1_update(&st, block, 64u);
		}
		sha1_finish(&st, out);
		CHECK(bytes_eq(out, "34aa973cd4c4daa4f61eeb2bdbad27316534016f", 20));
	}
}

static void test_hmac_vectors(void)
{
	uint8_t out[20];
	uint8_t key[80];

	printf("== HMAC-SHA1 (RFC 2202)\n");
	memset(key, 0x0b, 20);
	dtv_wpa2_hmac_sha1(key, 20, (const uint8_t *)"Hi There", 8, out);
	CHECK(bytes_eq(out, "b617318655057264e28bc0b6fb378c8ef146be00", 20));
	dtv_wpa2_hmac_sha1((const uint8_t *)"Jefe", 4,
			   (const uint8_t *)"what do ya want for nothing?", 28, out);
	CHECK(bytes_eq(out, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", 20));
	memset(key, 0xaa, 80);
	dtv_wpa2_hmac_sha1(key, 80,
			   (const uint8_t *)"Test Using Larger Than Block-Size Key - Hash Key First",
			   54, out);
	CHECK(bytes_eq(out, "aa4ae5e15272d00e95705637ce8a3b55ed402112", 20));
}

static void test_aes_vectors(void)
{
	uint8_t key[16], in[16], out[16];

	printf("== AES-128 decryption (FIPS-197)\n");
	unhex("000102030405060708090a0b0c0d0e0f", key, 16);
	unhex("69c4e0d86a7b0430d8cdb78070b4c55a", in, 16);
	CHECK(dtv_wpa2_aes128_decrypt(key, in, out));
	CHECK(bytes_eq(out, "00112233445566778899aabbccddeeff", 16));
	/* The test's own encrypt must round-trip with the core's decrypt. */
	t_aes128_encrypt(key, out, in);
	CHECK(bytes_eq(in, "69c4e0d86a7b0430d8cdb78070b4c55a", 16));
	CHECK(dtv_wpa2_aes128_decrypt(key, in, out));
	CHECK(bytes_eq(out, "00112233445566778899aabbccddeeff", 16));
}

static void test_unwrap_vectors(void)
{
	uint8_t kek[16], cipher[64], plain[64];
	uint32_t plain_len = 0;

	printf("== AES key unwrap (RFC 3394)\n");
	/* RFC 3394 §4.1: 128 bits of key data with a 128-bit KEK. */
	unhex("000102030405060708090a0b0c0d0e0f", kek, 16);
	unhex("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5", cipher, 24);
	CHECK(dtv_wpa2_key_unwrap(kek, cipher, 24, plain, sizeof(plain), &plain_len));
	CHECK(plain_len == 16u);
	CHECK(bytes_eq(plain, "00112233445566778899aabbccddeeff", 16));
	/* A 256-bit key data wrapped with the test's own wrap (the RFC's §4.6 uses a
	 * 256-bit KEK, which this AES-128 core does not take): the round-trip. */
	{
		uint8_t big[32], wrapped[40];
		uint32_t wrapped_len;

		unhex("00112233445566778899aabbccddeeff000102030405060708090a0b0c0d0e0f",
		      big, 32);
		wrapped_len = t_key_wrap(kek, big, 32, wrapped, sizeof(wrapped));
		CHECK(wrapped_len == 40u);
		CHECK(dtv_wpa2_key_unwrap(kek, wrapped, wrapped_len, plain, sizeof(plain),
					  &plain_len));
		CHECK(plain_len == 32u);
		CHECK(memcmp(plain, big, 32) == 0);
	}
	/* A corrupted cipher fails the A6 integrity check. */
	cipher[0] ^= 1u;
	CHECK(!dtv_wpa2_key_unwrap(kek, cipher, 24, plain, sizeof(plain), &plain_len));
	cipher[0] ^= 1u;
	/* Wrong lengths are refused. */
	CHECK(!dtv_wpa2_key_unwrap(kek, cipher, 16, plain, sizeof(plain), &plain_len));
	CHECK(!dtv_wpa2_key_unwrap(kek, cipher, 25, plain, sizeof(plain), &plain_len));
	CHECK(!dtv_wpa2_key_unwrap(kek, cipher, 24, plain, 8, &plain_len));
	/* The test's own wrap round-trips through the core's unwrap. */
	{
		uint8_t gtk_kde[24] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01,
				       0x01, 0x00, 0, 0, 0, 0, 0, 0, 0, 0,
				       0,    0,    0,    0,    0,    0,    0, 0};
		uint8_t wrapped[32];
		uint32_t wrapped_len;

		for (unsigned i = 0; i < 16u; i++) gtk_kde[8u + i] = (uint8_t)(i * 7u + 1u);
		wrapped_len = t_key_wrap(kek, gtk_kde, 24, wrapped, sizeof(wrapped));
		CHECK(wrapped_len == 32u);
		CHECK(dtv_wpa2_key_unwrap(kek, wrapped, wrapped_len, plain, sizeof(plain),
					  &plain_len));
		CHECK(plain_len == 24u);
		CHECK(memcmp(plain, gtk_kde, 24) == 0);
	}
}

static void test_prf_vectors(void)
{
	uint8_t pmk[32], ptk[48];
	uint8_t aa[6], spa[6], anonce[32], snonce[32];

	printf("== PRF-384 and PMK (IEEE 802.11, \"password\"/\"IEEE\")\n");
	/* The PMK of the IEEE 802.11 annex: PBKDF2-HMAC-SHA1("password", "IEEE", 4096, 32),
	 * computed here with the test's own HMAC, not the core's. */
	{
		uint8_t u[20], t[32];
		uint8_t salt[4 + 4] = {'I', 'E', 'E', 'E', 0, 0, 0, 1};

		memset(t, 0, 32);
		t_hmac_sha1((const uint8_t *)"password", 8, salt, 8, u);
		memcpy(t, u, 20);
		for (unsigned i = 2; i <= 4096u; i++) {
			t_hmac_sha1((const uint8_t *)"password", 8, u, 20, u);
			for (unsigned b = 0; b < 20u; b++) t[b] ^= u[b];
		}
		/* Block 2 for the remaining 12 bytes. */
		{
			uint8_t salt2[8] = {'I', 'E', 'E', 'E', 0, 0, 0, 2};
			uint8_t t2[20];

			t_hmac_sha1((const uint8_t *)"password", 8, salt2, 8, u);
			memcpy(t2, u, 20);
			for (unsigned i = 2; i <= 4096u; i++) {
				t_hmac_sha1((const uint8_t *)"password", 8, u, 20, u);
				for (unsigned b = 0; b < 20u; b++) t2[b] ^= u[b];
			}
			memcpy(t + 20, t2, 12);
		}
		memcpy(pmk, t, 32);
		CHECK(bytes_eq(pmk,
			       "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e",
			       32));
	}
	/* The PRF: the published vector computed with an independent implementation. */
	unhex("000f66112233", aa, 6);
	unhex("001011223344", spa, 6);
	for (unsigned i = 0; i < 32u; i++) {
		anonce[i] = (uint8_t)i;
		snonce[i] = (uint8_t)(i + 32u);
	}
	dtv_wpa2_ptk(pmk, aa, spa, anonce, snonce, ptk);
	CHECK(bytes_eq(ptk,
		       "b69f4cd5a008d85fe657482c7decd6ac8ce445e2d0659c3eb7dcd576395d8e5c"
		       "888bca7d4eadefef8fbd2a5b7c42433f",
		       48));
}

/* ---- The authenticator, written for this test ------------------------------------------------ */

/*
 * The authenticator holds the PMK, the two addresses and the nonces, and builds the frames of
 * the two handshakes with its own crypto (above).  It knows the replay counter it last used
 * and the RSN element of its beacon.
 */
struct authenticator {
	uint8_t pmk[32];
	uint8_t aa[6];
	uint8_t spa[6];
	uint8_t anonce[32];
	uint8_t ptk[48]; /* derived after M2, with the supplicant's SNonce */
	uint8_t gtk[16];
	uint8_t rsn_ie[64];
	uint32_t rsn_ie_len;
	uint64_t replay;
	bool have_ptk;
};

static void ap_init(struct authenticator *ap, const uint8_t pmk[32], const uint8_t aa[6],
		    const uint8_t spa[6], const uint8_t *rsn_ie, uint32_t rsn_ie_len)
{
	memset(ap, 0, sizeof(*ap));
	memcpy(ap->pmk, pmk, 32);
	memcpy(ap->aa, aa, 6);
	memcpy(ap->spa, spa, 6);
	memcpy(ap->rsn_ie, rsn_ie, rsn_ie_len);
	ap->rsn_ie_len = rsn_ie_len;
	for (unsigned i = 0; i < 32u; i++) ap->anonce[i] = (uint8_t)(0xa0u + i);
	for (unsigned i = 0; i < 16u; i++) ap->gtk[i] = (uint8_t)(0x50u + i * 3u);
	ap->replay = 1;
}

/* Derives the AP's PTK from the SNonce of an M2 (the test's own PRF, not the core's). */
static void ap_derive_ptk(struct authenticator *ap, const uint8_t snonce[32])
{
	static const uint8_t label[] = "Pairwise key expansion";
	uint8_t msg[23u + 76u + 1u];
	uint8_t block[20];
	const uint8_t *first = memcmp(ap->aa, ap->spa, 6) < 0 ? ap->aa : ap->spa;
	const uint8_t *second = memcmp(ap->aa, ap->spa, 6) < 0 ? ap->spa : ap->aa;
	const uint8_t *nfirst = memcmp(ap->anonce, snonce, 32) < 0 ? ap->anonce : snonce;
	const uint8_t *nsecond = memcmp(ap->anonce, snonce, 32) < 0 ? snonce : ap->anonce;

	memcpy(msg, label, 23u);
	memcpy(msg + 23u, first, 6u);
	memcpy(msg + 29u, second, 6u);
	memcpy(msg + 35u, nfirst, 32u);
	memcpy(msg + 67u, nsecond, 32u);
	for (uint8_t i = 0; i < 3u; i++) {
		uint32_t take = i == 2u ? 8u : 20u;

		msg[99] = i;
		t_hmac_sha1(ap->pmk, 32, msg, sizeof(msg), block);
		memcpy(ap->ptk + (uint32_t)i * 20u, block, take);
	}
	ap->have_ptk = true;
}

/* Builds an EAPOL-Key frame from the AP.  key_data is wrapped with the KEK when encrypted. */
static uint32_t ap_build(struct authenticator *ap, uint8_t *out, uint16_t key_info,
			 const uint8_t *nonce, const uint8_t *key_data, uint32_t key_data_len,
			 bool mic)
{
	uint32_t body_len = 95u + key_data_len;
	uint32_t total = 14u + 4u + body_len;
	uint8_t replay_be[8];

	memset(out, 0, total);
	memcpy(out + 0, ap->spa, 6u); /* to the supplicant */
	memcpy(out + 6, ap->aa, 6u);  /* from the AP */
	out[12] = 0x88u; out[13] = 0x8eu;
	out[14] = 2u; /* EAPOL version 2 */
	out[15] = 3u; /* EAPOL-Key */
	out[16] = (uint8_t)(body_len >> 8); out[17] = (uint8_t)body_len;
	out[18] = 2u; /* descriptor type */
	out[19] = (uint8_t)(key_info >> 8); out[20] = (uint8_t)key_info;
	/* out[21..22]: key length, 0 */
	for (unsigned i = 0; i < 8u; i++) replay_be[i] = (uint8_t)(ap->replay >> (56u - i * 8u));
	memcpy(out + 23, replay_be, 8u);
	if (nonce != NULL) memcpy(out + 31, nonce, 32u);
	/* out[63..94]: key IV and RSC, zero */
	out[111] = (uint8_t)(key_data_len >> 8); out[112] = (uint8_t)key_data_len;
	if (key_data != NULL && key_data_len != 0u) memcpy(out + 113, key_data, key_data_len);
	if (mic && ap->have_ptk) {
		uint8_t mac[20];

		t_hmac_sha1(ap->ptk, 16, out + 14, 4u + body_len, mac);
		memcpy(out + 95, mac, 16u);
	}
	return total;
}

/* Builds M1: pairwise, ack, no mic, no install. */
static uint32_t ap_build_m1(struct authenticator *ap, uint8_t *out)
{
	return ap_build(ap, out, 0x008au, /* desc 2 | pairwise | ack */
			ap->anonce, NULL, 0u, false);
}

/* Builds M3: pairwise, ack, mic, install, secure, encrypted; the key data is the GTK KDE
 * wrapped with the KEK. */
static uint32_t ap_build_m3(struct authenticator *ap, uint8_t *out)
{
	static const uint8_t gtk_kde[8] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01, 0x01, 0x00};
	uint8_t kde[96] = {0};
	uint8_t wrapped[104];
	uint32_t wrapped_len, n = 0;

	/* the beacon's RSN element, the GTK, then the padding of the key wrap: 0xdd and zeros */
	memcpy(kde, ap->rsn_ie, ap->rsn_ie_len);
	n = ap->rsn_ie_len;
	memcpy(kde + n, gtk_kde, sizeof(gtk_kde));
	memcpy(kde + n + 8, ap->gtk, 16u);
	n += 24u;
	if ((n & 7u) != 0u) {
		kde[n] = 0xddu;
		n = (n + 7u) & ~7u;
	}
	wrapped_len = t_key_wrap(ap->ptk + 16, kde, n, wrapped, sizeof(wrapped));
	if (wrapped_len == 0u) return 0;
	ap->replay++;
	return ap_build(ap, out,
			0x13cau, /* desc 2 | pairwise | install | ack | mic | secure | encrypted */
			ap->anonce, wrapped, wrapped_len, true);
}

/* Builds G1: no pairwise, ack, mic, secure, encrypted; a fresh GTK wrapped with the KEK. */
static uint32_t ap_build_g1(struct authenticator *ap, uint8_t *out, uint8_t key_id)
{
	uint8_t kde[24] = {0xdd, 0x16, 0x00, 0x0f, 0xac, 0x01, 0x00, 0x00};
	uint8_t wrapped[32];
	uint32_t wrapped_len;

	kde[6] = key_id;
	for (unsigned i = 0; i < 16u; i++) ap->gtk[i] = (uint8_t)(ap->gtk[i] + 0x11u);
	memcpy(kde + 8, ap->gtk, 16u);
	wrapped_len = t_key_wrap(ap->ptk + 16, kde, 24, wrapped, sizeof(wrapped));
	if (wrapped_len == 0u) return 0;
	ap->replay++;
	return ap_build(ap, out,
			0x13c2u, /* desc 2 | install | ack | mic | secure | encrypted, no pairwise */
			NULL, wrapped, wrapped_len, true);
}

/* Verifies the MIC of a frame from the supplicant (M2, M4, G2) with the test's own HMAC. */
static bool ap_verify_mic(struct authenticator *ap, const uint8_t *frame, uint32_t len)
{
	uint8_t buf[512];
	uint8_t mac[20];
	uint32_t body_len;
	uint32_t eapol_bytes;

	if (!ap->have_ptk || len < 14u + 4u + 95u || len - 14u > sizeof(buf)) return false;
	body_len = ((uint32_t)frame[16] << 8) | frame[17];
	eapol_bytes = 4u + body_len;
	if (eapol_bytes > len - 14u || eapol_bytes > sizeof(buf)) return false;
	memcpy(buf, frame + 14, eapol_bytes);
	memset(buf + (95u - 14u), 0, 16u);
	t_hmac_sha1(ap->ptk, 16, buf, eapol_bytes, mac);
	return memcmp(mac, frame + 95, 16) == 0;
}

/* The random source of the supplicant, for the test: a fixed pattern, and a mode that fails.
 */
struct test_random {
	uint8_t next;
	int fail;
};

static int test_random_bytes(void *ctx, uint8_t *out, uint32_t n)
{
	struct test_random *r = ctx;

	if (r->fail) return -1;
	for (uint32_t i = 0; i < n; i++) out[i] = (uint8_t)(r->next + i * 13u);
	r->next += (uint8_t)n;
	return 0;
}

/* ---- The scenarios --------------------------------------------------------------------------- */

/* The RSN element of the test's beacon: WPA2-PSK, CCMP, the version 1 (M/ kDefaultWpa2Rsn). */
static const uint8_t k_test_rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00,
				     0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};

static void sup_init(struct dtv_wpa2 *s, struct test_random *rnd)
{
	static const struct dtv_wpa2_ops ops = {test_random_bytes};
	uint8_t pmk[32];
	uint8_t aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	memset(s, 0, sizeof(*s));
	memset(rnd, 0, sizeof(*rnd));
	rnd->next = 0x42u;
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	CHECK(dtv_wpa2_init(s, &ops, rnd) == 0);
	CHECK(dtv_wpa2_arm(s, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn), k_test_rsn,
			   sizeof(k_test_rsn)) == 0);
	CHECK(dtv_wpa2_armed(s));
}

static void test_full_handshake(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	struct dtv_wpa2_result res;
	uint8_t frame[512];
	uint32_t len;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== the full handshake: M1, M2, M3, M4, G1, G2\n");
	sup_init(&s, &rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));

	/* M1 -> M2 */
	len = ap_build_m1(&ap, frame);
	CHECK(len > 0u);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_SEND_M2);
	CHECK(res.reply_len > 0u);
	CHECK(dtv_wpa2_in_handshake(&s));
	/* The AP reads the SNonce from M2 and derives its PTK. */
	ap_derive_ptk(&ap, res.reply + 31);
	CHECK(ap_verify_mic(&ap, res.reply, res.reply_len));
	/* M2 carries the beacon's RSN element. */
	CHECK(res.reply_len >= 113u + sizeof(k_test_rsn));
	CHECK(memcmp(res.reply + 113, k_test_rsn, sizeof(k_test_rsn)) == 0);
	dtv_wpa2_result_wipe(&res);

	/* M3 -> M4, with the TK and the GTK */
	len = ap_build_m3(&ap, frame);
	CHECK(len > 0u);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(res.key_index != 0u);
	CHECK(res.have_gtk);
	CHECK(res.gtk_index != 0u);
	CHECK(res.gtk_index != res.key_index);
	CHECK(memcmp(res.key, ap.ptk + 32, 16) == 0); /* the TK */
	CHECK(memcmp(res.gtk, ap.gtk, 16) == 0);	  /* the GTK */
	CHECK(res.reply_len > 0u);
	CHECK(ap_verify_mic(&ap, res.reply, res.reply_len));
	CHECK(!dtv_wpa2_in_handshake(&s));
	dtv_wpa2_result_wipe(&res);

	/* G1 -> G2, a fresh GTK */
	{
		uint8_t old_gtk[16];

		memcpy(old_gtk, ap.gtk, 16);
		len = ap_build_g1(&ap, frame, 1u);
		CHECK(len > 0u);
		CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
		CHECK(res.action == DTV_WPA2_INSTALL_GROUP);
		CHECK(res.key_index != 0u);
		CHECK(res.key_id == 1u);
		CHECK(memcmp(res.key, ap.gtk, 16) == 0);
		CHECK(memcmp(res.key, old_gtk, 16) != 0); /* a fresh key */
		CHECK(res.reply_len > 0u);
		CHECK(ap_verify_mic(&ap, res.reply, res.reply_len));
		dtv_wpa2_result_wipe(&res);
	}
	dtv_wpa2_reset(&s);
	CHECK(!dtv_wpa2_armed(&s));
}

static void test_krack_retransmitted_m3(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	struct dtv_wpa2_result res, res2;
	uint8_t frame[512], frame_copy[512];
	uint32_t len;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== a retransmitted M3: answered, not installed again (KRACK)\n");
	sup_init(&s, &rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));

	len = ap_build_m1(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_SEND_M2);
	ap_derive_ptk(&ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);

	len = ap_build_m3(&ap, frame);
	memcpy(frame_copy, frame, len);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(res.key_index != 0u);
	{
		uint8_t first_index = res.key_index;
		uint8_t first_gtk_index = res.gtk_index;

		dtv_wpa2_result_wipe(&res);
		/* The same M3 again (a retransmission): M4 is answered, no key is set. */
		CHECK(dtv_wpa2_process(&s, frame_copy, len, &res2) == 0);
		CHECK(res2.action == DTV_WPA2_REPLY_ONLY);
		CHECK(res2.key_index == 0u);
		CHECK(res2.reply_len > 0u);
		CHECK(ap_verify_mic(&ap, res2.reply, res2.reply_len));
		CHECK(res2.key_index != first_index);
		CHECK(res2.gtk_index != first_gtk_index);
		dtv_wpa2_result_wipe(&res2);
	}
	dtv_wpa2_reset(&s);
}

static void test_replay_backward(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	struct dtv_wpa2_result res;
	uint8_t frame[512];
	uint32_t len;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== a replay counter that goes backward: refused\n");
	sup_init(&s, &rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));

	len = ap_build_m1(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	ap_derive_ptk(&ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);

	len = ap_build_m3(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_INSTALL_PAIRWISE);
	dtv_wpa2_result_wipe(&res);

	/* An M3 with a lower replay counter: refused outright. */
	ap.replay -= 2;
	len = ap_build_m3(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	CHECK(res.reply_len == 0u);
	dtv_wpa2_result_wipe(&res);
	dtv_wpa2_reset(&s);
}

static void test_m3_wrong_anonce(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	struct dtv_wpa2_result res;
	uint8_t frame[512];
	uint32_t len;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== an M3 whose ANonce differs from M1's: refused\n");
	sup_init(&s, &rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));

	len = ap_build_m1(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	ap_derive_ptk(&ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);

	/* M3 with a different ANonce. */
	ap.anonce[0] ^= 0xffu;
	len = ap_build_m3(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	CHECK(res.reply_len == 0u);
	dtv_wpa2_result_wipe(&res);
	dtv_wpa2_reset(&s);
}

static void test_bad_mic(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	struct dtv_wpa2_result res;
	uint8_t frame[512];
	uint32_t len;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== a bad MIC: MIC_FAILURE\n");
	sup_init(&s, &rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));

	len = ap_build_m1(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	ap_derive_ptk(&ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);

	len = ap_build_m3(&ap, frame);
	frame[95] ^= 0xffu; /* corrupt the MIC */
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_MIC_FAILURE);
	CHECK(res.reply_len == 0u);
	dtv_wpa2_result_wipe(&res);
	dtv_wpa2_reset(&s);
}

static void test_g1_retransmitted(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	struct dtv_wpa2_result res;
	uint8_t frame[512], frame_copy[512];
	uint32_t len;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== a retransmitted G1: dropped\n");
	sup_init(&s, &rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));

	len = ap_build_m1(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	ap_derive_ptk(&ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);
	len = ap_build_m3(&ap, frame);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_INSTALL_PAIRWISE);
	dtv_wpa2_result_wipe(&res);

	len = ap_build_g1(&ap, frame, 1u);
	memcpy(frame_copy, frame, len);
	CHECK(dtv_wpa2_process(&s, frame, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_INSTALL_GROUP);
	dtv_wpa2_result_wipe(&res);

	/* The same G1 again: dropped (the replay counter did not increase). */
	CHECK(dtv_wpa2_process(&s, frame_copy, len, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	CHECK(res.reply_len == 0u);
	dtv_wpa2_result_wipe(&res);
	dtv_wpa2_reset(&s);
}

static void test_no_entropy(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	printf("== the random source fails: the supplicant stays unarmed\n");
	memset(&s, 0, sizeof(s));
	memset(&rnd, 0, sizeof(rnd));
	rnd.fail = 1;
	{
		static const struct dtv_wpa2_ops ops = {test_random_bytes};

		CHECK(dtv_wpa2_init(&s, &ops, &rnd) == 0);
		for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)i;
		CHECK(dtv_wpa2_arm(&s, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn), k_test_rsn,
				   sizeof(k_test_rsn)) != 0);
		CHECK(!dtv_wpa2_armed(&s));
	}
}

/* ---- What somebody on the air can try -------------------------------------------------------- */

/* A session up to its keys: the supplicant armed, M1 to M4 done.  The frames of the access point are
 * kept, as somebody who listens would keep them. */
struct session {
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct authenticator ap;
	uint8_t m1[512], m3[512];
	uint32_t m1_len, m3_len;
	uint8_t snonce[32];
	uint8_t tk[16];
};

static void session_begin(struct session *x)
{
	struct dtv_wpa2_result res;
	uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

	memset(x, 0, sizeof(*x));
	sup_init(&x->s, &x->rnd);
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
	ap_init(&x->ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));
	x->m1_len = ap_build_m1(&x->ap, x->m1);
	CHECK(dtv_wpa2_process(&x->s, x->m1, x->m1_len, &res) == 0);
	CHECK(res.action == DTV_WPA2_SEND_M2);
	memcpy(x->snonce, res.reply + 31, 32);
	ap_derive_ptk(&x->ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);
}

static void session_keys(struct session *x)
{
	struct dtv_wpa2_result res;

	session_begin(x);
	x->m3_len = ap_build_m3(&x->ap, x->m3);
	CHECK(dtv_wpa2_process(&x->s, x->m3, x->m3_len, &res) == 0);
	CHECK(res.action == DTV_WPA2_INSTALL_PAIRWISE && res.key_index != 0u && res.have_gtk);
	memcpy(x->tk, res.key, 16);
	dtv_wpa2_result_wipe(&res);
}

static enum dtv_wpa2_action give(struct session *x, const uint8_t *frame, uint32_t len,
				 struct dtv_wpa2_result *res)
{
	CHECK(dtv_wpa2_process(&x->s, frame, len, res) == 0);
	return res->action;
}

/* The key in use still works: a fresh G1 of the access point is taken and answered. */
static void check_alive(struct session *x)
{
	struct dtv_wpa2_result res;
	uint8_t g1[512];
	uint32_t len = ap_build_g1(&x->ap, g1, 2u);

	CHECK(give(x, g1, len, &res) == DTV_WPA2_INSTALL_GROUP);
	CHECK(memcmp(res.key, x->ap.gtk, 16) == 0);
	CHECK(ap_verify_mic(&x->ap, res.reply, res.reply_len));
	dtv_wpa2_result_wipe(&res);
}

static void test_replayed_handshake(void)
{
	struct session x;
	struct dtv_wpa2_result res;
	uint8_t forged[512];

	printf("== a forged M1, then the old handshake again: no key is set twice\n");
	session_keys(&x);
	/* anyone can send an M1: the key in use does not move */
	memcpy(forged, x.m1, x.m1_len);
	memset(forged + 31, 0x5a, 32);
	CHECK(give(&x, forged, x.m1_len, &res) == DTV_WPA2_SEND_M2);
	CHECK(memcmp(res.reply + 31, x.snonce, 32) != 0);
	check_alive(&x);
	/* the old M1: answered with another SNonce, so the old M3 proves nothing */
	CHECK(give(&x, x.m1, x.m1_len, &res) == DTV_WPA2_SEND_M2);
	CHECK(memcmp(res.reply + 31, x.snonce, 32) != 0);
	(void)give(&x, x.m3, x.m3_len, &res);
	CHECK(res.action == DTV_WPA2_NONE || res.action == DTV_WPA2_REPLY_ONLY);
	CHECK(res.key_index == 0u && !res.have_gtk);
	check_alive(&x);
	/* the same M1 twice while its handshake is under way: the same M2 */
	{
		uint8_t first[32];

		CHECK(give(&x, forged, x.m1_len, &res) == DTV_WPA2_SEND_M2);
		memcpy(first, res.reply + 31, 32);
		CHECK(give(&x, forged, x.m1_len, &res) == DTV_WPA2_SEND_M2);
		CHECK(memcmp(res.reply + 31, first, 32) == 0);
	}
	dtv_wpa2_reset(&x.s);
}

static void test_downgrade(void)
{
	struct session x;
	struct dtv_wpa2_result res;

	printf("== an M3 whose RSN element is not the beacon's: refused\n");
	session_begin(&x);
	x.ap.rsn_ie[7] = 2; /* the beacon said CCMP; the access point, under the MIC, says TKIP */
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_RSN_MISMATCH);
	CHECK(res.reply_len == 0u && res.key_index == 0u && !res.have_gtk);
	/* no RSN element at all */
	session_begin(&x);
	x.ap.rsn_ie_len = 0;
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_RSN_MISMATCH);
	CHECK(res.reply_len == 0u && res.key_index == 0u);
	/* key data in the clear */
	session_begin(&x);
	x.ap.replay++;
	x.m3_len = ap_build(&x.ap, x.m3, 0x03cau, x.ap.anonce, k_test_rsn, sizeof(k_test_rsn), true);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_NONE);
	CHECK(res.reply_len == 0u && res.key_index == 0u);
	/* and the right one still goes through */
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	dtv_wpa2_reset(&x.s);
}

/* ---- The element of the association request, read back ----------------------------------- */

/* What the firmware of the CYW43455 sends in its first association request after a start: ours,
 * with 16 replay counters in the capabilities (Pectin, commit dbb7979).  A router that checks
 * refuses an M2 whose element is not the request's, bit for bit. */
static const uint8_t k_sent_rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac,
				     4,	1,  0,  0x00, 0x0f, 0xac, 2, 0x0c, 0};
static const uint8_t k_other_rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac,
				      4,  1,  0,  0x00, 0x0f, 0xac, 2, 0xc0, 0};

/* The RSN element M2's key data holds, whole and alone, or NULL. */
static const uint8_t *m2_rsn(const struct dtv_wpa2_result *res)
{
	uint32_t key_data = ((uint32_t)res->reply[111] << 8) | res->reply[112];

	if (res->action != DTV_WPA2_SEND_M2 || key_data < 2u || res->reply_len != 113u + key_data ||
	    res->reply[113] != 48u || res->reply[114] != key_data - 2u) {
		return NULL;
	}
	return res->reply + 113u;
}

static void test_request_rsn(void)
{
	struct session x;
	struct dtv_wpa2_result res;
	uint8_t m1[512], m3[512], pmk[32];
	uint8_t aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
	uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};
	uint32_t len;

	printf("== the element of the request as the firmware sent it: M2 repeats it, until the "
	       "first M2 only\n");
	for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);

	/* refused while unarmed, and for what is not an element of a length it takes */
	memset(&x, 0, sizeof(x));
	CHECK(dtv_wpa2_set_rsn(&x.s, k_sent_rsn, sizeof(k_sent_rsn)) == -22);
	sup_init(&x.s, &x.rnd);
	CHECK(dtv_wpa2_set_rsn(&x.s, NULL, sizeof(k_sent_rsn)) == -22);
	CHECK(dtv_wpa2_set_rsn(&x.s, k_sent_rsn, 0u) == -22);
	CHECK(dtv_wpa2_set_rsn(&x.s, k_sent_rsn, DTV_WPA2_RSN_IE_MAX + 1u) == -22);
	CHECK(dtv_wpa2_set_rsn(NULL, k_sent_rsn, sizeof(k_sent_rsn)) == -22);

	/* given before any M1: M2 repeats it, its MIC right under the key of the two nonces */
	CHECK(dtv_wpa2_set_rsn(&x.s, k_sent_rsn, sizeof(k_sent_rsn)) == 0);
	ap_init(&x.ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));
	len = ap_build_m1(&x.ap, m1);
	CHECK(dtv_wpa2_process(&x.s, m1, len, &res) == 0 && res.action == DTV_WPA2_SEND_M2);
	ap_derive_ptk(&x.ap, res.reply + 31);
	CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
	CHECK(m2_rsn(&res) != NULL && memcmp(m2_rsn(&res), k_sent_rsn, sizeof(k_sent_rsn)) == 0);
	dtv_wpa2_result_wipe(&res);

	/* the beacon's element is still the one M3 is checked against */
	x.ap.rsn_ie[7] = 2; /* under the MIC, TKIP where the beacon said CCMP */
	len = ap_build_m3(&x.ap, m3);
	CHECK(give(&x, m3, len, &res) == DTV_WPA2_RSN_MISMATCH);
	CHECK(res.reply_len == 0u && res.key_index == 0u && !res.have_gtk);
	x.ap.rsn_ie[7] = 4;

	/* too late once an M2 was made: refused, and a handshake that starts anew repeats the
	 * same element */
	CHECK(dtv_wpa2_set_rsn(&x.s, k_other_rsn, sizeof(k_other_rsn)) == -22);
	memset(x.ap.anonce, 0x77, 32); /* another M1: a handshake of its own */
	x.ap.replay++;
	len = ap_build_m1(&x.ap, m1);
	CHECK(give(&x, m1, len, &res) == DTV_WPA2_SEND_M2);
	ap_derive_ptk(&x.ap, res.reply + 31);
	CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
	CHECK(memcmp(m2_rsn(&res), k_sent_rsn, sizeof(k_sent_rsn)) == 0);
	dtv_wpa2_result_wipe(&res);
	len = ap_build_m3(&x.ap, m3);
	CHECK(give(&x, m3, len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	dtv_wpa2_result_wipe(&res);

	/* a reset disarms: refused; armed again, the next association's element may come */
	dtv_wpa2_reset(&x.s);
	CHECK(dtv_wpa2_set_rsn(&x.s, k_other_rsn, sizeof(k_other_rsn)) == -22);
	sup_init(&x.s, &x.rnd);
	CHECK(dtv_wpa2_set_rsn(&x.s, k_other_rsn, sizeof(k_other_rsn)) == 0);
	memset(&x.ap, 0, sizeof(x.ap));
	ap_init(&x.ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));
	len = ap_build_m1(&x.ap, m1);
	CHECK(give(&x, m1, len, &res) == DTV_WPA2_SEND_M2);
	CHECK(memcmp(m2_rsn(&res), k_other_rsn, sizeof(k_other_rsn)) == 0);
	dtv_wpa2_result_wipe(&res);
	dtv_wpa2_reset(&x.s);
}

static void test_new_handshake_same_gtk(void)
{
	struct session x;
	struct dtv_wpa2_result res;
	uint8_t m1[512], m3[512];
	uint32_t len;

	printf("== a new handshake with the same GTK: a new pairwise key, the GTK left alone\n");
	session_keys(&x);
	memset(x.ap.anonce, 0x77, 32);
	x.ap.replay++;
	len = ap_build_m1(&x.ap, m1);
	CHECK(give(&x, m1, len, &res) == DTV_WPA2_SEND_M2);
	ap_derive_ptk(&x.ap, res.reply + 31);
	CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
	len = ap_build_m3(&x.ap, m3);
	CHECK(give(&x, m3, len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(res.key_index != 0u && memcmp(res.key, x.tk, 16) != 0);
	CHECK(!res.have_gtk && res.gtk_index == 0u);
	CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
	check_alive(&x);
	dtv_wpa2_reset(&x.s);
}

static void test_group_key_shapes(void)
{
	struct session x;
	struct dtv_wpa2_result res;
	uint8_t g1[512], kde[40] = {0xdd, 0x26, 0x00, 0x0f, 0xac, 0x01, 0x01, 0x00};
	uint8_t wrapped[48];
	uint32_t len;

	printf("== a GTK of another length, or with the pairwise key's id: not taken\n");
	session_keys(&x);
	memset(kde + 8, 0x33, 32); /* 32 bytes: TKIP's */
	len = t_key_wrap(x.ap.ptk + 16, kde, 40, wrapped, sizeof(wrapped));
	x.ap.replay++;
	len = ap_build(&x.ap, g1, 0x1382u, NULL, wrapped, len, true);
	CHECK(give(&x, g1, len, &res) == DTV_WPA2_NONE);
	CHECK(res.reply_len == 0u && res.key_index == 0u);
	len = ap_build_g1(&x.ap, g1, 0u);
	CHECK(give(&x, g1, len, &res) == DTV_WPA2_NONE);
	CHECK(res.reply_len == 0u && res.key_index == 0u);
	check_alive(&x);
	dtv_wpa2_reset(&x.s);
}

static void test_many_rekeys(void)
{
	struct session x;
	struct dtv_wpa2_result res;
	uint8_t g1[512];
	unsigned bad = 0;

	printf("== 600 group keys: the index never says \"set nothing\"\n");
	session_keys(&x);
	for (unsigned i = 0; i < 600u; i++) {
		uint32_t len = ap_build_g1(&x.ap, g1, 1u + (i & 1u));

		/* ap_build_g1 adds 0x11 to each byte: the 16th key would be the first again */
		x.ap.gtk[0] = (uint8_t)i;
		x.ap.gtk[1] = (uint8_t)(i >> 8);
		bad += give(&x, g1, len, &res) != DTV_WPA2_INSTALL_GROUP || res.key_index == 0u;
	}
	CHECK(bad == 0u);
	dtv_wpa2_reset(&x.s);
}

static void test_after_the_keys(void)
{
	struct session x;
	struct dtv_wpa2_result res;
	uint8_t bad[512];

	printf("== a bad MIC once the keys are set, and no entropy for a new handshake\n");
	session_keys(&x);
	memcpy(bad, x.m3, x.m3_len);
	bad[95] ^= 1u;
	CHECK(give(&x, bad, x.m3_len, &res) == DTV_WPA2_NONE); /* not "the passphrase is wrong" */
	x.rnd.fail = 1;
	memcpy(bad, x.m1, x.m1_len);
	memset(bad + 31, 0x66, 32);
	CHECK(give(&x, bad, x.m1_len, &res) == DTV_WPA2_NO_ENTROPY);
	CHECK(res.reply_len == 0u);
	x.rnd.fail = 0;
	check_alive(&x);
	dtv_wpa2_reset(&x.s);
}

/*
 * Delayed key installation (Project Malum, commit 0f63300, MIT): keys wait 150 ms after M4
 * leaves; M3 repeated 1, 3 and 10 times before, during and after the wait (with the same and
 * higher replay counters) is answered, starts the wait over (600 ms in all at most), and never
 * installs a pairwise or group key twice.
 */
static void test_key_delay_and_repeats(void)
{
	static const unsigned counts[] = {1u, 3u, 10u};
	struct dtv_wpa2_keys keys;

	printf("== key delay: 150 ms wait, exact deadline, and M3 repeated 1, 3 and 10 times\n");

	/* M3 before M1 (before the wait): ignored, nothing staged. */
	{
		struct session x;
		struct dtv_wpa2_result res;
		uint8_t pmk[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
		uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};
		uint8_t m3[512];
		uint32_t m3_len;

		memset(&x, 0, sizeof(x));
		sup_init(&x.s, &x.rnd);
		for (unsigned i = 0; i < 32u; i++) pmk[i] = (uint8_t)(i * 5u + 1u);
		ap_init(&x.ap, pmk, aa, spa, k_test_rsn, sizeof(k_test_rsn));
		ap_derive_ptk(&x.ap, x.s.snonce);
		m3_len = ap_build_m3(&x.ap, m3);
		CHECK(give(&x, m3, m3_len, &res) == DTV_WPA2_NONE);
		CHECK(res.reply_len == 0u);
		CHECK(!dtv_wpa2_keys_pending(&x.s));
		CHECK(dtv_wpa2_keys_deadline(&x.s) == 0u);
		CHECK(!dtv_wpa2_keys_tick(&x.s, 1000000u, &keys));
		dtv_wpa2_reset(&x.s);
	}

	/* Exact 150 ms deadline starting at t = 0 and at a non-zero t0. */
	{
		static const uint64_t starts[] = {0u, 1000u};

		for (unsigned si = 0; si < 2u; si++) {
			struct session x;
			struct dtv_wpa2_result res;
			uint64_t t0 = starts[si];

			session_begin(&x);
			x.m3_len = ap_build_m3(&x.ap, x.m3);
			CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
			CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
			CHECK(dtv_wpa2_schedule_keys(&x.s, &res, t0));
			CHECK(dtv_wpa2_keys_pending(&x.s));
			CHECK(dtv_wpa2_keys_deadline(&x.s) == t0 + DTV_WPA2_KEY_DELAY_US);
			/* Before the deadline: nothing released. */
			CHECK(!dtv_wpa2_keys_tick(&x.s, t0, &keys));
			CHECK(!dtv_wpa2_keys_tick(&x.s, t0 + 100000u, &keys));
			CHECK(!dtv_wpa2_keys_tick(&x.s, t0 + DTV_WPA2_KEY_DELAY_US - 1u, &keys));
			CHECK(!keys.have_tk && !keys.have_gtk);
			/* At the exact deadline: TK and GTK released once. */
			CHECK(dtv_wpa2_keys_tick(&x.s, t0 + DTV_WPA2_KEY_DELAY_US, &keys));
			CHECK(keys.have_tk && keys.have_gtk);
			CHECK(memcmp(keys.tk, x.ap.ptk + 32, 16) == 0);
			CHECK(memcmp(keys.gtk, x.ap.gtk, 16) == 0);
			CHECK(!dtv_wpa2_keys_pending(&x.s));
			CHECK(dtv_wpa2_keys_deadline(&x.s) == 0u);
			/* Never released a second time. */
			CHECK(!dtv_wpa2_keys_tick(&x.s, t0 + DTV_WPA2_KEY_DELAY_US + 1u, &keys));
			/* Defense-in-depth: scheduling the already-installed TK again is refused. */
			CHECK(!dtv_wpa2_schedule_keys(&x.s, &res, t0 + 500000u));
			CHECK(!dtv_wpa2_keys_pending(&x.s));
			dtv_wpa2_keys_wipe(&keys);
			dtv_wpa2_result_wipe(&res);
			dtv_wpa2_reset(&x.s);
		}
	}

	/* M3 repeated 1, 3, and 10 times during AND after the wait, with same and higher replay
	 * counters. */
	for (unsigned ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
		unsigned rep = counts[ci];
		struct session x;
		struct dtv_wpa2_result res;
		uint64_t t0 = 50000u;
		uint64_t deadline = t0 + DTV_WPA2_KEY_DELAY_US;
		uint8_t m3_rep[512];
		uint32_t m3_rep_len;

		session_begin(&x);
		x.m3_len = ap_build_m3(&x.ap, x.m3);
		CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
		CHECK(dtv_wpa2_schedule_keys(&x.s, &res, t0));
		dtv_wpa2_result_wipe(&res);

		/* During the wait: every repeat gets M4, and the keys wait 150 ms from it, but
		 * never past 600 ms from the first (the 10th repeat asks for 1150). */
		for (unsigned i = 0; i < rep; i++) {
			uint64_t t = t0 + (uint64_t)(i + 1u) * 100000u;

			if (t >= t0 + 600000u) t = t0 + 599000u + i;
			const uint8_t *src;
			uint32_t slen;

			if ((i & 1u) == 0u) {
				/* Same replay counter as previous M3. */
				src = x.m3;
				slen = x.m3_len;
			} else {
				/* Higher replay counter (AP increments on retransmit). */
				m3_rep_len = ap_build_m3(&x.ap, m3_rep);
				memcpy(x.m3, m3_rep, m3_rep_len);
				x.m3_len = m3_rep_len;
				src = x.m3;
				slen = x.m3_len;
			}
			CHECK(give(&x, src, slen, &res) == DTV_WPA2_REPLY_ONLY);
			CHECK(res.reply_len > 0u && res.key_index == 0u && !res.have_gtk);
			CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
			/* Reply echoes the incoming M3's replay counter. */
			CHECK(memcmp(res.reply + 23, src + 23, 8) == 0);
			dtv_wpa2_result_wipe(&res);
			CHECK(dtv_wpa2_keys_deadline(&x.s) == deadline);
			dtv_wpa2_keys_again(&x.s, t);
			deadline = t + 150000u < t0 + 600000u ? t + 150000u : t0 + 600000u;
			CHECK(dtv_wpa2_keys_pending(&x.s));
			CHECK(dtv_wpa2_keys_deadline(&x.s) == deadline);
			CHECK(!dtv_wpa2_keys_tick(&x.s, t, &keys));
		}
		/* 1 us before the deadline: still waiting; at the deadline: installed once. */
		CHECK(!dtv_wpa2_keys_tick(&x.s, deadline - 1u, &keys));
		CHECK(dtv_wpa2_keys_tick(&x.s, deadline, &keys));
		CHECK(keys.have_tk && keys.have_gtk);
		CHECK(memcmp(keys.tk, x.ap.ptk + 32, 16) == 0);
		CHECK(memcmp(keys.gtk, x.ap.gtk, 16) == 0);
		dtv_wpa2_keys_wipe(&keys);

		/* After the wait: repeat 1, 3, 10 times with higher replay counters -> M4 only,
		 * never reinstalled. */
		for (unsigned i = 0; i < rep; i++) {
			m3_rep_len = ap_build_m3(&x.ap, m3_rep);
			CHECK(give(&x, m3_rep, m3_rep_len, &res) == DTV_WPA2_REPLY_ONLY);
			CHECK(res.reply_len > 0u && res.key_index == 0u && !res.have_gtk);
			CHECK(ap_verify_mic(&x.ap, res.reply, res.reply_len));
			CHECK(memcmp(res.reply + 23, m3_rep + 23, 8) == 0);
			dtv_wpa2_result_wipe(&res);
			dtv_wpa2_keys_again(&x.s, deadline + 1u);
			CHECK(!dtv_wpa2_keys_pending(&x.s) && dtv_wpa2_keys_deadline(&x.s) == 0u);
			CHECK(!dtv_wpa2_keys_tick(&x.s, deadline + 500000u, &keys));
		}

		/* Lower replay counter after the wait: refused outright. */
		x.ap.replay -= 2u;
		m3_rep_len = ap_build_m3(&x.ap, m3_rep);
		CHECK(give(&x, m3_rep, m3_rep_len, &res) == DTV_WPA2_NONE);
		CHECK(res.reply_len == 0u);
		dtv_wpa2_result_wipe(&res);
		dtv_wpa2_reset(&x.s);
	}
}

/*
 * Disconnect or new join during the 150 ms wait forgets the pending keys and wipes them; a
 * rekey with the same GTK installs only the new PTK and leaves the GTK untouched.
 */
static void test_key_delay_disconnect_and_rejoin(void)
{
	static const uint8_t zeros[16] = {0};
	struct session x;
	struct dtv_wpa2_result res;
	struct dtv_wpa2_keys keys;

	printf("== key delay: disconnect or new join during the wait forgets the keys\n");

	/* Disconnect (reset) during the 150 ms wait. */
	session_begin(&x);
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(dtv_wpa2_schedule_keys(&x.s, &res, 10000u));
	dtv_wpa2_result_wipe(&res);
	CHECK(dtv_wpa2_keys_pending(&x.s));
	dtv_wpa2_reset(&x.s);
	CHECK(!dtv_wpa2_keys_pending(&x.s));
	CHECK(dtv_wpa2_keys_deadline(&x.s) == 0u);
	CHECK(memcmp(x.s.pending_tk, zeros, 16) == 0);
	CHECK(memcmp(x.s.pending_gtk, zeros, 16) == 0);
	CHECK(!dtv_wpa2_keys_tick(&x.s, 10000u + DTV_WPA2_KEY_DELAY_US, &keys));
	CHECK(!dtv_wpa2_keys_tick(&x.s, 1000000u, &keys));

	/* New join (re-arm) during the 150 ms wait forgets old pending keys. */
	session_begin(&x);
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(dtv_wpa2_schedule_keys(&x.s, &res, 20000u));
	dtv_wpa2_result_wipe(&res);
	CHECK(dtv_wpa2_keys_pending(&x.s));
	{
		uint8_t pmk2[32], aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};
		uint8_t spa[6] = {0x00, 0x10, 0x11, 0x22, 0x33, 0x44};

		for (unsigned i = 0; i < 32u; i++) pmk2[i] = (uint8_t)(i * 7u + 3u);
		CHECK(dtv_wpa2_arm(&x.s, pmk2, aa, spa, k_test_rsn, sizeof(k_test_rsn),
				   k_test_rsn, sizeof(k_test_rsn)) == 0);
		CHECK(!dtv_wpa2_keys_pending(&x.s));
		CHECK(dtv_wpa2_keys_deadline(&x.s) == 0u);
		CHECK(!dtv_wpa2_keys_tick(&x.s, 20000u + DTV_WPA2_KEY_DELAY_US, &keys));
	}
	dtv_wpa2_reset(&x.s);

	/* Rekey with same GTK after keys are installed: delayed tick releases new PTK only, not
	 * the already-installed GTK (KRACK). */
	session_begin(&x);
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(dtv_wpa2_schedule_keys(&x.s, &res, 1000u));
	dtv_wpa2_result_wipe(&res);
	CHECK(dtv_wpa2_keys_tick(&x.s, 1000u + DTV_WPA2_KEY_DELAY_US, &keys));
	CHECK(keys.have_tk && keys.have_gtk);
	memcpy(x.tk, keys.tk, 16);
	dtv_wpa2_keys_wipe(&keys);

	memset(x.ap.anonce, 0x77, 32);
	x.ap.replay++;
	x.m1_len = ap_build_m1(&x.ap, x.m1);
	CHECK(give(&x, x.m1, x.m1_len, &res) == DTV_WPA2_SEND_M2);
	ap_derive_ptk(&x.ap, res.reply + 31);
	dtv_wpa2_result_wipe(&res);
	x.m3_len = ap_build_m3(&x.ap, x.m3);
	CHECK(give(&x, x.m3, x.m3_len, &res) == DTV_WPA2_INSTALL_PAIRWISE);
	CHECK(res.key_index != 0u && !res.have_gtk);
	CHECK(dtv_wpa2_schedule_keys(&x.s, &res, 500000u));
	dtv_wpa2_result_wipe(&res);
	CHECK(!dtv_wpa2_keys_tick(&x.s, 500000u + DTV_WPA2_KEY_DELAY_US - 1u, &keys));
	CHECK(dtv_wpa2_keys_tick(&x.s, 500000u + DTV_WPA2_KEY_DELAY_US, &keys));
	CHECK(keys.have_tk && !keys.have_gtk);
	CHECK(memcmp(keys.tk, x.tk, 16) != 0);
	dtv_wpa2_keys_wipe(&keys);
	dtv_wpa2_reset(&x.s);
}

static void test_hostile_frames(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct dtv_wpa2_result res;
	uint8_t frame[600];

	printf("== hostile frames: short, long, wrong lengths\n");
	sup_init(&s, &rnd);

	/* Too short for any EAPOL-Key frame. */
	memset(frame, 0, sizeof(frame));
	CHECK(dtv_wpa2_process(&s, frame, 10, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	/* The Ethernet type is not EAPOL. */
	memset(frame, 0, sizeof(frame));
	frame[12] = 0x08; frame[13] = 0x00;
	CHECK(dtv_wpa2_process(&s, frame, 200, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	/* The source is not the authenticator. */
	memset(frame, 0, sizeof(frame));
	frame[12] = 0x88; frame[13] = 0x8e;
	frame[15] = 3;
	CHECK(dtv_wpa2_process(&s, frame, 200, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	/* A body length that overruns the frame. */
	memset(frame, 0, sizeof(frame));
	{
		uint8_t aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};

		memcpy(frame + 6, aa, 6);
	}
	frame[12] = 0x88; frame[13] = 0x8e;
	frame[14] = 2; frame[15] = 3;
	frame[16] = 0xff; frame[17] = 0xff; /* body length 65535 */
	frame[18] = 2;
	CHECK(dtv_wpa2_process(&s, frame, 200, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	/* A key data length that overruns the body. */
	memset(frame, 0, sizeof(frame));
	{
		uint8_t aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};

		memcpy(frame + 6, aa, 6);
	}
	frame[12] = 0x88; frame[13] = 0x8e;
	frame[14] = 2; frame[15] = 3;
	frame[16] = 0; frame[17] = 95; /* body length 95 */
	frame[18] = 2;
	frame[19] = 0x00; frame[20] = 0x89; /* M1 bits */
	frame[111] = 0xff; frame[112] = 0xff; /* key data length 65535 */
	CHECK(dtv_wpa2_process(&s, frame, 200, &res) == 0);
	CHECK(res.action == DTV_WPA2_NONE);
	dtv_wpa2_result_wipe(&res);
	dtv_wpa2_reset(&s);
}

/* A xorshift64 for the fuzz loop: fixed seed, deterministic. */
static uint64_t fuzz_state = 0x123456789abcdef0ull;

static uint64_t fuzz_next(void)
{
	fuzz_state ^= fuzz_state << 13;
	fuzz_state ^= fuzz_state >> 7;
	fuzz_state ^= fuzz_state << 17;
	return fuzz_state;
}

static void test_fuzz_parser(void)
{
	struct dtv_wpa2 s;
	struct test_random rnd;
	struct dtv_wpa2_result res;
	uint8_t frame[600];

	printf("== fuzz: 200000 frames over the parser\n");
	sup_init(&s, &rnd);
	fuzz_state = 0x123456789abcdef0ull;
	for (unsigned i = 0; i < 200000u; i++) {
		uint32_t len = (uint32_t)(fuzz_next() % 600u);
		uint32_t n = len < 14u ? len : 14u + (uint32_t)(fuzz_next() % (600u - 14u));

		for (uint32_t b = 0; b < n; b++) frame[b] = (uint8_t)fuzz_next();
		/* Half the frames look like EAPOL from the right address, to reach deeper.
		 */
		if ((i & 1u) != 0u && n >= 20u) {
			uint8_t aa[6] = {0x00, 0x0f, 0x66, 0x11, 0x22, 0x33};

			memcpy(frame + 6, aa, 6);
			frame[12] = 0x88; frame[13] = 0x8e;
			frame[15] = 3;
			frame[18] = 2;
		}
		CHECK(dtv_wpa2_process(&s, frame, n, &res) == 0);
		if (res.action != DTV_WPA2_NONE) {
			dtv_wpa2_result_wipe(&res);
		}
	}
	dtv_wpa2_reset(&s);
}

int main(void)
{
	test_sha1_vectors();
	test_hmac_vectors();
	test_aes_vectors();
	test_unwrap_vectors();
	test_prf_vectors();
	test_full_handshake();
	test_krack_retransmitted_m3();
	test_replay_backward();
	test_m3_wrong_anonce();
	test_bad_mic();
	test_g1_retransmitted();
	test_no_entropy();
	test_replayed_handshake();
	test_downgrade();
	test_request_rsn();
	test_new_handshake_same_gtk();
	test_group_key_shapes();
	test_many_rekeys();
	test_after_the_keys();
	test_key_delay_and_repeats();
	test_key_delay_disconnect_and_rejoin();
	test_hostile_frames();
	test_fuzz_parser();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
