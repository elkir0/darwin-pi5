/*
 * air_reflect_host.c: what tools/gpu/air/air_reflect.c reads in a module, printed, and the same
 * reader over metadata that no compiler wrote. Built with the address and undefined-behaviour
 * sanitizers by tests/test_air_reflect.py, with every file of the translator.
 *
 *   air_reflect_host show FILE.bc ENTRY [INDEX=BITS...]   the arguments, one line each
 *   air_reflect_host cut FILE.bc ENTRY          every length of the file up to its own
 *   air_reflect_host flip FILE.bc ENTRY N       N times, a few bytes changed
 *   air_reflect_host shuffle FILE.bc ENTRY N    N times, the metadata's nodes, strings and numbers
 *                                               exchanged once the module is read
 *   air_reflect_host made SHAPE                 metadata built here: see `shapes`
 *
 * air_reflect.c is compiled with air_module_read renamed, so that the last two can put their own
 * metadata where the module's was.
 *
 * SPDX-License-Identifier: MIT
 */

#include "air_private.h"
#include "air_reflect.h"

#include "util/hash_table.h"
#include "util/ralloc.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct air_module *test_module_read(void *mem_ctx, const void *data, size_t size,
                                    const char **error);

/* what test_module_read does to a module; NULL: nothing */
static void (*change)(struct air_module *m);

static uint64_t seed;

/* splitmix64: the same run every time */
static uint64_t
any(uint64_t under)
{
   uint64_t z = seed += 0x9e3779b97f4a7c15ull;
   z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
   z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
   return (z ^ (z >> 31)) % under;
}

struct air_module *
test_module_read(void *mem_ctx, const void *data, size_t size, const char **error)
{
   struct air_module *m = air_module_read(mem_ctx, data, size, error);

   /* each string in an allocation of its own size: a reader that expects a NUL is caught */
   for (unsigned i = 0; m && i < m->num_md; i++) {
      struct air_md *md = m->md[i];

      if (md && md->kind == AIR_MD_STRING && md->len)
         md->str = memcpy(ralloc_size(m->mem_ctx, md->len), md->str, md->len);
   }
   if (m && change)
      change(m);
   return m;
}

/* -- printed --------------------------------------------------------------- */

static void
show_type(const struct air_reflect_type *t, unsigned depth)
{
   if (!t)
      return;
   if (t->data_type == AIR_REFLECT_TYPE_STRUCT)
      printf("%*sstruct%s\n", 2 * depth, "", t->argument_buffer ? " ids" : "");
   for (unsigned i = 0; i < t->num_members; i++) {
      const struct air_reflect_member *m = &t->members[i];

      printf("%*s%s @%u type %u", 2 * depth + 2, "", m->name, m->offset, m->type->data_type);
      if (t->argument_buffer)
         printf(" id %u", m->argument_index);
      if (m->type->pixel_format)
         printf(" pixels %u as %u", m->type->pixel_format, m->type->alu_type);
      printf("\n");
      show_type(m->type, depth + 2);
   }
   if (t->data_type == AIR_REFLECT_TYPE_ARRAY)
      printf("%*s%u of %u every %u ids %u%s\n", 2 * depth, "", t->length, t->element_type,
             t->stride, t->index_stride, t->argument_buffer ? " values" : "");
   if (t->data_type == AIR_REFLECT_TYPE_POINTER)
      printf("%*sto %u access %u size %u align %u%s%s%s\n", 2 * depth, "", t->element_type,
             t->access, t->size, t->align, t->constant ? " constant" : "",
             t->argument_buffer ? " ids" : "", t->element ? "" : " above");
   if (t->data_type == AIR_REFLECT_TYPE_TEXTURE)
      printf("%*stexture %u of %u access %u%s\n", 2 * depth, "", t->texture_type, t->texel_type,
             t->access, t->depth ? " depth" : "");
   show_type(t->element, depth + 1);
}

static void
show(const struct air_reflection *r)
{
   static const char *const kinds[] = { "buffer", "threadgroup", "texture", "sampler" };

   for (unsigned i = 0; i < r->num_bindings; i++) {
      const struct air_reflect_binding *b = &r->bindings[i];

      if (b->kind < ARRAY_SIZE(kinds))
         printf("%s", kinds[b->kind]);
      else
         printf("kind %u", b->kind);
      printf(" %u %s count %u access %u size %u align %u%s\n", b->index, b->name, b->count,
             b->access, b->size, b->align, b->used ? "" : " unused");
      show_type(b->type, 1);
   }
   printf("attributes 0x%" PRIx64 "\n", r->attributes);
}

/* -- what must hold of any result ------------------------------------------- */

#define HEIGHT_OPEN UINT32_MAX

static uint64_t characters;   /* read, so that every name is */

static void
broken(const char *what)
{
   printf("broken: %s (seed %" PRIu64 ")\n", what, seed);
   exit(1);
}

/* The structs on the longest way down from t. Each type is walked once: there can be 2^40 ways. */
static unsigned
walk(const struct air_reflect_type *t, struct hash_table *seen)
{
   if (!t)
      return 0;
   struct hash_entry *he = _mesa_hash_table_search(seen, t);
   if (he) {
      if ((uintptr_t)he->data == HEIGHT_OPEN)
         broken("a type inside itself");
      return (uintptr_t)he->data;
   }
   _mesa_hash_table_insert(seen, t, (void *)(uintptr_t)HEIGHT_OPEN);
   unsigned height = walk(t->element, seen);
   if (t->element ? t->element_type != t->element->data_type
                  : t->data_type == AIR_REFLECT_TYPE_ARRAY)
      broken("an element's type");
   if (t->num_members && t->data_type != AIR_REFLECT_TYPE_STRUCT)
      broken("members of something else");
   for (unsigned i = 0; i < t->num_members; i++) {
      if (!t->members[i].name || !t->members[i].type)
         broken("a member without a name or a type");
      characters += strlen(t->members[i].name);
      height = MAX2(height, walk(t->members[i].type, seen));
   }
   height += t->data_type == AIR_REFLECT_TYPE_STRUCT;
   if (height > 64)
      broken("structs nested deeper than the reader says");
   _mesa_hash_table_insert(seen, t, (void *)(uintptr_t)height);
   return height;
}

/* true when there was a reflection */
static bool
read_one(const void *data, size_t size, const char *entry, const char **error)
{
   static const char *ignored;
   void *mem_ctx = ralloc_context(NULL);
   struct air_reflection *r = air_reflect(mem_ctx, data, size, entry, NULL, 0, &ignored);

   if (r) {
      struct hash_table *seen = _mesa_pointer_hash_table_create(mem_ctx);

      for (unsigned i = 0; i < r->num_bindings; i++) {
         const struct air_reflect_binding *b = &r->bindings[i];

         if (!b->name || !b->count)
            broken("a binding without a name or a count");
         characters += strlen(b->name);
         if ((b->kind <= AIR_REFLECT_TEXTURE) != (b->type != NULL))
            broken("a binding's type");
         walk(b->type, seen);
      }
      air_reflection_free(r);
   } else if (!ignored) {
      broken("no reflection and no reason");
   } else if (error) {
      *error = strdup(ignored);
   }
   ralloc_free(mem_ctx);
   return r != NULL;
}

/* -- metadata exchanged ----------------------------------------------------- */

static struct air_md *
md_new(struct air_module *m, enum air_md_kind kind)
{
   struct air_md *md = rzalloc(m->mem_ctx, struct air_md);

   md->kind = kind;
   return md;
}

static struct air_md *
md_number(struct air_module *m, uint64_t u)
{
   static struct air_type i32 = { .kind = AIR_TYPE_INT, .bits = 32 };
   struct air_constant *c = rzalloc(m->mem_ctx, struct air_constant);
   struct air_md *md = md_new(m, AIR_MD_VALUE);

   c->base.kind = AIR_VALUE_CONSTANT;
   c->base.type = &i32;
   c->ckind = AIR_CONST_INT;
   c->u = u;
   md->value = &c->base;
   return md;
}

static void
shuffle(struct air_module *m)
{
   static const uint64_t numbers[] = {
      0, 1, 2, 3, 63, 64, 255, 65535, INT32_MAX, UINT32_MAX, 1ull << 32, INT64_MAX, UINT64_MAX,
   };
   const unsigned times = 1 + any(6);

   for (unsigned i = 0; i < times && m->num_md; i++) {
      struct air_md *md = m->md[any(m->num_md)], *other = m->md[any(m->num_md)];

      if (!md || !other)
         continue;
      if (md->kind == AIR_MD_STRING && other->kind == AIR_MD_STRING) {
         md->str = other->str;
         md->len = other->len ? any(4) ? other->len : any(other->len) : 0;
      }
      if (md->kind != AIR_MD_NODE || !md->num_ops)
         continue;
      const unsigned at = any(md->num_ops), to = any(md->num_ops);
      struct air_md *op = md->ops[at];
      switch (any(6)) {
      case 0:   /* a string, a node, a ring */
         md->ops[at] = other;
         break;
      case 1:
         md->ops[at] = NULL;
         break;
      case 2:
         md->ops[at] = md->ops[to];
         md->ops[to] = op;
         break;
      case 3:
         md->num_ops = any(md->num_ops);
         break;
      case 4:
         md->ops[at] = md_number(m, numbers[any(ARRAY_SIZE(numbers))]);
         break;
      case 5:   /* everything after it one place off */
         memmove(&md->ops[at], &md->ops[at + 1], (md->num_ops - at - 1) * sizeof(*md->ops));
         md->num_ops--;
         break;
      }
   }
}

/* -- metadata made here ----------------------------------------------------- */

static struct air_md *
md_string(struct air_module *m, const char *text)
{
   struct air_md *md = md_new(m, AIR_MD_STRING);

   md->len = strlen(text);
   md->str = memcpy(ralloc_size(m->mem_ctx, MAX2(md->len, 1)), text, md->len);
   return md;
}

static void
add(struct air_module *m, struct air_md *node, struct air_md *op)
{
   if (node->num_ops % 64 == 0)
      node->ops = reralloc(m->mem_ctx, node->ops, struct air_md *, node->num_ops + 64);
   node->ops[node->num_ops++] = op;
}

/* a field of `fields`, itself a struct when `inner` is one */
static void
add_field(struct air_module *m, struct air_md *fields, struct air_md *inner, const char *type)
{
   if (inner) {
      add(m, fields, md_string(m, "air.struct_type_info"));
      add(m, fields, inner);
   }
   add(m, fields, md_number(m, 0));
   add(m, fields, md_number(m, 4));
   add(m, fields, md_number(m, 0));
   add(m, fields, md_string(m, type));
   add(m, fields, md_string(m, "f"));
}

/* a chain of `length` structs, the last one holding `last` or a float */
static struct air_md *
chain(struct air_module *m, unsigned length, struct air_md *last)
{
   for (unsigned i = 0; i < length; i++) {
      struct air_md *fields = md_new(m, AIR_MD_NODE);

      add_field(m, fields, last, last ? "S" : "float");
      last = fields;
   }
   return last;
}

static struct air_md *
make_ring(struct air_module *m)
{
   struct air_md *first = md_new(m, AIR_MD_NODE);

   add_field(m, first, chain(m, 3, first), "S");
   return first;
}

/* 40 structs of two fields, both the next struct: 2^40 floats */
static struct air_md *
make_graph(struct air_module *m)
{
   struct air_md *last = NULL;

   for (unsigned i = 0; i < 40; i++) {
      struct air_md *fields = md_new(m, AIR_MD_NODE);

      add_field(m, fields, last, last ? "S" : "float");
      add_field(m, fields, last, last ? "S" : "float");
      last = fields;
   }
   return last;
}

static struct air_md *
make_deepest(struct air_module *m)
{
   return chain(m, 64, NULL);
}

static struct air_md *
make_deep(struct air_module *m)
{
   return chain(m, 65, NULL);
}

static struct air_md *
make_deeper(struct air_module *m)
{
   return chain(m, 200000, NULL);
}

/* Each chain is short, and starts where the one read before it ended */
static struct air_md *
make_joined(struct air_module *m)
{
   struct air_md *all = md_new(m, AIR_MD_NODE), *last = NULL;

   for (unsigned i = 0; i < 300; i++) {
      last = chain(m, 50, last);
      add_field(m, all, last, "S");
   }
   return all;
}

static struct air_md *
make_wide(struct air_module *m)
{
   struct air_md *fields = md_new(m, AIR_MD_NODE);

   for (unsigned i = 0; i < 70000; i++)
      add_field(m, fields, NULL, "float");
   return fields;
}

static struct air_md *
make_long(struct air_module *m)
{
   struct air_md *fields = md_new(m, AIR_MD_NODE);
   char *name = ralloc_size(m->mem_ctx, 5001);

   memset(name, 'n', 5000);
   name[5000] = 0;
   add_field(m, fields, NULL, "float");
   fields->ops[4] = md_string(m, name);
   return fields;
}

static const struct {
   const char *name;
   struct air_md *(*make)(struct air_module *m);
} shapes[] = {
   { "ring", make_ring },     { "graph", make_graph },     { "deepest", make_deepest },
   { "deep", make_deep },     { "deeper", make_deeper },   { "joined", make_joined },
   { "wide", make_wide },     { "long", make_long },
};

static struct air_md *(*make)(struct air_module *m);

/* The fields of every struct argument replaced by the shape */
static void
put_shape(struct air_module *m)
{
   const unsigned num_md = m->num_md;

   for (unsigned i = 0; i < num_md; i++) {
      struct air_md *md = m->md[i];
      const int at = md && md->kind == AIR_MD_NODE && md_key(md, "air.arg_name") >= 0
                        ? md_key(md, "air.struct_type_info") : -1;

      if (at >= 0)
         md->ops[at + 1] = make(m);
   }
}

/* --------------------------------------------------------------------------- */

static uint8_t *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");

   if (!f) {
      perror(path);
      exit(2);
   }
   fseek(f, 0, SEEK_END);
   *size = ftell(f);
   rewind(f);
   uint8_t *data = malloc(*size);
   if (fread(data, 1, *size, f) != *size)
      exit(2);
   fclose(f);
   return data;
}

/* a copy of exactly this size, so that a read past the end is one */
static bool
read_copy(const uint8_t *data, size_t size, const char *entry)
{
   uint8_t *copy = malloc(MAX2(size, 1));

   memcpy(copy, data, size);
   const bool ok = read_one(copy, size, entry, NULL);
   free(copy);
   return ok;
}

int
main(int argc, char **argv)
{
   if (argc < 4)
      return 2;
   size_t size;
   uint8_t *data = read_file(argv[2], &size);
   const char *mode = argv[1], *entry = argv[3];
   const unsigned times = argc > 4 ? strtoul(argv[4], NULL, 0) : 0;
   unsigned read = 0, tried = 0;

   alarm(240);   /* a reader that loops ends here, by a signal */
   if (!strcmp(mode, "show")) {
      struct air_constant_value constants[8] = { 0 };
      unsigned n = 0;
      const char *error = NULL;

      for (int i = 4; i < argc && n < ARRAY_SIZE(constants); i++, n++)
         if (sscanf(argv[i], "%u=%" SCNu64, &constants[n].index, &constants[n].bits) != 2)
            return 2;
      void *mem_ctx = ralloc_context(NULL);
      struct air_reflection *r = air_reflect(mem_ctx, data, size, entry, constants, n, &error);
      if (r)
         show(r);
      else
         printf("%s\n", error);
      ralloc_free(mem_ctx);
      air_reflection_free(r);
      free(data);
      return r == NULL;
   }
   if (!strcmp(mode, "made")) {
      const char *error = NULL;

      for (unsigned i = 0; argc > 4 && i < ARRAY_SIZE(shapes); i++)
         if (!strcmp(argv[4], shapes[i].name))
            make = shapes[i].make;
      if (!make)
         return 2;
      change = put_shape;
      printf("%s\n", read_one(data, size, entry, &error) ? "read" : error);
      free((void *)error);
      free(data);
      return 0;
   }
   if (!strcmp(mode, "cut")) {
      for (size_t n = 0; n <= size; n += n + 97 < size ? 1 + any(97) : 1, tried++)
         read += read_copy(data, n, entry);
   } else if (!strcmp(mode, "flip")) {
      for (; tried < times; tried++) {
         uint8_t *copy = malloc(size);

         seed = tried;
         memcpy(copy, data, size);
         for (unsigned i = 0, n = 1 + any(4); i < n; i++)
            copy[any(size)] = any(256);
         read += read_copy(copy, size, any(2) ? entry : NULL);
         free(copy);
      }
   } else if (!strcmp(mode, "shuffle")) {
      change = shuffle;
      for (; tried < times; tried++) {
         seed = tried;
         read += read_copy(data, size, any(2) ? entry : NULL);
      }
   } else {
      return 2;
   }
   printf("%u of %u read\n", read, tried);
   free(data);
   return 0;
}
