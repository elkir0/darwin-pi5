/*
 * Copyright © 2026 darwin-pi5 contributors
 * SPDX-License-Identifier: MIT
 *
 * A shader made small for one content of a constant buffer: partial evaluation of kept
 * NIR (air_specialize.c). Used by air_metal.c for CoreAnimation's config_buffer.
 */

#ifndef AIR_SPECIALIZE_H
#define AIR_SPECIALIZE_H

#include <stddef.h>
#include <stdint.h>

#include "nir.h"

#ifdef __cplusplus
extern "C" {
#endif

struct air_specializer;

/* What one air_specialize() did. */
struct air_specialize_stats {
   unsigned visited;     /* instructions of the kept NIR walked, each loop iteration's counted */
   unsigned copied;      /* instructions the result was given */
};

/* Prepare `kept` for air_specialize(): what every copy shares is worked out once. `kept` must
 * outlive the result and not change; `ubo_index` is the buffer whose content is known, `size`
 * its size, and every load of it must be at a constant offset inside `size` (air_metal.c's
 * config_loads_are_constant). Allocated in `mem_ctx`. NULL, with a sentence in *why, when the
 * NIR has something this does not do. */
struct air_specializer *
air_specializer_create(void *mem_ctx, nir_shader *kept, unsigned ubo_index, unsigned size,
                       const char **why);

/* A new shader, in `mem_ctx`, equal to the kept one while the buffer holds `bytes`: only the
 * blocks those bytes reach are copied, and the loops they bound are unrolled. Not optimised:
 * the caller runs its passes. NULL, with a sentence in *why, when there is something this does
 * not do: the caller then takes another way. One call at a time on a specializer. */
nir_shader *
air_specialize(struct air_specializer *spec, void *mem_ctx, const uint8_t *bytes,
               struct air_specialize_stats *stats, const char **why);

/* Whether two finished shaders are the same program, for the check of this against the slow way
 * (RWA_VARIANT_CHECK=1): the same but for where constants stand and for unused locals. */
bool
air_same_shader(const nir_shader *a, const nir_shader *b);

#ifdef __cplusplus
}
#endif

#endif
