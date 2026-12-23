/*
 * Copyright © 2026 HakiOS contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * An entry point's arguments, read from its metadata (air_reflect.h). After Pectin 83945a2, MIT,
 * which reads the same nodes through LLVM and showed that SceneKit needs them.
 *
 * What an argument's node says, as Apple's compiler writes it (metal 32023, and the metallibs of
 * macOS 13 to 27): {i32 parameter, "air.buffer", "air.location_index", i32 index, i32 count,
 * "air.read", "air.address_space", i32 n, "air.struct_type_info", !fields, "air.arg_type_size",
 * i32 n, "air.arg_type_align_size", i32 n, "air.arg_type_name", "T", "air.arg_name", "x",
 * "air.arg_unused"}, the keys that do not apply left out. !fields is one flat list, five operands
 * a field: {i32 offset, i32 size of one element, i32 array length or 0, "type", "name"}, with
 * "air.struct_type_info", !fields BEFORE a field that is itself a struct, and in an argument
 * buffer "air.indirect_argument" after each field, then the id the field starts at or a node like
 * an argument's.
 *
 * The bytes come from an application, so nothing here trusts them: each fields node is read once
 * however many fields name it (metadata can be a graph where 40 nodes spell 2^40 structs, or a
 * ring), the nesting and the sizes have bounds, and what does not have the shape above is an
 * error rather than a guess. The nesting is measured both ways: from the argument down, for the
 * recursion here, and from the innermost struct up, for whoever walks or releases the result --
 * a struct read once can be the end of one long chain and the start of the next.
 */

#include "air_reflect.h"

#include "air_private.h"

#include "util/hash_table.h"
#include "util/ralloc.h"

#include <stdarg.h>
#include <string.h>

/* No shader comes near these: Metal has 31 buffers, 128 textures and 16 samplers a stage, and
 * the longest node Apple's compiler writes for one argument has under 30 operands. */
#define MAX_ARGUMENTS 512
#define MAX_OPERANDS 256
#define MAX_FIELDS 65536
#define MAX_NESTING 64
#define MAX_NAME 1024

/* A type, and what only its own readers ask */
struct type_entry {
   struct air_reflect_type t;
   uint64_t ids;       /* the argument buffer ids it takes */
   unsigned height;    /* the structs on the longest way down from it, itself included */
   bool holds_bytes;   /* it has a value somewhere, not only textures, samplers and pointers */
   bool open;          /* a struct whose fields are being read */
};

struct reader {
   struct air_reflection *out;   /* what the caller gets: the context of all it points at */
   struct air_ctx *c;            /* for the function constants */
   struct hash_table *structs;   /* fields node -> struct type_entry * */
   unsigned num_fields;
   const char *what;             /* the argument being read, for the error */
   char *error;
};

static bool PRINTFLIKE(2, 3)
refuse(struct reader *r, const char *fmt, ...)
{
   if (r->error)
      return false;
   va_list ap;
   va_start(ap, fmt);
   r->error = ralloc_vasprintf(r->c->mem_ctx, fmt, ap);
   va_end(ap);
   if (r->what)
      r->error = ralloc_asprintf(r->c->mem_ctx, "reflection: %s: %s", r->what, r->error);
   else
      r->error = ralloc_asprintf(r->c->mem_ctx, "reflection: %s", r->error);
   return false;
}

/* operand i as a number that fits what Metal's objects keep it in */
static bool
number(const struct air_md *node, unsigned i, unsigned *out)
{
   uint64_t u;
   if (!md_int(node, i, &u) || u > UINT32_MAX)
      return false;
   *out = u;
   return true;
}

static bool
is_string(const struct air_md *node, unsigned i, const char *text)
{
   return i < node->num_ops && node->ops[i] && node->ops[i]->kind == AIR_MD_STRING &&
          node->ops[i]->len == strlen(text) && !memcmp(node->ops[i]->str, text, node->ops[i]->len);
}

static const struct air_md *
child(const struct air_md *node, unsigned i)
{
   return i < node->num_ops && node->ops[i] && node->ops[i]->kind == AIR_MD_NODE ? node->ops[i]
                                                                                 : NULL;
}

/* operand i as a name of the result's own; NULL when it is not one */
static const char *
name_at(struct reader *r, const struct air_md *node, int i)
{
   if (i < 0 || (unsigned)i >= node->num_ops || !node->ops[i] ||
       node->ops[i]->kind != AIR_MD_STRING || node->ops[i]->len > MAX_NAME)
      return NULL;
   return ralloc_strndup(r->out, node->ops[i]->str, node->ops[i]->len);
}

/* A type's name where it lies in the bitcode, not terminated */
struct type_name {
   const char *s;
   size_t len;
};

static struct type_name
type_name_at(const struct air_md *node, int i)
{
   if (i < 0 || (unsigned)i >= node->num_ops || !node->ops[i] ||
       node->ops[i]->kind != AIR_MD_STRING)
      return (struct type_name){ "", 0 };
   return (struct type_name){ node->ops[i]->str, node->ops[i]->len };
}

static bool
starts(struct type_name *n, const char *prefix)
{
   size_t len = strlen(prefix);
   if (n->len < len || memcmp(n->s, prefix, len))
      return false;
   n->s += len;
   n->len -= len;
   return true;
}

/* -- types by name -------------------------------------------------------- */

/* The scalars, with the MTLDataType of the scalar; its vectors follow it. */
static const struct {
   const char *name;
   unsigned scalar, matrix2x2;
} scalars[] = {
   { "float", 3, 7 },  { "half", 16, 20 }, { "int", 29, 0 },    { "uint", 33, 0 },
   { "short", 37, 0 }, { "ushort", 41, 0 }, { "char", 45, 0 },   { "uchar", 49, 0 },
   { "bool", 53, 0 },  { "long", 81, 0 },  { "ulong", 85, 0 },  { "bfloat", 121, 0 },
};

/* The pixel types: rgba8unorm<half4> is a member that is stored in the format and read as the
 * type in brackets. */
static const struct {
   const char *name;
   unsigned data_type, pixel_format;
} pixels[] = {
   { "r8unorm", 62, 10 },      { "r8snorm", 63, 12 },      { "r16unorm", 64, 20 },
   { "r16snorm", 65, 22 },     { "rg8unorm", 66, 30 },     { "rg8snorm", 67, 32 },
   { "rg16unorm", 68, 60 },    { "rg16snorm", 69, 62 },    { "rgba8unorm", 70, 70 },
   { "srgba8unorm", 71, 71 },  { "rgba8snorm", 72, 72 },   { "rgba16unorm", 73, 110 },
   { "rgba16snorm", 74, 112 }, { "rgb10a2", 75, 90 },      { "rg11b10f", 76, 92 },
   { "rgb9e5", 77, 93 },
};

/* The MTLDataType of a scalar, a vector or a matrix: "uint", "packed_float3", "half4x4". An enum
 * arrives here as its integer already. NONE for any other name ("void", a struct's). */
static unsigned
plain_type(struct type_name n)
{
   starts(&n, "packed_");
   for (unsigned i = 0; i < ARRAY_SIZE(scalars); i++) {
      struct type_name rest = n;
      if (!starts(&rest, scalars[i].name))
         continue;
      if (rest.len == 0)
         return scalars[i].scalar;
      if (rest.s[0] < '2' || rest.s[0] > '4')
         continue;
      unsigned columns = rest.s[0] - '0';
      if (rest.len == 1)
         return scalars[i].scalar + columns - 1;
      if (rest.len == 3 && rest.s[1] == 'x' && rest.s[2] >= '2' && rest.s[2] <= '4' &&
          scalars[i].matrix2x2)
         return scalars[i].matrix2x2 + (columns - 2) * 3 + (rest.s[2] - '2');
   }
   return AIR_REFLECT_TYPE_NONE;
}

static void
named_type(struct type_name n, struct air_reflect_type *t)
{
   for (unsigned i = 0; i < ARRAY_SIZE(pixels); i++) {
      struct type_name rest = n;
      if (starts(&rest, pixels[i].name) && rest.len > 2 && rest.s[0] == '<' &&
          rest.s[rest.len - 1] == '>') {
         t->data_type = pixels[i].data_type;
         t->pixel_format = pixels[i].pixel_format;
         t->alu_type = plain_type((struct type_name){ rest.s + 1, rest.len - 2 });
         return;
      }
   }
   t->data_type = plain_type(n);
}

/* texture2d_array<float, sample>, depth2d<float, read>, array<texture2d<half, sample>, 4> */
static bool
texture_type(struct type_name n, struct air_reflect_type *t)
{
   static const char *const shapes[] = { /* by MTLTextureType */
      "1d", "1d_array", "2d", "2d_array", "2d_ms", "cube", "cube_array", "3d", "2d_ms_array",
      "_buffer",
   };
   while (starts(&n, "array<"))
      ;
   bool depth = starts(&n, "depth");
   if (!depth && !starts(&n, "texture"))
      return false;
   const char *open = memchr(n.s, '<', n.len);
   if (!open)
      return false;
   const size_t shape_len = open - n.s;
   for (unsigned i = 0; i < ARRAY_SIZE(shapes); i++) {
      if (strlen(shapes[i]) != shape_len || memcmp(n.s, shapes[i], shape_len))
         continue;
      struct type_name texel = { open + 1, 0 };
      while (texel.s + texel.len < n.s + n.len && texel.s[texel.len] != ',' &&
             texel.s[texel.len] != '>')
         texel.len++;
      t->data_type = AIR_REFLECT_TYPE_TEXTURE;
      t->texture_type = i;
      t->texel_type = plain_type(texel);
      t->depth = depth;
      return true;
   }
   return false;
}

/* -- arguments' and fields' nodes ----------------------------------------- */

/* What an argument buffer holds that is neither bytes, a texture nor a pointer */
static const struct {
   const char *key;
   unsigned data_type;
} handles[] = {
   { "air.sampler", AIR_REFLECT_TYPE_SAMPLER },
   { "air.render_pipeline_state", 78 },
   { "air.compute_pipeline_state", 79 },
   { "air.command_buffer", 80 },
   { "air.visible_function_table", 115 },
   { "air.intersection_function_table", 116 },
   { "air.primitive_acceleration_structure", 117 },
   { "air.instance_acceleration_structure", 118 },
   { "air.depth_stencil_state", 139 },
};

static enum air_reflect_access
access_of(const struct air_md *node)
{
   if (md_key(node, "air.read_write") >= 0)
      return AIR_REFLECT_READ_WRITE;
   if (md_key(node, "air.write") >= 0)
      return AIR_REFLECT_WRITE_ONLY;
   return AIR_REFLECT_READ_ONLY;   /* air.read, air.sample */
}

static const struct type_entry *struct_type(struct reader *r, const struct air_md *fields,
                                            unsigned depth);

/* What `node` -- an air.buffer or an air.indirect_buffer -- points at, as a pointer type. The
 * address space is the parameter's when the node has none (metallib 2.4). */
static const struct type_entry *
pointer_type(struct reader *r, const struct air_md *node, unsigned space, unsigned depth)
{
   struct type_entry *p = rzalloc(r->out, struct type_entry);
   p->t.data_type = AIR_REFLECT_TYPE_POINTER;
   p->t.access = access_of(node);
   p->ids = 1;
   uint64_t u;
   if (md_key_int(node, "air.address_space", &u))
      space = MIN2(u, UINT32_MAX);
   p->t.constant = space == 2;
   int at = md_key(node, "air.arg_type_size");
   if (at >= 0 && !number(node, at + 1, &p->t.size)) {
      refuse(r, "a size that is not a number");
      return NULL;
   }
   at = md_key(node, "air.arg_type_align_size");
   if (at >= 0 && !number(node, at + 1, &p->t.align)) {
      refuse(r, "an alignment that is not a number");
      return NULL;
   }
   /* Metal binds a constant buffer at a multiple of 4 whatever is in it */
   if (p->t.constant)
      p->t.align = MAX2(p->t.align, 4);

   const struct air_md *fields = md_key_node(node, "air.struct_type_info");
   const struct type_entry *element;
   if (fields) {
      element = struct_type(r, fields, depth + 1);
      if (!element)
         return NULL;
      p->t.element_type = AIR_REFLECT_TYPE_STRUCT;
      if (element->open)   /* a list's `next`: described already, further up */
         return p;
      p->t.argument_buffer = md_key(node, "air.indirect_buffer") >= 0;
   } else {
      struct type_entry *e = rzalloc(r->out, struct type_entry);
      named_type(type_name_at(node, md_key(node, "air.arg_type_name") + 1), &e->t);
      p->t.element_type = e->t.data_type;
      p->t.pixel_format = e->t.pixel_format;
      p->t.alu_type = e->t.alu_type;
      element = e;
   }
   p->t.element = &element->t;
   p->height = element->height;
   return p;
}

/* `count` of `element`, one after the other */
static const struct type_entry *
array_type(struct reader *r, const struct type_entry *element, unsigned count, unsigned stride,
           bool in_argument_buffer, bool values)
{
   struct type_entry *a = rzalloc(r->out, struct type_entry);
   a->t.data_type = AIR_REFLECT_TYPE_ARRAY;
   a->t.element = &element->t;
   a->t.element_type = element->t.data_type;
   a->t.length = count;
   a->t.stride = stride;
   a->ids = MIN2(element->ids * count, UINT32_MAX);
   a->holds_bytes = element->holds_bytes;
   a->height = element->height;
   if (in_argument_buffer) {
      a->t.argument_buffer = values;
      a->t.index_stride = element->t.data_type == AIR_REFLECT_TYPE_STRUCT ? element->ids : 1;
      /* what a pipeline of Apple's says of an array of handles alone: only the encoder knows */
      if (!element->holds_bytes)
         a->t.stride = 0;
   }
   return a;
}

/*
 * One field: `inner` its own fields when it is a struct, `about` what an argument buffer says of
 * it (NULL elsewhere, and for a struct kept whole).
 */
static const struct type_entry *
field_type(struct reader *r, const struct air_md *inner, const struct air_md *about,
           struct type_name type, unsigned size, unsigned length, bool in_argument_buffer,
           unsigned depth)
{
   const struct type_entry *t = NULL;
   unsigned handles_of = 1;   /* array<sampler, 3> is one field of three ids */

   if (about && (md_key(about, "air.buffer") >= 0 || md_key(about, "air.indirect_buffer") >= 0)) {
      t = pointer_type(r, about, 0, depth);
      if (!t)
         return NULL;
   } else if (about && md_key(about, "air.texture") >= 0) {
      struct type_entry *e = rzalloc(r->out, struct type_entry);
      if (!texture_type(type, &e->t)) {
         refuse(r, "a texture of an unknown kind (%.*s)", (int)MIN2(type.len, 64), type.s);
         return NULL;
      }
      e->t.access = access_of(about);
      e->ids = 1;
      t = e;
   } else if (about) {
      for (unsigned i = 0; !t && i < ARRAY_SIZE(handles); i++) {
         if (md_key(about, handles[i].key) < 0)
            continue;
         struct type_entry *e = rzalloc(r->out, struct type_entry);
         e->t.data_type = handles[i].data_type;
         e->ids = 1;
         t = e;
      }
   }
   if (t) {
      int at = md_key(about, "air.location_index");
      if (at >= 0 && !number(about, at + 2, &handles_of))
         handles_of = 1;
   } else if (inner) {
      t = struct_type(r, inner, depth + 1);
      if (!t)
         return NULL;
      if (t->open) {
         refuse(r, "a struct inside itself");
         return NULL;
      }
   } else {
      struct type_entry *e = rzalloc(r->out, struct type_entry);
      named_type(type, &e->t);
      e->ids = 1;
      e->holds_bytes = true;
      t = e;
   }
   if (handles_of > 1)
      t = array_type(r, t, handles_of, size / handles_of, in_argument_buffer, false);
   if (length)
      t = array_type(r, t, length, size, in_argument_buffer, true);
   return t;
}

static const struct type_entry *
struct_type(struct reader *r, const struct air_md *fields, unsigned depth)
{
   struct hash_entry *he = _mesa_hash_table_search(r->structs, fields);
   if (he)
      return he->data;
   if (depth > MAX_NESTING) {
      refuse(r, "structs nested deeper than %u", MAX_NESTING);
      return NULL;
   }
   /* (a budget over the whole function: the array below is sized before a field is read) */
   if (fields->num_ops / 5 > MAX_FIELDS - r->num_fields) {
      refuse(r, "more than %u fields", MAX_FIELDS);
      return NULL;
   }
   r->num_fields += fields->num_ops / 5;

   struct type_entry *s = rzalloc(r->out, struct type_entry);
   s->t.data_type = AIR_REFLECT_TYPE_STRUCT;
   s->height = 1;
   s->open = true;
   _mesa_hash_table_insert(r->structs, fields, s);
   struct air_reflect_member *members =
      rzalloc_array(r->out, struct air_reflect_member, MAX2(fields->num_ops / 5, 1));

   unsigned n = 0;
   for (unsigned i = 0; i < fields->num_ops;) {
      const struct air_md *inner = NULL, *about = NULL;
      if (is_string(fields, i, "air.struct_type_info")) {
         inner = child(fields, i + 1);
         i += 2;
         if (!inner) {
            refuse(r, "a struct's field without its own fields");
            return NULL;
         }
      }
      struct air_reflect_member *m = &members[n];
      unsigned size, length;
      /* (all five are there, or `members`, one for each five operands, has no room for it) */
      if (fields->num_ops - MIN2(i, fields->num_ops) < 5 ||
          !number(fields, i, &m->offset) || !number(fields, i + 1, &size) ||
          !number(fields, i + 2, &length) || !(m->name = name_at(r, fields, i + 4))) {
         refuse(r, "field %u of a struct is not one", n);
         return NULL;
      }
      const struct type_name type = type_name_at(fields, i + 3);
      i += 5;
      bool indirect = is_string(fields, i, "air.indirect_argument");
      if (indirect) {
         about = child(fields, i + 1);
         int at = about && about->num_ops <= MAX_OPERANDS ? md_key(about, "air.location_index") : -1;
         if (about ? at < 0 || !number(about, at + 1, &m->argument_index)
                   : !number(fields, i + 1, &m->argument_index)) {
            refuse(r, "field %u of an argument buffer has no id", n);
            return NULL;
         }
         i += 2;
         s->t.argument_buffer = true;
      }
      const struct type_entry *t =
         field_type(r, inner, about, type, size, length, indirect, depth);
      if (!t)
         return NULL;
      m->type = &t->t;
      s->height = MAX2(s->height, t->height + 1);
      if (s->height > MAX_NESTING) {
         refuse(r, "structs nested deeper than %u", MAX_NESTING);
         return NULL;
      }
      s->ids = MIN2(s->ids + t->ids, UINT32_MAX);
      s->holds_bytes |= t->holds_bytes;
      n++;
   }
   s->t.num_members = n;
   s->t.members = members;
   s->open = false;
   return s;
}

/* -- the function --------------------------------------------------------- */

/* [[attribute(n)]] of a node that carries one */
static void
read_attribute(struct reader *r, const struct air_md *node)
{
   uint64_t location;
   int at = md_key(node, "air.location_index");
   if (at >= 0 && md_int_or_eval(r->c, node, at + 1, &location) && location < 64 &&
       md_key(node, "air.arg_unused") < 0 && !gated_off(r->c, node))
      r->out->attributes |= 1ull << location;
}

static const struct {
   const char *key;
   enum air_reflect_kind kind;
} kinds[] = {
   { "air.buffer", AIR_REFLECT_BUFFER },
   { "air.indirect_buffer", AIR_REFLECT_BUFFER },
   { "air.texture", AIR_REFLECT_TEXTURE },
   { "air.sampler", AIR_REFLECT_SAMPLER },
   { "air.visible_function_table", AIR_REFLECT_VISIBLE_FUNCTION_TABLE },
   { "air.primitive_acceleration_structure", AIR_REFLECT_PRIMITIVE_ACCELERATION_STRUCTURE },
   { "air.instance_acceleration_structure", AIR_REFLECT_INSTANCE_ACCELERATION_STRUCTURE },
   { "air.intersection_function_table", AIR_REFLECT_INTERSECTION_FUNCTION_TABLE },
};

/* One argument into *b; *is_binding false for what an application does not bind */
static bool
read_argument(struct reader *r, const struct air_function *fn, const struct air_md *node,
              struct air_reflect_binding *b, bool *is_binding)
{
   *is_binding = false;
   if (gated_off(r->c, node))
      return true;   /* it does not exist */
   if (md_key(node, "air.vertex_input") >= 0 || md_key(node, "air.stage_in") >= 0 ||
       md_key(node, "air.patch_input") >= 0) {
      read_attribute(r, node);
      return true;
   }
   if (md_key(node, "air.patch_control_point_input") >= 0) {
      for (unsigned i = 0; i < node->num_ops; i++)
         if (child(node, i) && child(node, i)->num_ops <= MAX_OPERANDS)
            read_attribute(r, child(node, i));
      return true;
   }
   unsigned k = 0;
   while (k < ARRAY_SIZE(kinds) && md_key(node, kinds[k].key) < 0)
      k++;
   if (k == ARRAY_SIZE(kinds))
      return true;   /* [[vertex_id]], an interpolated input, an imageblock */

   uint64_t index;
   int at = md_key(node, "air.location_index");
   if (at < 0 || !md_int_or_eval(r->c, node, at + 1, &index) || index > UINT32_MAX)
      return refuse(r, "no index");
   b->kind = kinds[k].kind;
   b->index = index;
   if (!number(node, at + 2, &b->count) || !b->count)
      b->count = 1;
   b->name = name_at(r, node, md_key(node, "air.arg_name") + 1);
   if (!b->name || md_key(node, "air.arg_name") < 0)
      b->name = "";
   b->used = md_key(node, "air.arg_unused") < 0;

   if (b->kind == AIR_REFLECT_BUFFER) {
      uint64_t param, space = 0;
      if (md_int(node, 0, &param) && param < fn->num_args &&
          fn->args[param].type->kind == AIR_TYPE_POINTER)
         space = fn->args[param].type->addrspace;
      const struct type_entry *p = pointer_type(r, node, space, 0);
      if (!p)
         return false;
      md_key_int(node, "air.address_space", &space);
      b->access = p->t.access;
      b->size = p->t.size;
      b->align = p->t.align;
      b->type = &p->t;
      if (space == 3) {   /* threadgroup memory: Metal shows what is in it, not a pointer */
         b->kind = AIR_REFLECT_THREADGROUP;
         b->type = p->t.element;
      }
   } else if (b->kind == AIR_REFLECT_TEXTURE) {
      struct type_entry *t = rzalloc(r->out, struct type_entry);
      const struct type_name type = type_name_at(node, md_key(node, "air.arg_type_name") + 1);
      if (!texture_type(type, &t->t))
         return refuse(r, "a texture of an unknown kind (%.*s)", (int)MIN2(type.len, 64), type.s);
      b->access = t->t.access = access_of(node);
      b->type = &t->t;
   }
   *is_binding = true;
   return true;
}

/* The entry point's node, {function, outputs, inputs}, and the function */
static const struct air_md *
entry_node(const struct air_module *m, const char *entry, const struct air_function **fn)
{
   static const char *const stages[] = { "air.vertex", "air.fragment", "air.kernel" };
   for (unsigned s = 0; s < ARRAY_SIZE(stages); s++) {
      const struct air_named_md *n = named_md(m, stages[s]);
      for (unsigned i = 0; i < (n ? n->num_ops : 0); i++) {
         const struct air_md *node = n->ops[i];
         if (!node || node->kind != AIR_MD_NODE || node->num_ops < 3 || !node->ops[0] ||
             node->ops[0]->kind != AIR_MD_VALUE || !node->ops[0]->value ||
             node->ops[0]->value->kind != AIR_VALUE_FUNCTION)
            continue;
         const struct air_value *f = node->ops[0]->value;
         if (entry && (!f->name || strcmp(f->name, entry)))
            continue;
         *fn = (const struct air_function *)f;
         return node;
      }
   }
   return NULL;
}

static bool
read_function(struct reader *r, const struct air_module *m, const char *entry)
{
   const struct air_function *fn = NULL;
   const struct air_md *node = entry_node(m, entry, &fn);
   if (!node)
      return refuse(r, "no function %s to describe", entry ? entry : "at all");
   const struct air_md *inputs = child(node, 2);
   if (!inputs)
      return refuse(r, "a function without a list of arguments");
   if (inputs->num_ops > MAX_ARGUMENTS)
      return refuse(r, "%u arguments", inputs->num_ops);

   struct air_reflect_binding *bindings =
      rzalloc_array(r->out, struct air_reflect_binding, MAX2(inputs->num_ops, 1));
   unsigned n = 0;
   for (unsigned i = 0; i < inputs->num_ops; i++) {
      const struct air_md *input = child(inputs, i);
      bool is_binding;
      if (!input || input->num_ops > MAX_OPERANDS)
         return refuse(r, "argument %u is not one", i);
      const char *name = name_at(r, input, md_key(input, "air.arg_name") + 1);
      r->what = name ? name : "an argument";
      if (!read_argument(r, fn, input, &bindings[n], &is_binding))
         return false;
      n += is_binding;
      r->what = NULL;
   }
   r->out->bindings = bindings;
   r->out->num_bindings = n;
   return true;
}

struct air_reflection *
air_reflect(void *mem_ctx, const void *bitcode, size_t size, const char *entry,
            const struct air_constant_value *constants, unsigned num_constants,
            const char **error)
{
   void *work = ralloc_context(mem_ctx);
   const char *unread = NULL;
   struct air_module *m = air_module_read(work, bitcode, size, &unread);
   if (!m) {
      if (error)
         *error = ralloc_strdup(mem_ctx, unread ? unread : "the module could not be read");
      ralloc_free(work);
      return NULL;
   }

   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
   };
   struct reader r = {
      .out = rzalloc(NULL, struct air_reflection),
      .c = rzalloc(work, struct air_ctx),
      .structs = _mesa_pointer_hash_table_create(work),
   };
   r.c->mem_ctx = work;
   r.c->m = m;
   r.c->options = &options;

   if (!read_function(&r, m, entry)) {
      if (error)
         *error = ralloc_strdup(mem_ctx, r.error);
      ralloc_free(r.out);
      r.out = NULL;
   }
   ralloc_free(work);
   return r.out;
}

void
air_reflection_free(struct air_reflection *reflection)
{
   ralloc_free(reflection);
}
