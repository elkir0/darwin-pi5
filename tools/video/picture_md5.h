/*
 * picture_md5.h: the MD5 (RFC 1321) of a 4:2:0 video picture, in the order ffmpeg's framemd5
 * hashes a frame.
 *
 * The luma plane, then Cb, then Cr; a row at a time, without the padding of the rows; a sample is a
 * byte at 8 bits, and a 16-bit little-endian word with the value in its low bits at 10 bits (x420
 * and xf20 keep it in the high bits: it is brought down). So the MD5 of a picture is the one of
 * `ffmpeg -i FILE -pix_fmt yuv420p -f framemd5 -` (yuv420p10le at 10 bits) for the same decoded
 * picture, and a run on the board can be checked against a run anywhere.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PICTURE_MD5_H
#define PICTURE_MD5_H

#include <CoreVideo/CoreVideo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct md5 {
	uint32_t a, b, c, d;
	uint64_t bits;
	uint8_t block[64];
	unsigned used;
};

void md5_init(struct md5 *m);
void md5_update(struct md5 *m, const void *data, size_t bytes);
void md5_final(struct md5 *m, uint8_t digest[16]);
void md5_hex(const uint8_t digest[16], char out[33]);

/* Hashes the picture into m (which the caller started). False when it cannot be locked, or when
 * its format is not 4:2:0 of 8 or 10 bits in two planes (420v, 420f, x420, xf20) or three. */
bool picture_md5(CVPixelBufferRef picture, struct md5 *m);

#ifdef __cplusplus
}
#endif

#endif /* PICTURE_MD5_H */
