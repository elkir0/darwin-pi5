/*
 * drawable.m — An IOSurface of CoreAnimation's, as a texture of DtvMetal.bundle.
 *
 * Ported and adapted from oosexgang/hakios-xnu-kernel:
 *   - userland/userland/src/drawable.m
 *
 * DarwinTV changes from HakiOS:
 *   - No HakiosGPU IOKit client or kHakiosSurface (0x7e) / kDrmGemClose (0x09)
 *     requests: surface metadata is read directly from IOSurface.framework.
 *   - Uses air_metal.h directly and looks up rwa_texture_from_surface from
 *     libdtv-air.dylib (air_library.h, RTLD_NOLOAD).
 *   - Drops the Adreno-specific 64-byte pitch requirement (libdtv-air.dylib
 *     checks the active Gallium driver's own alignment).
 *   - Logs with the dtvmetal[<progname> <pid>]: prefix.
 *
 * Copyright (c) 2026 HakiOS contributors; modifications (c) 2026 DarwinTV contributors
 * SPDX-License-Identifier: APSL-2.0
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "air_library.h"
#include "drawable.h"
#include "import.h"

static void
rwd_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
rwd_log(const char *format, ...)
{
	const char *prog = getprogname();
	char msg[512];
	va_list ap;

	va_start(ap, format);
	vsnprintf(msg, sizeof(msg), format, ap);
	va_end(ap);
	fprintf(stderr, "dtvmetal[%s %d]: drawable: %s\n", prog != NULL ? prog : "?",
		(int)getpid(), msg);
	fflush(stderr);
}

/* A sentence into a caller's buffer, once, with no dependency on the caller having one. */
static void
rwd_say(char *why, size_t why_size, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

static void
rwd_say(char *why, size_t why_size, const char *format, ...)
{
	va_list arguments;

	if (why == NULL || why_size == 0) {
		return;
	}
	va_start(arguments, format);
	vsnprintf(why, why_size, format, arguments);
	va_end(arguments);
}

uint32_t
rwd_surface_id(void *iosurface)
{
	if (iosurface == NULL) {
		return 0;
	}
	return IOSurfaceGetID((IOSurfaceRef)iosurface);
}

static int
rwd_surface_describe_iosurface(IOSurfaceRef iosurface, uint32_t surfaceID,
			       struct rwd_surface *surface, char *why, size_t why_size)
{
	if (iosurface == NULL || surface == NULL) {
		rwd_say(why, why_size, "rwd_surface_describe_iosurface needs a surface and output");
		return -1;
	}
	memset(surface, 0, sizeof(*surface));
	surface->surface = surfaceID;
	surface->size = (uint64_t)IOSurfaceGetAllocSize(iosurface);
	surface->offset = 0;
	surface->rowBytes = (uint32_t)IOSurfaceGetBytesPerRow(iosurface);
	surface->width = (uint32_t)IOSurfaceGetWidth(iosurface);
	surface->height = (uint32_t)IOSurfaceGetHeight(iosurface);
	surface->pixelFormat = (uint32_t)IOSurfaceGetPixelFormat(iosurface);
	surface->planes = (uint32_t)IOSurfaceGetPlaneCount(iosurface);
	if (surface->width == 0 || surface->height == 0 || surface->rowBytes == 0) {
		rwd_say(why, why_size,
			"surface %u has empty geometry (%ux%u, rowBytes %u)",
			surfaceID, surface->width, surface->height, surface->rowBytes);
		return -1;
	}
	return 0;
}

int
rwd_surface_fits(const struct rwd_surface *surface, unsigned bytes_per_pixel,
		 char *why, size_t why_size)
{
	uint64_t least;

	if (surface == NULL || bytes_per_pixel == 0) {
		rwd_say(why, why_size, "rwd_surface_fits needs a surface and a pixel size");
		return -1;
	}
	if (surface->planes > 1) {
		rwd_say(why, why_size,
			"surface %u has %u planes; a drawable's texture is one "
			"plane and this driver imports no others",
			surface->surface, surface->planes);
		return -1;
	}
	least = (uint64_t)surface->width * bytes_per_pixel;
	if (surface->rowBytes < least) {
		rwd_say(why, why_size,
			"surface %u has %u bytes a row, and %ux%u pixels of %u "
			"bytes need at least %llu",
			surface->surface, surface->rowBytes, surface->width, surface->height,
			bytes_per_pixel, (unsigned long long)least);
		return -1;
	}
	if (surface->size < (uint64_t)surface->rowBytes * surface->height + surface->offset) {
		rwd_say(why, why_size,
			"surface %u is %llu bytes, and %u rows of %u bytes from "
			"offset %u need %llu",
			surface->surface, (unsigned long long)surface->size, surface->height,
			surface->rowBytes, surface->offset,
			(unsigned long long)((uint64_t)surface->rowBytes * surface->height +
					     surface->offset));
		return -1;
	}
	return 0;
}

/*
 * Metal's pixel format, CoreAnimation's FourCC and the size of a pixel, in one table.
 * Ported from HakiOS drawable.m.
 */
struct rwd_format {
	unsigned metal;
	uint32_t fourcc;
	unsigned bytes_per_pixel;
	int substituted;
	const char *name;
};

#define DTV_FOURCC(a, b, c, d)                                                 \
	(((uint32_t)(unsigned char)(a) << 24) |                                \
	 ((uint32_t)(unsigned char)(b) << 16) |                                \
	 ((uint32_t)(unsigned char)(c) << 8) |                                 \
	 (uint32_t)(unsigned char)(d))

static const struct rwd_format rwd_formats[] = {
	{ 10, DTV_FOURCC('A', '0', '0', '8'), 1, 0, "MTLPixelFormatR8Unorm" },
	{ 11, DTV_FOURCC('A', '0', '0', '8'), 1, 0, "MTLPixelFormatR8Unorm_sRGB" },
	{ 30, DTV_FOURCC('2', 'C', '0', '8'), 2, 0, "MTLPixelFormatRG8Unorm" },
	{ 70, DTV_FOURCC('R', 'G', 'B', 'A'), 4, 0, "MTLPixelFormatRGBA8Unorm" },
	{ 71, DTV_FOURCC('R', 'G', 'B', 'A'), 4, 0, "MTLPixelFormatRGBA8Unorm_sRGB" },
	{ 80, DTV_FOURCC('B', 'G', 'R', 'A'), 4, 0, "MTLPixelFormatBGRA8Unorm" },
	{ 81, DTV_FOURCC('B', 'G', 'R', 'A'), 4, 0, "MTLPixelFormatBGRA8Unorm_sRGB" },
	{ 90, DTV_FOURCC('R', '1', '0', 'k'), 4, 0, "a ten-bit RGB format" },
	{ 94, DTV_FOURCC('l', '1', '0', 'r'), 4, 1, "a ten-bit RGB format" },
	{ 115, DTV_FOURCC('R', 'G', 'h', 'A'), 8, 0, "MTLPixelFormatRGBA16Float" },
	/* Integer views, FourCC 0: laid over any one-plane surface with matching pixel size. */
	{ 13, 0, 1, 0, "MTLPixelFormatR8Uint" },
	{ 23, 0, 2, 0, "MTLPixelFormatR16Uint" },
	{ 53, 0, 4, 0, "MTLPixelFormatR32Uint" },
	{ 54, 0, 4, 0, "MTLPixelFormatR32Sint" },
	{ 103, 0, 8, 0, "MTLPixelFormatRG32Uint" },
	{ 113, 0, 8, 0, "MTLPixelFormatRGBA16Uint" },
	{ 550, DTV_FOURCC('b', '3', 'a', '8'), 4, 1, "a ten-bit XR format" },
	{ 551, DTV_FOURCC('b', '3', 'a', '8'), 4, 1, "a ten-bit XR format" },
	{ 552, DTV_FOURCC('w', '4', '0', 'a'), 4, 1, "a ten-bit XR format" },
	{ 553, DTV_FOURCC('w', '4', '0', 'a'), 4, 1, "a ten-bit XR format" },
	{ 554, DTV_FOURCC('w', '3', '0', 'r'), 4, 1, "a ten-bit XR format" },
	{ 555, DTV_FOURCC('w', '3', '0', 'r'), 4, 1, "a ten-bit XR format" },
};

int
rwd_format_of_metal(unsigned metal_pixel_format, uint32_t *fourcc, unsigned *bytes_per_pixel,
		    char *why, size_t why_size)
{
	for (size_t i = 0; i < sizeof(rwd_formats) / sizeof(rwd_formats[0]); i++) {
		const struct rwd_format *f = &rwd_formats[i];

		if (f->metal != metal_pixel_format) {
			continue;
		}
		if (f->substituted) {
			rwd_say(why, why_size,
				"pixel format %u is %s, whose surface this "
				"kernel makes as ordinary BGRA of the same geometry "
				"('%c%c%c%c'); a texture of the asked-for format over such "
				"a surface would write wrong colours rather than fail, so it "
				"is refused",
				metal_pixel_format, f->name,
				(char)(f->fourcc >> 24), (char)(f->fourcc >> 16),
				(char)(f->fourcc >> 8), (char)f->fourcc);
			return -1;
		}
		if (fourcc != NULL) {
			*fourcc = f->fourcc;
		}
		if (bytes_per_pixel != NULL) {
			*bytes_per_pixel = f->bytes_per_pixel;
		}
		return 0;
	}
	if (metal_pixel_format >= 500 && metal_pixel_format <= 629) {
		rwd_say(why, why_size,
			"pixel format %u is %s: YCbCr in TWO PLANES, and this "
			"import serves one; refused whole rather than served as its "
			"luma plane",
			metal_pixel_format,
			metal_pixel_format == 500
			    ? "MTLPixelFormatYCBCR8_420_2P"
			    : "one of Metal's private YCbCr formats (500-629)");
		return -1;
	}

	char served[160] = "", refused[160] = "";
	size_t sn = 0, rn = 0;

	for (size_t i = 0; i < sizeof(rwd_formats) / sizeof(rwd_formats[0]); i++) {
		char *into = rwd_formats[i].substituted ? refused : served;
		size_t cap = rwd_formats[i].substituted ? sizeof(refused) : sizeof(served);
		size_t *at = rwd_formats[i].substituted ? &rn : &sn;
		if (*at >= cap) {
			continue;
		}
		int wrote = snprintf(into + *at, cap - *at, "%s%u", *at ? ", " : "",
				     rwd_formats[i].metal);
		if (wrote > 0) {
			size_t adv = (size_t)wrote;
			*at += adv < cap - *at ? adv : cap - *at - 1;
		}
	}
	rwd_say(why, why_size,
		"pixel format %u is not one this import can lay over a single "
		"linear plane. It serves %s; it refuses %s because this kernel substitutes "
		"BGRA for those FourCCs, and 500-629 because they are two planes",
		metal_pixel_format, served, refused);
	return -1;
}

typedef struct rwa_texture *(*rwd_import_call)(struct rwa_device *device,
					       const struct rwa_texture_shape *shape,
					       int surface_id, unsigned offset,
					       unsigned row_bytes, char *why, size_t why_size);

static rwd_import_call
rwd_import(void)
{
#ifndef DTV_AIR_LIBRARY /* (tests/metal_queue_host.m has its own) */
#define DTV_AIR_LIBRARY dtv_air_library(path, sizeof(path))
#endif
	static rwd_import_call import;
	static dispatch_once_t looked;

	dispatch_once(&looked, ^{
	  char path[1024] = "";
	  void *library = dlopen(DTV_AIR_LIBRARY, RTLD_NOW | RTLD_NOLOAD);

	  (void)path;
	  if (library != NULL) {
		  *(void **)&import = dlsym(library, "rwa_texture_from_surface");
	  }
	  rwd_log("the compiler library %s, and %s rwa_texture_from_surface",
		  library != NULL ? "is loaded in this process" : "is not loaded here",
		  import != NULL ? "has" : "has NOT");
	});
	return import;
}

int
rwd_import_available(void)
{
	return rwd_import() != NULL;
}

/* dtvgpu_import=N, read once: 1 unless the argument says more, since without it the kernel refuses each import anyway */
static unsigned
rwd_import_mode(void)
{
	static unsigned mode;

	if (mode == 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 ? strstr(args, "dtvgpu_import=") : NULL;

		mode = at != NULL && at[14] >= '2' && at[14] <= '9' ? (unsigned)(at[14] - '0') : 1;
	}
	return mode;
}

struct rwa_texture *
rwd_texture_for_surface(struct rwa_device *mesa_device, void *iosurface, unsigned long plane,
			const struct rwa_texture_shape *want, struct rwd_surface *took,
			char *why, size_t why_size)
{
	struct rwd_surface surface;
	rwd_import_call import;
	struct rwa_texture *texture;
	unsigned bytes_per_pixel = 0;
	uint32_t fourcc = 0, id;

	if (took != NULL) {
		memset(took, 0, sizeof(*took));
	}
	if (mesa_device == NULL || want == NULL) {
		rwd_say(why, why_size,
			"a drawable's texture needs the compiler library's device "
			"and a shape to make it in");
		return NULL;
	}
	if (plane != 0) {
		rwd_say(why, why_size,
			"plane %lu of a surface is asked for, format %u, %ux%u: only plane 0 is imported",
			plane, want->pixel_format, want->width, want->height);
		return NULL;
	}
	id = rwd_surface_id(iosurface);
	if (id == 0) {
		rwd_say(why, why_size,
			"that surface has no ID, so there is nothing to import "
			"(a surface is given one when it is made shareable)");
		return NULL;
	}
	/*
	 * Import only a surface the descriptor means to DRAW INTO and never to
	 * sample (import.h's rule): Mesa converts an imported, linear texture again
	 * at every draw that samples it, which would eat the gain of the import, so
	 * a surface that is both sampled and drawn keeps today's copy. Every other
	 * use of a surface goes on being copied.
	 */
	if (!rw_import_usage_allows(want->usage, rwd_import_mode())) {
		rwd_say(why, why_size,
			"surface %u is asked for with usage %llu, not a render target "
			"alone: it is copied, as a surface that is sampled as well as "
			"drawn would be reconverted at every draw that reads it",
			id, (unsigned long long)want->usage);
		return NULL;
	}
	if (rwd_format_of_metal(want->pixel_format, &fourcc, &bytes_per_pixel, why,
				why_size) != 0) {
		return NULL;
	}
	if (rwd_surface_describe_iosurface((IOSurfaceRef)iosurface, id, &surface, why,
					   why_size) != 0) {
		return NULL;
	}
	if (surface.width != want->width || surface.height != want->height) {
		rwd_say(why, why_size,
			"surface %u is %ux%u and the descriptor asks for %ux%u",
			id, surface.width, surface.height, want->width, want->height);
		return NULL;
	}
	if (surface.pixelFormat == DTV_FOURCC('&', 'B', 'G', 'A') &&
	    fourcc == DTV_FOURCC('B', 'G', 'R', 'A')) {
		surface.pixelFormat = fourcc;
	} else if (surface.pixelFormat == DTV_FOURCC('&', 'R', 'h', 'A') &&
		   fourcc == DTV_FOURCC('R', 'G', 'h', 'A')) {
		surface.pixelFormat = fourcc;
	} else if (surface.pixelFormat == DTV_FOURCC('&', 'w', '3', 'r') &&
		   fourcc == DTV_FOURCC('w', '3', '0', 'r')) {
		surface.pixelFormat = fourcc;
	}
	if (fourcc == 0) {
		static const struct {
			uint32_t fourcc;
			unsigned bytes;
		} sizes[] = {
			{ DTV_FOURCC('A', '0', '0', '8'), 1 },
			{ DTV_FOURCC('L', '0', '0', '8'), 1 },
			{ DTV_FOURCC('2', 'C', '0', '8'), 2 },
			{ DTV_FOURCC('L', '0', '1', '6'), 2 },
			{ DTV_FOURCC('B', 'G', 'R', 'A'), 4 },
			{ DTV_FOURCC('&', 'B', 'G', 'A'), 4 },
			{ DTV_FOURCC('R', 'G', 'B', 'A'), 4 },
			{ DTV_FOURCC('R', '1', '0', 'k'), 4 },
			{ DTV_FOURCC('l', '1', '0', 'r'), 4 },
			{ DTV_FOURCC('w', '3', '0', 'r'), 4 },
			{ DTV_FOURCC('&', 'w', '3', 'r'), 4 },
			{ DTV_FOURCC('b', '3', 'a', '8'), 4 },
			{ DTV_FOURCC('w', '4', '0', 'a'), 4 },
			{ DTV_FOURCC('L', '0', '3', '2'), 4 },
			{ DTV_FOURCC('R', 'G', 'h', 'A'), 8 },
			{ DTV_FOURCC('&', 'R', 'h', 'A'), 8 },
		};
		unsigned have = 0;

		for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			if (sizes[i].fourcc == surface.pixelFormat) {
				have = sizes[i].bytes;
			}
		}
		if (have != bytes_per_pixel) {
			rwd_say(why, why_size,
				"surface %u is '%c%c%c%c' (%u bytes a pixel, 0 for unknown), and "
				"Metal format %u is a view of %u-byte pixels",
				id, (char)(surface.pixelFormat >> 24),
				(char)(surface.pixelFormat >> 16),
				(char)(surface.pixelFormat >> 8), (char)surface.pixelFormat, have,
				want->pixel_format, bytes_per_pixel);
			return NULL;
		}
	} else if (surface.pixelFormat != fourcc) {
		rwd_say(why, why_size,
			"surface %u is '%c%c%c%c' and Metal format %u is '%c%c%c%c'",
			id, (char)(surface.pixelFormat >> 24),
			(char)(surface.pixelFormat >> 16), (char)(surface.pixelFormat >> 8),
			(char)surface.pixelFormat, want->pixel_format, (char)(fourcc >> 24),
			(char)(fourcc >> 16), (char)(fourcc >> 8), (char)fourcc);
		return NULL;
	}
	if (rwd_surface_fits(&surface, bytes_per_pixel, why, why_size) != 0) {
		return NULL;
	}
	import = rwd_import();
	if (import == NULL) {
		rwd_say(why, why_size,
			"surface %u fits (%ux%u '%c%c%c%c', %u bytes a row, "
			"%llu bytes from offset %u) but libdtv-air.dylib has no "
			"rwa_texture_from_surface",
			id, surface.width, surface.height, (char)(surface.pixelFormat >> 24),
			(char)(surface.pixelFormat >> 16), (char)(surface.pixelFormat >> 8),
			(char)surface.pixelFormat, surface.rowBytes,
			(unsigned long long)surface.size, surface.offset);
		return NULL;
	}
	texture = import(mesa_device, want, (int)id, surface.offset, surface.rowBytes, why,
			 why_size);
	if (texture == NULL) {
		return NULL;
	}
	if (took != NULL) {
		*took = surface;
	}
	return texture;
}
