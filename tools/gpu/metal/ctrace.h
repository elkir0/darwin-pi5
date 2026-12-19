/*
 * ctrace.h: what a compute dispatch's textures and buffers held, for `dtvmetal_ctrace=N`, and
 * what a draw's sources and target held, for `dtvmetal_dtrace=N` (DtvMetalDevice.m, docs in
 * this directory's README).
 *
 * Pure C on purpose: no Metal, no Objective-C, no Mesa, so that the arithmetic that decides
 * what a line says can be compiled and checked on the host (tests/ctrace_host.c) instead of
 * only on a guest. The device includes this header and hands it a copy of a texture's texels
 * or a buffer's bytes; everything it needs to know about them is a pixel format number, the
 * geometry and the row stride.
 *
 * `static inline` rather than plain `static`: a caller that uses three of these four (the
 * dispatch path does not call rw_ct_hash itself) must not be warned about the fourth by
 * -Wall -Wextra -Werror, and both of this tree's callers build with that.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTVMETAL_CTRACE_H
#define DTVMETAL_CTRACE_H

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * The FNV-1a 64-bit hash: one line of arithmetic that says whether two runs of the same
 * dispatch handed the kernel the same texels. 64 bits is not a proof of equality, but a
 * softpipe run and a v3d run of the same kernel differ in their megabyte of output by more
 * than a hash can hide, and the alternative -- comparing the bytes of two guests -- needs
 * both guests' memory here at once.
 */
static inline uint64_t
rw_ct_hash(const void *bytes, size_t n)
{
	const uint8_t *p = bytes;
	uint64_t h = 0xcbf29ce484222325ull;

	for (size_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * 0x100000001b3ull;
	}
	return h;
}

/* What a set of texels is, by its MTLPixelFormat number: how wide a texel is in memory and
 * how its channels are stored. The numbers are Metal's own (MTLPixelFormat in
 * Metal/MTLPixelFormat.h) and are only ever compared, never turned into a type. */
enum rw_ct_kind {
	RW_CT_NONE = 0,
	RW_CT_UNORM8,   /* one byte a channel, value / 255 */
	RW_CT_HALF,     /* one half a channel */
	RW_CT_FLOAT32,  /* one float a channel */
	RW_CT_UINT16,   /* one 16-bit unsigned a channel */
	RW_CT_UINT32,   /* one 32-bit unsigned a channel */
	RW_CT_RGB10A2,  /* four channels packed in one word, 10/10/10/2 bits, red low */
	RW_CT_UNORM16,  /* one 16-bit unsigned a channel, value / 65535 */
	RW_CT_BGR10A2,  /* the same word with blue low, as a little-endian BGR format stores it */
};

struct rw_ct_format {
	unsigned bpp;        /* bytes a texel, 0 when the format is not decoded */
	unsigned channels;   /* 1, 2 or 4 */
	enum rw_ct_kind kind;
};

/*
 * The formats a compute kernel or a draw of the window server can bind, and nothing else: an
 * unknown format is the caller's answer to give (RW_CT_NONE, and the statistics then cover bytes
 * rather than values). BGRA8Unorm is decoded as four 8-bit channels in MEMORY order, so its
 * `c0` is the BLUE channel, not the red one, exactly as BGR10A2Unorm's is; a comparison between
 * two runs is unaffected, which is what these lines are for.
 */
static inline struct rw_ct_format
rw_ct_format_of(unsigned mtl_pixel_format)
{
	struct rw_ct_format f = { 0, 0, RW_CT_NONE };

	switch (mtl_pixel_format) {
	case 10:  /* MTLPixelFormatR8Unorm */
		f = (struct rw_ct_format){ 1, 1, RW_CT_UNORM8 };
		break;
	case 30:  /* RG8Unorm */
		f = (struct rw_ct_format){ 2, 2, RW_CT_UNORM8 };
		break;
	case 70:  /* RGBA8Unorm */
	case 71:  /* RGBA8Unorm_sRGB */
		f = (struct rw_ct_format){ 4, 4, RW_CT_UNORM8 };
		break;
	case 80:  /* BGRA8Unorm */
	case 81:  /* BGRA8Unorm_sRGB */
		f = (struct rw_ct_format){ 4, 4, RW_CT_UNORM8 };
		break;
	case 25:  /* R16Float */
		f = (struct rw_ct_format){ 2, 1, RW_CT_HALF };
		break;
	case 65:  /* RG16Float */
		f = (struct rw_ct_format){ 4, 2, RW_CT_HALF };
		break;
	case 115: /* RGBA16Float */
		f = (struct rw_ct_format){ 8, 4, RW_CT_HALF };
		break;
	case 55:  /* R32Float */
		f = (struct rw_ct_format){ 4, 1, RW_CT_FLOAT32 };
		break;
	case 105: /* RG32Float */
		f = (struct rw_ct_format){ 8, 2, RW_CT_FLOAT32 };
		break;
	case 125: /* RGBA32Float */
		f = (struct rw_ct_format){ 16, 4, RW_CT_FLOAT32 };
		break;
	case 23:  /* R16Uint */
		f = (struct rw_ct_format){ 2, 1, RW_CT_UINT16 };
		break;
	case 53:  /* R32Uint */
		f = (struct rw_ct_format){ 4, 1, RW_CT_UINT32 };
		break;
	case 103: /* RG32Uint */
		f = (struct rw_ct_format){ 8, 2, RW_CT_UINT32 };
		break;
	case 123: /* RGBA32Uint */
		f = (struct rw_ct_format){ 16, 4, RW_CT_UINT32 };
		break;
	case 113: /* RGBA16Uint */
		f = (struct rw_ct_format){ 8, 4, RW_CT_UINT16 };
		break;
	case 90:  /* RGB10A2Unorm: R at bits 0-9, G 10-19, B 20-29, A 30-31 */
		f = (struct rw_ct_format){ 4, 4, RW_CT_RGB10A2 };
		break;
	case 94:  /* BGR10A2Unorm: the channels of the word above in the other memory
		   * order -- B at bits 0-9, G 10-19, R 20-29, A 30-31 -- which is what a
		   * little-endian format whose first channel in memory is blue means */
		f = (struct rw_ct_format){ 4, 4, RW_CT_BGR10A2 };
		break;
	case 20:  /* R16Unorm */
		f = (struct rw_ct_format){ 2, 1, RW_CT_UNORM16 };
		break;
	case 60:  /* RG16Unorm */
		f = (struct rw_ct_format){ 4, 2, RW_CT_UNORM16 };
		break;
	case 110: /* RGBA16Unorm */
		f = (struct rw_ct_format){ 8, 4, RW_CT_UNORM16 };
		break;
	}
	return f;
}

/* Bytes a texel, 0 when the format is not one of the decoded ones. */
static inline unsigned
rw_ct_bytes_per_texel(unsigned mtl_pixel_format)
{
	return rw_ct_format_of(mtl_pixel_format).bpp;
}

/*
 * A half decoded by hand rather than through `_Float16`: the conversion is 15 lines and the
 * header then owes nothing to an extension being available on whichever architecture the
 * host test is built for. It is exact -- subnormals, NaN and infinity included -- because a
 * half is a subset of a double.
 */
static inline double
rw_ct_half_to_double(uint16_t h)
{
	unsigned sign = (h & 0x8000u) != 0;
	unsigned exponent = (h >> 10) & 0x1fu;
	unsigned mantissa = h & 0x3ffu;
	double v;

	if (exponent == 0) {
		/* zero and the subnormals: mantissa * 2^-24 */
		v = ldexp((double)mantissa, -24);
	} else if (exponent == 31) {
		v = mantissa != 0 ? (double)NAN : (double)INFINITY;
	} else {
		/* (1.mantissa) * 2^(exponent - 15) */
		v = ldexp((double)(mantissa | 0x400u), (int)exponent - 25);
	}
	return sign ? -v : v;
}

/* The channels of one texel, in memory order. */
static inline void
rw_ct_decode(const uint8_t *texel, const struct rw_ct_format *f, double out[4])
{
	unsigned i;

	out[0] = out[1] = out[2] = out[3] = 0.0;
	switch (f->kind) {
	case RW_CT_UNORM8:
		for (i = 0; i < f->channels; i++) {
			out[i] = texel[i] / 255.0;
		}
		break;
	case RW_CT_HALF:
		for (i = 0; i < f->channels; i++) {
			uint16_t h;

			memcpy(&h, texel + 2 * i, sizeof(h));
			out[i] = rw_ct_half_to_double(h);
		}
		break;
	case RW_CT_FLOAT32:
		for (i = 0; i < f->channels; i++) {
			float v;

			memcpy(&v, texel + 4 * i, sizeof(v));
			out[i] = (double)v;
		}
		break;
	case RW_CT_UINT16:
		for (i = 0; i < f->channels; i++) {
			uint16_t v;

			memcpy(&v, texel + 2 * i, sizeof(v));
			out[i] = (double)v;
		}
		break;
	case RW_CT_UINT32:
		for (i = 0; i < f->channels; i++) {
			uint32_t v;

			memcpy(&v, texel + 4 * i, sizeof(v));
			out[i] = (double)v;
		}
		break;
	case RW_CT_RGB10A2: {
		uint32_t w;

		memcpy(&w, texel, sizeof(w));
		out[0] = (double)(w & 0x3ffu) / 1023.0;
		out[1] = (double)((w >> 10) & 0x3ffu) / 1023.0;
		out[2] = (double)((w >> 20) & 0x3ffu) / 1023.0;
		out[3] = (double)((w >> 30) & 0x3u) / 3.0;
		break;
	}
	/* the same arithmetic: both report their channels in MEMORY order from the low bits, so
	 * a BGR word's `c0` is its blue channel and an RGB word's is its red one */
	case RW_CT_BGR10A2: {
		uint32_t w;

		memcpy(&w, texel, sizeof(w));
		out[0] = (double)(w & 0x3ffu) / 1023.0;
		out[1] = (double)((w >> 10) & 0x3ffu) / 1023.0;
		out[2] = (double)((w >> 20) & 0x3ffu) / 1023.0;
		out[3] = (double)((w >> 30) & 0x3u) / 3.0;
		break;
	}
	case RW_CT_UNORM16:
		for (i = 0; i < f->channels; i++) {
			uint16_t v;

			memcpy(&v, texel + 2 * i, sizeof(v));
			out[i] = v / 65535.0;
		}
		break;
	case RW_CT_NONE:
		break;
	}
}

struct rw_ct_stats {
	/* the format the walk was given, so that a line about an undecoded one can name it */
	unsigned format;
	unsigned texels, zero_texels, channels;
	/* the texels whose COLOUR channels are not all zero: every channel of a 1- or
	 * 2-channel format, the first three of a four-channel one, since an image nobody has
	 * drawn into can carry an alpha of 1 and a black one of 0 */
	unsigned lit_texels;
	double min[4], max[4], sum[4];
	unsigned finite[4], nan[4], inf[4];
	uint64_t hash;
	int decoded;
};

/*
 * Walk `height` rows of `width` texels of `format`, `row_bytes` bytes apart (which may be more
 * than a row of texels needs: a surface's pitch is rounded up, and the padding is not
 * texels).
 *
 * The hash covers the `width * bpp` bytes that are texels of each row and not the padding
 * between them, so that the same image tightly packed and padded hashes the same;
 * `zero_texels` counts the texels whose every byte is zero, which is what a black region of
 * an untouched image is; `lit_texels` counts the texels whose COLOUR channels are not all zero,
 * the alpha excluded (a NaN is not a zero, and counts as lit); `min`/`max`/`sum` cover finite
 * values only, and the NaNs and the infinities are counted beside them, because the window
 * server's colour conversion producing a NaN is the failure being looked for and a NaN in a sum
 * hides the rest of the row.
 *
 * An undecoded format fills `texels`, `format` and `hash` (over every byte, padding
 * included: there is no texel to tell the padding from) and sets `decoded` 0.
 */
static inline void
rw_ct_stats(const void *bytes, unsigned width, unsigned height, size_t row_bytes,
	    unsigned format, struct rw_ct_stats *out)
{
	const struct rw_ct_format f = rw_ct_format_of(format);
	const uint8_t *base = bytes;

	memset(out, 0, sizeof(*out));
	out->format = format;
	out->texels = width * height;
	if (f.bpp == 0 || f.channels == 0 || bytes == NULL) {
		out->decoded = 0;
		out->hash = bytes != NULL ? rw_ct_hash(bytes, row_bytes * (size_t)height)
					  : rw_ct_hash("", 0);
		return;
	}
	out->decoded = 1;
	out->channels = f.channels;
	out->hash = 0xcbf29ce484222325ull;
	for (unsigned y = 0; y < height; y++) {
		const uint8_t *row = base + (size_t)y * row_bytes;

		for (unsigned x = 0; x < width; x++) {
			const uint8_t *texel = row + (size_t)x * f.bpp;
			double value[4];
			unsigned zero = 1;

			for (unsigned b = 0; b < f.bpp; b++) {
				out->hash = (out->hash ^ texel[b]) * 0x100000001b3ull;
				zero &= texel[b] == 0;
			}
			out->zero_texels += zero;
			rw_ct_decode(texel, &f, value);
			{
				/* the colour channels only: a four-channel format's fourth is its
				 * alpha, and an image nobody drew into can hold an alpha of 1 */
				unsigned colour = f.channels < 4 ? f.channels : 3;
				unsigned lit = 0;

				for (unsigned c = 0; c < colour; c++) {
					lit |= value[c] != 0.0;
				}
				out->lit_texels += lit;
			}
			for (unsigned c = 0; c < f.channels; c++) {
				double v = value[c];

				if (isnan(v)) {
					out->nan[c]++;
				} else if (isinf(v)) {
					out->inf[c]++;
				} else {
					if (out->finite[c] == 0 || v < out->min[c]) {
						out->min[c] = v;
					}
					if (out->finite[c] == 0 || v > out->max[c]) {
						out->max[c] = v;
					}
					out->finite[c]++;
					out->sum[c] += v;
				}
			}
		}
	}
}

/* snprintf at `out + *at`, and *at kept inside `size`: what makes a line that does not fit
 * end in a NUL rather than in the middle of a number. */
static inline void
rw_ct_add(char *out, size_t size, size_t *at, const char *fmt, ...)
{
	va_list ap;
	size_t room;
	int n;

	if (*at >= size) {
		return;
	}
	room = size - *at;
	va_start(ap, fmt);
	n = vsnprintf(out + *at, room, fmt, ap);
	va_end(ap);
	if (n < 0) {
		out[*at] = '\0';
		return;
	}
	*at += (size_t)n < room ? (size_t)n : room - 1;
}

/*
 * One line about a set of texels. `%.6g` prints a value, and `-` a channel that had no finite
 * value at all (every texel of it was NaN): the distinction matters, since a mean of a
 * channel that is all NaN is not 0.
 */
static inline void
rw_ct_format_stats(const struct rw_ct_stats *s, char *out, size_t size)
{
	size_t at = 0;

	if (size == 0) {
		return;
	}
	out[0] = '\0';
	rw_ct_add(out, size, &at, "%u texels, ", s->texels);
	if (!s->decoded) {
		rw_ct_add(out, size, &at, "format %u not decoded, ", s->format);
		rw_ct_add(out, size, &at, "hash %016llx", (unsigned long long)s->hash);
		return;
	}
	rw_ct_add(out, size, &at, "%u zero, %u lit", s->zero_texels, s->lit_texels);
	for (unsigned c = 0; c < s->channels && c < 4; c++) {
		if (s->finite[c] == 0) {
			rw_ct_add(out, size, &at, ", c%u [- .. -] mean - nan %u inf %u", c, s->nan[c],
				  s->inf[c]);
			continue;
		}
		rw_ct_add(out, size, &at, ", c%u [%.6g .. %.6g] mean %.6g nan %u inf %u", c,
			  s->min[c], s->max[c], s->sum[c] / (double)s->finite[c], s->nan[c],
			  s->inf[c]);
	}
	rw_ct_add(out, size, &at, ", hash %016llx", (unsigned long long)s->hash);
}

/*
 * The share of the sampled texels that is not black, in per cent and rounded down: the `lit P%`
 * of the console's lines. A sampled image of no texels is 0% and not a division by zero.
 */
static inline unsigned
rw_ct_lit_percent(const struct rw_ct_stats *s)
{
	if (s->texels == 0) {
		return 0;
	}
	return (unsigned)((uint64_t)s->lit_texels * 100u / s->texels);
}

/*
 * `mean 0.25 0.5 0.75 1 lit 42%`: the means of the channels the format HAS, in memory order,
 * and how much of the image is not black. The console's line about a source has room for this
 * and not for the whole of `rw_ct_format_stats`, which is what the file's line carries; `-` for
 * a channel with no finite value at all, as above; `not decoded` for a format this header does
 * not know, since a mean over four bytes is not a mean.
 */
static inline void
rw_ct_format_means(const struct rw_ct_stats *s, char *out, size_t size)
{
	size_t at = 0;

	if (size == 0) {
		return;
	}
	out[0] = '\0';
	if (!s->decoded) {
		rw_ct_add(out, size, &at, "not decoded");
		return;
	}
	rw_ct_add(out, size, &at, "mean");
	for (unsigned c = 0; c < s->channels && c < 4; c++) {
		if (s->finite[c] == 0) {
			rw_ct_add(out, size, &at, " -");
			continue;
		}
		rw_ct_add(out, size, &at, " %.6g", s->sum[c] / (double)s->finite[c]);
	}
	rw_ct_add(out, size, &at, " lit %u%%", rw_ct_lit_percent(s));
}

#define RW_CT_BANDS     8u   /* the bands a tall image is sampled in ... */
#define RW_CT_BAND_ROWS 4u   /* ... of this many rows each */

/*
 * Where the bands of an image of `height` rows start, for a trace that has to cost the same on
 * every boot: reading a 1920x1080 texture whole for each draw is too slow, and eight bands of
 * four rows spread over the image is the same 32 rows whether the image is 135 rows tall or
 * 1080. Band b starts at row `b * (height - 4) / 7`, rounded down, so the first starts at 0 and
 * the last ends at `height`. An image of at most RW_CT_BANDS * RW_CT_BAND_ROWS rows is read
 * whole, as one band of `height` rows.
 *
 * `first` gets each band's first row and `*rows` the rows a band has -- the same for every
 * band -- and the answer is how many bands there are: the caller reads `bands * *rows` rows in
 * all, 32 for a tall image and `height` for a short one, never a row outside the image and
 * never one twice.
 */
static inline unsigned
rw_ct_bands(unsigned height, unsigned first[RW_CT_BANDS], unsigned *rows)
{
	if (first == NULL || rows == NULL) {
		return 0;
	}
	if (height <= RW_CT_BANDS * RW_CT_BAND_ROWS) {
		first[0] = 0;
		*rows = height;
		return height == 0 ? 0 : 1;
	}
	*rows = RW_CT_BAND_ROWS;
	for (unsigned b = 0; b < RW_CT_BANDS; b++) {
		first[b] = b * (height - RW_CT_BAND_ROWS) / (RW_CT_BANDS - 1);
	}
	return RW_CT_BANDS;
}

#define RW_CT_SIG_SLOTS 4096u

/*
 * The signatures of the draw lines already printed: an open table with linear probing, fixed
 * size, nothing allocated and nothing freed. `taken` sits beside `key` so that the key 0 is a
 * key like any other rather than the marker of an empty slot.
 *
 * `rw_ct_sigset_add` answers 1 for a signature it has not seen -- and adds it -- and 0 for one
 * it has, or for one offered to a table with no room left: a full table costs the console the
 * rest of its lines rather than a reprint of every draw.
 */
struct rw_ct_sigset {
	uint64_t key[RW_CT_SIG_SLOTS];
	unsigned char taken[RW_CT_SIG_SLOTS];
	unsigned used;
};

static inline void
rw_ct_sigset_clear(struct rw_ct_sigset *set)
{
	memset(set, 0, sizeof(*set));
}

static inline int
rw_ct_sigset_add(struct rw_ct_sigset *set, uint64_t signature)
{
	unsigned at;

	if (set->used == RW_CT_SIG_SLOTS) {
		return 0;
	}
	at = (unsigned)(signature % RW_CT_SIG_SLOTS);
	while (set->taken[at] != 0) {
		if (set->key[at] == signature) {
			return 0;
		}
		at = (at + 1) % RW_CT_SIG_SLOTS;
	}
	set->taken[at] = 1;
	set->key[at] = signature;
	set->used++;
	return 1;
}

/*
 * A process's own trace file, DIR/PID.log, opened for writing -- and never one that is there
 * already: DIR is on the board's disk, several boots are traced before that disk is read, and a
 * window server's pid comes back from one boot to the next (162 in two boots of three). The
 * next ones are DIR/PID-2.log, DIR/PID-3.log and so on. `stem` gets the name without ".log", for
 * the files that go beside it. Returns the descriptor, or -1 with errno set and the name that
 * failed in `stem`.
 */
#define RW_CT_FILES_PER_PID 999u

static inline int
rw_ct_open_new(const char *dir, int pid, char *stem, size_t size)
{
	char path[192];

	for (unsigned n = 1; n <= RW_CT_FILES_PER_PID; n++) {
		int fd;

		if (n == 1) {
			snprintf(stem, size, "%s/%d", dir, pid);
		} else {
			snprintf(stem, size, "%s/%d-%u", dir, pid, n);
		}
		if ((size_t)snprintf(path, sizeof(path), "%s.log", stem) >= sizeof(path)) {
			errno = ENAMETOOLONG;
			return -1;
		}
		fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
		if (fd >= 0 || errno != EEXIST) {
			return fd;
		}
	}
	return -1;
}

#endif /* DTVMETAL_CTRACE_H */
