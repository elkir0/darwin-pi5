/*
 * pages.h — has a program written its pages since we last copied them? A check sum of all of them, fast: WindowServer asks at
 * each image for every window and for the wallpaper, some 40 MB. Pure C, tested on the host (tests/pages_host.c).
 *
 * Four CRC-32C side by side, by the processor's own instruction, each over every fourth word of 8 bytes; a CRC alone waits
 * for its own last result. What it replaces, FNV-1a over 64-bit words, was as slow as its multiplication and missed changes
 * of a certain shape: the highest bit of two words, the alpha of two pixels, flipped in it and flipped back.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RW_PAGES_H
#define RW_PAGES_H

#include <arm_acle.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t
rw_pages_hash(const uint8_t *bytes, size_t length)
{
	uint32_t a = ~0u, b = ~1u, c = ~2u, d = ~3u;
	uint64_t w[4];
	size_t x = 0;

	for (; x + sizeof(w) <= length; x += sizeof(w)) {
		memcpy(w, bytes + x, sizeof(w));
		a = __crc32cd(a, w[0]);
		b = __crc32cd(b, w[1]);
		c = __crc32cd(c, w[2]);
		d = __crc32cd(d, w[3]);
	}
	for (; x < length; x++) {
		a = __crc32cb(a, bytes[x]);
	}
	/* the four in 64 bits, with the length: each step can be undone, so a change of one of them is never lost */
	uint64_t h = ((uint64_t)a << 32 | b) ^ (uint64_t)length * 0x9e3779b97f4a7c15ull;

	h = (h ^ h >> 32) * 0xd6e8feb86659fd93ull;
	h ^= (uint64_t)c << 32 | d;
	return (h ^ h >> 32) * 0xd6e8feb86659fd93ull;
}

#endif /* RW_PAGES_H */
