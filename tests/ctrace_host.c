/*
 * Host checks for tools/gpu/metal/ctrace.h: the arithmetic behind `dtvmetal_ctrace=N`, the
 * trace of a compute dispatch's textures and buffers (tools/gpu/metal/README.md).
 *
 * Compiled and run by tests/test_ctrace.py under ASan and UBSan with the host compiler, so
 * that what a trace line says about a texture is checked here rather than guessed at from a
 * guest's log. Prints one line per check and ends with "N checks, F failed", exit 1 on any
 * failure.
 *
 * SPDX-License-Identifier: MIT
 */

#define _DEFAULT_SOURCE 1   /* O_CLOEXEC under -std=c11 on glibc */

#include "ctrace.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Metal's numbers, spelled out where a test reads them: a mismatch with
 * Metal/MTLPixelFormat.h must be a failure here and not a quiet misreading of a guest's
 * trace. */
#define FMT_R8UNORM        10
#define FMT_R16UNORM       20
#define FMT_R16FLOAT       25
#define FMT_R32FLOAT       55
#define FMT_RG16UNORM      60
#define FMT_RGB10A2UNORM   90
#define FMT_BGR10A2UNORM   94
#define FMT_RGBA8UNORM     70
#define FMT_BGRA8UNORM     80
#define FMT_RGBA16UNORM    110
#define FMT_RGBA16FLOAT    115
#define FMT_RGBA32FLOAT    125
#define FMT_NOT_A_FORMAT   252

static unsigned checks;
static unsigned failed;

static void
check(int cond, const char *name)
{
	checks++;
	if (!cond) {
		failed++;
		printf("FAIL: %s\n", name);
	}
}

static int
near(double a, double b)
{
	double d = a - b;

	return d < 1e-6 && d > -1e-6;
}

static void
put_f32(uint8_t *p, float v)
{
	memcpy(p, &v, sizeof(v));
}

static void
put_half(uint8_t *p, uint16_t h)
{
	memcpy(p, &h, sizeof(h));
}

/* 2x3 RGBA32Float, in row order: a known texel, a NaN, a texel that is zero throughout, a
 * negative, a +Inf and a positive. */
static void
case_rgba32float(void)
{
	uint8_t texels[3 * 2 * 16];
	struct rw_ct_stats s;
	/* one texel a row index, in this 2x3 image */
	static const unsigned at[6] = { 0, 16, 32, 48, 64, 80 };

	memset(texels, 0, sizeof(texels));
	put_f32(texels + at[0] + 0, 0.25f);
	put_f32(texels + at[0] + 4, 0.5f);
	put_f32(texels + at[0] + 8, 0.75f);
	put_f32(texels + at[0] + 12, 1.0f);
	put_f32(texels + at[1] + 0, (float)NAN);
	/* texel 2 is the zero-filled one */
	put_f32(texels + at[3] + 0, -2.0f);
	put_f32(texels + at[4] + 0, (float)INFINITY);
	put_f32(texels + at[5] + 0, 2.0f);

	rw_ct_stats(texels, 2, 3, 2 * 16, FMT_RGBA32FLOAT, &s);
	check(s.decoded == 1 && s.channels == 4, "rgba32float: decoded, four channels");
	check(s.texels == 6 && s.zero_texels == 1, "rgba32float: six texels, one all-zero");
	check(s.nan[0] == 1 && s.inf[0] == 1 && s.finite[0] == 4,
	      "rgba32float: one NaN, one Inf, four finite");
	check(near(s.min[0], -2.0) && near(s.max[0], 2.0), "rgba32float: c0 min and max");
	check(near(s.sum[0] / (double)s.finite[0], (0.25 - 2.0 + 2.0) / 4.0),
	      "rgba32float: c0 mean over the finite values only");
	check(near(s.max[1], 0.5) && near(s.max[3], 1.0), "rgba32float: c1 and c3 max");
	check(s.nan[1] == 0 && s.finite[1] == 6, "rgba32float: c1 has no NaN");
	check(s.hash == rw_ct_hash(texels, sizeof(texels)),
	      "rgba32float: hash covers the tightly packed texels");
}

/* 2x2 RGBA16Float: 1.0, 0.5, -2.0 and a half Inf in one texel; a half NaN in the next. */
static void
case_rgba16float(void)
{
	uint8_t texels[2 * 2 * 8];
	struct rw_ct_stats s;

	memset(texels, 0, sizeof(texels));
	put_half(texels + 0, 0x3c00);   /* 1.0 */
	put_half(texels + 2, 0x3800);   /* 0.5 */
	put_half(texels + 4, 0xc000);   /* -2.0 */
	put_half(texels + 6, 0x7c00);   /* +Inf */
	put_half(texels + 8, 0x7e00);   /* NaN */

	rw_ct_stats(texels, 2, 2, 2 * 8, FMT_RGBA16FLOAT, &s);
	check(s.decoded == 1 && s.channels == 4, "rgba16float: decoded, four channels");
	check(near(s.max[0], 1.0) && near(s.min[0], 0.0), "rgba16float: c0 is 1.0 and 0.0");
	check(near(s.max[1], 0.5), "rgba16float: c1 is 0.5");
	check(near(s.min[2], -2.0), "rgba16float: c2 is -2.0");
	check(s.inf[3] == 1, "rgba16float: c3 holds the half Inf");
	check(s.nan[0] == 1, "rgba16float: c0 holds the half NaN");
	check(s.zero_texels == 2, "rgba16float: the two zero texels are counted");
}

/* 3x1 RGBA8Unorm: 0, 255 and 128 in every channel. */
static void
case_rgba8unorm(void)
{
	uint8_t texels[3 * 4];
	struct rw_ct_stats s;

	memset(texels, 0, sizeof(texels));
	memset(texels + 4, 255, 4);
	memset(texels + 8, 128, 4);

	rw_ct_stats(texels, 3, 1, 3 * 4, FMT_RGBA8UNORM, &s);
	check(s.decoded == 1 && s.channels == 4, "rgba8unorm: decoded, four channels");
	check(near(s.min[0], 0.0) && near(s.max[0], 1.0), "rgba8unorm: 0 and 255 are 0 and 1");
	check(near(128.0 / 255.0, 0.5019607843137255), "rgba8unorm: 128 is 0.50196 in a double");
	check(near(s.sum[0] / (double)s.finite[0], (1.0 + 128.0 / 255.0) / 3.0),
	      "rgba8unorm: mean carries the 128");
	check(s.zero_texels == 1, "rgba8unorm: the zero texel is counted");

	rw_ct_stats(texels + 8, 1, 1, 4, FMT_RGBA8UNORM, &s);
	check(near(s.min[0], 128.0 / 255.0), "rgba8unorm: one texel of 128 decodes to 0.50196");
}

/* BGRA8Unorm reports its channels in MEMORY order: c0 is blue. */
static void
case_bgra8unorm(void)
{
	uint8_t texel[4] = { 10, 20, 30, 40 };
	struct rw_ct_stats s;

	rw_ct_stats(texel, 1, 1, 4, FMT_BGRA8UNORM, &s);
	check(near(s.min[0], 10.0 / 255.0), "bgra8unorm: c0 is the first byte (blue), 10");
	check(near(s.min[1], 20.0 / 255.0), "bgra8unorm: c1 is 20");
	check(near(s.min[2], 30.0 / 255.0), "bgra8unorm: c2 is 30");
	check(near(s.min[3], 40.0 / 255.0), "bgra8unorm: c3 is 40");
}

/* RGB10A2Unorm: 10 bits a colour channel, 2 for the alpha, in one little-endian word. */
static void
case_rgb10a2unorm(void)
{
	uint8_t texel[4];
	uint32_t word = 1023u | (0u << 10) | (512u << 20) | (3u << 30);
	struct rw_ct_stats s;

	memcpy(texel, &word, sizeof(word));
	rw_ct_stats(texel, 1, 1, 4, FMT_RGB10A2UNORM, &s);
	check(s.decoded == 1 && s.channels == 4, "rgb10a2unorm: decoded, four channels");
	check(near(s.min[0], 1.0) && near(s.max[0], 1.0), "rgb10a2unorm: 1023 is 1.0");
	check(near(s.min[1], 0.0), "rgb10a2unorm: 0 is 0.0");
	check(near(s.min[2], 512.0 / 1023.0), "rgb10a2unorm: 512 is 0.500489");
	check(near(s.min[3], 1.0), "rgb10a2unorm: 3 of 3 is 1.0");
}

/* R32Float with a pitch wider than the row: the padding must change neither the hash nor the
 * statistics. */
static void
case_r32float_padding(void)
{
	uint8_t packed[2 * 12];
	uint8_t padded[2 * 20];
	struct rw_ct_stats tight, wide;

	for (unsigned i = 0; i < 6; i++) {
		put_f32(packed + i * 4, (float)i - 2.5f);
	}
	memset(padded, 0xaa, sizeof(padded));
	for (unsigned y = 0; y < 2; y++) {
		memcpy(padded + y * 20, packed + y * 12, 12);
	}

	rw_ct_stats(packed, 3, 2, 12, FMT_R32FLOAT, &tight);
	rw_ct_stats(padded, 3, 2, 20, FMT_R32FLOAT, &wide);
	check(wide.hash == tight.hash, "r32float: pitch padding does not change the hash");
	check(wide.texels == tight.texels && wide.zero_texels == tight.zero_texels,
	      "r32float: pitch padding does not change the texel counts");
	check(near(wide.min[0], tight.min[0]) && near(wide.max[0], tight.max[0]) &&
	      near(wide.sum[0], tight.sum[0]),
	      "r32float: pitch padding does not change min, max or sum");
	check(near(tight.min[0], -2.5) && near(tight.max[0], 2.5),
	      "r32float: the six values are -2.5 to 2.5");
}

/* A format this header does not decode: everything is a byte, and the hash covers them all. */
static void
case_unknown_format(void)
{
	uint8_t bytes[2 * 32];
	struct rw_ct_stats s;
	char line[512];

	for (unsigned i = 0; i < sizeof(bytes); i++) {
		bytes[i] = (uint8_t)(i * 7 + 1);
	}
	rw_ct_stats(bytes, 4, 2, 32, FMT_NOT_A_FORMAT, &s);
	check(s.decoded == 0, "unknown format: decoded is 0");
	check(s.texels == 8, "unknown format: the texels are still counted");
	check(s.hash == rw_ct_hash(bytes, sizeof(bytes)),
	      "unknown format: the hash covers every byte, padding included");
	check(rw_ct_bytes_per_texel(FMT_NOT_A_FORMAT) == 0,
	      "unknown format: bytes per texel is 0");

	rw_ct_format_stats(&s, line, sizeof(line));
	check(strstr(line, "format 252 not decoded") != NULL &&
	      strstr(line, "8 texels") != NULL,
	      "unknown format: the line names the format and says it is not decoded");
}

/* The two hashes the requirement fixes, so that the function is FNV-1a and not something that
 * only looks like it. */
static void
case_hash(void)
{
	check(rw_ct_hash("", 0) == 0xcbf29ce484222325ull, "hash: of no bytes is the offset basis");
	check(rw_ct_hash("a", 1) == 0xaf63dc4c8601ec8cull, "hash: of a is 0xaf63dc4c8601ec8c");
	check(rw_ct_hash("foobar", 6) == 0x85944171f73967e8ull,
	      "hash: of foobar is 0x85944171f73967e8");
}

/* A line that does not fit must be truncated and NUL-terminated, never overrun. */
static void
case_truncation(void)
{
	uint8_t texels[2 * 2 * 16];
	char line[16];
	struct rw_ct_stats s;

	memset(texels, 0, sizeof(texels));
	put_f32(texels + 0, 0.25f);
	put_f32(texels + 16, (float)NAN);
	rw_ct_stats(texels, 2, 2, 32, FMT_RGBA32FLOAT, &s);

	memset(line, 'x', sizeof(line));
	rw_ct_format_stats(&s, line, sizeof(line));
	check(memchr(line, '\0', sizeof(line)) != NULL, "truncation: the 16-byte line ends in a NUL");
	check(strlen(line) < sizeof(line), "truncation: the 16-byte line stays inside its buffer");
	check(strncmp(line, "4 texels", 8) == 0, "truncation: what fits is the start of the line");

	/* and a zero-sized buffer is not written at all */
	rw_ct_format_stats(&s, line, 0);
	check(line[0] == '4', "truncation: a zero-sized buffer is left alone");
}

/* A channel whose every texel is NaN has no minimum, no maximum and no mean: the line says so
 * rather than printing 0. */
static void
case_no_finite_channel(void)
{
	uint8_t texel[16];
	struct rw_ct_stats s;
	char line[512];

	for (unsigned i = 0; i < 4; i++) {
		put_f32(texel + i * 4, (float)NAN);
	}
	rw_ct_stats(texel, 1, 1, 16, FMT_RGBA32FLOAT, &s);
	check(s.finite[0] == 0 && s.nan[0] == 1, "all-NaN: no finite values, one NaN");

	rw_ct_format_stats(&s, line, sizeof(line));
	check(strstr(line, "c0 [- .. -] mean -") != NULL,
	      "all-NaN: a channel with no finite value prints [- .. -] mean -");
	check(strstr(line, "nan 1 inf 0") != NULL, "all-NaN: the NaN is counted on the line");
	check(strstr(line, "1 texels, 0 zero") != NULL, "all-NaN: the texel is not a zero texel");
}

/* The formats the window server's kernels bind, by width: a number the driver's own
 * arithmetic depends on (a wrongly wide texel would read the wrong texels). */
static void
case_bytes_per_texel(void)
{
	check(rw_ct_bytes_per_texel(FMT_R8UNORM) == 1, "bytes per texel: R8Unorm is 1");
	check(rw_ct_bytes_per_texel(FMT_R16UNORM) == 2, "bytes per texel: R16Unorm is 2");
	check(rw_ct_bytes_per_texel(FMT_R16FLOAT) == 2, "bytes per texel: R16Float is 2");
	check(rw_ct_bytes_per_texel(FMT_R32FLOAT) == 4, "bytes per texel: R32Float is 4");
	check(rw_ct_bytes_per_texel(FMT_RG16UNORM) == 4, "bytes per texel: RG16Unorm is 4");
	check(rw_ct_bytes_per_texel(FMT_RGBA8UNORM) == 4, "bytes per texel: RGBA8Unorm is 4");
	check(rw_ct_bytes_per_texel(FMT_BGRA8UNORM) == 4, "bytes per texel: BGRA8Unorm is 4");
	check(rw_ct_bytes_per_texel(FMT_RGB10A2UNORM) == 4, "bytes per texel: RGB10A2Unorm is 4");
	check(rw_ct_bytes_per_texel(FMT_BGR10A2UNORM) == 4, "bytes per texel: BGR10A2Unorm is 4");
	check(rw_ct_bytes_per_texel(FMT_RGBA16UNORM) == 8, "bytes per texel: RGBA16Unorm is 8");
	check(rw_ct_bytes_per_texel(FMT_RGBA16FLOAT) == 8, "bytes per texel: RGBA16Float is 8");
	check(rw_ct_bytes_per_texel(FMT_RGBA32FLOAT) == 16, "bytes per texel: RGBA32Float is 16");
}

/* The four 16-bit unorm formats the draws of the window server bind: value / 65535. */
static void
case_unorm16(void)
{
	uint8_t r16[2 * 3];
	uint8_t rg16[4 * 2];
	uint8_t rgba16[8 * 2];
	struct rw_ct_stats s;
	/* 0, 0xffff and 0x8000, little-endian */
	static const uint16_t halves[3] = { 0x0000, 0xffff, 0x8000 };

	for (unsigned i = 0; i < 3; i++) {
		memcpy(r16 + 2 * i, &halves[i], 2);
	}
	rw_ct_stats(r16, 3, 1, 6, FMT_R16UNORM, &s);
	check(s.decoded == 1 && s.channels == 1, "r16unorm: decoded, one channel");
	check(near(s.min[0], 0.0) && near(s.max[0], 1.0), "r16unorm: 0 and 0xffff are 0 and 1");
	check(near(s.sum[0] / (double)s.finite[0], (1.0 + 32768.0 / 65535.0) / 3.0),
	      "r16unorm: 0x8000 is 0.50000763 in the mean");

	memset(rg16, 0, sizeof(rg16));
	memcpy(rg16 + 2, &halves[1], 2);   /* c1 of the first texel is 1.0 */
	rw_ct_stats(rg16, 1, 2, 4, FMT_RG16UNORM, &s);
	check(s.decoded == 1 && s.channels == 2, "rg16unorm: decoded, two channels");
	check(near(s.max[1], 1.0) && near(s.max[0], 0.0), "rg16unorm: c1 is 1.0, c0 is 0");

	memset(rgba16, 0, sizeof(rgba16));
	memcpy(rgba16 + 6, &halves[1], 2);   /* c3, the alpha, of the first texel */
	rw_ct_stats(rgba16, 2, 1, 16, FMT_RGBA16UNORM, &s);
	check(s.decoded == 1 && s.channels == 4, "rgba16unorm: decoded, four channels");
	check(near(s.max[3], 1.0), "rgba16unorm: the alpha of the first texel is 1.0");
	check(s.lit_texels == 0, "rgba16unorm: an alpha alone does not make a texel lit");
}

/* BGR10A2Unorm: the channels of the word in MEMORY order from the low bits, so c0 is the
 * blue channel -- and the same word read as RGB10A2Unorm has its red there. */
static void
case_bgr10a2unorm(void)
{
	uint8_t texel[4];
	uint32_t word = 1023u | (0u << 10) | (512u << 20) | (3u << 30);
	struct rw_ct_stats s;

	memcpy(texel, &word, sizeof(word));
	check(rw_ct_format_of(FMT_BGR10A2UNORM).kind == RW_CT_BGR10A2,
	      "bgr10a2unorm: the format is decoded as a BGR word");
	check(rw_ct_format_of(FMT_RGB10A2UNORM).kind == RW_CT_RGB10A2,
	      "bgr10a2unorm: RGB10A2Unorm keeps its own kind");
	rw_ct_stats(texel, 1, 1, 4, FMT_BGR10A2UNORM, &s);
	check(s.decoded == 1 && s.channels == 4, "bgr10a2unorm: decoded, four channels");
	check(near(s.min[0], 1.0), "bgr10a2unorm: c0 is the low 10 bits, the blue, 1023");
	check(near(s.min[2], 512.0 / 1023.0), "bgr10a2unorm: c2 is the red, 512");
	check(near(s.min[3], 1.0), "bgr10a2unorm: c3 is 3 of 3, 1.0");
	check(s.lit_texels == 1, "bgr10a2unorm: two colour channels of it are not zero");
}

/* lit: the texels whose colour channels are not all zero, the alpha excluded. */
static void
case_lit(void)
{
	uint8_t rgba8[2 * 4];
	uint8_t r8[3];
	uint8_t rg16[3 * 4];
	struct rw_ct_stats s;
	char line[128];

	/* one black with an opaque alpha, one blue with a zero alpha */
	memset(rgba8, 0, sizeof(rgba8));
	rgba8[3] = 255;
	rgba8[4 + 2] = 200;
	rw_ct_stats(rgba8, 2, 1, 8, FMT_RGBA8UNORM, &s);
	check(s.lit_texels == 1, "lit: an opaque black texel is not lit, a transparent blue one is");
	check(rw_ct_lit_percent(&s) == 50, "lit: one of two texels is 50%");

	r8[0] = 0;
	r8[1] = 0;
	r8[2] = 7;
	rw_ct_stats(r8, 3, 1, 3, FMT_R8UNORM, &s);
	check(s.lit_texels == 1 && rw_ct_lit_percent(&s) == 33,
	      "lit: one of three one-channel texels is 33%");

	/* a two-channel format: any channel counts */
	memset(rg16, 0, sizeof(rg16));
	rg16[4] = 1;   /* c0 of the second texel */
	rg16[6 + 2] = 1;   /* c1 of the third texel */
	rw_ct_stats(rg16, 3, 1, 12, FMT_RG16UNORM, &s);
	check(s.lit_texels == 2, "lit: a two-channel texel is lit by either channel");

	check(rw_ct_lit_percent(&s) == 66, "lit: two of three is 66%");

	/* a NaN is not a zero: a texel the colour conversion turned into NaN is lit */
	{
		uint8_t f32[16];
		uint8_t f32_zero_alpha[16];

		for (unsigned i = 0; i < 4; i++) {
			put_f32(f32 + 4 * i, (float)NAN);
		}
		memset(f32_zero_alpha, 0, sizeof(f32_zero_alpha));
		put_f32(f32_zero_alpha + 12, 1.0f);   /* only the alpha */
		{
			uint8_t both[32];

			memcpy(both, f32, 16);
			memcpy(both + 16, f32_zero_alpha, 16);
			rw_ct_stats(both, 2, 1, 32, FMT_RGBA32FLOAT, &s);
			check(s.lit_texels == 1,
			      "lit: a NaN texel is lit, a texel with only an alpha is not");
		}
	}

	rw_ct_format_means(&s, line, sizeof(line));
	check(strstr(line, "lit 50%") != NULL, "lit: the brief line carries the share");
}

/* The means of the channels a format has, and `-` for one with no finite value. */
static void
case_means(void)
{
	uint8_t texel[16];
	struct rw_ct_stats s;
	char line[256];

	memset(texel, 0, sizeof(texel));
	put_f32(texel + 0, 0.25f);
	put_f32(texel + 4, 0.5f);
	put_f32(texel + 8, 0.75f);
	put_f32(texel + 12, 1.0f);
	rw_ct_stats(texel, 1, 1, 16, FMT_RGBA32FLOAT, &s);
	rw_ct_format_means(&s, line, sizeof(line));
	check(strcmp(line, "mean 0.25 0.5 0.75 1 lit 100%") == 0,
	      "means: four channels and the share, in memory order");

	/* a format of one channel prints one mean, not four */
	rw_ct_stats(texel, 1, 1, 16, FMT_R32FLOAT, &s);
	rw_ct_format_means(&s, line, sizeof(line));
	check(strcmp(line, "mean 0.25 lit 100%") == 0, "means: one channel prints one mean");

	/* a channel with no finite value is a -, not a 0 */
	for (unsigned i = 0; i < 4; i++) {
		put_f32(texel + 4 * i, (float)NAN);
	}
	rw_ct_stats(texel, 1, 1, 16, FMT_RGBA32FLOAT, &s);
	rw_ct_format_means(&s, line, sizeof(line));
	check(strcmp(line, "mean - - - - lit 100%") == 0,
	      "means: a channel that is all NaN prints a -");

	/* and an undecoded format says so rather than averaging four bytes */
	rw_ct_stats(texel, 1, 1, 16, FMT_NOT_A_FORMAT, &s);
	rw_ct_format_means(&s, line, sizeof(line));
	check(strcmp(line, "not decoded") == 0, "means: an undecoded format says not decoded");
}

/* The bands a tall image is sampled in: inside the image, never twice, first at 0 and the last
 * ending at the image's height. */
static void
case_bands(void)
{
	static const unsigned heights[] = { 1, 4, 31, 32, 33, 135, 1080 };
	unsigned first[RW_CT_BANDS];
	unsigned rows = 0, bands;
	char name[128];

	for (unsigned h = 0; h < sizeof(heights) / sizeof(heights[0]); h++) {
		unsigned height = heights[h];

		memset(first, 0xff, sizeof(first));
		bands = rw_ct_bands(height, first, &rows);
		snprintf(name, sizeof(name), "bands %u: at least one band, of at least one row",
			 height);
		check(bands >= 1 && rows >= 1, name);
		snprintf(name, sizeof(name), "bands %u: the first band starts at row 0", height);
		check(first[0] == 0, name);
		snprintf(name, sizeof(name), "bands %u: the last band ends at the height", height);
		check(first[bands - 1] + rows == height, name);
		snprintf(name, sizeof(name), "bands %u: %u rows in all", height,
			 height > RW_CT_BANDS * RW_CT_BAND_ROWS ? 32 : height);
		check(bands * rows == (height > RW_CT_BANDS * RW_CT_BAND_ROWS ? 32 : height), name);
		snprintf(name, sizeof(name), "bands %u: every band inside the image", height);
		{
			int inside = 1;

			for (unsigned b = 0; b < bands; b++) {
				inside &= first[b] + rows <= height;
			}
			check(inside, name);
		}
		snprintf(name, sizeof(name), "bands %u: no band overlaps the one before", height);
		{
			int apart = 1;

			for (unsigned b = 1; b < bands; b++) {
				apart &= first[b] >= first[b - 1] + rows;
			}
			check(apart, name);
		}
	}

	/* a tall image is sampled in the eight bands, a short one in one */
	bands = rw_ct_bands(1080, first, &rows);
	check(bands == RW_CT_BANDS && rows == RW_CT_BAND_ROWS, "bands 1080: eight bands of four");
	bands = rw_ct_bands(32, first, &rows);
	check(bands == 1 && rows == 32, "bands 32: read whole, 32 rows");
	bands = rw_ct_bands(33, first, &rows);
	check(bands == RW_CT_BANDS && rows == RW_CT_BAND_ROWS, "bands 33: eight bands of four");
	check(rw_ct_bands(0, first, &rows) == 0, "bands 0: no bands");
	check(rw_ct_bands(1080, NULL, &rows) == 0, "bands: no first rows, no bands");
	check(rw_ct_bands(1080, first, NULL) == 0, "bands: no rows out, no bands");

	/* and every height up to 4095, not just those seven: the properties have to hold for the
	 * odd heights too, and one of them is a texture the window server makes a frame of */
	{
		unsigned bad = 0;

		for (unsigned height = 0; height < 4096; height++) {
			unsigned rows_here = 0;
			unsigned count = rw_ct_bands(height, first, &rows_here);
			unsigned total = count * rows_here;

			if (height == 0) {
				bad += count != 0;
				continue;
			}
			bad += count == 0 || rows_here == 0;
			bad += first[0] != 0;
			bad += first[count - 1] + rows_here != height;
			bad += total != (height > RW_CT_BANDS * RW_CT_BAND_ROWS ? 32 : height);
			for (unsigned b = 0; b < count; b++) {
				bad += first[b] + rows_here > height;
				bad += b > 0 && first[b] < first[b - 1] + rows_here;
			}
		}
		check(bad == 0, "bands: every height up to 4095 has its bands inside the image");
	}
}

/* The signature table: an open table that answers 1 once per signature, 0 after, and 0 for
 * everything once it has no room. */
static void
case_sigset(void)
{
	static struct rw_ct_sigset set;
	char name[128];

	rw_ct_sigset_clear(&set);
	check(rw_ct_sigset_add(&set, 1234) == 1, "sigset: a new signature is added");
	check(rw_ct_sigset_add(&set, 1234) == 0, "sigset: the same signature again is seen");
	check(rw_ct_sigset_add(&set, 5678) == 1, "sigset: a second signature is added");
	check(set.used == 2, "sigset: two signatures in the table");
	check(rw_ct_sigset_add(&set, 0) == 1 && rw_ct_sigset_add(&set, 0) == 0,
	      "sigset: a signature of 0 is a signature like any other");
	/* two signatures that land in the same slot do not hide each other */
	check(rw_ct_sigset_add(&set, RW_CT_SIG_SLOTS) == 1, "sigset: a colliding signature is added");
	check(rw_ct_sigset_add(&set, RW_CT_SIG_SLOTS) == 0, "sigset: and is seen the second time");
	check(rw_ct_sigset_add(&set, 1234) == 0, "sigset: a collision does not hide the first");

	rw_ct_sigset_clear(&set);
	{
		unsigned added = 0;

		for (uint64_t i = 0; i < RW_CT_SIG_SLOTS; i++) {
			added += (unsigned)rw_ct_sigset_add(&set, i * 7919u + 1u);
		}
		snprintf(name, sizeof(name), "sigset: %u distinct signatures fill the table", added);
		check(added == RW_CT_SIG_SLOTS, name);
		check(set.used == RW_CT_SIG_SLOTS, "sigset: the table is full");
		check(rw_ct_sigset_add(&set, 0xffffffull) == 0,
		      "sigset: a full table answers seen rather than growing");
		check(rw_ct_sigset_add(&set, RW_CT_SIG_SLOTS) == 0,
		      "sigset: and one of its own signatures is still seen");
	}
}

/* a boot's trace never takes an earlier boot's: same pid, same directory, another file */
static void
case_open_new(const char *dir)
{
	char stem[256], want[256], path[300], got[8] = "";
	int fd;

	fd = rw_ct_open_new(dir, 162, stem, sizeof(stem));
	snprintf(want, sizeof(want), "%s/162", dir);
	check(fd >= 0 && strcmp(stem, want) == 0, "open_new: the first file is PID.log");
	check(write(fd, "one", 3) == 3 && close(fd) == 0, "open_new: and can be written");

	fd = rw_ct_open_new(dir, 162, stem, sizeof(stem));
	snprintf(want, sizeof(want), "%s/162-2", dir);
	check(fd >= 0 && strcmp(stem, want) == 0, "open_new: the second is PID-2.log");
	close(fd);
	fd = rw_ct_open_new(dir, 162, stem, sizeof(stem));
	snprintf(want, sizeof(want), "%s/162-3", dir);
	check(fd >= 0 && strcmp(stem, want) == 0, "open_new: the third is PID-3.log");
	close(fd);

	snprintf(path, sizeof(path), "%s/162.log", dir);
	fd = open(path, O_RDONLY);
	check(fd >= 0 && read(fd, got, sizeof(got) - 1) == 3 && strcmp(got, "one") == 0,
	      "open_new: the first file still holds what it held");
	close(fd);

	snprintf(path, sizeof(path), "%s/absent", dir);
	errno = 0;
	check(rw_ct_open_new(path, 7, stem, sizeof(stem)) == -1 && errno == ENOENT,
	      "open_new: a directory that is not there is an error, not a loop");
}

int
main(int argc, char **argv)
{
	case_rgba32float();
	case_rgba16float();
	case_rgba8unorm();
	case_bgra8unorm();
	case_rgb10a2unorm();
	case_unorm16();
	case_bgr10a2unorm();
	case_lit();
	case_means();
	case_bands();
	case_sigset();
	case_r32float_padding();
	case_unknown_format();
	case_hash();
	case_truncation();
	case_no_finite_channel();
	case_bytes_per_texel();
	check(argc == 2, "a scratch directory is given");
	if (argc == 2) {
		case_open_new(argv[1]);
	}

	printf("%u checks, %u failed\n", checks, failed);
	return failed == 0 ? 0 : 1;
}
