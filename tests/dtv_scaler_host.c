/*
 * Host-side unit tests for iokit/Kernel/arm/dtv_scaler_copy.c, the CPU copy
 * and nearest-neighbour scaler added to XNU by patch
 * 0074-iokit-AppleM2ScalerCSCDriver-a-scaler-of-ours-that-copies-by-the-CPU.patch.
 *
 * Exercises 0x170-byte transform request parsing, identity copies with row
 * padding, destination sub-rectangles, integer / non-integer / vertical
 * nearest-neighbour scaling, 16.16 fixed-point source rectangles, clipping,
 * invalid image / overflow rejection, and same-buffer overlapping copies.
 * Prints "scaler: N checks passed" on success and exits non-zero on failure.
 *
 * Built and executed under ASan + UBSan by tests/test_dtv_scaler.py.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_scaler_copy.h"

static int g_checks = 0;

static void fail(const char *name, const char *detail)
{
	fprintf(stderr, "scaler: FAIL: %s (%s)\n", name, detail);
	exit(1);
}

#define CHECK(cond, name)                                                                          \
	do {                                                                                       \
		if (!(cond)) {                                                                     \
			fail((name), #cond);                                                       \
		}                                                                                  \
		g_checks++;                                                                        \
	} while (0)

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)(v & 0xffffffffu));
	put_le32(p + 4, (uint32_t)(v >> 32));
}

static void put_le32s(uint8_t *p, int32_t v)
{
	uint32_t u;
	memcpy(&u, &v, sizeof(u));
	put_le32(p, u);
}

static uint32_t pixel_at(const struct dtv_scaler_image *img, uint32_t x, uint32_t y)
{
	uint32_t v;
	memcpy(&v, img->base + (size_t)y * img->bytes_per_row + (size_t)x * 4u, 4u);
	return v;
}

static void set_pixel(const struct dtv_scaler_image *img, uint32_t x, uint32_t y, uint32_t v)
{
	memcpy(img->base + (size_t)y * img->bytes_per_row + (size_t)x * 4u, &v, 4u);
}

static struct dtv_scaler_image alloc_image(uint32_t w, uint32_t h, uint32_t extra_stride,
					   uint8_t fill_byte)
{
	struct dtv_scaler_image img;
	img.width = w;
	img.height = h;
	img.bytes_per_row = w * 4u + extra_stride;
	img.length = (size_t)img.bytes_per_row * h;
	img.base = (uint8_t *)malloc(img.length);
	if (img.base == NULL) {
		fail("alloc_image", "malloc returned NULL");
	}
	memset(img.base, fill_byte, img.length);
	return img;
}

static uint32_t pattern_pixel(uint32_t x, uint32_t y)
{
	return 0xff000000u | ((y & 0xffu) << 16) | ((x & 0xffu) << 8) |
	       (((x * 7u + y * 13u) ^ 0x5au) & 0xffu);
}

static void fill_pattern(const struct dtv_scaler_image *img)
{
	for (uint32_t y = 0; y < img->height; y++) {
		for (uint32_t x = 0; x < img->width; x++) {
			set_pixel(img, x, y, pattern_pixel(x, y));
		}
	}
}

static void fill_solid(const struct dtv_scaler_image *img, uint32_t color)
{
	for (uint32_t y = 0; y < img->height; y++) {
		for (uint32_t x = 0; x < img->width; x++) {
			set_pixel(img, x, y, color);
		}
	}
}

static void test_parse(void)
{
	uint8_t buf[DTV_SCALER_REQUEST_SIZE + 16];
	struct dtv_scaler_request req;

	memset(buf, 0xaa, sizeof(buf));
	put_le32(buf + 0x00, 0x11223344u);
	put_le32(buf + 0x04, 0x55667788u);
	put_le64(buf + 0x08, 0x0102030405060708ULL);
	put_le64(buf + 0x10, 0x1112131415161718ULL);
	put_le64(buf + 0x18, 0x2122232425262728ULL);
	put_le64(buf + 0x20, 0x3132333435363738ULL);
	put_le64(buf + 0x28, (12ULL << 16) | 0x8000ULL);
	put_le64(buf + 0x30, (34ULL << 16) | 0x4000ULL);
	put_le64(buf + 0x38, (560ULL << 16) | 0xc000ULL);
	put_le64(buf + 0x40, (780ULL << 16) | 0x0001ULL);
	put_le32s(buf + 0x58, -17);
	put_le32s(buf + 0x5c, -23);
	put_le32s(buf + 0x60, 1920);
	put_le32s(buf + 0x64, 1080);

	CHECK(dtv_scaler_parse(buf, DTV_SCALER_REQUEST_SIZE, &req) == 0, "parse exact 0x170");
	CHECK(req.src_id == 0x11223344u, "parse src_id");
	CHECK(req.dst_id == 0x55667788u, "parse dst_id");
	CHECK(req.callback == 0x0102030405060708ULL, "parse callback");
	CHECK(req.refcon == 0x1112131415161718ULL, "parse refcon");
	CHECK(req.arg == 0x2122232425262728ULL, "parse arg");
	CHECK(req.flags == 0x3132333435363738ULL, "parse flags");
	CHECK(req.src_x_fp == ((12ULL << 16) | 0x8000ULL), "parse src_x_fp");
	CHECK(req.src_y_fp == ((34ULL << 16) | 0x4000ULL), "parse src_y_fp");
	CHECK(req.src_w_fp == ((560ULL << 16) | 0xc000ULL), "parse src_w_fp");
	CHECK(req.src_h_fp == ((780ULL << 16) | 0x0001ULL), "parse src_h_fp");
	CHECK(req.dst_x == -17, "parse dst_x negative");
	CHECK(req.dst_y == -23, "parse dst_y negative");
	CHECK(req.dst_w == 1920, "parse dst_w");
	CHECK(req.dst_h == 1080, "parse dst_h");

	CHECK(dtv_scaler_parse(buf, sizeof(buf), &req) == 0, "parse larger buffer");
	CHECK(dtv_scaler_parse(buf, DTV_SCALER_REQUEST_SIZE - 1u, &req) < 0, "parse short by 1");
	CHECK(dtv_scaler_parse(buf, 0, &req) < 0, "parse len 0");
	CHECK(dtv_scaler_parse(NULL, DTV_SCALER_REQUEST_SIZE, &req) < 0, "parse NULL buf");
	CHECK(dtv_scaler_parse(buf, DTV_SCALER_REQUEST_SIZE, NULL) < 0, "parse NULL out");
}

static void test_identity_copy(void)
{
	struct dtv_scaler_image src = alloc_image(64, 32, 16, 0x11);
	struct dtv_scaler_image dst = alloc_image(64, 32, 32, 0x22);
	struct dtv_scaler_request req;

	fill_pattern(&src);
	memset(&req, 0, sizeof(req));
	/* Zero sizes mean whole source and whole destination. */
	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "identity 64x32 zero sizes");

	int all_eq = 1;
	int pad_ok = 1;
	for (uint32_t y = 0; y < 32; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			if (pixel_at(&dst, x, y) != pixel_at(&src, x, y)) {
				all_eq = 0;
			}
		}
		for (uint32_t p = 64u * 4u; p < dst.bytes_per_row; p++) {
			if (dst.base[(size_t)y * dst.bytes_per_row + p] != 0x22) {
				pad_ok = 0;
			}
		}
	}
	CHECK(all_eq, "identity 64x32 every pixel equal");
	CHECK(pad_ok, "identity 64x32 row padding untouched");

	/* Explicit sizes matching full image. */
	fill_solid(&dst, 0xdeadbeefu);
	req.src_w_fp = 64ULL << 16;
	req.src_h_fp = 32ULL << 16;
	req.dst_w = 64;
	req.dst_h = 32;
	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "identity 64x32 explicit sizes");
	all_eq = 1;
	for (uint32_t y = 0; y < 32; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			if (pixel_at(&dst, x, y) != pixel_at(&src, x, y)) {
				all_eq = 0;
			}
		}
	}
	CHECK(all_eq, "identity 64x32 explicit every pixel equal");

	free(src.base);
	free(dst.base);
}

static void test_dst_subrect(void)
{
	const uint32_t sentinel = 0xaabbccddu;
	struct dtv_scaler_image src = alloc_image(16, 12, 0, 0);
	struct dtv_scaler_image dst = alloc_image(64, 32, 8, 0);
	struct dtv_scaler_request req;

	fill_pattern(&src);
	fill_solid(&dst, sentinel);
	memset(&req, 0, sizeof(req));
	req.dst_x = 10;
	req.dst_y = 6;
	req.dst_w = 16;
	req.dst_h = 12;

	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "dst subrect copy");

	int inside_ok = 1;
	int outside_ok = 1;
	for (uint32_t y = 0; y < 32; y++) {
		for (uint32_t x = 0; x < 64; x++) {
			if (x >= 10 && x < 26 && y >= 6 && y < 18) {
				if (pixel_at(&dst, x, y) != pixel_at(&src, x - 10, y - 6)) {
					inside_ok = 0;
				}
			} else {
				if (pixel_at(&dst, x, y) != sentinel) {
					outside_ok = 0;
				}
			}
		}
	}
	CHECK(inside_ok, "dst subrect inside pixels match");
	CHECK(outside_ok, "dst subrect outside pixels untouched");

	free(src.base);
	free(dst.base);
}

static void test_scale_2x_up_and_down(void)
{
	/* 2x upscale: 8x6 -> 16x12 */
	struct dtv_scaler_image small = alloc_image(8, 6, 4, 0);
	struct dtv_scaler_image big = alloc_image(16, 12, 8, 0);
	struct dtv_scaler_request req;

	fill_pattern(&small);
	fill_solid(&big, 0);
	memset(&req, 0, sizeof(req));

	CHECK(dtv_scaler_transform(&small, &big, &req) == 0, "2x upscale");
	int up_ok = 1;
	for (uint32_t y = 0; y < 12; y++) {
		for (uint32_t x = 0; x < 16; x++) {
			if (pixel_at(&big, x, y) != pixel_at(&small, x / 2u, y / 2u)) {
				up_ok = 0;
			}
		}
	}
	CHECK(up_ok, "2x upscale pixel by pixel");

	/* 2x downscale: 16x12 -> 8x6 */
	fill_pattern(&big);
	fill_solid(&small, 0);
	CHECK(dtv_scaler_transform(&big, &small, &req) == 0, "2x downscale");
	int down_ok = 1;
	for (uint32_t y = 0; y < 6; y++) {
		for (uint32_t x = 0; x < 8; x++) {
			if (pixel_at(&small, x, y) != pixel_at(&big, x * 2u, y * 2u)) {
				down_ok = 0;
			}
		}
	}
	CHECK(down_ok, "2x downscale pixel by pixel");

	free(small.base);
	free(big.base);
}

static void test_non_integer_and_vertical_scale(void)
{
	struct dtv_scaler_image s = alloc_image(5, 3, 0, 0);
	struct dtv_scaler_image d = alloc_image(11, 7, 0, 0);
	struct dtv_scaler_request req;

	fill_pattern(&s);
	memset(&req, 0, sizeof(req));
	CHECK(dtv_scaler_transform(&s, &d, &req) == 0, "non-integer upscale 5x3->11x7");
	int ok = 1;
	for (uint32_t y = 0; y < 7; y++) {
		for (uint32_t x = 0; x < 11; x++) {
			uint32_t sx = (uint32_t)(((uint64_t)x * 5u) / 11u);
			uint32_t sy = (uint32_t)(((uint64_t)y * 3u) / 7u);
			if (pixel_at(&d, x, y) != pixel_at(&s, sx, sy)) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "non-integer upscale 5x3->11x7 exact");

	/* Vertical-only scale (c_sw == c_dw, c_sh != c_dh). */
	struct dtv_scaler_image v = alloc_image(5, 9, 0, 0);
	CHECK(dtv_scaler_transform(&s, &v, &req) == 0, "vertical-only scale 5x3->5x9");
	ok = 1;
	for (uint32_t y = 0; y < 9; y++) {
		for (uint32_t x = 0; x < 5; x++) {
			uint32_t sy = (uint32_t)(((uint64_t)y * 3u) / 9u);
			if (pixel_at(&v, x, y) != pixel_at(&s, x, sy)) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "vertical-only scale 5x3->5x9 exact");

	free(s.base);
	free(d.base);
	free(v.base);
}

static void test_fixed_point_source_rect(void)
{
	const uint32_t sentinel = 0x12345678u;
	struct dtv_scaler_image src = alloc_image(20, 16, 0, 0);
	struct dtv_scaler_image dst = alloc_image(12, 10, 0, 0);
	struct dtv_scaler_request req;

	fill_pattern(&src);
	fill_solid(&dst, sentinel);
	memset(&req, 0, sizeof(req));
	/* 16.16 origin (3.75, 2.5) -> (3, 2); size (4.9999, 3.25) -> (4, 3). */
	req.src_x_fp = (3ULL << 16) | 0xc000ULL;
	req.src_y_fp = (2ULL << 16) | 0x8000ULL;
	req.src_w_fp = (4ULL << 16) | 0xffffULL;
	req.src_h_fp = (3ULL << 16) | 0x4000ULL;
	req.dst_x = 1;
	req.dst_y = 2;
	req.dst_w = 4;
	req.dst_h = 3;

	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "16.16 src origin and size");
	int ok = 1;
	for (uint32_t y = 0; y < 10; y++) {
		for (uint32_t x = 0; x < 12; x++) {
			if (x >= 1 && x < 5 && y >= 2 && y < 5) {
				if (pixel_at(&dst, x, y) !=
				    pixel_at(&src, 3u + (x - 1u), 2u + (y - 2u))) {
					ok = 0;
				}
			} else if (pixel_at(&dst, x, y) != sentinel) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "16.16 src rounded down and outside untouched");

	/* Non-zero fractional width < 1.0 rounds down to 0 -> empty rect, no write. */
	fill_solid(&dst, sentinel);
	req.src_w_fp = 0x8000ULL;
	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "16.16 sub-pixel width -> empty");
	ok = 1;
	for (uint32_t y = 0; y < 10; y++) {
		for (uint32_t x = 0; x < 12; x++) {
			if (pixel_at(&dst, x, y) != sentinel) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "16.16 sub-pixel width dst untouched");

	free(src.base);
	free(dst.base);
}

static void test_clipping(void)
{
	const uint32_t sentinel = 0x55aa55aau;
	/* Tight buffers (extra_stride = 0) so ASan catches any 1-byte overflow. */
	struct dtv_scaler_image src = alloc_image(16, 12, 0, 0);
	struct dtv_scaler_image dst = alloc_image(16, 12, 0, 0);
	struct dtv_scaler_request req;

	fill_pattern(&src);
	fill_solid(&dst, sentinel);

	/* Destination rect extending past right and bottom edges. */
	memset(&req, 0, sizeof(req));
	req.dst_x = 8;
	req.dst_y = 6;
	req.dst_w = 40;
	req.dst_h = 30;
	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "clip dst larger than dst");

	int ok = 1;
	for (uint32_t y = 0; y < 12; y++) {
		for (uint32_t x = 0; x < 16; x++) {
			if (x >= 8 && y >= 6) {
				uint32_t sx = (uint32_t)(((uint64_t)(x - 8u) * 16u) / 8u);
				uint32_t sy = (uint32_t)(((uint64_t)(y - 6u) * 12u) / 6u);
				if (pixel_at(&dst, x, y) != pixel_at(&src, sx, sy)) {
					ok = 0;
				}
			} else if (pixel_at(&dst, x, y) != sentinel) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "clip dst larger than dst pixels and sentinel");

	/* Negative destination origin extending into dst. */
	fill_solid(&dst, sentinel);
	memset(&req, 0, sizeof(req));
	req.dst_x = -4;
	req.dst_y = -3;
	req.dst_w = 10;
	req.dst_h = 8;
	CHECK(dtv_scaler_transform(&src, &dst, &req) == 0, "clip negative dst origin");
	ok = 1;
	for (uint32_t y = 0; y < 12; y++) {
		for (uint32_t x = 0; x < 16; x++) {
			if (x < 6 && y < 5) {
				uint32_t sx = (uint32_t)(((uint64_t)x * 16u) / 6u);
				uint32_t sy = (uint32_t)(((uint64_t)y * 12u) / 5u);
				if (pixel_at(&dst, x, y) != pixel_at(&src, sx, sy)) {
					ok = 0;
				}
			} else if (pixel_at(&dst, x, y) != sentinel) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "clip negative dst origin pixels and sentinel");

	/* Source rect partly outside the source (clipped to [10,16) x [8,12) = 6x4). */
	struct dtv_scaler_image dst64 = alloc_image(6, 4, 0, 0);
	fill_solid(&dst64, sentinel);
	memset(&req, 0, sizeof(req));
	req.src_x_fp = 10ULL << 16;
	req.src_y_fp = 8ULL << 16;
	req.src_w_fp = 20ULL << 16;
	req.src_h_fp = 20ULL << 16;
	CHECK(dtv_scaler_transform(&src, &dst64, &req) == 0, "clip src partly outside");
	ok = 1;
	for (uint32_t y = 0; y < 4; y++) {
		for (uint32_t x = 0; x < 6; x++) {
			if (pixel_at(&dst64, x, y) != pixel_at(&src, 10u + x, 8u + y)) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "clip src partly outside exact pixels");

	/* Completely outside source -> empty -> returns 0, dst untouched. */
	fill_solid(&dst64, sentinel);
	req.src_x_fp = 20ULL << 16;
	CHECK(dtv_scaler_transform(&src, &dst64, &req) == 0, "clip src completely outside");
	CHECK(pixel_at(&dst64, 0, 0) == sentinel, "clip src completely outside untouched");

	/* Completely outside destination -> empty -> returns 0, dst untouched. */
	memset(&req, 0, sizeof(req));
	req.dst_x = -20;
	req.dst_w = 10;
	CHECK(dtv_scaler_transform(&src, &dst64, &req) == 0, "clip dst completely outside");
	CHECK(pixel_at(&dst64, 0, 0) == sentinel, "clip dst completely outside untouched");

	/* Negative destination width -> empty -> returns 0, dst untouched. */
	memset(&req, 0, sizeof(req));
	req.dst_w = -5;
	CHECK(dtv_scaler_transform(&src, &dst64, &req) == 0, "negative dst_w -> empty");
	CHECK(pixel_at(&dst64, 0, 0) == sentinel, "negative dst_w untouched");

	free(src.base);
	free(dst.base);
	free(dst64.base);
}

static void test_rejections(void)
{
	struct dtv_scaler_image good_src = alloc_image(8, 4, 8, 0);
	struct dtv_scaler_image good_dst = alloc_image(8, 4, 8, 0);
	struct dtv_scaler_image bad;
	struct dtv_scaler_request req;

	fill_pattern(&good_src);
	memset(&req, 0, sizeof(req));

	/* NULL pointers */
	CHECK(dtv_scaler_transform(NULL, &good_dst, &req) < 0, "reject NULL src");
	CHECK(dtv_scaler_transform(&good_src, NULL, &req) < 0, "reject NULL dst");
	CHECK(dtv_scaler_transform(&good_src, &good_dst, NULL) < 0, "reject NULL req");

	bad = good_src;
	bad.base = NULL;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0, "reject NULL src->base");
	CHECK(dtv_scaler_transform(&good_src, &bad, &req) < 0, "reject NULL dst->base");

	/* Zero-sized images */
	bad = good_src;
	bad.width = 0;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0, "reject src width 0");
	CHECK(dtv_scaler_transform(&good_src, &bad, &req) < 0, "reject dst width 0");

	bad = good_src;
	bad.height = 0;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0, "reject src height 0");
	CHECK(dtv_scaler_transform(&good_src, &bad, &req) < 0, "reject dst height 0");

	/* bytes_per_row < width * 4 */
	bad = good_src;
	bad.bytes_per_row = bad.width * 4u - 1u;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0, "reject src bpr < width*4");
	CHECK(dtv_scaler_transform(&good_src, &bad, &req) < 0, "reject dst bpr < width*4");

	/* length < bytes_per_row * (height - 1) + width * 4 */
	size_t exact_min =
	    (size_t)good_src.bytes_per_row * (good_src.height - 1u) + (size_t)good_src.width * 4u;
	bad = good_src;
	bad.length = exact_min - 1u;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0, "reject src length too small by 1");
	CHECK(dtv_scaler_transform(&good_src, &bad, &req) < 0, "reject dst length too small by 1");

	/* Exact minimum length (last row without trailing stride padding) must succeed. */
	struct dtv_scaler_image exact_src = good_src;
	struct dtv_scaler_image exact_dst = good_dst;
	exact_src.length = exact_min;
	exact_dst.length = exact_min;
	CHECK(dtv_scaler_transform(&exact_src, &exact_dst, &req) == 0,
	      "accept exact minimum length");

	/* Overflow guards: 32-bit width*4 and (height-1)*bytes_per_row must not wrap */
	bad = good_src;
	bad.width = 0x40000001u;
	bad.bytes_per_row = 4u;
	bad.length = good_src.length;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0, "reject width*4 32-bit wrap");

	bad = good_src;
	bad.width = 1u;
	bad.height = 0x10001u;
	bad.bytes_per_row = 0x10000u;
	bad.length = good_src.length;
	CHECK(dtv_scaler_transform(&bad, &good_dst, &req) < 0,
	      "reject stride*(height-1) 32-bit wrap");

	free(good_src.base);
	free(good_dst.base);
}

static void test_aliasing_buffer(void)
{
	struct dtv_scaler_image img = alloc_image(16, 12, 0, 0);
	struct dtv_scaler_image ref = alloc_image(16, 12, 0, 0);
	struct dtv_scaler_request req;

	fill_pattern(&img);
	fill_pattern(&ref);
	memset(&req, 0, sizeof(req));
	req.src_x_fp = 0;
	req.src_y_fp = 0;
	req.src_w_fp = 8ULL << 16;
	req.src_h_fp = 6ULL << 16;
	req.dst_x = 2;
	req.dst_y = 2;
	req.dst_w = 8;
	req.dst_h = 6;

	CHECK(dtv_scaler_transform(&img, &img, &req) == 0, "same-buffer overlapping copy");
	int ok = 1;
	for (uint32_t y = 0; y < 6; y++) {
		for (uint32_t x = 0; x < 8; x++) {
			if (pixel_at(&img, x + 2u, y + 2u) != pixel_at(&ref, x, y)) {
				ok = 0;
			}
		}
	}
	CHECK(ok, "same-buffer overlapping copy pixels match");

	free(img.base);
	free(ref.base);
}

int main(void)
{
	test_parse();
	test_identity_copy();
	test_dst_subrect();
	test_scale_2x_up_and_down();
	test_non_integer_and_vertical_scale();
	test_fixed_point_source_rect();
	test_clipping();
	test_rejections();
	test_aliasing_buffer();

	printf("scaler: %d checks passed\n", g_checks);
	return 0;
}
