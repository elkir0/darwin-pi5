/* tools/gpu/metal/DtvMetalReflection.h — MTLRenderPipelineReflection and
 * MTLComputePipelineReflection of the functions this device builds a pipeline from.
 *
 * SceneKit asks for the reflection of every pipeline and binds its uniforms, its geometry and
 * its textures by the names and the indices it finds there: with nil it binds nothing and its
 * views are empty. Metal fills these objects from what its compiler answers, and this device has
 * none, so they are made here of what rwa_module_reflect (air_metal.h) reads in the functions'
 * AIR, in Metal's own classes: a program may do with them all it does on another Mac.
 *
 * Those classes are private. They and their initialisers are looked up at run time, all at once,
 * before the first object is made: when a system lacks one, the answer is nil and a sentence.
 *
 * After Pectin 83945a2, MIT, which found the initialisers and the order of the lists.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_METAL_REFLECTION_H
#define DTV_METAL_REFLECTION_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "../air/air_reflect.h"

/* The two calls of libdtv-air.dylib this uses, which the caller has looked up. */
struct dtv_reflection_calls {
	struct air_reflection *(*read)(const void *bitcode, size_t size, const char *entry,
				       char *why, size_t why_size);
	void (*free)(struct air_reflection *reflection);
};

/* One function: its AIR (the driver's copy, for a specialised one) and its name. */
struct dtv_reflected_function {
	NSData *air;
	NSString *name;
};

/*
 * The reflection of a render pipeline, autoreleased. A pipeline without a fragment function has
 * fragment.air nil and an empty list; `descriptor` may be nil. nil and a sentence in `why` when a
 * function cannot be read or Metal lacks a class.
 */
id dtv_render_reflection(const struct dtv_reflection_calls *calls,
			 struct dtv_reflected_function vertex,
			 struct dtv_reflected_function fragment, MTLVertexDescriptor *descriptor,
			 char *why, size_t why_size);

/* And of a compute pipeline; `descriptor` is its stageInputDescriptor, or nil. */
id dtv_compute_reflection(const struct dtv_reflection_calls *calls,
			  struct dtv_reflected_function kernel,
			  MTLStageInputOutputDescriptor *descriptor, char *why, size_t why_size);

#endif /* DTV_METAL_REFLECTION_H */
