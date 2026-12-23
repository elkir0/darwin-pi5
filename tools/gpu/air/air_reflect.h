/*
 * Copyright © 2026 HakiOS contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * What a Metal function takes, read from its AIR: the arguments with the names, indices, sizes
 * and types their source gave them, which Apple's compiler writes in the metadata of the entry
 * point. MTLRenderPipelineReflection and MTLComputePipelineReflection are made of it
 * (tools/gpu/metal/DtvMetalReflection.m), and SceneKit binds every buffer of a draw by them.
 *
 * Plain C without Mesa's types, so that the Metal driver can include it. Every number Metal has
 * an enum for is that enum's value: MTLBindingType, MTLDataType, MTLBindingAccess,
 * MTLTextureType, MTLPixelFormat.
 */

#ifndef AIR_REFLECT_H
#define AIR_REFLECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MTLBindingType */
enum air_reflect_kind {
   AIR_REFLECT_BUFFER = 0,
   AIR_REFLECT_THREADGROUP = 1,
   AIR_REFLECT_TEXTURE = 2,
   AIR_REFLECT_SAMPLER = 3,
   AIR_REFLECT_VISIBLE_FUNCTION_TABLE = 24,
   AIR_REFLECT_PRIMITIVE_ACCELERATION_STRUCTURE = 25,
   AIR_REFLECT_INSTANCE_ACCELERATION_STRUCTURE = 26,
   AIR_REFLECT_INTERSECTION_FUNCTION_TABLE = 27,
};

/* MTLBindingAccess */
enum air_reflect_access {
   AIR_REFLECT_READ_ONLY = 0,
   AIR_REFLECT_READ_WRITE = 1,
   AIR_REFLECT_WRITE_ONLY = 2,
};

/* the values of MTLDataType whose type has more to say than its number */
enum air_reflect_data_type {
   AIR_REFLECT_TYPE_NONE = 0,
   AIR_REFLECT_TYPE_STRUCT = 1,
   AIR_REFLECT_TYPE_ARRAY = 2,
   AIR_REFLECT_TYPE_TEXTURE = 58,
   AIR_REFLECT_TYPE_SAMPLER = 59,
   AIR_REFLECT_TYPE_POINTER = 60,
};

struct air_reflect_member;

/*
 * A type. The fields after `alu_type` belong to the data types named beside them and are zero
 * in the others.
 *
 * A type can be shared by several members, never by a member of its own: where a struct points
 * at itself (a list's `next`), the pointer has the struct's data type and no `element`.
 */
struct air_reflect_type {
   unsigned data_type;      /* MTLDataType; NONE for void and for a name this does not know */
   unsigned pixel_format;   /* of a pixel type (rgba8unorm<half4>) or a POINTER to one, else 0 */
   unsigned alu_type;       /* ... and the MTLDataType a shader reads it as, else 0 */

   /* ARRAY and POINTER: what is in it. NULL only in a pointer to a struct being described */
   const struct air_reflect_type *element;
   unsigned element_type;   /* element's data type */

   unsigned length;         /* ARRAY: its elements, all dimensions multiplied */
   unsigned stride;         /* ARRAY: bytes from one to the next */
   unsigned index_stride;   /* ARRAY in an argument buffer: the ids one element takes */

   unsigned access;         /* POINTER, TEXTURE: enum air_reflect_access */
   unsigned align;          /* POINTER: of what it points at */
   unsigned size;           /* POINTER: of what it points at */
   bool constant;           /* POINTER: to the constant address space */

   unsigned texture_type;   /* TEXTURE: MTLTextureType */
   unsigned texel_type;     /* TEXTURE: the MTLDataType a read gives */
   bool depth;              /* TEXTURE: depth2d and its family */

   bool argument_buffer;    /* STRUCT: its members have argument buffer ids; ARRAY of such a
                             * struct's values; POINTER to such a struct */
   unsigned num_members;    /* STRUCT */
   const struct air_reflect_member *members;
};

struct air_reflect_member {
   const char *name;             /* "" for an anonymous union */
   unsigned offset;
   unsigned argument_index;      /* the id in an argument buffer, else 0 */
   const struct air_reflect_type *type;
};

struct air_reflect_binding {
   enum air_reflect_kind kind;
   const char *name;
   unsigned index;               /* [[buffer(index)]] and the like */
   unsigned count;               /* the length of an array of textures or samplers, else 1 */
   enum air_reflect_access access;
   bool used;                    /* false: the source declares it and does not read it */
   unsigned size, align;         /* BUFFER, THREADGROUP: of one element; 0 for void */
   const struct air_reflect_type *type;   /* BUFFER: a POINTER; THREADGROUP: the element;
                                           * TEXTURE: a TEXTURE; else NULL */
};

struct air_reflection {
   unsigned num_bindings;
   const struct air_reflect_binding *bindings;   /* in the order of the source */
   /* The [[stage_in]] attributes the function reads, one bit per [[attribute(n)]]: Metal calls a
    * buffer of the vertex descriptor used when one of them comes from it. */
   uint64_t attributes;
};

struct air_constant_value;

/*
 * Reads the entry point `entry` (NULL: the module's first) of one module. The constants are
 * those the function is specialised with: an argument whose [[function_constant(p)]] is false
 * does not exist. NULL and the reason in *error (allocated under mem_ctx) when the module has
 * no such function or its metadata is not what Apple's compiler writes.
 */
struct air_reflection *air_reflect(void *mem_ctx, const void *bitcode, size_t size,
                                   const char *entry, const struct air_constant_value *constants,
                                   unsigned num_constants, const char **error);

void air_reflection_free(struct air_reflection *reflection);

#ifdef __cplusplus
}
#endif

#endif /* AIR_REFLECT_H */
