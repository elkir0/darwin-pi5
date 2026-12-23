/*
 * picture_md5.c: the MD5 of a 4:2:0 video picture (picture_md5.h).
 *
 * SPDX-License-Identifier: MIT
 */
#include "picture_md5.h"

#include <stdlib.h>
#include <string.h>

/* ---- MD5, RFC 1321 -----------------------------------------------------------------------------
 */

static uint32_t left(uint32_t x, unsigned n)
{
	return x << n | x >> (32 - n);
}

/* floor(2^32 * |sin(i + 1)|) */
static const uint32_t K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const unsigned shifts[4][4] = {
    {7, 12, 17, 22},
    {5, 9, 14, 20},
    {4, 11, 16, 23},
    {6, 10, 15, 21},
};

static void compress(struct md5 *m, const uint8_t *p)
{
	uint32_t x[16], a, b, c, d;
	unsigned i, round;

	for (i = 0; i < 16; i++)
		x[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 |
		       (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
	a = m->a;
	b = m->b;
	c = m->c;
	d = m->d;
	for (round = 0; round < 4; round++) {
		for (i = 0; i < 16; i++) {
			unsigned k = round == 0	  ? i
				     : round == 1 ? (5 * i + 1) & 15
				     : round == 2 ? (3 * i + 5) & 15
						  : (7 * i) & 15;
			uint32_t f = round == 0	  ? (b & c) | (~b & d)
				     : round == 1 ? (d & b) | (~d & c)
				     : round == 2 ? b ^ c ^ d
						  : c ^ (b | ~d);
			uint32_t next =
			    b + left(a + f + x[k] + K[16 * round + i], shifts[round][i & 3]);

			a = d;
			d = c;
			c = b;
			b = next;
		}
	}
	m->a += a;
	m->b += b;
	m->c += c;
	m->d += d;
}

void md5_init(struct md5 *m)
{
	m->a = 0x67452301;
	m->b = 0xefcdab89;
	m->c = 0x98badcfe;
	m->d = 0x10325476;
	m->bits = 0;
	m->used = 0;
}

void md5_update(struct md5 *m, const void *data, size_t bytes)
{
	const uint8_t *p = data;

	m->bits += (uint64_t)bytes << 3;
	while (bytes) {
		if (!m->used && bytes >= 64) {
			compress(m, p);
			p += 64;
			bytes -= 64;
			continue;
		}
		{
			size_t n = 64 - m->used < bytes ? 64 - m->used : bytes;

			memcpy(m->block + m->used, p, n);
			m->used = (unsigned)(m->used + n);
			p += n;
			bytes -= n;
			if (m->used == 64) {
				compress(m, m->block);
				m->used = 0;
			}
		}
	}
}

void md5_final(struct md5 *m, uint8_t digest[16])
{
	uint8_t tail[72];
	uint64_t bits = m->bits;
	size_t pad = m->used < 56 ? 56 - m->used : 120 - m->used;
	unsigned i;

	memset(tail, 0, sizeof tail);
	tail[0] = 0x80;
	for (i = 0; i < 8; i++)
		tail[pad + i] = (uint8_t)(bits >> (8 * i));
	md5_update(m, tail, pad + 8);
	for (i = 0; i < 16; i++)
		digest[i] = (uint8_t)(i < 4    ? m->a >> (8 * i)
				      : i < 8  ? m->b >> (8 * (i - 4))
				      : i < 12 ? m->c >> (8 * (i - 8))
					       : m->d >> (8 * (i - 12)));
}

void md5_hex(const uint8_t digest[16], char out[33])
{
	static const char digits[] = "0123456789abcdef";
	unsigned i;

	for (i = 0; i < 16; i++) {
		out[2 * i] = digits[digest[i] >> 4];
		out[2 * i + 1] = digits[digest[i] & 15];
	}
	out[32] = '\0';
}

/* ---- a picture ---------------------------------------------------------------------------------
 */

/* rows rows of samples samples, every other sample when step is 2 (the even ones, or the odd
 * ones with phase 1), each brought down by shift and written as it is hashed. */
static bool hash_plane(struct md5 *m, const uint8_t *base, size_t stride, uint32_t rows,
		       uint32_t samples, size_t sample, unsigned shift, uint32_t step,
		       uint32_t phase)
{
	uint8_t *scratch = NULL;
	uint32_t r;

	if (step != 1 || shift) {
		scratch = malloc((size_t)samples * sample);
		if (!scratch)
			return false;
	}
	for (r = 0; r < rows; r++) {
		const uint8_t *row = base + (size_t)r * stride;

		if (!scratch)
			md5_update(m, row, samples * sample);
		else {
			uint32_t i;

			for (i = 0; i < samples; i++) {
				const uint8_t *s = row + ((size_t)step * i + phase) * sample;

				if (sample == 1)
					scratch[i] = s[0];
				else {
					uint16_t word;

					memcpy(&word, s, 2);
					word = (uint16_t)(word >> shift);
					memcpy(scratch + 2 * i, &word, 2);
				}
			}
			md5_update(m, scratch, (size_t)samples * sample);
		}
	}
	free(scratch);
	return true;
}

bool picture_md5(CVPixelBufferRef picture, struct md5 *m)
{
	int planes, good = false;
	size_t sample;
	unsigned shift;

	if (!picture || !m)
		return false;
	/* The format says the sample: x420 and xf20 keep their 10 bits in the high bits of 16 */
	switch (CVPixelBufferGetPixelFormatType(picture)) {
	case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
	case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
	case kCVPixelFormatType_420YpCbCr8Planar:
	case kCVPixelFormatType_420YpCbCr8PlanarFullRange:
		sample = 1;
		shift = 0;
		break;
	case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
	case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
		sample = 2;
		shift = 6;
		break;
	default:
		return false;
	}
	planes = CVPixelBufferGetPlaneCount(picture);
	if (CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly))
		return false;
	{
		int32_t width = CVPixelBufferGetWidth(picture),
			height = CVPixelBufferGetHeight(picture);
		const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(picture, 0);

		if (!y || (width & 1) || (height & 1))
			goto unlock;
		if (!hash_plane(m, y, CVPixelBufferGetBytesPerRowOfPlane(picture, 0),
				(uint32_t)height, (uint32_t)width, sample, shift, 1, 0))
			goto unlock;
		if (planes == 2) { /* Cb and Cr interleaved in one plane */
			const uint8_t *c = CVPixelBufferGetBaseAddressOfPlane(picture, 1);

			if (!c || CVPixelBufferGetHeightOfPlane(picture, 1) != (size_t)height / 2)
				goto unlock;
			if (!hash_plane(m, c, CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
					(uint32_t)height / 2, (uint32_t)width / 2, sample, shift, 2,
					0))
				goto unlock;
			if (!hash_plane(m, c, CVPixelBufferGetBytesPerRowOfPlane(picture, 1),
					(uint32_t)height / 2, (uint32_t)width / 2, sample, shift, 2,
					1))
				goto unlock;
		} else if (planes == 3) {
			int plane;

			for (plane = 1; plane <= 2; plane++) {
				const uint8_t *c =
				    CVPixelBufferGetBaseAddressOfPlane(picture, plane);

				if (!c ||
				    CVPixelBufferGetWidthOfPlane(picture, plane) !=
					(size_t)width / 2 ||
				    CVPixelBufferGetHeightOfPlane(picture, plane) !=
					(size_t)height / 2)
					goto unlock;
				if (!hash_plane(m, c,
						CVPixelBufferGetBytesPerRowOfPlane(picture, plane),
						(uint32_t)height / 2, (uint32_t)width / 2, sample,
						shift, 1, 0))
					goto unlock;
			}
		} else
			goto unlock;
		good = true;
	}
unlock:
	CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	return good;
}
