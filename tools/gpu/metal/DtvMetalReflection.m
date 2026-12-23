/* tools/gpu/metal/DtvMetalReflection.m — see DtvMetalReflection.h.
 *
 * Every initialiser below retains (or copies) what it is given, as measured on macOS 27: each
 * object made here is released once its owner has it.
 *
 * SPDX-License-Identifier: MIT
 */

#import "DtvMetalReflection.h"

#import <objc/message.h>
#import <objc/runtime.h>

/* Metal's members and tables have no more than this many buffers a stage, and a vertex
 * descriptor as many attributes. */
#define SLOTS 31

/* what Metal writes where a member has no [[color(n)]] and no raster order group */
#define NO_INDEX ((NSUInteger)UINT32_MAX)

/* ------------------------------------------------------------------ */
/* Metal's classes, all or none                                        */
/* ------------------------------------------------------------------ */

/* The selectors, by a short name of ours, and the class that has to answer each. */
#define SELECTORS(X)                                                                               \
	X(binding, init_binding, "initWithName:type:access:index:active:arrayLength:")             \
	X(binding, set_argument, "setIsArgument:")                                                 \
	X(buffer, init_buffer,                                                                     \
	  "initWithName:type:access:isActive:locationIndex:arraySize:dataType:pixelFormat:"        \
	  "aluType:isConstantBuffer:dataSize:alignment:")                                          \
	X(buffer, set_buffer_struct, "setStructType:doRetain:")                                    \
	X(buffer, set_vertex_buffer, "setVertexDescriptorBuffer:")                                 \
	X(texture, init_texture,                                                                   \
	  "initWithName:access:isActive:locationIndex:arraySize:dataType:textureType:"             \
	  "isDepthTexture:")                                                                       \
	X(threadgroup, init_threadgroup,                                                           \
	  "initWithName:type:access:isActive:locationIndex:arraySize:dataType:dataSize:"           \
	  "alignment:")                                                                            \
	X(threadgroup, set_threadgroup_struct, "setStructType:doRetain:")                          \
	X(structure, init_struct, "initWithMembers:count:")                                        \
	X(structure, set_struct_ids, "setIsIndirectArgumentBuffer:")                               \
	X(member, init_member,                                                                     \
	  "initWithName:offset:dataType:pixelFormat:aluType:indirectArgumentIndex:render_target:"  \
	  "raster_order_group:details:")                                                           \
	X(array, init_array, "initWithArrayLength:elementType:stride:pixelFormat:aluType:details:") \
	X(array, set_array_ids, "setIsIndirectArgumentBuffer:")                                    \
	X(array, set_array_id_stride, "setArgumentIndexStride:")                                   \
	X(pointer, init_pointer,                                                                   \
	  "initWithElementType:elementTypeDescription:access:alignment:dataSize:"                  \
	  "elementIsIndirectArgumentBuffer:isConstantBuffer:")                                     \
	X(texture_reference, init_texture_reference,                                               \
	  "initWithDataType:textureType:access:isDepthTexture:")

static struct {
	Class binding, buffer, texture, threadgroup;
	Class structure, member, array, pointer, texture_reference;
	Class render, compute;
#define DECLARE(class, name, text) SEL name;
	SELECTORS(DECLARE)
#undef DECLARE
	Ivar vertex_bindings, vertex_arguments, fragment_bindings, fragment_arguments;
	Ivar bindings, arguments;
	const char *missing;   /* NULL: everything is there */
} metal;

static Class
class_named(const char *name)
{
	Class found = objc_getClass(name);

	if (found == Nil && metal.missing == NULL) {
		metal.missing = name;
	}
	return found;
}

static SEL
selector_of(Class class, const char *name)
{
	SEL selector = sel_registerName(name);

	if (metal.missing == NULL && class_getInstanceMethod(class, selector) == NULL) {
		metal.missing = name;
	}
	return selector;
}

static Ivar
list_of(Class class, const char *name)
{
	Ivar found = metal.missing == NULL ? class_getInstanceVariable(class, name) : NULL;

	/* an object, or object_setIvar would write a pointer over something else */
	if (metal.missing == NULL &&
	    (found == NULL || ivar_getTypeEncoding(found) == NULL ||
	     ivar_getTypeEncoding(found)[0] != '@')) {
		metal.missing = name;
	}
	return found;
}

static bool
look_metal_up(char *why, size_t why_size)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		metal.binding = class_named("MTLBindingInternal");
		metal.buffer = class_named("MTLBufferBindingInternal");
		metal.texture = class_named("MTLTextureBindingInternal");
		metal.threadgroup = class_named("MTLThreadgroupMemoryBindingInternal");
		metal.structure = class_named("MTLStructTypeInternal");
		metal.member = class_named("MTLStructMemberInternal");
		metal.array = class_named("MTLArrayTypeInternal");
		metal.pointer = class_named("MTLPointerTypeInternal");
		metal.texture_reference = class_named("MTLTextureReferenceTypeInternal");
		metal.render = class_named("MTLRenderPipelineReflectionInternal");
		metal.compute = class_named("MTLComputePipelineReflectionInternal");
#define LOOK_UP(class, name, text) metal.name = selector_of(metal.class, text);
		SELECTORS(LOOK_UP)
#undef LOOK_UP
		metal.vertex_bindings = list_of(metal.render, "_vertexBindings");
		metal.vertex_arguments = list_of(metal.render, "_vertexArguments");
		metal.fragment_bindings = list_of(metal.render, "_fragmentBindings");
		metal.fragment_arguments = list_of(metal.render, "_fragmentArguments");
		metal.bindings = list_of(metal.compute, "_bindings");
		metal.arguments = list_of(metal.compute, "_arguments");
	});
	if (metal.missing != NULL) {
		snprintf(why, why_size, "Metal has no %s here", metal.missing);
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

/*
 * The Metal object of a type, or nil for one whose data type says it all (a float4). `made` keeps
 * those of this reflection by their description's address: two members of one type share its
 * object, as they share the description, so the work follows the size of the shader's metadata
 * and not the number of ways through it.
 */
static id
type_object(const struct air_reflect_type *type, NSMapTable *made)
{
	if (type == NULL) {
		return nil;
	}
	id object = [made objectForKey:(id)type];
	if (object != nil) {
		return object;
	}
	switch (type->data_type) {
	case AIR_REFLECT_TYPE_STRUCT: {
		NSMutableArray *members = [[NSMutableArray alloc] init];

		for (unsigned i = 0; i < type->num_members; i++) {
			const struct air_reflect_member *m = &type->members[i];
			NSString *name = [[NSString alloc] initWithUTF8String:m->name];
			id member = ((id(*)(id, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger,
					    NSUInteger, NSUInteger, NSUInteger, NSUInteger,
					    id))objc_msgSend)(
			    [metal.member alloc], metal.init_member, name != nil ? name : @"",
			    m->offset, m->type->data_type, m->type->pixel_format, m->type->alu_type,
			    m->argument_index, NO_INDEX, NO_INDEX, type_object(m->type, made));

			if (member != nil) {
				[members addObject:member];
			}
			[member release];
			[name release];
		}
		NSUInteger count = [members count];
		id *list = calloc(count != 0 ? count : 1, sizeof(*list));

		if (list != NULL) {
			[members getObjects:list range:NSMakeRange(0, count)];
			object = ((id(*)(id, SEL, id *, NSUInteger))objc_msgSend)(
			    [metal.structure alloc], metal.init_struct, list, count);
			((void (*)(id, SEL, BOOL))objc_msgSend)(object, metal.set_struct_ids,
								type->argument_buffer);
		}
		free(list);
		[members release];
		break;
	}
	case AIR_REFLECT_TYPE_ARRAY:
		object = ((id(*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger,
				 id))objc_msgSend)(
		    [metal.array alloc], metal.init_array, type->length, type->element_type,
		    type->stride, type->element->pixel_format, type->element->alu_type,
		    type_object(type->element, made));
		((void (*)(id, SEL, BOOL))objc_msgSend)(object, metal.set_array_ids,
							type->argument_buffer);
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(object, metal.set_array_id_stride,
							      type->index_stride);
		break;
	case AIR_REFLECT_TYPE_POINTER:
		object = ((id(*)(id, SEL, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger, BOOL,
				 BOOL))objc_msgSend)(
		    [metal.pointer alloc], metal.init_pointer, type->element_type,
		    type_object(type->element, made), type->access, type->align, type->size,
		    type->argument_buffer, type->constant);
		break;
	case AIR_REFLECT_TYPE_TEXTURE:
		object = ((id(*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
		    [metal.texture_reference alloc], metal.init_texture_reference, type->texel_type,
		    type->texture_type, type->access, type->depth);
		break;
	default:
		return nil;
	}
	if (object != nil) {
		[made setObject:object forKey:(id)type];
		[object release];   /* the table has it */
	}
	return object;
}

/* ------------------------------------------------------------------ */
/* Bindings                                                            */
/* ------------------------------------------------------------------ */

static id
buffer_object(NSString *name, const struct air_reflect_binding *b, NSUInteger size,
	      unsigned data_type, unsigned pixel_format, unsigned alu_type, bool constant)
{
	return ((id(*)(id, SEL, NSString *, NSUInteger, NSUInteger, BOOL, NSUInteger, NSUInteger,
		       NSUInteger, NSUInteger, NSUInteger, BOOL, NSUInteger,
		       NSUInteger))objc_msgSend)(
	    [metal.buffer alloc], metal.init_buffer, name, MTLBindingTypeBuffer, b->access, b->used,
	    b->index, b->count, data_type, pixel_format, alu_type, constant, size, b->align);
}

/* One argument of the source, retained */
static id
binding_object(const struct air_reflect_binding *b, NSMapTable *made)
{
	NSString *text = [[NSString alloc] initWithUTF8String:b->name];
	NSString *name = text != nil ? text : @"";
	id object = nil;

	switch (b->kind) {
	case AIR_REFLECT_BUFFER:
		object = buffer_object(name, b, b->size, b->type->element_type, b->type->pixel_format,
				       b->type->alu_type, b->type->constant);
		if (b->type->element_type == AIR_REFLECT_TYPE_STRUCT) {
			((void (*)(id, SEL, id, BOOL))objc_msgSend)(
			    object, metal.set_buffer_struct, type_object(b->type->element, made), YES);
		}
		break;
	case AIR_REFLECT_THREADGROUP:
		object = ((id(*)(id, SEL, NSString *, NSUInteger, NSUInteger, BOOL, NSUInteger,
				 NSUInteger, NSUInteger, NSUInteger, NSUInteger))objc_msgSend)(
		    [metal.threadgroup alloc], metal.init_threadgroup, name,
		    MTLBindingTypeThreadgroupMemory, b->access, b->used, b->index, b->count,
		    b->type->data_type, b->size, b->align);
		if (b->type->data_type == AIR_REFLECT_TYPE_STRUCT) {
			((void (*)(id, SEL, id, BOOL))objc_msgSend)(
			    object, metal.set_threadgroup_struct, type_object(b->type, made), YES);
		}
		break;
	case AIR_REFLECT_TEXTURE:
		object = ((id(*)(id, SEL, NSString *, NSUInteger, BOOL, NSUInteger, NSUInteger,
				 NSUInteger, NSUInteger, BOOL))objc_msgSend)(
		    [metal.texture alloc], metal.init_texture, name, b->access, b->used, b->index,
		    b->count, b->type->texel_type, b->type->texture_type, b->type->depth);
		break;
	default:
		/* a sampler, a function table, an acceleration structure; Metal calls a table
		 * read-only whatever its metadata says */
		object = ((id(*)(id, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, BOOL,
				 NSUInteger))objc_msgSend)(
		    [metal.binding alloc], metal.init_binding, name, (NSUInteger)b->kind,
		    MTLBindingAccessReadOnly, b->index, b->used, b->count);
		break;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(object, metal.set_argument, YES);
	[text release];
	return object;
}

/* A vertex descriptor and a stage-input descriptor, as the lists below need them */
struct stage_in {
	const char *prefix;        /* of the names Metal gives these buffers */
	uint64_t slots;            /* the buffers an attribute names */
	uint64_t of[SLOTS];        /* ... and the attributes of each */
	NSUInteger stride[SLOTS];
};

static void
add_attribute(struct stage_in *in, unsigned attribute, NSUInteger format, NSUInteger slot)
{
	if (format != 0 && slot < SLOTS) {
		in->slots |= 1ull << slot;
		in->of[slot] |= 1ull << attribute;
	}
}

/*
 * All a function's bindings: first the buffers its [[stage_in]] comes from, which are the
 * descriptor's and no argument of the function (SceneKit finds its vertex buffers there), named
 * by their order and not by their index; then the arguments, as the source has them. NULL stands
 * for a function that is not there. Autoreleased.
 */
static NSArray *
bindings_of(const struct air_reflection *function, const struct stage_in *in, NSMapTable *made)
{
	NSMutableArray *list = [NSMutableArray array];
	unsigned order = 0;

	for (unsigned slot = 0; in != NULL && function != NULL && slot < SLOTS; slot++) {
		if ((in->slots & 1ull << slot) == 0) {
			continue;
		}
		const struct air_reflect_binding b = {
			.kind = AIR_REFLECT_BUFFER,
			.index = slot,
			.count = 1,
			.access = AIR_REFLECT_READ_ONLY,
			.used = (function->attributes & in->of[slot]) != 0,
			.align = 4,
		};
		NSString *name = [[NSString alloc] initWithFormat:@"%s.%u", in->prefix, order++];
		/* (the stride as it is: MTLBufferLayoutStrideDynamic is 64 bits of ones) */
		id object = buffer_object(name, &b, in->stride[slot], AIR_REFLECT_TYPE_STRUCT, 0, 0,
					  false);

		if (object != nil) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(object, metal.set_vertex_buffer, YES);
			[list addObject:object];
		}
		[object release];
		[name release];
	}
	for (unsigned i = 0; function != NULL && i < function->num_bindings; i++) {
		id object = binding_object(&function->bindings[i], made);

		if (object != nil) {
			[list addObject:object];
		}
		[object release];
	}
	return list;
}

/* ------------------------------------------------------------------ */
/* The two reflections                                                 */
/* ------------------------------------------------------------------ */

/* the object's own reference: its dealloc releases the list */
static void
set_list(id object, Ivar ivar, NSArray *list)
{
	object_setIvar(object, ivar, [list copy]);
}

/* A number the object has and that zero would misstate. One that is not there is let be: it
 * changes what a debugger prints, not what a program reads. */
static void
set_number(id object, const char *name, uint64_t value, size_t size)
{
	Ivar ivar = class_getInstanceVariable(object_getClass(object), name);
	const char *type = ivar != NULL ? ivar_getTypeEncoding(ivar) : NULL;

	if (type != NULL && ((size == 4 && type[0] == 'I') || (size == 8 && type[0] == 'Q'))) {
		memcpy((char *)object + ivar_getOffset(ivar), &value, size);
	}
}

static NSMapTable *
type_table(void)
{
	return [[[NSMapTable alloc]
	    initWithKeyOptions:NSPointerFunctionsOpaqueMemory | NSPointerFunctionsOpaquePersonality
		  valueOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality
		      capacity:0] autorelease];
}

static struct air_reflection *
read_function(const struct dtv_reflection_calls *calls, struct dtv_reflected_function function,
	      char *why, size_t why_size)
{
	return calls->read([function.air bytes], [function.air length], [function.name UTF8String],
			   why, why_size);
}

id
dtv_render_reflection(const struct dtv_reflection_calls *calls,
		      struct dtv_reflected_function vertex, struct dtv_reflected_function fragment,
		      MTLVertexDescriptor *descriptor, char *why, size_t why_size)
{
	if (!look_metal_up(why, why_size)) {
		return nil;
	}
	struct air_reflection *v = read_function(calls, vertex, why, why_size);
	if (v == NULL) {
		return nil;
	}
	struct air_reflection *f = NULL;
	if (fragment.air != nil && (f = read_function(calls, fragment, why, why_size)) == NULL) {
		calls->free(v);
		return nil;
	}

	struct stage_in in = { .prefix = "vertexBuffer" };
	for (unsigned i = 0; descriptor != nil && i < SLOTS; i++) {
		MTLVertexAttributeDescriptor *a = [descriptor.attributes objectAtIndexedSubscript:i];

		add_attribute(&in, i, a.format, a.bufferIndex);
		in.stride[i] = [descriptor.layouts objectAtIndexedSubscript:i].stride;
	}
	NSMapTable *made = type_table();
	NSArray *in_vertex = bindings_of(v, &in, made), *in_fragment = bindings_of(f, NULL, made);
	id object = [[[metal.render alloc] init] autorelease];

	/* one list under two names: MTLBindingInternal is an MTLArgument too */
	set_list(object, metal.vertex_bindings, in_vertex);
	set_list(object, metal.vertex_arguments, in_vertex);
	set_list(object, metal.fragment_bindings, in_fragment);
	set_list(object, metal.fragment_arguments, in_fragment);
	set_number(object, "_traceBufferIndex", UINT32_MAX, 4);
	set_number(object, "_printStyle", 3, 8);   /* -description: the vertex and the fragment list */
	calls->free(v);
	if (f != NULL) {
		calls->free(f);
	}
	return object;
}

id
dtv_compute_reflection(const struct dtv_reflection_calls *calls,
		       struct dtv_reflected_function kernel,
		       MTLStageInputOutputDescriptor *descriptor, char *why, size_t why_size)
{
	if (!look_metal_up(why, why_size)) {
		return nil;
	}
	struct air_reflection *k = read_function(calls, kernel, why, why_size);
	if (k == NULL) {
		return nil;
	}

	struct stage_in in = { .prefix = "stageInBuffer" };
	for (unsigned i = 0; descriptor != nil && i < SLOTS; i++) {
		MTLAttributeDescriptor *a = [descriptor.attributes objectAtIndexedSubscript:i];

		add_attribute(&in, i, a.format, a.bufferIndex);
		in.stride[i] = [descriptor.layouts objectAtIndexedSubscript:i].stride;
	}
	NSArray *list = bindings_of(k, &in, type_table());
	id object = [[[metal.compute alloc] init] autorelease];

	set_list(object, metal.bindings, list);
	set_list(object, metal.arguments, list);
	set_number(object, "_traceBufferIndex", UINT32_MAX, 4);
	calls->free(k);
	return object;
}
