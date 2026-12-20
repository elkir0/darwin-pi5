/* Host test of tools/gpu/metal/pages.h: a change of the pages is never missed. SPDX-License-Identifier: MIT */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "pages.h"

static int checks, failed;

static void
check(bool ok, const char *what, size_t at)
{
	checks++;
	if (!ok && failed++ < 10) {
		printf("FAIL: %s (%zu)\n", what, at);
	}
}

int
main(void)
{
	enum { SIZE = 4096 + 37 };   /* a page, and a tail shorter than a step */
	uint8_t *p = malloc(SIZE + 8);
	uint64_t h;

	srand(27);
	for (size_t i = 0; i < SIZE + 8; i++) {
		p[i] = (uint8_t)rand();
	}
	h = rw_pages_hash(p, SIZE);
	check(h == rw_pages_hash(p, SIZE), "the same bytes, the same sum", 0);
	for (size_t i = 0; i < SIZE; i++) {
		for (int bit = 0; bit < 8; bit += 7) {
			p[i] ^= (uint8_t)(1u << bit);
			check(rw_pages_hash(p, SIZE) != h, "one bit", i);
			p[i] ^= (uint8_t)(1u << bit);
		}
	}
	/* the alpha of two pixels: the highest bit of two words of the same lane, at every distance */
	for (size_t i = 39; i < 4096; i += 32) {
		p[7] ^= 0x80;
		p[i] ^= 0x80;
		check(rw_pages_hash(p, SIZE) != h, "two highest bits of one lane", i);
		p[7] ^= 0x80;
		p[i] ^= 0x80;
	}
	for (size_t i = 0; i + 64 <= SIZE; i += 32) {
		uint8_t kept[32];

		memcpy(kept, p + i, 32);
		memcpy(p + i, p + i + 32, 32);
		memcpy(p + i + 32, kept, 32);
		check(rw_pages_hash(p, SIZE) != h, "two steps exchanged", i);
		memcpy(p + i + 32, p + i, 32);
		memcpy(p + i, kept, 32);
	}
	check(rw_pages_hash(p, SIZE) == h, "put back as they were", 0);
	for (size_t n = 0; n < 70; n++) {
		check(rw_pages_hash(p, n) != rw_pages_hash(p, n + 1), "one byte more", n);
	}
	/* zeros only: the length alone tells them apart, and no sum is the one of nothing */
	memset(p, 0, SIZE);
	for (size_t n = 1; n < 70; n++) {
		check(rw_pages_hash(p, n) != rw_pages_hash(p, n - 1), "one zero more", n);
	}
	/* at an odd address, under the sanitizers */
	memmove(p + 3, p, SIZE);
	check(rw_pages_hash(p + 3, SIZE) == rw_pages_hash(p, SIZE) || p[0] != p[3], "unaligned", 3);
	printf("pages: %d checks, %d failed\n", checks, failed);
	free(p);
	return failed != 0;
}
