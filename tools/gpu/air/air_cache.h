/*
 * Copyright © 2026 darwin-pi5 contributors
 * SPDX-License-Identifier: MIT
 *
 * A translation (air_to_nir) kept in Mesa's disk cache for the next process (air_cache.c).
 */

#ifndef AIR_CACHE_H
#define AIR_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nir_air.h"
#include "util/mesa-blake3.h"

#ifdef __cplusplus
extern "C" {
#endif

struct blob;
struct disk_cache;

/* The hash of all a translation depends on, but for the NIR options and the translator's own
 * code: air_cache.c lists each thing. The same in every process. */
void
air_translation_key(const void *bitcode, size_t size, const char *entry,
                    const struct air_to_nir_options *opts, blake3_hash key);

/* air_to_nir, through `cache` when it is not NULL: found there under `key` (of
 * air_translation_key, for the same arguments), or translated and stored. What it returns, and
 * *info, are mem_ctx's either way. Holds no lock. */
nir_shader *
air_to_nir_cached(struct disk_cache *cache, const blake3_hash key, void *mem_ctx,
                  const void *bitcode, size_t size, const char *entry,
                  const struct air_to_nir_options *opts,
                  const nir_shader_compiler_options *nir_options,
                  struct air_shader_info *info, const char **error);

/* What air_to_nir_cached has done since the process started. */
struct air_cache_stats {
   uint64_t disk, disk_ns;   /* translations the disk gave, and the time to read them */
   uint64_t made, made_ns;   /* translations made, with a cache or without, and their time */
};

void
air_cache_get_stats(struct air_cache_stats *out);

/* An entry's bytes, written at the start of an empty blob. False when there is no memory. */
bool
air_cache_write_entry(struct blob *b, const nir_shader *nir, const struct air_shader_info *info);

/* An entry read back, under mem_ctx. NULL, with *info untouched, for anything that is not
 * whole. */
nir_shader *
air_cache_read_entry(void *mem_ctx, const void *data, size_t size,
                     const nir_shader_compiler_options *nir_options, struct air_shader_info *info);

#ifdef __cplusplus
}
#endif

#endif
