/*
 * drawable.h — DarwinTV IOSurface-to-texture bridge for DtvMetal.bundle.
 *
 * Ported and adapted from oosexgang/hakios-xnu-kernel:
 *   - userland/userland/src/board/drawable.h
 *
 * Copyright (c) 2026 HakiOS contributors; modifications (c) 2026 DarwinTV contributors
 * SPDX-License-Identifier: APSL-2.0
 */

#ifndef DTV_DRAWABLE_H
#define DTV_DRAWABLE_H

#include <stddef.h>
#include <stdint.h>

#include "air_metal.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Geometry read from an IOSurface before offering it to libdtv-air.dylib's
 * rwa_texture_from_surface(). Unlike HakiOS (which queried HakiosGPU via
 * kHakiosSurface 0x7e), DarwinTV has no IOKit GPU user client here and reads
 * the surface metadata directly from IOSurface.framework.
 */
struct rwd_surface {
	uint32_t surface;
	uint64_t size;
	uint32_t offset;
	uint32_t rowBytes;
	uint32_t width;
	uint32_t height;
	uint32_t pixelFormat;
	uint32_t planes;
};

uint32_t rwd_surface_id(void *iosurface);

int rwd_format_of_metal(unsigned metal_pixel_format, uint32_t *fourcc,
			unsigned *bytes_per_pixel, char *why, size_t why_size);

int rwd_surface_fits(const struct rwd_surface *surface, unsigned bytes_per_pixel,
		     char *why, size_t why_size);

int rwd_import_available(void);

struct rwa_texture *rwd_texture_for_surface(struct rwa_device *mesa_device, void *iosurface,
					    unsigned long plane,
					    const struct rwa_texture_shape *want,
					    struct rwd_surface *took, char *why,
					    size_t why_size);

#ifdef __cplusplus
}
#endif

#endif /* DTV_DRAWABLE_H */
