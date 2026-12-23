/*
 * ycbcr_numbers.h: how a Y'CbCr surface keeps a colour, as the shaders of a recording's target read
 * it (rw_ycbcr_load.metal, rw_ycbcr_luma.metal, rw_ycbcr_chroma.metal) and as ycbcr_target.m fills
 * it in. Shared by C and Metal.
 *
 * A "code" is a sample's number, 0 to 255 or 0 to 1023.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_YCBCR_NUMBERS_H
#define DTV_YCBCR_NUMBERS_H

#ifdef __METAL_VERSION__
typedef float4 ycbcr_float4;
typedef uint4 ycbcr_uint4;
#else
#include <stdint.h>
typedef struct {
	float x, y, z, w;
} __attribute__((aligned(16))) ycbcr_float4;
typedef struct {
	uint32_t x, y, z, w;
} __attribute__((aligned(16))) ycbcr_uint4;
#endif

struct ycbcr_numbers {
	/* codes, of (red, green, blue, 1) */
	ycbcr_float4 luma, cb, cr;
	/* colours, of the codes (luma, Cb, Cr, 1) */
	ycbcr_float4 red, green, blue;
	/* x: the code that a texture reads as 1.0; y: how close to a code a colour that RGB cannot
	 * show must be to be the one the surface has */
	ycbcr_float4 scale;
	/* the picture's width and height, and the pixels one chroma sample covers in each direction
	 */
	ycbcr_uint4 size;
};

#endif /* DTV_YCBCR_NUMBERS_H */
