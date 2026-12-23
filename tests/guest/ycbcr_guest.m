/*
 * ycbcr_guest: what WindowServer does with the surfaces of a screen recording, from a command line
 * and without a window or a display.
 *
 *   xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=13.0 -O2 -fno-objc-arc \
 *       -framework Foundation -framework IOSurface -framework Metal -o ycbcr_guest ycbcr_guest.m
 *
 *   ycbcr_guest            every case
 *   ycbcr_guest planes     a texture on each plane, one pass with two colour attachments
 *   ycbcr_guest targets    one texture on both planes, of a pixel format of Metal's private range
 *                          (the board needs dtvmetal_ycbcr=1; without it the cases are skipped)
 *   ycbcr_guest refused    surfaces that cannot be such a target: a pass over one draws nothing,
 *                          and ends well (not on a Mac's own GPU, which ends the program)
 *   ycbcr_guest off        that the device answers NO to -supportsYCBCRFormats12, and gives neither
 *                          such a texture nor a pipeline for one
 *
 * One line per case, "ok" or "FAILED" with the first wrong sample, then "ycbcr: N cases, M
 * failed"; the exit status is 0 when none failed.
 *
 * The board has no other GPU to compare with, so each case works out the samples it expects on the
 * processor, from the rules Apple's GPUs follow. That these are the rules is checked on a Mac:
 * tests/test_metal_ycbcr.py runs this same program there, against the Mac's own GPU, and over
 * tools/gpu/metal/DtvMetalDevice.m on softpipe.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The surfaces: 'v' formats keep luma in 16..235, 'f' ones use every value; the 10-bit ones have
 * their samples in the high bits of 16. `target` is the MTLPixelFormat of both planes together. */
struct format {
	uint32_t surface;
	unsigned target;
	int across, down; /* the pixels one chroma sample covers */
	bool ten, full;
};
static const struct format formats[] = {
    {'420v', 500, 2, 2, false, false}, {'420f', 500, 2, 2, false, true},
    {'422v', 502, 2, 1, false, false}, {'422f', 502, 2, 1, false, true},
    {'444v', 503, 1, 1, false, false}, {'444f', 503, 1, 1, false, true},
    {'x420', 505, 2, 2, true, false},  {'xf20', 505, 2, 2, true, true},
    {'x422', 506, 2, 1, true, false},  {'xf22', 506, 2, 1, true, true},
    {'x444', 507, 1, 1, true, false},  {'xf44', 507, 1, 1, true, true},
};
#define FORMATS (sizeof(formats) / sizeof(formats[0]))

static const char shaders[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "vertex float4 whole(uint i [[vertex_id]]) {\n"
    "    return float4(i & 1 ? 3 : -1, i & 2 ? 3 : -1, 0, 1);\n"
    "}\n"
    "struct Both { float4 luma [[color(0)]]; float4 chroma [[color(1)]]; };\n"
    /* sample n of a plane: a number from 0 to `most`, over `one`, the plane's largest */
    "fragment Both both(float4 p [[position]], constant float4 &k [[buffer(0)]]) {\n"
    "    const uint2 at = uint2(p.xy);\n"
    "    const uint y = (at.x * 7 + at.y * 3 + uint(k.x)) % 200u;\n"
    "    const uint2 c = (uint2(at.x * 5 + at.y, at.y * 11 + at.x) + uint(k.x)) % 220u;\n"
    "    return {float4(float(y) * k.y, 0, 0, k.z), float4(float2(c) * k.y, 0, k.z)};\n"
    "}\n"
    "fragment float4 shrink(float4 p [[position]], texture2d<float> t [[texture(0)]]) {\n"
    "    constexpr sampler s(coord::pixel, filter::linear);\n"
    "    return t.sample(s, p.xy * 2.0f);\n"
    "}\n"
    "fragment float4 pixels(float4 p [[position]], texture2d<float> t [[texture(0)]]) {\n"
    "    return t.read(uint2(p.xy));\n"
    "}\n";

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
static bool apple; /* an Apple GPU: the cases themselves are being checked */
static int cases, failures;

static void said(const char *why, const char *name, ...)
{
	va_list args;

	cases++;
	failures += why != NULL;
	printf("%s ", why != NULL ? "FAILED" : "ok    ");
	va_start(args, name);
	vprintf(name, args);
	va_end(args);
	printf(why != NULL ? ": %s\n" : "\n", why);
}

/* ---- surfaces and what they hold ------------------------------------------------------------- */

/* The samples of both planes, 8 or 16 bits each. */
struct samples {
	int width, height, across, down;
	uint16_t *luma, *chroma; /* chroma: Cb and Cr by turns */
};

static int chroma_width(const struct samples *s)
{
	return (s->width + s->across - 1) / s->across;
}

static int chroma_height(const struct samples *s)
{
	return (s->height + s->down - 1) / s->down;
}

static struct samples samples_of(const struct format *f, int width, int height)
{
	struct samples s = {width, height, f->across, f->down, NULL, NULL};

	s.luma = calloc((size_t)width * (size_t)height, 2);
	s.chroma = calloc((size_t)chroma_width(&s) * (size_t)chroma_height(&s) * 2, 2);
	return s;
}

static void samples_free(struct samples *s)
{
	free(s->luma);
	free(s->chroma);
}

#define ROW_PAD 0xa5

/* `chroma_rows` 0 is as many as there have to be. */
static IOSurfaceRef surface_with(const struct format *f, int width, int height, const char *matrix,
				 int chroma_rows)
{
	const int element = f->ten ? 2 : 1;
	const int cw = (width + f->across - 1) / f->across;
	const int ch = chroma_rows != 0 ? chroma_rows : (height + f->down - 1) / f->down;
	const int row = (width * element + 63) / 64 * 64;
	const int chroma_row = (cw * 2 * element + 63) / 64 * 64;
	const int at = (row * height + 16383) / 16384 * 16384;
	const int size = at + (chroma_row * ch + 16383) / 16384 * 16384;
	NSDictionary *luma = @{
		(id)kIOSurfacePlaneWidth : @(width),
		(id)kIOSurfacePlaneHeight : @(height),
		(id)kIOSurfacePlaneBytesPerElement : @(element),
		(id)kIOSurfacePlaneBytesPerRow : @(row),
		(id)kIOSurfacePlaneOffset : @0,
		(id)kIOSurfacePlaneSize : @(at),
	};
	NSDictionary *chroma = @{
		(id)kIOSurfacePlaneWidth : @(cw),
		(id)kIOSurfacePlaneHeight : @(ch),
		(id)kIOSurfacePlaneBytesPerElement : @(2 * element),
		(id)kIOSurfacePlaneBytesPerRow : @(chroma_row),
		(id)kIOSurfacePlaneOffset : @(at),
		(id)kIOSurfacePlaneSize : @(size - at),
	};
	IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef) @{
		(id)kIOSurfaceWidth : @(width),
		(id)kIOSurfaceHeight : @(height),
		(id)kIOSurfacePixelFormat : @(f->surface),
		(id)kIOSurfaceAllocSize : @(size),
		(id)kIOSurfacePlaneInfo : @[ luma, chroma ],
	});

	if (s == NULL) {
		printf("no surface of %dx%d\n", width, height);
		exit(1);
	}
	if (matrix != NULL) {
		IOSurfaceSetValue(s, CFSTR("IOSurfaceYCbCrMatrix"), (CFStringRef) @(matrix));
	}
	IOSurfaceLock(s, 0, NULL);
	memset(IOSurfaceGetBaseAddress(s), ROW_PAD, IOSurfaceGetAllocSize(s));
	IOSurfaceUnlock(s, 0, NULL);
	return s;
}

static IOSurfaceRef surface_of(const struct format *f, int width, int height, const char *matrix)
{
	return surface_with(f, width, height, matrix, 0);
}

static void move_plane(IOSurfaceRef surface, const struct format *f, size_t plane,
		       uint16_t *samples, int count, int rows, bool write)
{
	for (int y = 0; y < rows; y++) {
		uint8_t *row = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, plane) +
			       (size_t)y * IOSurfaceGetBytesPerRowOfPlane(surface, plane);

		for (int x = 0; x < count; x++) {
			uint16_t *s = samples + y * count + x;

			if (f->ten && write) {
				memcpy(row + 2 * x, s, 2);
			} else if (f->ten) {
				memcpy(s, row + 2 * x, 2);
			} else if (write) {
				row[x] = (uint8_t)*s;
			} else {
				*s = row[x];
			}
		}
	}
}

static void move(IOSurfaceRef surface, const struct format *f, struct samples *s, bool write)
{
	const IOSurfaceLockOptions how = write ? 0 : kIOSurfaceLockReadOnly;

	IOSurfaceLock(surface, how, NULL);
	move_plane(surface, f, 0, s->luma, s->width, s->height, write);
	move_plane(surface, f, 1, s->chroma, 2 * chroma_width(s), chroma_height(s), write);
	IOSurfaceUnlock(surface, how, NULL);
}

/* The bytes of the rows that no pixel is in must be as they were. */
static bool padding_kept(IOSurfaceRef surface, const struct format *f, const struct samples *s)
{
	bool kept = true;

	IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
	for (size_t plane = 0; plane < 2; plane++) {
		const size_t row = IOSurfaceGetBytesPerRowOfPlane(surface, plane);
		const size_t used =
		    (size_t)(plane == 0 ? s->width : 2 * chroma_width(s)) * (f->ten ? 2 : 1);

		for (int y = 0; y < (plane == 0 ? s->height : chroma_height(s)); y++) {
			const uint8_t *at =
			    (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, plane) +
			    (size_t)y * row;

			for (size_t x = used; x < row; x++) {
				kept = kept && at[x] == ROW_PAD;
			}
		}
	}
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	return kept;
}

/* Every bit of the samples in use: colours that RGB does not have, and the 6 bits under a 10-bit
 * code. A pass must leave the samples of the pixels it does not draw exactly so. */
static void any_samples(const struct format *f, struct samples *s)
{
	uint32_t n = 1;

	for (int i = 0; i < s->width * s->height + 2 * chroma_width(s) * chroma_height(s); i++) {
		uint16_t *at =
		    i < s->width * s->height ? &s->luma[i] : &s->chroma[i - s->width * s->height];

		n = n * 1664525 + 1013904223;
		*at = (uint16_t)(f->ten ? n >> 16 : n >> 24);
	}
}

/* What is in a surface before a case. Old chroma is even and its colours are ones RGB can show: an
 * Apple GPU smooths the one and limits the other when it loads a target of both planes. */
static void old_samples(const struct format *f, struct samples *s)
{
	const int unit = f->ten ? 256 : 1;

	for (int i = 0; i < s->width * s->height; i++) {
		s->luma[i] = (uint16_t)((100 + (i * 7 + i / s->width * 3) % 50) * unit +
					(f->ten ? (i & 3) << 6 : 0));
	}
	for (int i = 0; i < chroma_width(s) * chroma_height(s); i++) {
		s->chroma[2 * i] = (uint16_t)(112 * unit);
		s->chroma[2 * i + 1] = (uint16_t)(139 * unit);
	}
}

/* The samples of `got` against those wanted, `most` apart at most; the first that is not in `why`.
 */
static bool same(const struct samples *got, const struct samples *want, int most, char *why,
		 size_t size)
{
	const int cw = chroma_width(want), ch = chroma_height(want);

	for (int i = 0; i < want->width * want->height; i++) {
		if (abs(got->luma[i] - want->luma[i]) > most) {
			snprintf(why, size, "luma at %d,%d is %#x and not %#x", i % want->width,
				 i / want->width, got->luma[i], want->luma[i]);
			return false;
		}
	}
	for (int i = 0; i < 2 * cw * ch; i++) {
		if (abs(got->chroma[i] - want->chroma[i]) > most) {
			snprintf(why, size, "%s at %d,%d is %#x and not %#x", i & 1 ? "Cr" : "Cb",
				 i / 2 % cw, i / 2 / cw, got->chroma[i], want->chroma[i]);
			return false;
		}
	}
	return true;
}

/* A pass clears what its smallest attachment covers, and Metal does not say what becomes of the
 * rest of a larger one: an M1 and a V3D leave it, an M4 and Mesa's software renderer clear all of
 * it, or whole tiles. SkyLight does not look. So luma out of the first `width` by `height` is as it
 * was, or `cleared`. */
static void any_luma_beyond(IOSurfaceRef surface, const struct format *f, struct samples *want,
			    int width, int height, uint16_t cleared)
{
	struct samples got = samples_of(f, want->width, want->height);

	move(surface, f, &got, false);
	for (int i = 0; i < want->width * want->height; i++) {
		if ((i % want->width >= width || i / want->width >= height) &&
		    got.luma[i] == cleared) {
			want->luma[i] = cleared;
		}
	}
	samples_free(&got);
}

/* The case `name` ends: the surface against what it should hold. */
static void judge(IOSurfaceRef surface, const struct format *f, const struct samples *want,
		  int most, const char *failed, const char *name)
{
	struct samples got = samples_of(f, want->width, want->height);
	char why[200] = "";

	move(surface, f, &got, false);
	if (failed != NULL) {
		snprintf(why, sizeof(why), "%s", failed);
	} else if (same(&got, want, most, why, sizeof(why)) && !padding_kept(surface, f, want)) {
		snprintf(why, sizeof(why), "bytes after the end of a row were written");
	}
	said(why[0] != '\0' ? why : NULL, "%c%c%c%c %dx%d %s", (int)(f->surface >> 24),
	     (int)(f->surface >> 16 & 255), (int)(f->surface >> 8 & 255), (int)(f->surface & 255),
	     want->width, want->height, name);
	samples_free(&got);
}

/* ---- Metal ----------------------------------------------------------------------------------- */

static const char *finish(id<MTLCommandBuffer> work)
{
	[work commit];
	[work waitUntilCompleted];
	return work.status == MTLCommandBufferStatusCompleted
		   ? NULL
		   : [NSString stringWithFormat:@"the command buffer failed: %@", work.error]
			 .UTF8String;
}

/* A pipeline of `fragment` for one or two attachments; `blends` as source-over of a colour that is
 * not multiplied by its alpha. */
static id<MTLRenderPipelineState> pipeline(NSString *fragment, unsigned first, unsigned second,
					   bool blends)
{
	static NSMutableDictionary *made;
	NSString *key = [NSString stringWithFormat:@"%@ %u %u %d", fragment, first, second, blends];
	const unsigned at[2] = {first, second};
	NSError *error = nil;

	if (made == nil) {
		made = [[NSMutableDictionary alloc] init];
	}
	if (made[key] != nil) {
		return made[key];
	}
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];

	d.vertexFunction = [library newFunctionWithName:@"whole"];
	d.fragmentFunction = [library newFunctionWithName:fragment];
	for (NSUInteger i = 0; i < 2; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];

		c.pixelFormat = (MTLPixelFormat)at[i];
		if (at[i] != 0) {
			c.blendingEnabled = blends;
			c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
			c.sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
			c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
			c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
		}
	}
	id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d
										  error:&error];

	if (state == nil) {
		printf("the pipeline %s is refused: %s\n", key.UTF8String,
		       error.localizedDescription.UTF8String);
	} else {
		made[key] = state;
	}
	return state;
}

static id<MTLTexture> texture_on(IOSurfaceRef surface, unsigned format, size_t plane, int width,
				 int height)
{
	MTLTextureDescriptor *d =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
							       width:(NSUInteger)width
							      height:(NSUInteger)height
							   mipmapped:NO];

	d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	return surface != NULL ? [device newTextureWithDescriptor:d iosurface:surface plane:plane]
			       : [device newTextureWithDescriptor:d];
}

/* A pass over one or two targets; `clear` NULL loads what they hold. */
static id<MTLRenderCommandEncoder> pass(id<MTLCommandBuffer> work, id<MTLTexture> first,
					id<MTLTexture> second, const double *clear)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
	const id<MTLTexture> at[2] = {first, second};

	for (NSUInteger i = 0; i < 2 && at[i] != nil; i++) {
		d.colorAttachments[i].texture = at[i];
		d.colorAttachments[i].storeAction = MTLStoreActionStore;
		d.colorAttachments[i].loadAction =
		    clear != NULL ? MTLLoadActionClear : MTLLoadActionLoad;
		if (clear != NULL) {
			d.colorAttachments[i].clearColor =
			    MTLClearColorMake(clear[2 * i], clear[2 * i + 1], clear[0], clear[4]);
		}
	}
	return [work renderCommandEncoderWithDescriptor:d];
}

static void triangle(id<MTLRenderCommandEncoder> to, id<MTLRenderPipelineState> state)
{
	if (state != nil) {
		[to setRenderPipelineState:state];
		[to drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
	}
}

/* ---- a texture on each plane ----------------------------------------------------------------- */

/* The fragment function `both`: its shift, one step of a sample, its alpha. */
static void two_colors(id<MTLRenderCommandEncoder> to, id<MTLRenderPipelineState> state,
		       const struct format *f, int shift, float alpha)
{
	const float k[4] = {(float)shift, f->ten ? 257.0f / 65535 : 1.0f / 255, alpha, 0};

	[to setFragmentBytes:k length:sizeof(k) atIndex:0];
	triangle(to, state);
}

static int over(int old, int new, double alpha)
{
	return (int)lround(new *alpha + old * (1 - alpha));
}

/* ... and what it leaves in the planes, in the first `width` by `height` samples of each. */
static void two_colors_leave(struct samples *s, const struct format *f, int width, int height,
			     int shift, double alpha)
{
	const int unit = f->ten ? 257 : 1;

	for (int y = 0; y < height; y++) {
		for (int x = 0; x < width; x++) {
			uint16_t *l = &s->luma[y * s->width + x];
			uint16_t *c = &s->chroma[2 * (y * chroma_width(s) + x)];

			*l = (uint16_t)over(*l, (x * 7 + y * 3 + shift) % 200 * unit, alpha);
			c[0] = (uint16_t)over(c[0], (x * 5 + y + shift) % 220 * unit, alpha);
			c[1] = (uint16_t)over(c[1], (y * 11 + x + shift) % 220 * unit, alpha);
		}
	}
}

static void planes_of(const struct format *f, int width, int height)
{
	const unsigned one = f->ten ? 20 : 10, two = f->ten ? 60 : 30;
	const double most = f->ten ? 65535 : 255;
	const double clear[5] = {(f->ten ? 0x3200 : 0x32) / most, 0,
				 (f->ten ? 0x7000 : 0x70) / most, (f->ten ? 0x9100 : 0x91) / most,
				 1};
	const int step = f->ten ? 2 : 1; /* (a blend's rounding) */
	id<MTLRenderPipelineState> opaque = pipeline(@"both", one, two, false);
	id<MTLRenderPipelineState> blends = pipeline(@"both", one, two, true);
	const char *no = opaque == nil || blends == nil ? "a pipeline is refused" : NULL;

	/* clear, draw, load + blend, a second pass, a second command buffer */
	for (int how = 0; how < 7; how++) {
		static const char *const names[] = {
		    "a pass that only clears both planes",
		    "luma and chroma drawn at once, over a clear",
		    "luma and chroma drawn at once, over what was there",
		    "a blend with what was there",
		    "a second pass that loads, and blends",
		    "a second command buffer that blends",
		    "two draws of a pass, the second of which blends",
		};
		IOSurfaceRef surface = surface_of(f, width, height, NULL);
		struct samples want = samples_of(f, width, height);
		const int cw = chroma_width(&want), ch = chroma_height(&want);
		const char *failed = no;

		old_samples(f, &want);
		move(surface, f, &want, true);
		id<MTLTexture> luma = texture_on(surface, one, 0, width, height);
		id<MTLTexture> chroma = texture_on(surface, two, 1, cw, ch);
		id<MTLCommandBuffer> work = [queue commandBuffer];

		if (luma == nil || chroma == nil) {
			judge(surface, f, &want, 0, "no texture on a plane", names[how]);
			continue;
		}
		id<MTLRenderCommandEncoder> to = pass(work, luma, chroma, how < 2 ? clear : NULL);
		if (how < 2) {
			/* a pass covers what its smallest attachment does, its clears too */
			for (int y = 0; y < ch; y++) {
				for (int x = 0; x < cw; x++) {
					want.luma[y * width + x] = f->ten ? 0x3200 : 0x32;
					want.chroma[2 * (y * cw + x)] = f->ten ? 0x7000 : 0x70;
					want.chroma[2 * (y * cw + x) + 1] = f->ten ? 0x9100 : 0x91;
				}
			}
		}
		if (how == 1 || how == 2 || how >= 4) {
			two_colors(to, opaque, f, how, 1);
			two_colors_leave(&want, f, cw, ch, how, 1);
		}
		if (how == 4) {
			[to endEncoding];
			to = pass(work, luma, chroma, NULL);
		} else if (how == 5) {
			[to endEncoding];
			[work commit];
			work = [queue commandBuffer];
			to = pass(work, luma, chroma, NULL);
		}
		if (how >= 3) {
			two_colors(to, blends, f, 60, 0.25f);
			two_colors_leave(&want, f, cw, ch, 60, 0.25);
		}
		[to endEncoding];
		failed = finish(work) ?: failed;
		if (how < 2) {
			any_luma_beyond(surface, f, &want, cw, ch, f->ten ? 0x3200 : 0x32);
		}
		judge(surface, f, &want, how >= 3 ? step : how >= 1, failed, names[how]);
		samples_free(&want);
		CFRelease(surface);
	}

	/* chroma drawn as large as luma into a texture of its own, beside luma, then shrunk into
	 * its plane: 4:2:0 as SkyLight makes it */
	if (f->across == 2 && f->down == 2) {
		IOSurfaceRef surface = surface_of(f, width, height, NULL);
		struct samples want = samples_of(f, width, height);
		const int cw = chroma_width(&want), ch = chroma_height(&want);
		const int unit = f->ten ? 257 : 1;
		id<MTLRenderPipelineState> shrink = pipeline(@"shrink", two, 0, false);

		old_samples(f, &want);
		move(surface, f, &want, true);
		id<MTLTexture> luma = texture_on(surface, one, 0, width, height);
		id<MTLTexture> chroma = texture_on(surface, two, 1, cw, ch);
		id<MTLTexture> large = texture_on(NULL, two, 0, 2 * cw, 2 * ch);
		id<MTLCommandBuffer> work = [queue commandBuffer];
		id<MTLRenderCommandEncoder> to = pass(work, luma, large, clear);

		two_colors(to, opaque, f, 9, 1);
		[to endEncoding];
		to = pass(work, chroma, nil, NULL);
		[to setFragmentTexture:large atIndex:0];
		triangle(to, shrink);
		[to endEncoding];
		const char *failed = finish(work) ?: shrink == nil ? "a pipeline is refused" : no;

		for (int y = 0; y < height; y++) {
			for (int x = 0; x < width; x++) {
				want.luma[y * width + x] =
				    (uint16_t)((x * 7 + y * 3 + 9) % 200 * unit);
			}
		}
		for (int y = 0; y < height / 2; y++) {
			for (int x = 0; x < width / 2; x++) {
				int cb = 0, cr = 0;

				for (int i = 0; i < 4; i++) {
					const int px = 2 * x + (i & 1), py = 2 * y + (i >> 1);

					cb += (px * 5 + py + 9) % 220 * unit;
					cr += (py * 11 + px + 9) % 220 * unit;
				}
				want.chroma[2 * (y * cw + x)] = (uint16_t)((cb + 2) / 4);
				want.chroma[2 * (y * cw + x) + 1] = (uint16_t)((cr + 2) / 4);
			}
		}
		judge(surface, f, &want, 1, failed,
		      "luma beside a chroma of its size, which is then shrunk into its plane");
		samples_free(&want);
		CFRelease(surface);
	}
}

/* ---- one texture on both planes -------------------------------------------------------------- */

/* What the numbers of a surface mean: its matrix, and the range of its format. */
struct meaning {
	double kr, kb, low, range, middle, spread, unit;
};

static struct meaning meaning_of(const struct format *f, const char *matrix)
{
	/* a surface that says nothing, and one that says something unknown, are BT.601 */
	struct meaning m = {.kr = 0.299, .kb = 0.114, .unit = f->ten ? 4 : 1};
	const double most = f->ten ? 1023 : 255;

	if (matrix != NULL &&
	    (strcmp(matrix, "ITU_R_709_2") == 0 || strcmp(matrix, "SMPTE_240M_1995") == 0)) {
		m.kr = 0.2126;
		m.kb = 0.0722;
	} else if (matrix != NULL && strcmp(matrix, "ITU_R_2020") == 0) {
		m.kr = 0.2627;
		m.kb = 0.0593;
	}
	m.low = f->full ? 0 : 16 * m.unit;
	m.range = f->full ? most : 219 * m.unit;
	m.middle = 128 * m.unit;
	m.spread = f->full ? most : 224 * m.unit;
	return m;
}

/* The target as it should be: its samples, and the picture of the pass that is open. */
struct model {
	const struct format *f;
	struct meaning m;
	struct samples s;
	double *rgb;
	bool *drawn;
};

static double limited(double v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

static void pass_begins(struct model *t, const double *clear)
{
	const double shift = t->f->ten ? 64 : 1;

	for (int i = 0; i < t->s.width * t->s.height; i++) {
		const int x = i % t->s.width / t->f->across, y = i / t->s.width / t->f->down;
		const uint16_t *c = &t->s.chroma[2 * (y * chroma_width(&t->s) + x)];
		const double l = (t->s.luma[i] / shift - t->m.low) / t->m.range;
		const double b = l + (c[0] / shift - t->m.middle) / t->m.spread * 2 * (1 - t->m.kb);
		const double r = l + (c[1] / shift - t->m.middle) / t->m.spread * 2 * (1 - t->m.kr);
		const double g = (l - t->m.kr * r - t->m.kb * b) / (1 - t->m.kr - t->m.kb);
		const double old[3] = {r, g, b};

		for (int k = 0; k < 3; k++) {
			t->rgb[3 * i + k] = clear != NULL ? clear[k] : limited(old[k]);
		}
		t->drawn[i] = clear != NULL;
	}
}

static uint16_t sample_of(const struct model *t, double code)
{
	return (uint16_t)((int)floor(code + 0.5) * (t->f->ten ? 64 : 1));
}

static void pass_ends(struct model *t)
{
	const struct format *f = t->f;

	for (int y = 0; y < t->s.height; y += f->down) {
		for (int x = 0; x < t->s.width; x += f->across) {
			uint16_t *c =
			    &t->s.chroma[2 * (y / f->down * chroma_width(&t->s) + x / f->across)];
			double cb = 0, cr = 0;
			int count = 0, drawn = 0;

			for (int i = 0; i < f->across * f->down; i++) {
				const int px = x + i % f->across, py = y + i / f->across;

				if (px >= t->s.width || py >= t->s.height) {
					continue;
				}
				const int at = py * t->s.width + px;

				count++;
				if (!t->drawn[at]) {
					cb += c[0] / (f->ten ? 64.0 : 1.0);
					cr += c[1] / (f->ten ? 64.0 : 1.0);
					continue;
				}
				const double r = limited(t->rgb[3 * at]);
				const double g = limited(t->rgb[3 * at + 1]);
				const double b = limited(t->rgb[3 * at + 2]);
				const double l =
				    t->m.kr * r + (1 - t->m.kr - t->m.kb) * g + t->m.kb * b;

				drawn++;
				t->s.luma[at] = sample_of(t, t->m.low + t->m.range * l);
				cb += t->m.middle + t->m.spread * (b - l) / (2 * (1 - t->m.kb));
				cr += t->m.middle + t->m.spread * (r - l) / (2 * (1 - t->m.kr));
			}
			if (drawn != 0) {
				const double most = f->ten ? 1023 : 255;

				c[0] = sample_of(t, fmin(cb / count, most));
				c[1] = sample_of(t, fmin(cr / count, most));
			}
		}
	}
}

/*
 * The colours the cases draw. EVERY: every channel over its range; BEYOND: and out of it; SAME_HUE:
 * brighter and darker, with the chroma that old_samples() has, for what a later pass loads. An
 * Apple GPU interpolates the chroma it loads, over whole tiles, and ours gives each pixel its own
 * sample's: with one chroma for all, there is nothing to choose between the two.
 */
enum kind { EVERY, BEYOND, SAME_HUE };

static void colour_of(const struct meaning *m, int x, int y, enum kind kind, float rgba[4])
{
	rgba[0] = (float)((x * 37 + y * 11) % 256) / 255;
	rgba[1] = (float)((x * 5 + y * 83) % 256) / 255;
	rgba[2] = (float)((x * 101 + y * 29 + 60) % 256) / 255;
	rgba[3] = (float)((x * 3 + y * 7) % 5) / 4;
	if (kind == BEYOND) {
		for (int k = 0; k < 3; k++) {
			rgba[k] = rgba[k] * 3 - 1;
		}
	} else if (kind == SAME_HUE) {
		const double l = 0.3 + 0.4 * ((x * 7 + y * 13) % 32) / 31;
		const double b = l + (112 - 128) * m->unit / m->spread * 2 * (1 - m->kb);
		const double r = l + (139 - 128) * m->unit / m->spread * 2 * (1 - m->kr);

		rgba[0] = (float)r;
		rgba[1] = (float)((l - m->kr * r - m->kb * b) / (1 - m->kr - m->kb));
		rgba[2] = (float)b;
	}
}

struct box {
	int x, y, width, height;
};

static void colours_drawn(struct model *t, struct box at, bool blends, enum kind kind)
{
	for (int y = at.y; y < at.y + at.height; y++) {
		for (int x = at.x; x < at.x + at.width; x++) {
			const int i = y * t->s.width + x;
			float c[4];

			colour_of(&t->m, x, y, kind, c);
			for (int k = 0; k < 3; k++) {
				t->rgb[3 * i + k] =
				    blends ? c[k] * c[3] + t->rgb[3 * i + k] * (1 - c[3]) : c[k];
			}
			t->drawn[i] = true;
		}
	}
}

static id<MTLTexture> colours(const struct model *m, enum kind kind)
{
	const int width = m->s.width, height = m->s.height;
	float *rgba = malloc((size_t)(width * height) * 16);
	id<MTLTexture> t = texture_on(NULL, MTLPixelFormatRGBA32Float, 0, width, height);

	for (int i = 0; i < width * height; i++) {
		colour_of(&m->m, i % width, i / width, kind, rgba + 4 * i);
	}
	[t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)width, (NSUInteger)height)
	     mipmapLevel:0
	       withBytes:rgba
	     bytesPerRow:(NSUInteger)width * 16];
	free(rgba);
	return [t autorelease];
}

/* What one case does to a target. */
struct step {
	enum { NO_PASS, PASS, CLEARING_PASS, BUFFER, ANY_SAMPLES } begins;
	struct box at; /* {0} draws nothing, width -1 all of it */
	bool blends;
	enum kind kind;
};

static void target_case(const struct format *f, int width, int height, const char *matrix,
			const char *name, const struct step *steps, int count)
{
	static const double grey[5] = {0.25, 0.5, 0, 0, 1};
	static const double cleared[3] = {0.25, 0.5, 0.25};
	IOSurfaceRef surface = surface_of(f, width, height, matrix);
	struct model t = {.f = f, .m = meaning_of(f, matrix), .s = samples_of(f, width, height)};
	struct samples old = samples_of(f, width, height), got = samples_of(f, width, height);
	bool *drawn = calloc((size_t)(width * height), sizeof(bool));
	id<MTLTexture> target;
	id<MTLCommandBuffer> work = [queue commandBuffer];
	id<MTLRenderCommandEncoder> to = nil;
	const char *failed = NULL;
	bool blended = false;
	char what[200];

	snprintf(what, sizeof(what), "%s, %s", matrix != NULL ? matrix : "no matrix", name);
	t.rgb = calloc((size_t)(width * height) * 3, sizeof(double));
	t.drawn = calloc((size_t)(width * height), sizeof(bool));
	(steps[0].begins == ANY_SAMPLES ? any_samples : old_samples)(f, &t.s);
	move(surface, f, &t.s, true);
	move(surface, f, &old, false);
	target = texture_on(surface, f->target, 0, width, height);
	if (target == nil && apple && width & 1) {
		goto done; /* no GPU of Apple's takes an odd size, and WindowServer asks for none */
	} else if (target == nil) {
		failed = "no texture";
	} else if (target.pixelFormat != (MTLPixelFormat)f->target ||
		   target.width != (NSUInteger)width || target.height != (NSUInteger)height) {
		failed = "the texture does not say what it is";
	}
	for (int i = 0; i < count && target != nil; i++) {
		const struct step *s = &steps[i];
		struct box at = s->at;

		if (s->begins == ANY_SAMPLES) {
			continue;
		}
		if (s->begins != NO_PASS) {
			if (to != nil) {
				[to endEncoding];
				pass_ends(&t);
			}
			if (s->begins == BUFFER) {
				[work commit];
				work = [queue commandBuffer];
			}
			to = pass(work, target, nil, s->begins == CLEARING_PASS ? grey : NULL);
			pass_begins(&t, s->begins == CLEARING_PASS ? cleared : NULL);
			for (int k = 0; k < width * height && s->begins == CLEARING_PASS; k++) {
				drawn[k] = true;
			}
		}
		if (at.width == 0) {
			continue;
		}
		if (at.width < 0) {
			at = (struct box){0, 0, width, height};
		}
		[to setScissorRect:(MTLScissorRect){(NSUInteger)at.x, (NSUInteger)at.y,
						    (NSUInteger)at.width, (NSUInteger)at.height}];
		[to setFragmentTexture:colours(&t, s->kind) atIndex:0];
		id<MTLRenderPipelineState> state = pipeline(@"pixels", f->target, 0, s->blends);
		if (state == nil) {
			failed = "the pipeline is refused";
		}
		triangle(to, state);
		colours_drawn(&t, at, s->blends, s->kind);
		blended = blended || s->blends;
		for (int k = 0; k < width * height; k++) {
			drawn[k] = drawn[k] || t.drawn[k];
		}
	}
	if (to != nil) {
		[to endEncoding];
		pass_ends(&t);
		failed = finish(work) ?: failed;
	}
	/* what nothing was drawn into: bit for bit, where an Apple GPU, which loads and stores
	 * whole tiles, may be a step off */
	move(surface, f, &got, false);
	for (int y = 0; y < height && !apple && failed == NULL; y++) {
		for (int x = 0; x < width; x++) {
			const int i = y * width + x,
				  c = y / f->down * chroma_width(&old) + x / f->across;
			const int left = x - x % f->across, top = y - y % f->down;
			bool any = false;

			for (int k = 0; k < f->across * f->down; k++) {
				const int px = left + k % f->across, py = top + k / f->across;

				any = any || (px < width && py < height && drawn[py * width + px]);
			}
			if ((!drawn[i] && got.luma[i] != old.luma[i]) ||
			    (!any && (got.chroma[2 * c] != old.chroma[2 * c] ||
				      got.chroma[2 * c + 1] != old.chroma[2 * c + 1]))) {
				printf("at %d,%d, %#x %#x %#x were %#x %#x %#x\n", x, y,
				       got.luma[i], got.chroma[2 * c], got.chroma[2 * c + 1],
				       old.luma[i], old.chroma[2 * c], old.chroma[2 * c + 1]);
				failed = "samples nothing was drawn into have changed";
				y = height;
				break;
			}
		}
	}
	judge(surface, f, &t.s, (f->ten ? 64 : 1) * (f->ten && blended ? 2 : 1), failed, what);
done:
	samples_free(&old);
	samples_free(&got);
	free(drawn);
	free(t.rgb);
	free(t.drawn);
	samples_free(&t.s);
	CFRelease(surface);
}

/* A target that a draw samples, as RGB, before and after it is drawn into in the same buffer. */
static void target_sampled(const struct format *f, const char *matrix)
{
	const int width = 62, height = 32;
	const struct box part = {11, 5, 34, 20};
	IOSurfaceRef surface = surface_of(f, width, height, matrix);
	struct model t = {.f = f, .m = meaning_of(f, matrix), .s = samples_of(f, width, height)};
	id<MTLRenderPipelineState> read = pipeline(@"pixels", MTLPixelFormatRGBA8Unorm, 0, false);
	id<MTLRenderPipelineState> state = pipeline(@"pixels", f->target, 0, false);
	id<MTLCommandBuffer> work = [queue commandBuffer];
	id<MTLTexture> target, seen[2];
	double *wanted[2];
	char why[200] = "";

	t.rgb = calloc((size_t)(width * height) * 3, sizeof(double));
	t.drawn = calloc((size_t)(width * height), sizeof(bool));
	old_samples(f, &t.s);
	move(surface, f, &t.s, true);
	target = texture_on(surface, f->target, 0, width, height);
	for (int i = 0; i < 2; i++) {
		pass_begins(&t, NULL);
		if (i == 1) {
			id<MTLRenderCommandEncoder> to = pass(work, target, nil, NULL);

			[to setScissorRect:(MTLScissorRect){(NSUInteger)part.x, (NSUInteger)part.y,
							    (NSUInteger)part.width,
							    (NSUInteger)part.height}];
			[to setFragmentTexture:colours(&t, SAME_HUE) atIndex:0];
			triangle(to, state);
			[to endEncoding];
			colours_drawn(&t, part, false, SAME_HUE);
			pass_ends(&t);
		}
		wanted[i] = memcpy(malloc((size_t)(width * height) * 3 * sizeof(double)), t.rgb,
				   (size_t)(width * height) * 3 * sizeof(double));
		seen[i] = texture_on(NULL, MTLPixelFormatRGBA8Unorm, 0, width, height);
		id<MTLRenderCommandEncoder> to = pass(work, seen[i], nil, NULL);

		[to setFragmentTexture:target atIndex:0];
		triangle(to, read);
		[to endEncoding];
	}
	const char *failed = finish(work) ?: target == nil ? "no texture" : NULL;

	if (failed != NULL) {
		snprintf(why, sizeof(why), "%s", failed);
	}
	for (int i = 0; i < 2 && why[0] == '\0'; i++) {
		uint8_t *got = malloc((size_t)(width * height) * 4);

		[seen[i] getBytes:got
		      bytesPerRow:(NSUInteger)width * 4
		       fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)width, (NSUInteger)height)
		      mipmapLevel:0];
		for (int k = 0; k < width * height * 4 && why[0] == '\0'; k++) {
			const double want = k % 4 == 3 ? 255 : wanted[i][k / 4 * 3 + k % 4] * 255;

			/* (a step of the surface's, and the rounding of what is read) */
			if (fabs(got[k] - want) > 1.7) {
				snprintf(why, sizeof(why), "%s, %c at %d,%d is %d and not %.1f",
					 i ? "after" : "before", "RGBA"[k % 4], k / 4 % width,
					 k / 4 / width, got[k], want);
			}
		}
		free(got);
		free(wanted[i]);
	}
	judge(surface, f, &t.s, f->ten ? 64 : 1, why[0] != '\0' ? why : NULL,
	      matrix != NULL ? "sampled before and after it is drawn into"
			     : "no matrix, sampled before and after it is drawn into");
	free(t.rgb);
	free(t.drawn);
	samples_free(&t.s);
	CFRelease(surface);
}

/* Factors that read the target's alpha read 1, whatever was cleared or drawn: it has none. */
static void target_alpha(const struct format *f)
{
	static const double clear[5] = {0.25, 0, 0.25, 0, 0.5}; /* (pass: green 0, alpha 0.5) */
	IOSurfaceRef surface = surface_of(f, 62, 32, NULL);
	struct model t = {.f = f, .m = meaning_of(f, NULL), .s = samples_of(f, 62, 32)};
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
	id<MTLCommandBuffer> work = [queue commandBuffer];
	id<MTLTexture> target = texture_on(surface, f->target, 0, 62, 32);
	NSError *error = nil;

	t.rgb = calloc(62 * 32 * 3, sizeof(double));
	t.drawn = calloc(62 * 32, sizeof(bool));
	d.vertexFunction = [library newFunctionWithName:@"whole"];
	d.fragmentFunction = [library newFunctionWithName:@"pixels"];
	d.colorAttachments[0].pixelFormat = (MTLPixelFormat)f->target;
	d.colorAttachments[0].blendingEnabled = YES;
	d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationAlpha;
	d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
	id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d
										  error:&error];
	id<MTLRenderCommandEncoder> to = pass(work, target, nil, clear);

	[to setFragmentTexture:colours(&t, EVERY) atIndex:0];
	triangle(to, state);
	triangle(to, state);
	[to endEncoding];
	pass_begins(&t, clear);
	colours_drawn(&t, (struct box){0, 0, 62, 32}, false, EVERY);
	pass_ends(&t);
	const char *failed = finish(work) ?: state == nil ? "the pipeline is refused" : NULL;

	judge(surface, f, &t.s, f->ten ? 64 : 1, failed, "a blend by the target's own alpha");
	free(t.rgb);
	free(t.drawn);
	samples_free(&t.s);
	[d release];
	CFRelease(surface);
}

#define CASE(f, w, h, matrix, name, ...)                                                           \
	do {                                                                                       \
		const struct step steps_[] = {__VA_ARGS__};                                        \
		target_case(f, w, h, matrix, name, steps_, sizeof(steps_) / sizeof(steps_[0]));    \
	} while (0)
#define ALL {.width = -1}

static void target_of(const struct format *f)
{
	static const char *const matrices[] = {
	    NULL, "ITU_R_601_4", "ITU_R_709_2", "SMPTE_240M_1995", "ITU_R_2020", "of no country"};
	/* corners in the middle of a chroma sample, in both directions */
	const struct box part = {11, 5, 34, 20}, other = {19, 3, 9, 15};

	for (unsigned i = 0; i < sizeof(matrices) / sizeof(matrices[0]); i++) {
		CASE(f, 62, 32, matrices[i], "all drawn over a clear", {CLEARING_PASS, ALL, 0, 0});
		CASE(f, 62, 32, matrices[i], "a blend with what was there", {PASS, part, 1, 0});
	}
	const char *const hd = "ITU_R_709_2";

	CASE(f, 62, 32, hd, "a pass that only clears", {CLEARING_PASS, {0}, 0, 0});
	CASE(f, 62, 32, hd, "a pass that does nothing", {PASS, {0}, 0, 0});
	CASE(f, 62, 32, hd, "a part drawn", {PASS, part, 0, 0});
	CASE(f, 62, 32, hd, "a part drawn over a clear", {CLEARING_PASS, part, 0, 0});
	CASE(f, 62, 32, hd, "colours out of range", {PASS, part, 0, BEYOND});
	CASE(f, 62, 32, hd, "two draws, and a blend", {PASS, part, 0, 0}, {NO_PASS, other, 0, 0},
	     {NO_PASS, part, 1, 0});
	CASE(f, 62, 32, hd, "a second pass elsewhere", {PASS, other, 0, SAME_HUE},
	     {PASS, part, 0, SAME_HUE});
	CASE(f, 62, 32, hd, "a second pass that blends", {PASS, part, 0, SAME_HUE},
	     {PASS, other, 1, 0});
	CASE(f, 62, 32, hd, "a second command buffer that blends", {PASS, part, 0, SAME_HUE},
	     {BUFFER, other, 1, 0});
	if (!apple) {
		const struct box odd = {0, 7, 35, 9};

		for (unsigned i = 0; i < 5; i++) {
			CASE(f, 62, 32, matrices[i], "a part drawn among samples of any value",
			     {ANY_SAMPLES, {0}, 0, 0}, {PASS, odd, 0, 0});
		}
		CASE(f, 62, 32, hd, "two passes among samples of any value",
		     {ANY_SAMPLES, {0}, 0, 0}, {PASS, odd, 0, 0}, {PASS, part, 0, 0});
	}
	target_alpha(f);
	target_sampled(f, hd);
	target_sampled(f, NULL);
	/* odd sizes: the last chroma samples cover fewer pixels */
	CASE(f, 63, 33, hd, "all drawn over a clear", {CLEARING_PASS, ALL, 0, 0});
	CASE(f, 63, 33, hd, "a part drawn",
	     {PASS, {.x = 40, .y = 21, .width = 23, .height = 12}, 0, 0});
}

/* Whether the device says that it draws into both planes at once: SkyLight's own question. */
static bool targets_supported(void)
{
	const SEL asked = NSSelectorFromString(@"supportsYCBCRFormats12");

	return [device respondsToSelector:asked] &&
	       ((BOOL (*)(id, SEL))[(NSObject *)device methodForSelector:asked])(device, asked);
}

/* A pass over a target that a surface cannot be: it ends, and not a byte of the surface changes. */
static void refused(IOSurfaceRef surface, unsigned format, int width, int height, const char *name)
{
	const size_t size = IOSurfaceGetAllocSize(surface);
	static const double grey[5] = {0.25, 0.5, 0, 0, 1};
	uint8_t *before = malloc(size);
	const char *why = NULL;

	memcpy(before, IOSurfaceGetBaseAddress(surface), size);
	id<MTLTexture> target = texture_on(surface, format, 0, width, height);
	id<MTLRenderPipelineState> state = pipeline(@"shrink", format, 0, false);

	for (int cleared = 0; cleared < 2 && target != nil; cleared++) {
		id<MTLCommandBuffer> work = [queue commandBuffer];
		id<MTLRenderCommandEncoder> to = pass(work, target, nil, cleared ? grey : NULL);
		id<MTLTexture> large = texture_on(NULL, 30, 0, 2 * width, 2 * height);

		[to setFragmentTexture:large atIndex:0];
		triangle(to, state);
		[to endEncoding];
		why = why ?: finish(work);
	}
	if (target == nil) {
		why = "no texture, which SkyLight ends the program for";
	} else if (state == nil) {
		why = "no pipeline";
	} else if (why == NULL && memcmp(before, IOSurfaceGetBaseAddress(surface), size) != 0) {
		why = "the surface has changed";
	}
	said(why, "%s", name);
	free(before);
	CFRelease(surface);
}

static void all_refused(void)
{
	const struct format *f = &formats[0];
	IOSurfaceRef plain = IOSurfaceCreate((CFDictionaryRef) @{
		(id)kIOSurfaceWidth : @64,
		(id)kIOSurfaceHeight : @32,
		(id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
		(id)kIOSurfaceBytesPerElement : @4,
	});

	refused(plain, 500, 64, 32, "a BGRA surface as a target of two planes");
	refused(surface_of(f, 62, 32, NULL), 502, 62, 32, "a 4:2:0 surface as a target of 4:2:2");
	refused(surface_of(f, 62, 32, NULL), 505, 62, 32,
		"an 8-bit surface as a target of 10 bits");
	refused(surface_of(f, 62, 32, NULL), 500, 62, 34, "a target larger than its surface");
	refused(surface_with(f, 62, 32, NULL, 15), 500, 62, 32, "a surface that lacks chroma rows");
}

static void switched_off(void)
{
	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];

	d.vertexFunction = [library newFunctionWithName:@"whole"];
	d.fragmentFunction = [library newFunctionWithName:@"pixels"];
	said(targets_supported() ? "it says YES" : NULL, "supportsYCBCRFormats12 is NO");
	for (unsigned i = 0; i < FORMATS; i++) {
		IOSurfaceRef surface = surface_of(&formats[i], 62, 32, NULL);

		said(texture_on(surface, formats[i].target, 0, 62, 32) != nil ? "it is one" : NULL,
		     "no texture of format %u", formats[i].target);
		d.colorAttachments[0].pixelFormat = (MTLPixelFormat)formats[i].target;
		said([device newRenderPipelineStateWithDescriptor:d error:NULL] != nil ? "it is one"
										       : NULL,
		     "no pipeline for format %u", formats[i].target);
		CFRelease(surface);
	}
	[d release];
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "all";
	const bool all = strcmp(what, "all") == 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	@autoreleasepool {
		NSError *error = nil;

		device = MTLCreateSystemDefaultDevice();
		if (device == nil) {
			printf("no Metal device\n");
			return 3;
		}
		apple = [device.name hasPrefix:@"Apple"];
		queue = [device newCommandQueue];
		library = [device newLibraryWithSource:@(shaders) options:nil error:&error];
		if (library == nil) {
			printf("no library: %s\n", error.localizedDescription.UTF8String);
			return 1;
		}
		if (all || strcmp(what, "planes") == 0) {
			for (unsigned i = 0; i < FORMATS; i++) {
				@autoreleasepool {
					planes_of(&formats[i], 62, 32);
				}
			}
		}
		const bool targets = all || strcmp(what, "targets") == 0;

		if (strcmp(what, "off") == 0) {
			switched_off();
		} else if ((targets || strcmp(what, "refused") == 0) && !targets_supported()) {
			printf(
			    "skipped: no targets of two planes here (boot-arg dtvmetal_ycbcr=1)\n");
		} else if (!apple && (all || strcmp(what, "refused") == 0)) {
			all_refused();
		}
		if (targets && targets_supported()) {
			for (unsigned i = 0; i < FORMATS; i++) {
				@autoreleasepool {
					target_of(&formats[i]);
				}
			}
		}
	}
	printf("ycbcr: %d cases, %d failed\n", cases, failures);
	return failures != 0;
}
