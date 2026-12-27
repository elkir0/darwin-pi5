/*
 * Copyright © 2026 darwin-pi5 contributors
 * SPDX-License-Identifier: MIT
 *
 * A translation kept in Mesa's disk cache, for the next process that asks for the same one.
 *
 * WindowServer makes 75 pipelines of one function of QuartzCore at each start, each under other
 * function constants. Mesa's cache gives the backend's part back; what is left is air_to_nir,
 * nine tenths of a pipeline's time. Its result is stored here beside the backend's own, under a
 * hash of what the translation depends on.
 */

#include "air_cache.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nir.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "util/disk_cache.h"
#include "util/log.h"
#include "util/ralloc.h"

/* "DTVA", then the version of an entry's layout. The version is in the key too: raise it when
 * the layout or the key changes. (A changed translator needs nothing here: see below.) */
#define AIR_CACHE_MAGIC 0x41565444u
#define AIR_CACHE_VERSION 1u

/* -- The key -------------------------------------------------------------------------
 *
 * All that a translation depends on, and how each is in the key:
 *
 *   the module's bytes                    air_translation_key
 *   the function's name (NULL: the        air_translation_key, NULL apart from ""
 *     module's own entry point)
 *   the function constants, those of      air_translation_key, field by field: the structure has
 *     the linked functions too              padding, which nobody clears
 *   the linked functions                  air_translation_key: names and modules
 *   the [[stage_in]] layout               air_translation_key, none apart from an empty one
 *   library_wrapper, the sample count     air_translation_key
 *   AIR_DEMOTE, AIR_NARROW_SCRATCH,       air_translation_key. The translator's other variables
 *     AIR_LOOP_CAP in the environment       (AIR_TIME, AIR_*_DEBUG) only print
 *   the NIR options                       disk_cache_compute_key: they are constant data of the
 *                                           driver, chosen by the GPU's name, and it mixes in
 *                                           the driver's build and the GPU's name. Their pointer
 *                                           means nothing in another process
 *   the translator's own code, and the    disk_cache_compute_key: the driver's build is the
 *     NIR passes it runs                    LC_UUID of the library it is in (mesa-patches/0012),
 *                                           which is ours: air_to_nir.c, this file, NIR and the
 *                                           driver are linked into one dylib, and the linker
 *                                           makes the UUID from its contents
 *
 * The translator reads no boot argument and keeps nothing between two translations. What an
 * application registers for a module (rwa_module_constants, _stage_in, _linked) comes to it
 * through the options above.
 */

static const char *const translation_env[] = {
   "AIR_DEMOTE",
   "AIR_NARROW_SCRATCH", "AIR_KEEP_LOOPS",
   "AIR_LOOP_CAP",
};

static void
key_u64(struct mesa_blake3 *h, uint64_t v)
{
   _mesa_blake3_update(h, &v, sizeof(v));
}

/* The length goes first, so that two things in a row cannot be cut elsewhere and read the same;
 * all ones for no bytes at all, which is not none of them. */
static void
key_bytes(struct mesa_blake3 *h, const void *data, size_t size)
{
   key_u64(h, data ? (uint64_t)size : UINT64_MAX);
   if (data && size)
      _mesa_blake3_update(h, data, size);
}

static void
key_string(struct mesa_blake3 *h, const char *s)
{
   key_bytes(h, s, s ? strlen(s) : 0);
}

static void
key_constants(struct mesa_blake3 *h, const struct air_constant_value *constants, unsigned count)
{
   key_u64(h, count);
   for (unsigned i = 0; i < count; i++) {
      const struct air_constant_value *v = &constants[i];
      key_u64(h, v->index);
      key_u64(h, v->undefined);
      key_u64(h, v->bits);
      for (unsigned k = 0; k < ARRAY_SIZE(v->more); k++)
         key_u64(h, v->more[k]);
   }
}

void
air_translation_key(const void *bitcode, size_t size, const char *entry,
                    const struct air_to_nir_options *opts, blake3_hash key)
{
   struct mesa_blake3 h;
   _mesa_blake3_init(&h);
   key_u64(&h, AIR_CACHE_VERSION);
   key_bytes(&h, bitcode, size);
   key_string(&h, entry);
   key_constants(&h, opts->constants, opts->num_constants);
   key_u64(&h, opts->num_linked);
   for (unsigned i = 0; i < opts->num_linked; i++) {
      const struct air_linked_function *l = &opts->linked[i];
      key_string(&h, l->name);
      key_bytes(&h, l->bitcode, l->size);
      key_string(&h, l->entry);
      key_constants(&h, l->constants, l->num_constants);
   }
   /* (unsigned words and nothing else, so its bytes are its fields) */
   static_assert(sizeof(struct air_stage_in) == (31 * 3 + 31 * 3 + 2) * sizeof(unsigned),
                 "air_stage_in has padding now: hash its fields one by one");
   key_bytes(&h, opts->stage_in, sizeof(*opts->stage_in));
   key_u64(&h, opts->library_wrapper);
   key_u64(&h, opts->sample_count);
   for (unsigned i = 0; i < ARRAY_SIZE(translation_env); i++)
      key_string(&h, getenv(translation_env[i]));
   _mesa_blake3_final(&h, key);
}

/* -- The interface, field by field ----------------------------------------------------
 *
 * One function per structure, which writes it or reads it: the two cannot disagree on a field.
 * Reading trusts nothing: a count is held against the bytes left before anything is allocated
 * for it, a bool is 0 or 1, an enum one of its values. After the first thing that is wrong every
 * read gives zero, and the entry is refused at the end.
 */

struct air_io {
   struct blob *out;         /* written to; NULL when reading */
   struct blob_reader *in;
   void *mem;                /* what is read is allocated here */
   bool bad;
};

static void
io_u32(struct air_io *io, uint32_t *v)
{
   if (io->out) {
      blob_write_uint32(io->out, *v);
      return;
   }
   *v = io->bad ? 0 : blob_read_uint32(io->in);
   if (io->in->overrun) {
      io->bad = true;
      *v = 0;
   }
}

static void
io_u64(struct air_io *io, uint64_t *v)
{
   uint32_t low = (uint32_t)*v, high = (uint32_t)(*v >> 32);
   io_u32(io, &low);
   io_u32(io, &high);
   *v = (uint64_t)high << 32 | low;
}

static void
io_int(struct air_io *io, int *v)
{
   uint32_t bits = (uint32_t)*v;
   io_u32(io, &bits);
   *v = (int)bits;
}

static void
io_bool(struct air_io *io, bool *v)
{
   uint32_t bits = io->out ? *v : 0;
   io_u32(io, &bits);
   if (bits > 1)
      io->bad = true;
   *v = bits == 1;
}

/* a value from `first` to `last` */
static int
io_enum(struct air_io *io, int v, int first, int last)
{
   io_int(io, &v);
   if (!io->out && (v < first || v > last)) {
      io->bad = true;
      return first;
   }
   return v;
}

/* `size` bytes, or NULL for none */
static void
io_bytes(struct air_io *io, const void **data, uint32_t size)
{
   if (io->out) {
      blob_write_bytes(io->out, *data, size);
      return;
   }
   *data = NULL;
   if (io->bad || size == 0)
      return;
   if (size > (size_t)(io->in->end - io->in->current)) {
      io->bad = true;
      return;
   }
   void *copy = ralloc_size(io->mem, size);
   if (!copy) {
      io->bad = true;
      return;
   }
   blob_copy_bytes(io->in, copy, size);
   *data = copy;
}

/* The length and one, and 0 for NULL, which is not the empty string: a runtime tells an unnamed
 * argument from one named "". */
static void
io_string(struct air_io *io, const char **s)
{
   uint32_t size = io->out && *s ? (uint32_t)strlen(*s) + 1 : 0;
   io_u32(io, &size);
   const void *bytes = *s;
   io_bytes(io, &bytes, size);
   *s = bytes;
   if (!io->out && *s && strnlen(*s, size) != size - 1) {
      io->bad = true;
      *s = NULL;
   }
}

/* An array's count, and room for it when reading. Each element takes four bytes at least. */
static void *
io_array(struct air_io *io, void *array, unsigned *count, size_t element)
{
   io_u32(io, count);
   if (io->out)
      return array;
   if (io->bad || *count > (size_t)(io->in->end - io->in->current) / 4) {
      io->bad = true;
      *count = 0;
   }
   if (*count == 0)
      return NULL;
   void *room = rzalloc_array_size(io->mem, element, *count);
   if (!room) {
      io->bad = true;
      *count = 0;
   }
   return room;
}

/* A field added to one of these structures and forgotten below would be lost in the second
 * process only. When one of these fails: add the field to its function, raise
 * AIR_CACHE_VERSION, and then change the number. (One that fits in padding changes no size:
 * tests/test_air_cache.py reads the fields' names in nir_air.h and looks for each one here.) */
#if UINTPTR_MAX == UINT64_MAX
static_assert(sizeof(struct air_sampler_state) == 52, "io_sampler_state: a field was added");
static_assert(sizeof(struct air_resource) == 160, "io_resource: a field was added");
static_assert(sizeof(struct air_varying) == 24, "io_varying: a field was added");
static_assert(sizeof(struct air_vertex_attribute) == 56, "io_attribute: a field was added");
static_assert(sizeof(struct air_argbuf_set_layout) == 12, "io_argbuf_set: a field was added");
static_assert(sizeof(struct air_argbuf_value) == 24, "io_argbuf_value: a field was added");
static_assert(sizeof(struct air_shader_info) == 160, "io_info: a field was added");
static_assert(sizeof(struct air_constant_value) == 48, "key_constants: a field was added");
static_assert(sizeof(struct air_linked_function) == 48, "air_translation_key: a field was added");
static_assert(sizeof(struct air_to_nir_options) == 48, "air_translation_key: a field was added");
#endif

static void
io_sampler_state(struct air_io *io, struct air_sampler_state *s)
{
   for (unsigned i = 0; i < ARRAY_SIZE(s->address); i++)
      io_u32(io, &s->address[i]);
   io_u32(io, &s->mag_filter);
   io_u32(io, &s->min_filter);
   io_u32(io, &s->mip_filter);
   io_bool(io, &s->pixel_coord);
   io_u32(io, &s->compare_func);
   io_u32(io, &s->max_anisotropy);
   io_u32(io, &s->lod_min);
   io_u32(io, &s->lod_max);
   io_u32(io, &s->border_color);
   io_u32(io, &s->reduction);
}

static void
io_resource(struct air_io *io, struct air_resource *r)
{
   r->kind = io_enum(io, r->kind, AIR_RESOURCE_CONSTANT_BUFFER, AIR_RESOURCE_SAMPLER);
   io_u32(io, &r->index);
   io_u32(io, &r->size);
   io_bool(io, &r->read);
   io_bool(io, &r->write);
   io_u32(io, &r->param);
   io_string(io, &r->name);
   io_string(io, &r->type_name);
   io_bool(io, &r->inline_sampler);
   io_u64(io, &r->sampler_state);
   io_sampler_state(io, &r->sampler);
   io_int(io, &r->raster_order_group);
   io_u32(io, &r->argbuf_set);
   io_u32(io, &r->argbuf_id);
   io_bool(io, &r->unused);
   io_u32(io, &r->level);
   io_bool(io, &r->level_from_buffer);
   io_u32(io, &r->level_buffer);
   io_u32(io, &r->level_offset);
   io_u32(io, &r->level_bytes);
   io_bool(io, &r->level_float);
   io_int(io, &r->level_bias);
   io_bool(io, &r->level_written);
   io_bool(io, &r->alias);
   io_u32(io, &r->alias_of);
}

static void
io_varying(struct air_io *io, struct air_varying *v)
{
   io_string(io, &v->name);
   io_u32(io, &v->slot);
   io_u32(io, &v->components);
   io_bool(io, &v->flat);
   io_bool(io, &v->centroid);
   io_bool(io, &v->sample);
   io_bool(io, &v->no_perspective);
}

static void
io_attribute(struct air_io *io, struct air_vertex_attribute *a)
{
   io_u32(io, &a->index);
   io_u32(io, &a->location);
   io_u32(io, &a->driver_location);
   io_u32(io, &a->components);
   io_u32(io, &a->bit_size);
   a->base_type = io_enum(io, a->base_type, AIR_ATTRIB_FLOAT, AIR_ATTRIB_UINT);
   io_string(io, &a->name);
   io_string(io, &a->type_name);
   io_bool(io, &a->used);
   io_string(io, &a->function_constant);
}

static void
io_argbuf_set(struct air_io *io, struct air_argbuf_set_layout *s)
{
   io_u32(io, &s->set);
   io_u32(io, &s->size);
   io_u32(io, &s->align);
}

static void
io_argbuf_value(struct air_io *io, struct air_argbuf_value *v)
{
   io_u32(io, &v->set);
   io_u32(io, &v->id);
   io_u32(io, &v->offset);
   io_u32(io, &v->size);
   io_string(io, &v->name);
}

static void
io_info(struct air_io *io, struct air_shader_info *info)
{
   info->stage = io_enum(io, info->stage, MESA_SHADER_NONE, MESA_SHADER_STAGES - 1);
   io_string(io, &info->entry_point);
   info->resources = io_array(io, info->resources, &info->num_resources, sizeof(*info->resources));
   for (unsigned i = 0; i < info->num_resources; i++)
      io_resource(io, &info->resources[i]);
   info->varyings = io_array(io, info->varyings, &info->num_varyings, sizeof(*info->varyings));
   for (unsigned i = 0; i < info->num_varyings; i++)
      io_varying(io, &info->varyings[i]);
   io_u32(io, &info->num_render_targets);
   io_u32(io, &info->clip_distances);
   io_u32(io, &info->threadgroup_bytes);
   info->vertex_attributes = io_array(io, info->vertex_attributes, &info->num_vertex_attributes,
                                      sizeof(*info->vertex_attributes));
   for (unsigned i = 0; i < info->num_vertex_attributes; i++)
      io_attribute(io, &info->vertex_attributes[i]);
   io_u32(io, &info->vertex_attributes_read);
   info->argbuf_sets = io_array(io, info->argbuf_sets, &info->num_argbuf_sets,
                                sizeof(*info->argbuf_sets));
   for (unsigned i = 0; i < info->num_argbuf_sets; i++)
      io_argbuf_set(io, &info->argbuf_sets[i]);
   info->argbuf_values = io_array(io, info->argbuf_values, &info->num_argbuf_values,
                                  sizeof(*info->argbuf_values));
   for (unsigned i = 0; i < info->num_argbuf_values; i++)
      io_argbuf_value(io, &info->argbuf_values[i]);
   io_u32(io, &info->threadgroup_buffers);
   info->tess_domain = io_enum(io, info->tess_domain, AIR_TESS_NONE, AIR_TESS_QUAD);
   io_u32(io, &info->tess_control_points);
   io_u32(io, &info->imageblock_pixel_bytes);
   io_bool(io, &info->compares_buffers);
   io_u32(io, &info->function_tables);
   io_u32(io, &info->constant_data_size);
   io_bytes(io, &info->constant_data, info->constant_data_size);
   io_u32(io, &info->raster_order_groups);
   io_u32(io, &info->fbfetch_targets);
   info->notes = io_array(io, info->notes, &info->num_notes, sizeof(*info->notes));
   for (unsigned i = 0; i < info->num_notes; i++)
      io_string(io, &info->notes[i]);
}

/* -- An entry ------------------------------------------------------------------------
 *
 *   u32 magic, u32 version
 *   the blake3 of all that follows it
 *   u32 the interface's size, u32 the NIR's
 *   the interface (io_info), to a multiple of 8
 *   the NIR (nir_serialize), not stripped: the backend hashes it for its own cache, names and
 *     all, and must find what it stored for the fresh one
 *
 * The hash is checked before anything is read from what it covers: nir_deserialize asserts on
 * what it does not expect, which is an abort and not a miss.
 */

#define ENTRY_SUM_AT (2 * sizeof(uint32_t))
#define ENTRY_SIZES_AT (ENTRY_SUM_AT + sizeof(blake3_hash))
#define ENTRY_INFO_AT (ENTRY_SIZES_AT + 2 * sizeof(uint32_t))
static_assert(ENTRY_INFO_AT % 8 == 0, "the interface starts at a multiple of 8");

bool
air_cache_write_entry(struct blob *b, const nir_shader *nir, const struct air_shader_info *info)
{
   static const uint8_t room[ENTRY_INFO_AT];
   assert(b->size == 0);
   blob_write_bytes(b, room, sizeof(room));
   struct air_shader_info copy = *info;   /* (io_info writes the fields back as they were) */
   struct air_io io = { .out = b };
   io_info(&io, &copy);
   blob_align(b, 8);
   size_t nir_at = b->size;
   nir_serialize(b, nir, false);
   if (b->out_of_memory || b->size > UINT32_MAX)
      return false;
   const uint32_t start[] = { AIR_CACHE_MAGIC, AIR_CACHE_VERSION };
   const uint32_t sizes[] = { (uint32_t)(nir_at - ENTRY_INFO_AT), (uint32_t)(b->size - nir_at) };
   blob_overwrite_bytes(b, 0, start, sizeof(start));
   blob_overwrite_bytes(b, ENTRY_SIZES_AT, sizes, sizeof(sizes));
   blake3_hash sum;
   _mesa_blake3_compute(b->data + ENTRY_SIZES_AT, b->size - ENTRY_SIZES_AT, sum);
   blob_overwrite_bytes(b, ENTRY_SUM_AT, sum, sizeof(sum));
   return true;
}

nir_shader *
air_cache_read_entry(void *mem_ctx, const void *data, size_t size,
                     const nir_shader_compiler_options *nir_options, struct air_shader_info *info)
{
   const uint8_t *bytes = data;
   uint32_t start[2], sizes[2];
   if (size < ENTRY_INFO_AT)
      return NULL;
   memcpy(start, bytes, sizeof(start));
   if (start[0] != AIR_CACHE_MAGIC || start[1] != AIR_CACHE_VERSION)
      return NULL;
   blake3_hash sum;
   _mesa_blake3_compute(bytes + ENTRY_SIZES_AT, size - ENTRY_SIZES_AT, sum);
   if (memcmp(sum, bytes + ENTRY_SUM_AT, sizeof(sum)) != 0)
      return NULL;
   memcpy(sizes, bytes + ENTRY_SIZES_AT, sizeof(sizes));
   if (sizes[0] % 8 != 0 || (uint64_t)sizes[0] + sizes[1] != size - ENTRY_INFO_AT)
      return NULL;

   /* What is read goes under a context of its own first, so that a refused entry leaves nothing
    * in the caller's. The interface cannot be read past its end into the NIR. */
   void *mem = ralloc_context(mem_ctx);
   if (!mem)
      return NULL;
   struct blob_reader reader;
   blob_reader_init(&reader, bytes, ENTRY_INFO_AT + sizes[0]);
   blob_skip_bytes(&reader, ENTRY_INFO_AT);
   struct air_shader_info read = { 0 };
   struct air_io io = { .in = &reader, .mem = mem };
   io_info(&io, &read);
   if (io.bad || (size_t)(reader.end - reader.current) >= 8)
      goto refused;

   /* (the alignment is counted from the entry's start, as it was written) */
   blob_reader_init(&reader, bytes, size);
   blob_skip_bytes(&reader, ENTRY_INFO_AT + sizes[0]);
   nir_shader *nir = nir_deserialize(mem_ctx, nir_options, &reader);
   if (!nir)
      goto refused;
   if (reader.overrun || reader.current != reader.end) {
      ralloc_free(nir);
      goto refused;
   }
   *info = read;
   return nir;

refused:
   ralloc_free(mem);
   return NULL;
}

/* -- The cache ------------------------------------------------------------------------ */

static uint64_t disk_count, disk_ns, made_count, made_ns;

static uint64_t
now_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void
tally(uint64_t *n, uint64_t *ns, uint64_t since)
{
   __atomic_add_fetch(n, 1, __ATOMIC_RELAXED);
   __atomic_add_fetch(ns, now_ns() - since, __ATOMIC_RELAXED);
}

void
air_cache_get_stats(struct air_cache_stats *out)
{
   out->disk = __atomic_load_n(&disk_count, __ATOMIC_RELAXED);
   out->disk_ns = __atomic_load_n(&disk_ns, __ATOMIC_RELAXED);
   out->made = __atomic_load_n(&made_count, __ATOMIC_RELAXED);
   out->made_ns = __atomic_load_n(&made_ns, __ATOMIC_RELAXED);
}

static void
say_bad_entry(const char *entry)
{
   static bool said;
   if (!__atomic_exchange_n(&said, true, __ATOMIC_RELAXED))
      mesa_log(MESA_LOG_WARN, "libdtv-air",
               "%s: the disk cache's translation is damaged: made again (said once)",
               entry ? entry : "a function");
}

nir_shader *
air_to_nir_cached(struct disk_cache *cache, const blake3_hash key, void *mem_ctx,
                  const void *bitcode, size_t size, const char *entry,
                  const struct air_to_nir_options *opts,
                  const nir_shader_compiler_options *nir_options,
                  struct air_shader_info *info, const char **error)
{
   uint64_t start = now_ns();
   cache_key disk_key = { 0 };
   if (!info)
      cache = NULL;   /* (an entry has the interface: there would be none to store) */
   if (cache) {
      /* the name keeps this apart from what else is in the cache under a hash */
      struct { char name[16]; blake3_hash key; } named = { .name = "dtv-air-nir" };
      memcpy(named.key, key, sizeof(named.key));
      disk_cache_compute_key(cache, &named, sizeof(named), disk_key);
      size_t bytes = 0;
      void *data = disk_cache_get(cache, disk_key, &bytes);
      if (data) {
         nir_shader *nir = air_cache_read_entry(mem_ctx, data, bytes, nir_options, info);
         free(data);
         if (nir) {
            tally(&disk_count, &disk_ns, start);
            return nir;
         }
         say_bad_entry(entry);
      }
   }

   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, opts, nir_options, info, error);
   if (!nir)
      return NULL;
   if (cache) {
      struct blob b;
      blob_init(&b);
      if (air_cache_write_entry(&b, nir, info)) {
         void *data;
         size_t bytes;
         blob_finish_get_buffer(&b, &data, &bytes);
         /* Mesa's cache never writes over a file that is there, so a damaged one would stay a
          * miss for good. Nothing happens when there is none. */
         disk_cache_remove(cache, disk_key);
         /* compressed and written on the cache's own thread, which frees it */
         disk_cache_put_nocopy(cache, disk_key, data, bytes, NULL);
      } else {
         blob_finish(&b);
      }
   }
   tally(&made_count, &made_ns, start);
   return nir;
}
