/*
 * Copyright © 2026 darwin-pi5 contributors
 * SPDX-License-Identifier: MIT
 *
 * Where a draw's vertices land, worked out on the processor before the draw is made: the part of
 * a vertex stage that makes its position, as a small program (air_bounds.c). air_metal.c narrows
 * the scissor of a small draw with it, so that a tile renderer loads and stores the tiles the
 * draw touches and no others.
 */

#ifndef AIR_BOUNDS_H
#define AIR_BOUNDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "air_metal.h"
#include "nir.h"
#include "util/format/u_formats.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The most vertices of one run. */
#define AIR_BOUNDS_MAX_VERTICES 64

struct air_bounds;

/* The program of `vs`, a vertex stage with its variables not lowered and its values of 32 bits
 * or booleans, allocated in `mem_ctx`. `vs` is the caller's own copy: it is cut down to the
 * position here, and not kept. NULL when the stage has something this does not follow, with a
 * sentence in *why (in `mem_ctx` too, or a constant). */
struct air_bounds *
air_bounds_create(void *mem_ctx, nir_shader *vs, const char **why);

/* The buffers the program reads, a bit for each index, and the vertex inputs, a bit for each driver
 * location: a run needs those, and no others. */
uint32_t air_bounds_ubos(const struct air_bounds *p);
uint32_t air_bounds_ssbos(const struct air_bounds *p);
uint32_t air_bounds_attributes(const struct air_bounds *p);

/* A buffer as the stage sees it: from its binding's offset to the end of what is bound. */
struct air_bounds_memory {
   const void *data;
   size_t size;
};

/* Where a vertex input comes from: a vertex element and its buffer. `data` is the element of
 * vertex 0 (or of instance 0, with a divisor) and `size` what there is of the buffer from it. */
struct air_bounds_attribute {
   const void *data;
   size_t size;
   unsigned stride, divisor;
   enum pipe_format format;
};

struct air_bounds_draw {
   const uint32_t *vertex;       /* each one's [[vertex_id]], the base vertex counted in... */
   const uint32_t *instance;     /* ...and its instance, counted from 0 */
   unsigned count;               /* 1 to AIR_BOUNDS_MAX_VERTICES */
   uint32_t first_vertex;        /* the base vertex of an indexed draw, the first of another */
   uint32_t base_instance;
   uint32_t base_instance_read;  /* what the stage reads for it */
   const struct air_bounds_memory *ubo, *ssbo;       /* by index, 32 of each */
   const struct air_bounds_attribute *attribute;     /* by driver location, 32 too */
};

/* The registers of a run, grown when a program needs more and kept from one run to the next.
 * Zeroed before the first; `memory` is freed with free(). */
struct air_bounds_scratch {
   void *memory;
   size_t size;
};

/* Run the program for the vertices of `draw`: RWA_BOUNDS_NARROWED with their positions in `out`,
 * or why there are none (READ, CLOSE, LONG). */
enum rwa_bounds
air_bounds_run(const struct air_bounds *p, struct air_bounds_scratch *scratch,
               const struct air_bounds_draw *draw, struct rwa_bounds_vertex *out);

/* -- what surrounds a run: rectangles are { x0, y0, x1, y1 }, the last ones left out ------------ */

/* A rectangle of fewer texels than this is a few tiles already. */
#define AIR_BOUNDS_MIN_TEXELS (128 * 128)

static inline unsigned
air_bounds_area(const unsigned box[4])
{
   return box[2] > box[0] && box[3] > box[1] ? (box[2] - box[0]) * (box[3] - box[1]) : 0;
}

/* What a draw may touch of attachments of `size`: its scissor (x, y, width and height, or NULL) in
 * its viewport (the same). */
void
air_bounds_caller(const unsigned *scissor, const float viewport[4], const unsigned size[2], unsigned box[4]);

/* The vertices of `draw`, each once, and all of them again for each instance: how many. `indices` is
 * where the draw's indices start, of index_size bytes, 0 for a draw without. The caller has seen
 * that there are no more than AIR_BOUNDS_MAX_VERTICES. */
unsigned
air_bounds_vertices(const struct rwa_draw *draw, const void *indices, unsigned index_size, bool strip,
                    unsigned instances, uint32_t *vertex, uint32_t *instance);

/* The part of `caller` that triangles between these vertices may cover, through Metal's viewport.
 * One texel is added on every side to the vertices' own rectangle. RWA_BOUNDS_NARROWED, NOWHERE,
 * or WIDE when it is about all of it. */
enum rwa_bounds
air_bounds_narrow(const struct rwa_bounds_vertex *vertex, unsigned count, const float viewport[4],
                  const unsigned caller[4], unsigned box[4]);

const char *air_bounds_name(enum rwa_bounds how);

#ifdef __cplusplus
}
#endif

#endif
