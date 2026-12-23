/* tests/air_cache_entry_host.c — the entries and the keys of tools/gpu/air/air_cache.c, alone, for
 * tests/test_air_cache.py, which builds it with the translator and the sanitizers.
 *
 * usage: air_cache_entry_host fields
 *            every field of the interface given a value of its own, and compared after a round trip
 *        air_cache_entry_host module FILE.bc FUNCTION [INDEX=BITS...]
 *            the function translated, stored and read back: the same NIR, the same interface; then
 *            the entry damaged in each way there is
 *        air_cache_entry_host functions LIBRARY LIST [INDEX=BITS...]
 *            the same round trip, undamaged, for each function of LIST -- a line each: where its
 *            module is in LIBRARY, its size and its name -- that this translates
 *        air_cache_entry_host keys FILE.bc FUNCTION
 *            what a translation depends on changed, one thing at a time: no two keys the same
 *
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_cache.h"
#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "util/ralloc.h"

/* where an entry has its parts (air_cache.c) */
#define SUM_AT 8
#define SIZES_AT 40
#define INFO_AT 48

static const nir_shader_compiler_options options = {.lower_fdiv = true, .max_unroll_iterations = 32};
static unsigned failures;

#define CHECK(what, ...)                                                                          \
	((what) ? (void)0                                                                         \
		: (failures++, printf("FAILED line %d: %s: ", __LINE__, #what), printf(__VA_ARGS__), \
		   printf("\n"), (void)0))

/* -- two interfaces, field by field -- */

static bool same_string(const char *a, const char *b)
{
	return a == NULL || b == NULL ? a == b : strcmp(a, b) == 0;
}

#define SAME(f) CHECK(a->f == b->f, "%llx and %llx", (unsigned long long)a->f, (unsigned long long)b->f)
#define SAME_STRING(f)                                                                            \
	CHECK(same_string(a->f, b->f), "%s and %s", a->f ? a->f : "NULL", b->f ? b->f : "NULL")

static void same_resource(const struct air_resource *a, const struct air_resource *b)
{
	SAME(kind), SAME(index), SAME(size), SAME(read), SAME(write), SAME(param);
	SAME_STRING(name), SAME_STRING(type_name);
	SAME(inline_sampler), SAME(sampler_state);
	SAME(sampler.address[0]), SAME(sampler.address[1]), SAME(sampler.address[2]);
	SAME(sampler.mag_filter), SAME(sampler.min_filter), SAME(sampler.mip_filter);
	SAME(sampler.pixel_coord), SAME(sampler.compare_func), SAME(sampler.max_anisotropy);
	SAME(sampler.lod_min), SAME(sampler.lod_max), SAME(sampler.border_color);
	SAME(sampler.reduction), SAME(raster_order_group), SAME(argbuf_set), SAME(argbuf_id);
	SAME(unused), SAME(level), SAME(level_from_buffer), SAME(level_buffer), SAME(level_offset);
	SAME(level_bytes), SAME(level_float), SAME(level_bias), SAME(level_written), SAME(alias);
	SAME(alias_of);
}

static void same_info(const struct air_shader_info *a, const struct air_shader_info *b)
{
	unsigned before = failures;

	SAME(stage), SAME(num_resources), SAME(num_varyings), SAME(num_render_targets);
	SAME_STRING(entry_point);
	SAME(clip_distances), SAME(threadgroup_bytes), SAME(num_vertex_attributes);
	SAME(vertex_attributes_read), SAME(num_argbuf_sets), SAME(num_argbuf_values);
	SAME(threadgroup_buffers), SAME(tess_domain), SAME(tess_control_points);
	SAME(imageblock_pixel_bytes), SAME(compares_buffers), SAME(function_tables);
	SAME(constant_data_size), SAME(raster_order_groups), SAME(fbfetch_targets), SAME(num_notes);
	if (failures != before)
		return;   /* (the arrays may not be of a length) */
	for (unsigned i = 0; i < a->num_resources; i++)
		same_resource(&a->resources[i], &b->resources[i]);
	for (unsigned i = 0; i < a->num_varyings; i++) {
		SAME_STRING(varyings[i].name);
		SAME(varyings[i].slot), SAME(varyings[i].components), SAME(varyings[i].flat);
		SAME(varyings[i].centroid), SAME(varyings[i].sample), SAME(varyings[i].no_perspective);
	}
	for (unsigned i = 0; i < a->num_vertex_attributes; i++) {
		SAME(vertex_attributes[i].index), SAME(vertex_attributes[i].location);
		SAME(vertex_attributes[i].driver_location), SAME(vertex_attributes[i].components);
		SAME(vertex_attributes[i].bit_size), SAME(vertex_attributes[i].base_type);
		SAME_STRING(vertex_attributes[i].name), SAME_STRING(vertex_attributes[i].type_name);
		SAME(vertex_attributes[i].used), SAME_STRING(vertex_attributes[i].function_constant);
	}
	for (unsigned i = 0; i < a->num_argbuf_sets; i++)
		SAME(argbuf_sets[i].set), SAME(argbuf_sets[i].size), SAME(argbuf_sets[i].align);
	for (unsigned i = 0; i < a->num_argbuf_values; i++) {
		SAME(argbuf_values[i].set), SAME(argbuf_values[i].id), SAME(argbuf_values[i].offset);
		SAME(argbuf_values[i].size), SAME_STRING(argbuf_values[i].name);
	}
	CHECK(a->constant_data_size == 0 ||
		  memcmp(a->constant_data, b->constant_data, a->constant_data_size) == 0,
	      "the constant data");
	for (unsigned i = 0; i < a->num_notes; i++)
		SAME_STRING(notes[i]);
}

/* -- an entry -- */

static struct blob entry_of(const nir_shader *nir, const struct air_shader_info *info)
{
	struct blob b;

	blob_init(&b);
	if (!air_cache_write_entry(&b, nir, info)) {
		printf("FAILED: no entry\n");
		exit(1);
	}
	return b;
}

static void put_sum(uint8_t *entry, size_t size)
{
	blake3_hash sum;

	_mesa_blake3_compute(entry + SIZES_AT, size - SIZES_AT, sum);
	memcpy(entry + SUM_AT, sum, sizeof(sum));
}

/* Read a copy of the exact size, so that the address sanitizer sees the first byte past it. */
static nir_shader *read_copy(void *mem, const uint8_t *entry, size_t size,
			     struct air_shader_info *info)
{
	uint8_t *copy = malloc(size ? size : 1);

	memcpy(copy, entry, size);
	nir_shader *nir = air_cache_read_entry(mem, copy, size, &options, info);
	free(copy);
	return nir;
}

static void same_nir(const nir_shader *a, const nir_shader *b)
{
	struct blob x, y;

	blob_init(&x);
	blob_init(&y);
	nir_serialize(&x, a, false);
	nir_serialize(&y, b, false);
	CHECK(x.size == y.size && memcmp(x.data, y.data, x.size) == 0, "%zu and %zu bytes", x.size,
	      y.size);
	CHECK(a->options == b->options, "the options");
	CHECK(same_string(a->info.name, b->info.name), "%s and %s", a->info.name, b->info.name);
	CHECK(a->constant_data_size == b->constant_data_size &&
		  (a->constant_data_size == 0 ||
		   memcmp(a->constant_data, b->constant_data, a->constant_data_size) == 0),
	      "the shader's own constant data");
	blob_finish(&x);
	blob_finish(&y);
}

static void round_trip(const nir_shader *nir, const struct air_shader_info *info)
{
	void *mem = ralloc_context(NULL);
	struct blob b = entry_of(nir, info);
	struct air_shader_info read;

	memset(&read, 0xa5, sizeof(read));
	nir_shader *back = read_copy(mem, b.data, b.size, &read);
	CHECK(back != NULL, "a whole entry is refused");
	if (back) {
		same_nir(nir, back);
		same_info(info, &read);
		struct blob again = entry_of(back, &read);
		CHECK(again.size == b.size && memcmp(again.data, b.data, b.size) == 0,
		      "written again, it is another entry");
		blob_finish(&again);
	}
	blob_finish(&b);
	ralloc_free(mem);
}

/* A refused entry leaves the caller's interface as it was, and nothing in the caller's memory. */
static void refused(const uint8_t *entry, size_t size, const char *how, size_t at)
{
	void *mem = ralloc_context(NULL);
	size_t empty = ralloc_total_size(mem);
	struct air_shader_info info, untouched;

	memset(&info, 0xa5, sizeof(info));
	memset(&untouched, 0xa5, sizeof(untouched));
	CHECK(read_copy(mem, entry, size, &info) == NULL, "%s at %zu is accepted", how, at);
	CHECK(memcmp(&info, &untouched, sizeof(info)) == 0, "%s at %zu wrote the interface", how, at);
	CHECK(ralloc_total_size(mem) == empty, "%s at %zu left memory", how, at);
	ralloc_free(mem);
}

/* Whether what was read from `bad` says all that `bad` does. The zeros that fill a word after a
 * string, and the last word of the interface when it only makes a multiple of 8, are read by
 * nobody. */
static bool says_the_same(const struct blob *again, const uint8_t *bad, size_t size, size_t nir_at)
{
	if (again->size != size)
		return false;
	for (size_t i = SIZES_AT; i < size; i++)
		if (again->data[i] != bad[i] &&
		    (again->data[i] != 0 || (i % 4 == 0 && i != nir_at - 4)))
			return false;
	return true;
}

static void damage(const nir_shader *nir, const struct air_shader_info *info)
{
	static const uint32_t lies[] = {0, 1, 2, 0x100, 0x10000, 0x7fffffff, 0x80000000, 0xfffffff8,
					0xffffffff};
	struct blob b = entry_of(nir, info);
	uint8_t *bad = malloc(b.size + 64);
	uint32_t sizes[2];
	unsigned lied = 0, taken = 0;

	memcpy(sizes, b.data + SIZES_AT, sizeof(sizes));
	/* cut short, everywhere in the head and the interface and then here and there; too long */
	for (size_t size = 0; size < b.size; size += size < INFO_AT + sizes[0] ? 1 : 97)
		refused(b.data, size, "a cut", size);
	memcpy(bad, b.data, b.size);
	memset(bad + b.size, 0, 64);
	refused(bad, b.size + 8, "a tail", b.size);
	put_sum(bad, b.size + 8);
	refused(bad, b.size + 8, "a tail with its sum", b.size);
	/* and cut short with the sum put right: the sizes say so */
	for (size_t size = INFO_AT; size < b.size; size += 61) {
		memcpy(bad, b.data, size);
		put_sum(bad, size);
		refused(bad, size, "a cut with its sum", size);
	}
	/* one bit */
	for (size_t at = 0; at < b.size; at += at < INFO_AT + sizes[0] ? 1 : 53) {
		memcpy(bad, b.data, b.size);
		bad[at] ^= (uint8_t)(1u << at % 8);
		refused(bad, b.size, "a bit", at);
	}
	/* another version and another magic, the rest whole */
	for (size_t at = 0; at < SUM_AT; at += 4) {
		memcpy(bad, b.data, b.size);
		bad[at]++;
		put_sum(bad, b.size);
		refused(bad, b.size, "another version", at);
	}
	/* the two sizes, moved against each other */
	for (int by = -16; by <= 16; by += 4) {
		uint32_t moved[2] = {sizes[0] + (uint32_t)by, sizes[1] - (uint32_t)by};

		if (by == 0)
			continue;
		memcpy(bad, b.data, b.size);
		memcpy(bad + SIZES_AT, moved, sizeof(moved));
		put_sum(bad, b.size);
		refused(bad, b.size, "sizes moved", (size_t)(by + 16));
	}
	/* A lie under a good sum, in each word of the sizes and of the interface: counts, lengths,
	 * enums, bools and plain numbers. What is still taken is an interface that says just that:
	 * written again it is the same entry. */
	for (size_t at = SIZES_AT; at + 4 <= INFO_AT + sizes[0]; at += 4) {
		for (unsigned i = 0; i < sizeof(lies) / sizeof(lies[0]); i++) {
			void *mem = ralloc_context(NULL);
			struct air_shader_info read;

			memcpy(bad, b.data, b.size);
			memcpy(bad + at, &lies[i], 4);
			put_sum(bad, b.size);
			nir_shader *back = read_copy(mem, bad, b.size, &read);
			lied++;
			if (back) {
				struct blob again = entry_of(back, &read);

				taken++;
				CHECK(says_the_same(&again, bad, b.size, INFO_AT + sizes[0]),
				      "a lie %x at %zu is taken for something else", lies[i], at);
				CHECK(at >= INFO_AT || memcmp(bad, b.data, b.size) == 0,
				      "a lie about a size is taken");
				blob_finish(&again);
			}
			ralloc_free(mem);
		}
	}
	printf("%u lies, %u of them a number like another\n", lied, taken);
	free(bad);
	blob_finish(&b);
}

/* -- every field -- */

static unsigned next_value = 1000;

/* each a value nothing else has */
static unsigned value(void)
{
	return next_value += 7;
}

static const char *name(void *mem)
{
	return ralloc_asprintf(mem, "name %u", value());
}

static void fill(void *mem, struct air_shader_info *info)
{
	memset(info, 0, sizeof(*info));
	info->stage = MESA_SHADER_VERTEX;
	info->entry_point = name(mem);
	info->num_render_targets = value();
	info->clip_distances = value();
	info->threadgroup_bytes = value();
	info->vertex_attributes_read = value();
	info->threadgroup_buffers = value();
	info->tess_domain = AIR_TESS_QUAD;
	info->tess_control_points = value();
	info->imageblock_pixel_bytes = value();
	info->compares_buffers = true;
	info->function_tables = value();
	info->raster_order_groups = value();
	info->fbfetch_targets = 0x80000001u;

	/* a resource of each kind; then one for each bool, with that one alone */
	info->num_resources = 6 + 10;
	info->resources = rzalloc_array(mem, struct air_resource, info->num_resources);
	for (unsigned i = 0; i < info->num_resources; i++) {
		struct air_resource *r = &info->resources[i];
		bool *flags[] = {&r->read, &r->write, &r->inline_sampler, &r->sampler.pixel_coord,
				 &r->unused, &r->level_from_buffer, &r->level_float,
				 &r->level_written, &r->alias};

		r->kind = i % 6;
		r->index = value();
		r->size = value();
		r->param = i == 0 ? ~0u : value();
		r->name = i == 1 ? NULL : i == 2 ? "" : name(mem);
		r->type_name = i == 1 ? "" : i == 2 ? NULL : name(mem);
		r->sampler_state = (uint64_t)value() << 32 | value();
		for (unsigned k = 0; k < 3; k++)
			r->sampler.address[k] = value();
		r->sampler.mag_filter = value();
		r->sampler.min_filter = value();
		r->sampler.mip_filter = value();
		r->sampler.compare_func = value();
		r->sampler.max_anisotropy = value();
		r->sampler.lod_min = value();
		r->sampler.lod_max = value();
		r->sampler.border_color = value();
		r->sampler.reduction = value();
		r->raster_order_group = i == 0 ? -1 : (int)value();
		r->argbuf_set = value();
		r->argbuf_id = value();
		r->level = value();
		r->level_buffer = value();
		r->level_offset = value();
		r->level_bytes = value();
		r->level_bias = -(int)value();
		r->alias_of = value();
		if (i >= 6 && i - 6 < sizeof(flags) / sizeof(flags[0]))
			*flags[i - 6] = true;
	}

	info->num_varyings = 5;
	info->varyings = rzalloc_array(mem, struct air_varying, info->num_varyings);
	for (unsigned i = 0; i < info->num_varyings; i++) {
		struct air_varying *v = &info->varyings[i];
		bool *flags[] = {&v->flat, &v->centroid, &v->sample, &v->no_perspective};

		v->name = i == 0 ? NULL : name(mem);
		v->slot = value();
		v->components = value();
		if (i < 4)
			*flags[i] = true;
	}

	info->num_vertex_attributes = 3;
	info->vertex_attributes =
	    rzalloc_array(mem, struct air_vertex_attribute, info->num_vertex_attributes);
	for (unsigned i = 0; i < info->num_vertex_attributes; i++) {
		struct air_vertex_attribute *a = &info->vertex_attributes[i];

		a->index = value();
		a->location = value();
		a->driver_location = i == 0 ? ~0u : value();
		a->components = value();
		a->bit_size = value();
		a->base_type = (enum air_attribute_base_type)i;
		a->name = name(mem);
		a->type_name = name(mem);
		a->used = i == 1;
		a->function_constant = i == 1 ? NULL : name(mem);
	}

	info->num_argbuf_sets = 2;
	info->argbuf_sets = rzalloc_array(mem, struct air_argbuf_set_layout, info->num_argbuf_sets);
	for (unsigned i = 0; i < info->num_argbuf_sets; i++)
		info->argbuf_sets[i] = (struct air_argbuf_set_layout){value(), value(), value()};
	info->num_argbuf_values = 2;
	info->argbuf_values = rzalloc_array(mem, struct air_argbuf_value, info->num_argbuf_values);
	for (unsigned i = 0; i < info->num_argbuf_values; i++)
		info->argbuf_values[i] = (struct air_argbuf_value){
		    .set = value(), .id = value(), .offset = value(), .size = value(), .name = name(mem)};

	info->constant_data_size = 13;   /* (no multiple of four) */
	info->constant_data = ralloc_memdup(mem, "thirteen byte", 13);
	info->num_notes = 3;
	info->notes = ralloc_array(mem, const char *, info->num_notes);
	info->notes[0] = name(mem);
	info->notes[1] = "";
	info->notes[2] = "a line\nand another, \xc3\xa9";
}

static void fields(void)
{
	void *mem = ralloc_context(NULL);
	struct air_shader_info info, none = {.stage = MESA_SHADER_NONE};
	nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, &options, "small");

	fill(mem, &info);
	round_trip(b.shader, &info);
	round_trip(b.shader, &none);
	damage(b.shader, &info);
	ralloc_free(b.shader);
	ralloc_free(mem);
}

/* -- a module -- */

static uint8_t *read_file(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");

	if (!f || fseek(f, 0, SEEK_END) != 0) {
		perror(path);
		exit(2);
	}
	*size = (size_t)ftell(f);
	rewind(f);
	uint8_t *bytes = malloc(*size);
	if (fread(bytes, 1, *size, f) != *size) {
		perror(path);
		exit(2);
	}
	fclose(f);
	return bytes;
}

/* One function under the constants of `values`; NULL, and why, when it is refused. */
static nir_shader *translate(void *mem, const uint8_t *bytes, size_t size, const char *entry,
			     char **values, int count, struct air_shader_info *info,
			     const char **error)
{
	struct air_constant_value *constants;
	struct air_to_nir_options opts = {0};

	opts.num_constants = air_module_function_constants(mem, bytes, size, &constants);
	opts.constants = constants;
	for (unsigned i = 0; i < opts.num_constants; i++)
		for (int k = 0; k < count; k++)
			if (strtoul(values[k], NULL, 0) == constants[i].index)
				constants[i].bits = strtoull(strchr(values[k], '=') + 1, NULL, 0);
	return air_to_nir(mem, bytes, size, entry, &opts, &options, info, error);
}

static void functions(const char *path, const char *list, char **values, int count)
{
	size_t size, at, length;
	uint8_t *bytes = read_file(path, &size);
	FILE *f = fopen(list, "r");
	char entry[256];
	unsigned looked = 0, refused_ones = 0;

	while (f && fscanf(f, "%zu %zu %255s", &at, &length, entry) == 3 && at + length <= size) {
		void *mem = ralloc_context(NULL);
		uint8_t *module = malloc(length);   /* (aligned, and with an end) */
		struct air_shader_info info;
		const char *error = NULL;

		memcpy(module, bytes + at, length);
		nir_shader *nir =
		    translate(mem, module, length, entry, values, count, &info, &error);
		if (nir) {
			unsigned before = failures;

			round_trip(nir, &info);
			if (failures != before)
				printf("(%s)\n", entry);
			looked++;
		} else {
			refused_ones++;
		}
		free(module);
		ralloc_free(mem);
	}
	if (f)
		fclose(f);
	free(bytes);
	printf("%u functions, %u not translated\n", looked, refused_ones);
}

static void module(const char *path, const char *entry, char **values, int count)
{
	void *mem = ralloc_context(NULL);
	size_t size;
	uint8_t *bytes = read_file(path, &size);
	struct air_shader_info info;
	const char *error = NULL;
	nir_shader *nir = translate(mem, bytes, size, entry, values, count, &info, &error);

	if (!nir) {
		printf("FAILED: %s\n", error);
		exit(1);
	}
	struct blob b = entry_of(nir, &info);
	printf("%s: an entry of %zu bytes, %u resources, %u notes, %u bytes of constant data\n",
	       entry, b.size, info.num_resources, info.num_notes, info.constant_data_size);
	blob_finish(&b);
	round_trip(nir, &info);
	damage(nir, &info);
	free(bytes);
	ralloc_free(mem);
}

/* -- the keys -- */

#define MOST_KEYS 512
static struct {
	blake3_hash key;
	char what[48];
} keys[MOST_KEYS];
static unsigned num_keys;

static const uint8_t *key_bytes;
static size_t key_size;

/* The key of one more way to ask, which no other way asked before may have. */
static void another(const char *what, unsigned n, const char *entry,
		    const struct air_to_nir_options *opts)
{
	assert(num_keys < MOST_KEYS);
	air_translation_key(key_bytes, key_size, entry, opts, keys[num_keys].key);
	snprintf(keys[num_keys].what, sizeof(keys[0].what), "%s %u", what, n);
	for (unsigned i = 0; i < num_keys; i++)
		CHECK(memcmp(keys[i].key, keys[num_keys].key, sizeof(blake3_hash)) != 0,
		      "%s and %s", keys[i].what, keys[num_keys].what);
	num_keys++;
}

static void same_key(const char *what, const char *entry, const struct air_to_nir_options *a,
		     const struct air_to_nir_options *b)
{
	blake3_hash x, y;

	air_translation_key(key_bytes, key_size, entry, a, x);
	air_translation_key(key_bytes, key_size, entry, b, y);
	CHECK(memcmp(x, y, sizeof(x)) == 0, "%s", what);
}

static void change_keys(const char *path, const char *entry)
{
	uint8_t *bytes = read_file(path, &key_size);
	struct air_to_nir_options opts = {0};

	key_bytes = bytes;
	another("nothing", 0, entry, &opts);

	/* the module and the name */
	bytes[key_size - 1] ^= 1;
	another("the last byte", 0, entry, &opts);
	bytes[key_size - 1] ^= 1;
	bytes[key_size / 2] ^= 0x80;
	another("a byte", 0, entry, &opts);
	bytes[key_size / 2] ^= 0x80;
	key_size--;
	another("the size", 0, entry, &opts);
	key_size++;
	another("the name", 0, "another", &opts);
	another("no name", 0, NULL, &opts);
	another("an empty name", 0, "", &opts);

	/* the constants: their number, their order and each field, whatever the padding holds */
	struct air_constant_value c[2] = {{.index = 1, .bits = 2, .more = {3, 4, 5}},
					  {.index = 6, .bits = 7, .more = {8, 9, 10}}};
	struct air_to_nir_options with = {.constants = c, .num_constants = 2};

	another("two constants", 0, entry, &with);
	with.num_constants = 1;
	another("one constant", 0, entry, &with);
	with.num_constants = 2;
	for (unsigned i = 0; i < 2; i++) {
		c[i].index += 100, another("index", i, entry, &with), c[i].index -= 100;
		c[i].bits ^= 1ull << 63, another("bits", i, entry, &with), c[i].bits ^= 1ull << 63;
		c[i].undefined = true, another("undefined", i, entry, &with), c[i].undefined = false;
		for (unsigned k = 0; k < 3; k++) {
			c[i].more[k] ^= 1ull << 40;
			another("more", 10 * i + k, entry, &with);
			c[i].more[k] ^= 1ull << 40;
		}
	}
	struct air_constant_value swapped[2] = {c[1], c[0]};
	with.constants = swapped;
	another("the other order", 0, entry, &with);
	with.constants = c;
	{
		struct air_constant_value dirty[2];
		struct air_to_nir_options other = {.constants = dirty, .num_constants = 2};

		memset(dirty, 0xee, sizeof(dirty));
		for (unsigned i = 0; i < 2; i++) {
			dirty[i].index = c[i].index;
			dirty[i].bits = c[i].bits;
			memcpy(dirty[i].more, c[i].more, sizeof(c[i].more));
			dirty[i].undefined = false;
		}
		same_key("the padding of a constant", entry, &with, &other);
	}

	/* the linked functions; "ab" and "c" are not "a" and "bc" */
	const uint8_t code[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
	struct air_linked_function l[2] = {
	    {.name = "ab", .bitcode = code[0], .size = 4, .entry = "c"},
	    {.name = "d", .bitcode = code[1], .size = 4, .constants = c, .num_constants = 1}};
	struct air_to_nir_options linked = {.linked = l, .num_linked = 2};

	another("two linked", 0, entry, &linked);
	linked.num_linked = 1;
	another("one linked", 0, entry, &linked);
	l[0].name = "a", l[0].entry = "bc";
	another("names cut elsewhere", 0, entry, &linked);
	l[0].name = "ab", l[0].entry = NULL;
	another("a linked function's name", 0, entry, &linked);
	l[0].name = NULL;
	another("a linked function's name", 1, entry, &linked);
	l[0].name = "ab", l[0].entry = "c", l[0].bitcode = code[1];
	another("a linked module", 0, entry, &linked);
	l[0].size = 3;
	another("a linked module", 1, entry, &linked);
	l[0].bitcode = code[0], l[0].size = 4, linked.num_linked = 2;
	l[1].num_constants = 0;
	another("a linked function's constants", 0, entry, &linked);
	l[1].num_constants = 1;
	c[0].bits = 77;
	another("a linked function's constants", 1, entry, &linked);
	c[0].bits = 2;

	/* the stage-in, each of its words */
	struct air_stage_in si = {0};
	struct air_to_nir_options staged = {.stage_in = &si};

	another("an empty stage-in", 0, entry, &staged);
	for (unsigned i = 0; i < sizeof(si) / sizeof(unsigned); i++) {
		((unsigned *)&si)[i] = 1;
		another("stage-in", i, entry, &staged);
		((unsigned *)&si)[i] = 0;
	}

	opts.library_wrapper = true;
	another("library_wrapper", 0, entry, &opts);
	opts.library_wrapper = false;
	for (opts.sample_count = 1; opts.sample_count <= 8; opts.sample_count *= 2)
		another("samples", opts.sample_count, entry, &opts);
	opts.sample_count = 0;

	/* the environment: what changes the translation, set and set to nothing; what prints */
	static const char *const counted[] = {"AIR_DEMOTE", "AIR_NARROW_SCRATCH", "AIR_LOOP_CAP"};
	static const char *const printing[] = {"AIR_TIME", "AIR_LIVE_DEBUG"};

	for (unsigned i = 0; i < 3; i++) {
		setenv(counted[i], "", 1);
		another(counted[i], 0, entry, &opts);
		setenv(counted[i], "100", 1);
		another(counted[i], 100, entry, &opts);
		unsetenv(counted[i]);
	}
	blake3_hash before, after;
	air_translation_key(key_bytes, key_size, entry, &opts, before);
	for (unsigned i = 0; i < 2; i++)
		setenv(printing[i], "1", 1);
	air_translation_key(key_bytes, key_size, entry, &opts, after);
	CHECK(memcmp(before, after, sizeof(before)) == 0, "a variable that only prints");
	CHECK(memcmp(before, keys[0].key, sizeof(before)) == 0, "asked again, another key");
	printf("%u keys\n", num_keys);
	free(bytes);
}

int main(int argc, char **argv)
{
	glsl_type_singleton_init_or_ref();
	if (argc == 2 && !strcmp(argv[1], "fields"))
		fields();
	else if (argc >= 4 && !strcmp(argv[1], "module"))
		module(argv[2], argv[3], argv + 4, argc - 4);
	else if (argc >= 4 && !strcmp(argv[1], "functions"))
		functions(argv[2], argv[3], argv + 4, argc - 4);
	else if (argc == 4 && !strcmp(argv[1], "keys"))
		change_keys(argv[2], argv[3]);
	else
		return 2;
	glsl_type_singleton_decref();
	printf(failures ? "%u failures\n" : "all as expected\n", failures);
	return failures ? 1 : 0;
}
