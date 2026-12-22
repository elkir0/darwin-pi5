/*
 * v3d_readback_host.c: a tiled texture written, then read back whole and in random boxes, through
 * libdtv-air and Mesa's v3d driver over the fake kernel (tests/test_v3d_readback.py builds and
 * runs it). The reading goes straight into the caller's rows, in bands on several cores
 * (mesa-patches/0023): each byte must be right, and none outside the box touched.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#define GUARD 0xa5

static uint32_t seed = 1;

static uint32_t rnd(uint32_t n)
{
	seed = seed * 1664525u + 1013904223u;
	return (uint32_t)(((uint64_t)seed * n) >> 32);
}

static int check(struct rwa_device *device, unsigned format, unsigned cpp, unsigned w, unsigned h)
{
	char why[512] = "";
	/* 2D (2), render target and read (5): what a window's image is */
	struct rwa_texture_shape shape = {.pixel_format = format,
	                                  .type = 2,
	                                  .width = w,
	                                  .height = h,
	                                  .depth = 1,
	                                  .array_length = 1,
	                                  .mip_levels = 1,
	                                  .sample_count = 1,
	                                  .usage = 5};
	struct rwa_texture *t = rwa_texture_create(device, &shape, why, sizeof(why));
	uint8_t *in = malloc((size_t)w * h * cpp);
	int bad = 0;

	if (t == NULL) {
		printf("format %u %ux%u: %s\n", format, w, h, why);
		return 1;
	}
	for (size_t i = 0; i < (size_t)w * h * cpp; i++)
		in[i] = (uint8_t)rnd(256);
	unsigned zero[3] = {0, 0, 0}, all[3] = {w, h, 1};
	if (rwa_texture_write(t, 0, 0, zero, all, in, (size_t)w * cpp, why, sizeof(why)) != 0) {
		printf("write: %s\n", why);
		return 1;
	}
	for (int turn = 0; turn < 24 && bad == 0; turn++) {
		unsigned at[3] = {0, 0, 0}, size[3] = {w, h, 1};
		if (turn != 0) {
			at[0] = rnd(w), at[1] = rnd(h);
			size[0] = 1 + rnd(w - at[0]), size[1] = 1 + rnd(h - at[1]);
		}
		size_t row = (size_t)size[0] * cpp + (turn & 1 ? 64 : 0), n = row * size[1];
		uint8_t *out = malloc(n + 64);
		memset(out, GUARD, n + 64);
		if (rwa_texture_read(t, 0, 0, at, size, out, row, why, sizeof(why)) != 0) {
			printf("read: %s\n", why);
			bad = 1;
		}
		for (unsigned y = 0; y < size[1] && !bad; y++) {
			const uint8_t *want = in + ((size_t)(at[1] + y) * w + at[0]) * cpp;
			bad = memcmp(out + y * row, want, (size_t)size[0] * cpp) != 0;
			for (size_t x = (size_t)size[0] * cpp; x < row && !bad; x++)
				bad = out[y * row + x] != GUARD;
			if (bad)
				printf("format %u %ux%u: box %u,%u %ux%u wrong at row %u\n", format,
				       w, h, at[0], at[1], size[0], size[1], y);
		}
		for (size_t x = n; x < n + 64 && !bad; x++)
			bad = out[x] != GUARD;
		free(out);
	}
	rwa_texture_destroy(t);
	free(in);
	return bad;
}

int main(void)
{
	/* MTLPixelFormat: R8Unorm, RG8Unorm, BGRA8Unorm, RGBA16Float, RGBA32Float */
	static const struct {
		unsigned format, cpp;
	} formats[] = {{10, 1}, {30, 2}, {80, 4}, {115, 8}, {125, 16}};
	static const unsigned sizes[][2] = {{1, 1},     {3, 5},      {16, 16},    {64, 700},
	                                    {257, 131}, {1324, 940}, {1920, 1080}};
	char why[512] = "";
	struct rwa_device *device = rwa_device_open(why, sizeof(why));
	int bad = 0, n = 0;

	if (device == NULL) {
		printf("no device: %s\n", why);
		return 1;
	}
	for (size_t f = 0; f < sizeof(formats) / sizeof(formats[0]); f++)
		for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++, n++)
			bad += check(device, formats[f].format, formats[f].cpp, sizes[s][0],
			             sizes[s][1]);
	rwa_device_close(device);
	printf("%d textures, %d wrong\n", n, bad);
	return bad != 0;
}
