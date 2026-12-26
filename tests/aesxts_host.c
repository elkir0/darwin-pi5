/*
 * aesxts_host.c: the kernel's own AES-XTS (libkern/crypto/dtv_aesxts.h, osfmk/arm64/dtv_aesxts.s)
 * against OpenSSL's, on an arm64 machine. Built by tests/test_aesxts.py.
 *
 *   aesxts_host            the vectors of IEEE 1619 and random texts, both directions
 *   aesxts_host speed      MB/s of each direction on 256 KiB, the size of a swap segment
 *
 * SPDX-License-Identifier: MIT
 */
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DTV_AESXTS_HOST 1
#include "dtv_aesxts.h"

static unsigned checks, failed;

static void check(int good, const char *what, unsigned a, unsigned b)
{
	checks++;
	if (!good && failed++ < 20)
		printf("FAIL: %s (%u, %u)\n", what, a, b);
}

static int reference(int encrypt, const uint8_t *k1, const uint8_t *k2, size_t key, const uint8_t iv[16], const uint8_t *in, uint8_t *out,
		     size_t length)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	uint8_t keys[64];
	int moved = 0;

	memcpy(keys, k1, key), memcpy(keys + key, k2, key);
	int good = EVP_CipherInit_ex(c, key == 16 ? EVP_aes_128_xts() : EVP_aes_256_xts(), NULL, keys, iv, encrypt) == 1 &&
		   EVP_CipherUpdate(c, out, &moved, in, (int)length) == 1 && (size_t)moved == length;
	EVP_CIPHER_CTX_free(c);
	return good ? 0 : -1;
}

/* IEEE 1619-2007, annex B: the vectors 1, 2, 3 (128 bits) and 10 (256 bits, its first 32 bytes) */
static void unhex(const char *s, uint8_t *out)
{
	for (unsigned v; sscanf(s, "%2x", &v) == 1; s += 2)
		*out++ = (uint8_t)v;
}

static void vector(unsigned n, const char *k1, const char *k2, const char *iv, const char *text, const char *cipher)
{
	uint8_t key1[32], key2[32], sector[16] = {0}, in[32], want[32], got[32];
	struct dtv_aesxts enc, dec;
	int length = (int)strlen(k1) / 2;

	unhex(k1, key1), unhex(k2, key2), unhex(iv, sector), unhex(text, in), unhex(cipher, want);
	check(dtv_aesxts_keys(&enc, &dec, key1, key2, length) == 0, "vector: keys", n, 0);
	check(dtv_aesxts_encrypt(&enc, in, 32, got, sector) == 0 && memcmp(got, want, 32) == 0, "vector: encrypted", n, 0);
	check(dtv_aesxts_decrypt(&dec, got, 32, got, sector) == 0 && memcmp(got, in, 32) == 0, "vector: decrypted", n, 0);
}

int main(int argc, char **argv)
{
	enum { MOST = 262144 };
	uint8_t *text = malloc(MOST + 64), *ours = malloc(MOST + 64), *theirs = malloc(MOST + 64);
	uint8_t k1[32], k2[32], iv[16];
	struct dtv_aesxts enc, dec;

	if (argc > 1 && strcmp(argv[1], "speed") == 0) {
		arc4random_buf(k1, 32), arc4random_buf(k2, 32), arc4random_buf(iv, 16), arc4random_buf(text, MOST);
		dtv_aesxts_keys(&enc, &dec, k1, k2, 32);
		for (int d = 0; d < 2; d++) {
			uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
			for (int i = 0; i < 1000; i++)
				d ? dtv_aesxts_decrypt(&dec, text, MOST, text, iv) : dtv_aesxts_encrypt(&enc, text, MOST, text, iv);
			t = clock_gettime_nsec_np(CLOCK_MONOTONIC) - t;
			printf("%s %.0f MB/s\n", d ? "decrypt" : "encrypt", MOST * 1000.0 / t * 1000);
		}
		return 0;
	}
	vector(1, "00000000000000000000000000000000", "00000000000000000000000000000000", "00", "0000000000000000000000000000000000000000000000000000000000000000",
	       "917cf69ebd68b2ec9b9fe9a3eadda692cd43d2f59598ed858c02c2652fbf922e");
	vector(2, "11111111111111111111111111111111", "22222222222222222222222222222222", "3333333333", "4444444444444444444444444444444444444444444444444444444444444444",
	       "c454185e6a16936e39334038acef838bfb186fff7480adc4289382ecd6d394f0");
	vector(3, "fffefdfcfbfaf9f8f7f6f5f4f3f2f1f0", "22222222222222222222222222222222", "3333333333", "4444444444444444444444444444444444444444444444444444444444444444",
	       "af85336b597afc1a900b2eb21ec949d292df4c047e0b21532186a5971a227a89");
	vector(10, "2718281828459045235360287471352662497757247093699959574966967627", "3141592653589793238462643383279502884197169399375105820974944592", "ff",
	       "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", "1c3b3a102f770386e4836c99e370cf9bea00803f5e482357a4ae12d414a3e63b");
	for (unsigned round = 0; round < 3000; round++) {
		int key = round & 1 ? 16 : 32;
		/* every count of blocks up to 40, then sizes of the swap's; the text at any address */
		size_t length = round < 1600 ? 16 * (round / 40 + 1) : round < 2900 ? 16 * (1 + arc4random_uniform(1024)) : 16384 * (1 + arc4random_uniform(16));
		unsigned shift = arc4random_uniform(17), where = arc4random_uniform(17);

		arc4random_buf(k1, 32), arc4random_buf(k2, 32), arc4random_buf(iv, 16), arc4random_buf(text, length + 64);
		if (round % 7 == 0)
			memset(iv, 0xff, 16);
		memset(ours, 0xa5, length + 64);
		check(dtv_aesxts_keys(&enc, &dec, k1, k2, key) == 0, "keys", round, (unsigned)key);
		check(dtv_aesxts_encrypt(&enc, text + shift, length, ours + where, iv) == 0 &&
			      reference(1, k1, k2, (size_t)key, iv, text + shift, theirs, length) == 0 && memcmp(ours + where, theirs, length) == 0,
		      "encrypted", round, (unsigned)length);
		int past = 1;
		for (unsigned i = 0; i < 64; i++)
			past &= i < where ? ours[i] == 0xa5 : ours[length + i] == 0xa5;
		check(past, "nothing written before or past the text", round, (unsigned)length);
		check(dtv_aesxts_decrypt(&dec, ours + where, length, ours + where, iv) == 0 && memcmp(ours + where, text + shift, length) == 0,
		      "decrypted in its place", round, (unsigned)length);
		check(reference(0, k1, k2, (size_t)key, iv, text + shift, theirs, length) == 0 &&
			      dtv_aesxts_decrypt(&dec, text + shift, length, ours, iv) == 0 && memcmp(ours, theirs, length) == 0,
		      "decrypted, a text that was never encrypted", round, (unsigned)length);
	}
	check(dtv_aesxts_keys(&enc, &dec, k1, k2, 24) != 0, "a key of 192 bits is refused", 0, 0);
	check(dtv_aesxts_keys(&enc, &dec, k1, k2, 32) == 0 && dtv_aesxts_encrypt(&enc, text, 17, ours, iv) != 0 && dtv_aesxts_decrypt(&dec, text, 15, ours, iv) != 0,
	      "a length that is not a multiple of 16 is refused", 0, 0);
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
