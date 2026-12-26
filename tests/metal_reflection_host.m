/*
 * metal_reflection_host.m: the reflection this driver gives a pipeline, beside the one Apple's
 * own driver gives on this Mac for the same functions and the same descriptor.
 *
 * Built by tests/test_air_reflect.py. It includes DtvMetalDevice.m itself, for the driver's own
 * methods and their static functions; DtvMetalReflection.m is compiled apart, with the runtime's
 * three lookups renamed so that a class, a selector or an ivar can be missing.
 *
 *   metal_reflection_host FILE.metallib compare   both reflections of every pipeline, in full
 *   metal_reflection_host FILE.metallib driver    the device's methods, one by one
 *   metal_reflection_host FILE.metallib missing NAME   Metal without NAME: nil and one line
 *   metal_reflection_host FILE.metallib archive        MTLPipelineOptionFailOnBinaryArchiveMiss
 *   metal_reflection_host FILE.metallib archive-ws     ... as WindowServer (never misses)
 *   metal_reflection_host FILE.metallib functions      each function against Apple's own
 *       -[MTLFunction reflectionWithOptions:], for a library that is not ours (SceneKit's)
 *
 * TEST_AIR_LIBRARY names the compiler library.
 *
 * It must stay without a window, a layer or a connection to WindowServer: like
 * metal_queue_host.m it runs only in a sandbox that refuses WindowServer's services, and stops
 * at once anywhere else.
 *
 * SPDX-License-Identifier: MIT
 */

#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#import <Metal/Metal.h>
#import <objc/runtime.h>

/* ---- a compiler library older than the reflection, and Metal's lookups --------- */

static bool old_library;

static void *test_dlsym(void *handle, const char *name)
{
	if (old_library && strcmp(name, "rwa_module_reflect") == 0) {
		return NULL;
	}
	return dlsym(handle, name);
}

static const char *missing_name;

static bool is_missing(const char *name)
{
	return missing_name != NULL && strcmp(name, missing_name) == 0;
}

/* what DtvMetalReflection.m calls for the runtime's own (the -D of test_air_reflect.py) */
Class test_getClass(const char *name)
{
	return is_missing(name) ? Nil : objc_getClass(name);
}

Method test_getInstanceMethod(Class class, SEL selector)
{
	return is_missing(sel_getName(selector)) ? NULL : class_getInstanceMethod(class, selector);
}

Ivar test_getInstanceVariable(Class class, const char *name)
{
	return is_missing(name) ? NULL : class_getInstanceVariable(class, name);
}

#define dlsym test_dlsym
#define DTV_AIR_LIBRARY getenv("TEST_AIR_LIBRARY")
#include "DtvMetalDevice.m"
#undef dlsym

extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

static int checks, failures;

static void check(BOOL ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	checks++;
	failures += !ok;
}

/* the runtime's, declared nowhere for code without ARC */
extern id objc_initWeak(id *location, id object);
extern id objc_loadWeakRetained(id *location);
extern void objc_destroyWeak(id *location);

/* ---- every property of a reflection, as text ----------------------------------- */

static id ask(id object, const char *name)
{
	SEL selector = sel_getUid(name);

	return [object respondsToSelector:selector]
		   ? ((id(*)(id, SEL))objc_msgSend)(object, selector) : nil;
}

static void number(NSMutableString *out, id object, const char *name)
{
	SEL selector = sel_getUid(name);
	Method method = class_getInstanceMethod(object_getClass(object), selector);
	const char *type = method != NULL ? method_getTypeEncoding(method) : "?";
	NSUInteger value = 0;

	if (type[0] == 'B' || type[0] == 'c') {
		value = ((BOOL(*)(id, SEL))objc_msgSend)(object, selector);
	} else if (type[0] == 'Q' || type[0] == 'q') {
		value = ((NSUInteger(*)(id, SEL))objc_msgSend)(object, selector);
	} else {
		[out appendFormat:@" %s?", name];
		return;
	}
	[out appendFormat:@" %s %lu", name, value];
}

static void numbers(NSMutableString *out, id object, const char *const *names)
{
	for (unsigned i = 0; names[i] != NULL; i++) {
		number(out, object, names[i]);
	}
}

#define NUMBERS(...) (const char *const[]){__VA_ARGS__, NULL}
#define DEPTH 12

/* A type and all below it. `above` are the structs around it: Apple's pointer to one of them
 * leads back to it, ours says that it is a struct and stops. */
static void type_text(NSMutableString *out, id type, unsigned depth, NSArray *above)
{
	const char *class = object_getClassName(type);

	[out appendFormat:@"%*s%s", 2 * depth, "", class];
	if (strcmp(class, "MTLStructTypeInternal") == 0) {
		numbers(out, type, NUMBERS("dataType", "isIndirectArgumentBuffer"));
		[out appendFormat:@" %@\n", ask(type, "typeName")];
		above = [above arrayByAddingObject:type];
		for (id member in ask(type, "members")) {
			[out appendFormat:@"%*s%@", 2 * depth + 2, "", ask(member, "name")];
			numbers(out, member,
				NUMBERS("offset", "dataType", "argumentIndex", "pixelFormat", "aluType",
					"render_target", "raster_order_group"));
			[out appendString:@"\n"];
			for (NSString *kind in @[ @"structType", @"arrayType", @"pointerType",
						  @"textureReferenceType" ]) {
				if (ask(member, kind.UTF8String) != nil) {
					type_text(out, ask(member, kind.UTF8String), depth + 2, above);
				}
			}
			/* a program finds it by its name too */
			if ([[type memberByName:[member name]] offset] != [member offset]) {
				[out appendString:@" NOT BY NAME\n"];
			}
		}
		return;
	}
	if (strcmp(class, "MTLArrayTypeInternal") == 0) {
		numbers(out, type,
			NUMBERS("dataType", "elementType", "arrayLength", "stride", "argumentIndexStride",
				"pixelFormat", "aluType", "isIndirectArgumentBuffer"));
	} else if (strcmp(class, "MTLPointerTypeInternal") == 0) {
		numbers(out, type,
			NUMBERS("dataType", "elementType", "access", "alignment", "dataSize",
				"elementIsArgumentBuffer", "isConstantBuffer"));
	} else {
		numbers(out, type,
			NUMBERS("dataType", "textureDataType", "textureType", "access",
				"isDepthTexture"));
	}
	[out appendString:@"\n"];
	bool around = [type isKindOfClass:[MTLPointerType class]] &&
		      [type elementType] == MTLDataTypeStruct &&
		      ([type elementStructType] == nil ||
		       [above indexOfObjectIdenticalTo:[type elementStructType]] != NSNotFound);
	if (around) {
		[out appendFormat:@"%*sa struct around it\n", 2 * depth + 2, ""];
		return;
	}
	for (NSString *kind in @[ @"elementStructType", @"elementArrayType", @"elementPointerType",
				  @"elementTextureReferenceType" ]) {
		if (ask(type, kind.UTF8String) != nil && depth < DEPTH) {
			type_text(out, ask(type, kind.UTF8String), depth + 1, above);
		}
	}
}

static NSString *binding_text(id binding)
{
	NSMutableString *out = [NSMutableString string];
	const char *class = object_getClassName(binding);

	[out appendFormat:@"%s %@", class, [binding name]];
	numbers(out, binding, NUMBERS("type", "access", "index", "isUsed", "isActive", "isArgument",
				      "arrayLength", "isVertexDescriptorBuffer"));
	if (strcmp(class, "MTLBufferBindingInternal") == 0) {
		numbers(out, binding, NUMBERS("bufferAlignment", "bufferDataSize", "bufferDataType"));
		[out appendString:@"\n"];
		if (ask(binding, "bufferPointerType") != nil) {
			type_text(out, ask(binding, "bufferPointerType"), 1, @[]);
		}
		if (ask(binding, "bufferStructType") != nil) {
			type_text(out, ask(binding, "bufferStructType"), 1, @[]);
		}
	} else if (strcmp(class, "MTLThreadgroupMemoryBindingInternal") == 0) {
		numbers(out, binding, NUMBERS("threadgroupMemoryAlignment", "threadgroupMemoryDataSize",
					      "threadgroupMemoryDataType"));
		[out appendString:@"\n"];
		if (ask(binding, "threadgroupStructType") != nil) {
			type_text(out, ask(binding, "threadgroupStructType"), 1, @[]);
		}
	} else if (strcmp(class, "MTLTextureBindingInternal") == 0) {
		numbers(out, binding, NUMBERS("textureType", "textureDataType", "isDepthTexture"));
		[out appendString:@"\n"];
	} else {
		[out appendString:@"\n"];
	}
	return out;
}

static NSString *list_text(NSArray *list)
{
	NSMutableString *out = [NSMutableString stringWithFormat:@"%lu\n", [list count]];

	for (id binding in list) {
		[out appendString:binding_text(binding)];
	}
	return out;
}

/* -description, whose class names carry addresses */
static NSString *described(id reflection)
{
	return [[reflection description]
	    stringByReplacingOccurrencesOfString:@"0x[0-9a-f]+"
				      withString:@"ADDRESS"
					 options:NSRegularExpressionSearch
					   range:NSMakeRange(0, [reflection description].length)];
}

/* the first line that differs, ours after Apple's */
static BOOL same_text(NSString *apple, NSString *ours)
{
	if ([apple isEqualToString:ours]) {
		return YES;
	}
	NSArray *a = [apple componentsSeparatedByString:@"\n"], *o = [ours componentsSeparatedByString:@"\n"];

	for (NSUInteger i = 0; i < [a count] || i < [o count]; i++) {
		NSString *x = i < [a count] ? a[i] : @"(end)", *y = i < [o count] ? o[i] : @"(end)";

		if (![x isEqualToString:y]) {
			printf("  line %lu\n  Apple: %s\n  ours:  %s\n", i, x.UTF8String, y.UTF8String);
			return NO;
		}
	}
	return NO;
}

/* ---- the two reflections of one descriptor ------------------------------------- */

static struct dtv_reflection_calls calls;

static NSData *air_of(id<MTLFunction> function)
{
	return ask(function, "bitcodeData");
}

static struct dtv_reflected_function reflected(id<MTLFunction> function)
{
	return (struct dtv_reflected_function){air_of(function), [function name]};
}

static id<MTLFunction> named(id<MTLLibrary> library, NSString *name)
{
	id<MTLFunction> function = [[library newFunctionWithName:name] autorelease];

	if (function == nil) {
		printf("no function %s\n", name.UTF8String);
		exit(1);
	}
	return function;
}

static void compare_render(id<MTLDevice> apple, MTLRenderPipelineDescriptor *descriptor)
{
	NSError *error = nil;
	MTLRenderPipelineReflection *theirs = nil;
	char what[128], why[256] = "";
	id state = [[apple newRenderPipelineStateWithDescriptor:descriptor
							options:MTLPipelineOptionBindingInfo |
								MTLPipelineOptionBufferTypeInfo
						     reflection:&theirs
							  error:&error] autorelease];

	snprintf(what, sizeof(what), "%s + %s", descriptor.vertexFunction.name.UTF8String,
		 descriptor.fragmentFunction.name.UTF8String ?: "nothing");
	if (state == nil) {
		printf("%s: %s\n", what, error.localizedDescription.UTF8String);
		failures++;
		return;
	}
	MTLRenderPipelineReflection *ours =
	    dtv_render_reflection(&calls, reflected(descriptor.vertexFunction),
				  reflected(descriptor.fragmentFunction), descriptor.vertexDescriptor, why,
				  sizeof(why));
	if (ours == nil) {
		printf("%s: %s\n", what, why);
	}
	check(ours != nil && [ours class] == [theirs class] &&
		  same_text(list_text(theirs.vertexBindings), list_text(ours.vertexBindings)) &&
		  same_text(list_text(theirs.fragmentBindings), list_text(ours.fragmentBindings)),
	      what);
	/* the older names of the same lists, which SceneKit reads */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	check(same_text(list_text(theirs.vertexArguments), list_text(ours.vertexArguments)) &&
		  same_text(list_text(theirs.fragmentArguments), list_text(ours.fragmentArguments)),
	      "  ... and as arguments");
#pragma clang diagnostic pop
	check(same_text(described(theirs), described(ours)), "  ... and printed");
}

static void compare_compute(id<MTLDevice> apple, MTLComputePipelineDescriptor *descriptor, BOOL printed)
{
	NSError *error = nil;
	MTLComputePipelineReflection *theirs = nil;
	char why[256] = "";
	const char *what = descriptor.computeFunction.name.UTF8String;
	id state = [[apple newComputePipelineStateWithDescriptor:descriptor
							 options:MTLPipelineOptionBindingInfo |
								 MTLPipelineOptionBufferTypeInfo
						      reflection:&theirs
							   error:&error] autorelease];

	if (state == nil) {
		printf("%s: %s\n", what, error.localizedDescription.UTF8String);
		failures++;
		return;
	}
	MTLComputePipelineReflection *ours =
	    dtv_compute_reflection(&calls, reflected(descriptor.computeFunction),
				   descriptor.stageInputDescriptor, why, sizeof(why));
	if (ours == nil) {
		printf("%s: %s\n", what, why);
	}
	check(ours != nil && [ours class] == [theirs class] &&
		  same_text(list_text(theirs.bindings), list_text(ours.bindings)),
	      what);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	check(same_text(list_text(theirs.arguments), list_text(ours.arguments)),
	      "  ... and as arguments");
#pragma clang diagnostic pop
	if (printed) {
		check(same_text(described(theirs), described(ours)), "  ... and printed");
	}
}

static MTLRenderPipelineDescriptor *render(id<MTLFunction> vertex, id<MTLFunction> fragment)
{
	MTLRenderPipelineDescriptor *d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];

	d.vertexFunction = vertex;
	d.fragmentFunction = fragment;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	return d;
}

/* Attributes 0, 1 and 5 out of three buffers in no order, 1 and 5 out of one of them */
static MTLVertexDescriptor *corners(void)
{
	MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];

	v.attributes[0].format = MTLVertexFormatFloat3;
	v.attributes[0].bufferIndex = 20;
	v.attributes[1].format = MTLVertexFormatFloat2;
	v.attributes[1].bufferIndex = 11;
	v.attributes[5].format = MTLVertexFormatFloat4;
	v.attributes[5].bufferIndex = 11;
	v.attributes[5].offset = 16;
	/* an attribute no function here declares */
	v.attributes[9].format = MTLVertexFormatFloat;
	v.attributes[9].bufferIndex = 30;
	v.layouts[20].stride = 12;
	v.layouts[11].stride = 32;
	v.layouts[30].stride = 4;
	return v;
}

static void compare(id<MTLLibrary> library)
{
	id<MTLDevice> apple = library.device;
	id<MTLFunction> flat = named(library, @"flat_fragment");

	for (NSString *name in @[ @"meshes", @"plain_vertex" ]) {
		MTLRenderPipelineDescriptor *d = render(named(library, name), named(library, @"textures"));

		d.vertexDescriptor = [name isEqualToString:@"meshes"] ? corners() : nil;
		compare_render(apple, d);
	}
	/* a descriptor the function has no use for is listed all the same */
	MTLRenderPipelineDescriptor *d = render(named(library, @"plain_vertex"), flat);
	d.vertexDescriptor = corners();
	compare_render(apple, d);
	/* a stride set at the draw */
	d = render(named(library, @"partly"), flat);
	d.vertexDescriptor = corners();
	d.vertexDescriptor.layouts[11].stride = MTLBufferLayoutStrideDynamic;
	compare_render(apple, d);
	/* no fragment function */
	d = render(named(library, @"partly"), nil);
	d.vertexDescriptor = corners();
	d.rasterizationEnabled = YES;
	compare_render(apple, d);

	for (NSString *name in @[ @"compute", @"odd_types", @"tables", @"argument_buffer", @"nodes",
				  @"small" ]) {
		MTLComputePipelineDescriptor *c = [[[MTLComputePipelineDescriptor alloc] init] autorelease];

		c.computeFunction = named(library, name);
		/* nodes has a struct that points at itself, which Apple prints as such */
		compare_compute(apple, c, ![name isEqualToString:@"nodes"]);
	}
	MTLComputePipelineDescriptor *c = [[[MTLComputePipelineDescriptor alloc] init] autorelease];
	c.computeFunction = named(library, @"staged");
	c.stageInputDescriptor = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
	c.stageInputDescriptor.attributes[0].format = MTLAttributeFormatFloat3;
	c.stageInputDescriptor.attributes[0].bufferIndex = 7;
	c.stageInputDescriptor.attributes[1].format = MTLAttributeFormatFloat2;
	c.stageInputDescriptor.attributes[1].bufferIndex = 3;
	c.stageInputDescriptor.layouts[7].stride = 12;
	c.stageInputDescriptor.layouts[7].stepFunction = MTLStepFunctionThreadPositionInGridX;
	c.stageInputDescriptor.layouts[3].stride = 8;
	c.stageInputDescriptor.layouts[3].stepFunction = MTLStepFunctionThreadPositionInGridX;
	compare_compute(apple, c, YES);
}

/* ---- a library's functions one by one ------------------------------------------ */

/* Apple's function reflection and its pipelines' differ in two things, and ours is a pipeline's:
 * the stride of an array of handles, and the pixel format of a member that points at pixels.
 * An imageblock, which no application binds, is not in ours. */
static NSString *function_text(NSArray *list)
{
	NSMutableArray *kept = [NSMutableArray array];

	for (id binding in list) {
		if (strncmp(object_getClassName(binding), "MTLImageBlock", 13) != 0) {
			[kept addObject:binding];
		}
	}
	NSString *text = list_text(kept);
	for (NSString *pattern in @[ @" stride [0-9]+", @"(?<= dataType 60 )argumentIndex.*" ]) {
		text = [text stringByReplacingOccurrencesOfString:pattern
						       withString:@""
							  options:NSRegularExpressionSearch
							    range:NSMakeRange(0, text.length)];
	}
	return text;
}

static void functions(id<MTLLibrary> library)
{
	unsigned compared = 0, skipped = 0, differ = 0;

	for (NSString *name in library.functionNames) {
		@autoreleasepool {
			id<MTLFunction> function = [[library newFunctionWithName:name] autorelease];
			SEL reflect = sel_getUid("reflectionWithOptions:");

			/* one that takes constants has no reflection before it is given them, a
			 * library can hold machine code alone, and the other types are no function
			 * of a pipeline's descriptor */
			if (function == nil || [function.functionConstantsDictionary count] != 0 ||
			    function.functionType > MTLFunctionTypeKernel || [air_of(function) length] == 0 ||
			    ![function respondsToSelector:reflect]) {
				skipped++;
				continue;
			}
			id theirs = ((id(*)(id, SEL, NSUInteger))objc_msgSend)(function, reflect, 3);
			char why[256] = "";
			NSArray *ours = nil;

			if (function.functionType == MTLFunctionTypeKernel) {
				ours = [dtv_compute_reflection(&calls, reflected(function), nil, why,
							       sizeof(why)) bindings];
			} else {
				/* read as the vertex function whatever it is: the lists are alike */
				ours = [dtv_render_reflection(&calls, reflected(function),
							      (struct dtv_reflected_function){0}, nil, why,
							      sizeof(why)) vertexBindings];
			}
			compared++;
			if (ours == nil ||
			    !same_text(function_text(ask(theirs, "bindings")), function_text(ours))) {
				printf("  in %s %s\n", name.UTF8String, why);
				differ++;
			}
		}
	}
	printf("functions: %u compared, %u skipped, %u differ\n", compared, skipped, differ);
	check(compared != 0 && differ == 0, "every function reads as Apple reads it");
}

/* ---- the device's own methods -------------------------------------------------- */

static id marker;   /* what stands for GLCoreIR's reflection */

@interface DtvMetalDevice (Test)
- (id)testRender:(id)descriptor error:(NSError **)error;
@end

@implementation DtvMetalDevice (Test)
/* -newRenderPipelineStateWithDescriptor:error: of a pipeline OpenGL makes, once exchanged */
- (id)testRender:(id)descriptor error:(NSError **)error
{
	id state = [self testRender:descriptor error:error];

	if (marker != nil) {
		objc_setAssociatedObject(state, &rw_key_glcoreir, marker, OBJC_ASSOCIATION_RETAIN);
	}
	return state;
}
@end

static BOOL names_are(NSArray *list, NSString *names)
{
	return [[[list valueForKey:@"name"] componentsJoinedByString:@" "] isEqualToString:names];
}

static void check_device(id<MTLDevice> device, id<MTLLibrary> library)
{
	NSError *error = nil;
	MTLRenderPipelineDescriptor *d =
	    render(named(library, @"partly"), named(library, @"flat_fragment"));
	d.vertexDescriptor = corners();
	NSString *vertex = @"vertexBuffer.0 vertexBuffer.1 vertexBuffer.2 m", *fragment = @"leaves";
	__block id reflection = nil;
	__block int called = 0;
	__block BOOL right = NO;
	id state;

	for (NSUInteger options = 0; options < 8; options++) {
		char what[96];

		reflection = d;   /* something that has to go */
		state = [device newRenderPipelineStateWithDescriptor:d
							     options:options
							  reflection:&reflection
							       error:&error];
		if (state == nil) {
			printf("%s\n", error.localizedDescription.UTF8String);
		}
		snprintf(what, sizeof(what), "render, options %lu", options);
		check(state != nil &&
			  ((options & 7) != 0 ? names_are([reflection vertexBindings], vertex) &&
						    names_are([reflection fragmentBindings], fragment)
					      : reflection == nil),
		      what);
		[state release];
	}
	state = [device newRenderPipelineStateWithDescriptor:d options:3 reflection:NULL error:&error];
	check(state != nil, "render, nowhere to put it");
	[state release];
	for (NSUInteger options = 0; options < 2; options++) {
		called = 0;
		[device newRenderPipelineStateWithDescriptor:d
						     options:options
					   completionHandler:^(id<MTLRenderPipelineState> made,
							       MTLRenderPipelineReflection *r, NSError *e) {
						   called++;
						   right = made != nil && e == nil &&
							   (options ? names_are(r.vertexBindings, vertex)
								    : r == nil);
					   }];
		check(called == 1 && right,
		      options ? "render, asynchronous" : "render, asynchronous, not asked for");
	}
	/* It belongs to the pool it was made in, and to nobody else; and so does all below it, down
	 * to the array in the struct of the fragment function's one buffer. */
	id kept = nil, parts[5] = { nil };
	BOOL there = YES, gone = YES;
	@autoreleasepool {
		state = [device newRenderPipelineStateWithDescriptor:d
							     options:1
							  reflection:&reflection
							       error:&error];
		kept = [reflection retain];
		[state release];
		id<MTLBufferBinding> leaves = (id)[reflection fragmentBindings][0];
		MTLStructMember *p = [leaves.bufferStructType memberByName:@"p"];
		id all[] = { [reflection vertexBindings][0], leaves, leaves.bufferStructType, p,
			     p.arrayType };
		for (unsigned i = 0; i < 5; i++) {
			there = there && all[i] != nil;
			objc_initWeak(&parts[i], all[i]);
		}
	}
	@autoreleasepool {
		check(there && [kept retainCount] == 1 &&
			  names_are([kept vertexBindings], vertex) &&
			  [ask([kept fragmentBindings][0], "bufferStructType") members].count == 2,
		      "render, autoreleased");
	}
	[kept release];
	for (unsigned i = 0; i < 5; i++) {
		id left = objc_loadWeakRetained(&parts[i]);

		gone = gone && left == nil;
		[left release];
		objc_destroyWeak(&parts[i]);
	}
	check(gone, "render, and nothing of it stays");

	/* a pipeline OpenGL made keeps the object its renderer reads, whatever is asked */
	method_exchangeImplementations(
	    class_getInstanceMethod([DtvMetalDevice class],
				    @selector(newRenderPipelineStateWithDescriptor:error:)),
	    class_getInstanceMethod([DtvMetalDevice class], @selector(testRender:error:)));
	marker = [[[NSObject alloc] init] autorelease];
	for (NSUInteger options = 0; options < 4; options += 3) {
		state = [device newRenderPipelineStateWithDescriptor:d
							     options:options
							  reflection:&reflection
							       error:&error];
		check(state != nil && reflection == marker, "render, of OpenGL");
		[state release];
	}
	marker = nil;

	/* a pipeline that is refused has none */
	reflection = d;
	state = [device newRenderPipelineStateWithDescriptor:[[[MTLRenderPipelineDescriptor alloc] init]
								 autorelease]
						     options:3
						  reflection:&reflection
						       error:&error];
	check(state == nil && reflection == nil, "render, refused");

	/* compute: the function's two forms and the descriptor's two */
	id<MTLFunction> kernel = named(library, @"staged");
	MTLComputePipelineDescriptor *c = [[[MTLComputePipelineDescriptor alloc] init] autorelease];
	c.computeFunction = kernel;
	c.stageInputDescriptor = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
	for (unsigned i = 0; i < 2; i++) {
		c.stageInputDescriptor.attributes[i].format =
		    i ? MTLAttributeFormatFloat2 : MTLAttributeFormatFloat3;
		c.stageInputDescriptor.attributes[i].bufferIndex = 4 + i;
		c.stageInputDescriptor.layouts[4 + i].stride = 16;
		c.stageInputDescriptor.layouts[4 + i].stepFunction = MTLStepFunctionThreadPositionInGridX;
	}
	for (NSUInteger options = 0; options < 2; options++) {
		reflection = d;
		state = [device newComputePipelineStateWithDescriptor:c
							      options:options
							   reflection:&reflection
								error:&error];
		check(state != nil && (options ? names_are([reflection bindings],
							   @"stageInBuffer.0 stageInBuffer.1 o")
					       : reflection == nil),
		      options ? "compute, a descriptor" : "compute, a descriptor, not asked for");
		[state release];
		reflection = d;
		state = [device newComputePipelineStateWithFunction:named(library, @"small")
							    options:options
							 reflection:&reflection
							      error:&error];
		check(state != nil && (options ? names_are([reflection bindings], @"us v tu tb tc")
					       : reflection == nil),
		      options ? "compute, a function" : "compute, a function, not asked for");
		[state release];
	}
	called = 0;
	[device newComputePipelineStateWithDescriptor:c
					      options:2
				    completionHandler:^(id<MTLComputePipelineState> made,
							MTLComputePipelineReflection *r, NSError *e) {
					    called++;
					    right = made != nil && e == nil && r.bindings.count == 3;
				    }];
	check(called == 1 && right, "compute, a descriptor, asynchronous");
	called = 0;
	[device newComputePipelineStateWithFunction:named(library, @"small")
					    options:1
				  completionHandler:^(id<MTLComputePipelineState> made,
						      MTLComputePipelineReflection *r, NSError *e) {
					  called++;
					  right = made != nil && e == nil && r.bindings.count == 5;
				  }];
	check(called == 1 && right, "compute, a function, asynchronous");

	/* a specialised function: an argument whose constant is false does not exist, and an index
	 * can be computed from a constant */
	for (unsigned on = 0; on < 2; on++) {
		MTLFunctionConstantValues *values = [[[MTLFunctionConstantValues alloc] init] autorelease];
		bool first = on;
		uint32_t place = 2 + on;

		[values setConstantValue:&first type:MTLDataTypeBool atIndex:0];
		[values setConstantValue:&place type:MTLDataTypeUInt atIndex:1];
		id<MTLFunction> special = [[library newFunctionWithName:@"special"
							 constantValues:values
								  error:&error] autorelease];
		state = [device newComputePipelineStateWithFunction:special
							    options:1
							 reflection:&reflection
							      error:&error];
		if (state == nil) {
			printf("special: %s\n", error.localizedDescription.UTF8String);
		}
		check(state != nil && names_are([reflection bindings], on ? @"o a t" : @"o b t") &&
			  [[[reflection bindings] lastObject] index] == place,
		      on ? "compute, a constant true" : "compute, a constant false");
		[state release];
	}
}

static void check_archives(id<MTLDevice> device, id<MTLLibrary> library, BOOL compositor)
{
	NSError *error = nil;
	const MTLPipelineOption fail = MTLPipelineOptionFailOnBinaryArchiveMiss;
	MTLRenderPipelineDescriptor *rd =
	    render(named(library, @"partly"), named(library, @"flat_fragment"));
	rd.vertexDescriptor = corners();
	MTLComputePipelineDescriptor *cd = [[[MTLComputePipelineDescriptor alloc] init] autorelease];
	cd.computeFunction = named(library, @"small");

	/* DtvMetalBinaryArchive basic contract: device, label, serializeToURL */
	MTLBinaryArchiveDescriptor *bd = [[[MTLBinaryArchiveDescriptor alloc] init] autorelease];
	id<MTLBinaryArchive> empty = [device newBinaryArchiveWithDescriptor:bd error:&error];
	BOOL basic = empty != nil && error == nil && empty.device == device &&
		     strcmp(object_getClassName(empty), "DtvMetalBinaryArchive") == 0;
	empty.label = @"probe-archive";
	basic = basic && [empty.label isEqualToString:@"probe-archive"];
	NSError *ser_err = nil;
	basic = basic &&
		[empty serializeToURL:[NSURL fileURLWithPath:@"/dev/null"] error:&ser_err] &&
		ser_err == nil;
	check(basic, "newBinaryArchiveWithDescriptor: returns a DtvMetalBinaryArchive");

	/* without binaryArchives, FailOnBinaryArchiveMiss builds as usual and returns reflection */
	for (int empty_arr = 0; empty_arr < 2; empty_arr++) {
		rd.binaryArchives = empty_arr ? @[] : nil;
		cd.binaryArchives = empty_arr ? @[] : nil;
		MTLRenderPipelineReflection *rr = nil;
		MTLComputePipelineReflection *cr = nil;
		NSError *re = nil, *ce = nil;
		id rs = [device newRenderPipelineStateWithDescriptor:rd
							     options:fail
							  reflection:&rr
							       error:&re];
		id cs = [device newComputePipelineStateWithDescriptor:cd
							      options:fail
							   reflection:&cr
								error:&ce];
		__block BOOL r_async = NO, c_async = NO;
		[device newRenderPipelineStateWithDescriptor:rd
						     options:fail
					   completionHandler:^(id<MTLRenderPipelineState> s,
							       MTLRenderPipelineReflection *r,
							       NSError *e) {
					     r_async = s != nil && r != nil && e == nil;
					   }];
		[device newComputePipelineStateWithDescriptor:cd
						      options:fail
					    completionHandler:^(id<MTLComputePipelineState> s,
								MTLComputePipelineReflection *r,
								NSError *e) {
					      c_async = s != nil && r != nil && e == nil;
					    }];
		check(rs != nil && rr != nil && re == nil && cs != nil && cr != nil && ce == nil &&
			  r_async && c_async,
		      empty_arr ? "empty binaryArchives array builds with reflection"
				: "nil binaryArchives builds with reflection");
		[rs release];
		[cs release];
	}

	/* compute function with FailOnBinaryArchiveMiss returns reflection too */
	{
		MTLComputePipelineReflection *cr = nil;
		NSError *ce = nil;
		id cs = [device newComputePipelineStateWithFunction:named(library, @"small")
							    options:fail
							 reflection:&cr
							      error:&ce];
		__block BOOL c_async = NO;
		[device newComputePipelineStateWithFunction:named(library, @"small")
						    options:fail
					  completionHandler:^(id<MTLComputePipelineState> s,
							      MTLComputePipelineReflection *r,
							      NSError *e) {
					    c_async = s != nil && r != nil && e == nil;
					  }];
		check(cs != nil && cr != nil && ce == nil && c_async,
		      "compute function with FailOnBinaryArchiveMiss returns reflection");
		[cs release];
	}

	/* empty archive: misses with FailOnBinaryArchiveMiss (unless WindowServer), succeeds with 0 */
	{
		rd.binaryArchives = @[ empty ];
		cd.binaryArchives = @[ empty ];
		MTLRenderPipelineReflection *rr = (id)rd;
		MTLComputePipelineReflection *cr = (id)cd;
		NSError *re = nil, *ce = nil;
		id rs = [device newRenderPipelineStateWithDescriptor:rd
							     options:fail
							  reflection:&rr
							       error:&re];
		id cs = [device newComputePipelineStateWithDescriptor:cd
							      options:fail
							   reflection:&cr
								error:&ce];
		__block BOOL r_async_made = NO, r_async_ok = NO;
		__block BOOL c_async_made = NO, c_async_ok = NO;
		[device newRenderPipelineStateWithDescriptor:rd
						     options:fail
					   completionHandler:^(id<MTLRenderPipelineState> s,
							       MTLRenderPipelineReflection *r,
							       NSError *e) {
					     r_async_made = s != nil;
					     r_async_ok = (s != nil) == (e == nil) &&
							  (s != nil) == (r != nil);
					   }];
		[device newComputePipelineStateWithDescriptor:cd
						      options:fail
					    completionHandler:^(id<MTLComputePipelineState> s,
								MTLComputePipelineReflection *r,
								NSError *e) {
					      c_async_made = s != nil;
					      c_async_ok = (s != nil) == (e == nil) &&
							   (s != nil) == (r != nil);
					    }];
		if (compositor) {
			check(rs != nil && rr != nil && re == nil && r_async_made && r_async_ok &&
				  cs != nil && cr != nil && ce == nil && c_async_made && c_async_ok,
			      "WindowServer gets pipelines even with an empty archive");
		} else {
			check(rs == nil && rr == nil && re != nil && !r_async_made && r_async_ok &&
				  cs == nil && cr == nil && ce != nil && !c_async_made &&
				  c_async_ok,
			      "empty archive with FailOnBinaryArchiveMiss returns nil, nil "
			      "reflection, and error");
		}
		[rs release];
		[cs release];

		/* options = 0 ignores empty archive and builds normally */
		re = nil;
		ce = nil;
		rs = [device newRenderPipelineStateWithDescriptor:rd
							  options:0
						       reflection:NULL
							    error:&re];
		cs = [device newComputePipelineStateWithDescriptor:cd
							   options:0
							reflection:NULL
							     error:&ce];
		check(rs != nil && re == nil && cs != nil && ce == nil,
		      "empty archive with options 0 builds normally");
		[rs release];
		[cs release];
	}

	/* tile and mesh descriptors with empty archive and FailOnBinaryArchiveMiss fail cleanly */
	{
		MTLTileRenderPipelineDescriptor *td =
		    [[[MTLTileRenderPipelineDescriptor alloc] init] autorelease];
		td.binaryArchives = @[ empty ];
		MTLRenderPipelineReflection *tr = (id)rd;
		NSError *te = nil;
		id ts = [device newRenderPipelineStateWithTileDescriptor:td
								 options:fail
							      reflection:&tr
								   error:&te];
		__block BOOL t_async = NO;
		[device newRenderPipelineStateWithTileDescriptor:td
							 options:fail
					       completionHandler:^(id<MTLRenderPipelineState> s,
								   MTLRenderPipelineReflection *r,
								   NSError *e) {
						 t_async = s == nil && r == nil && e != nil;
					       }];
		MTLMeshRenderPipelineDescriptor *md =
		    [[[MTLMeshRenderPipelineDescriptor alloc] init] autorelease];
		md.binaryArchives = @[ empty ];
		MTLRenderPipelineReflection *mr = (id)rd;
		NSError *me = nil;
		id ms = [device newRenderPipelineStateWithMeshDescriptor:md
								 options:fail
							      reflection:&mr
								   error:&me];
		__block BOOL m_async = NO;
		[device newRenderPipelineStateWithMeshDescriptor:md
							 options:fail
					       completionHandler:^(id<MTLRenderPipelineState> s,
								   MTLRenderPipelineReflection *r,
								   NSError *e) {
						 m_async = s == nil && r == nil && e != nil;
					       }];
		check(ts == nil && tr == nil && te != nil && t_async && ms == nil && mr == nil &&
			  me != nil && m_async,
		      "tile and mesh forms with FailOnBinaryArchiveMiss fail cleanly");
		[ts release];
		[ms release];
	}

	/* each of the four add* methods marks an archive filled and lets pipelines build */
	for (int kind = 0; kind < 4; kind++) {
		id<MTLBinaryArchive> filled =
		    [device newBinaryArchiveWithDescriptor:bd error:&error];
		NSError *ae = nil;
		BOOL added = NO;

		if (kind == 0) {
			added = [filled addRenderPipelineFunctionsWithDescriptor:rd error:&ae];
		} else if (kind == 1) {
			added = [filled addComputePipelineFunctionsWithDescriptor:cd error:&ae];
		} else if (kind == 2) {
			MTLTileRenderPipelineDescriptor *td =
			    [[[MTLTileRenderPipelineDescriptor alloc] init] autorelease];
			added = [filled addTileRenderPipelineFunctionsWithDescriptor:td error:&ae];
		} else {
			MTLFunctionDescriptor *fd =
			    [[[MTLFunctionDescriptor alloc] init] autorelease];
			fd.name = @"small";
			added = [filled addFunctionWithDescriptor:fd library:library error:&ae];
		}
		rd.binaryArchives = @[ empty, filled ];
		cd.binaryArchives = @[ empty, filled ];
		MTLRenderPipelineReflection *rr = nil;
		MTLComputePipelineReflection *cr = nil;
		NSError *re = nil, *ce = nil;
		id rs = [device newRenderPipelineStateWithDescriptor:rd
							     options:fail
							  reflection:&rr
							       error:&re];
		id cs = [device newComputePipelineStateWithDescriptor:cd
							      options:fail
							   reflection:&cr
								error:&ce];
		__block BOOL r_async = NO, c_async = NO;
		[device newRenderPipelineStateWithDescriptor:rd
						     options:fail
					   completionHandler:^(id<MTLRenderPipelineState> s,
							       MTLRenderPipelineReflection *r,
							       NSError *e) {
					     r_async = s != nil && r != nil && e == nil;
					   }];
		[device newComputePipelineStateWithDescriptor:cd
						      options:fail
					    completionHandler:^(id<MTLComputePipelineState> s,
								MTLComputePipelineReflection *r,
								NSError *e) {
					      c_async = s != nil && r != nil && e == nil;
					    }];
		check(added && ae == nil && rs != nil && rr != nil && re == nil && cs != nil &&
			  cr != nil && ce == nil && r_async && c_async,
		      "filled archive builds render and compute pipelines with reflection");
		[rs release];
		[cs release];
		[filled release];
	}
	[empty release];
}

int main(int argc, char **argv)
{
	static const char *const services[] = {
	    "com.apple.windowserver.active", "com.apple.windowserver", "com.apple.CARenderServer"};

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		if (sandbox_check(getpid(), "mach-lookup", GLOBAL_NAME_QUIETLY, services[i]) != 1) {
			printf("%s can be reached: nothing is run\n", services[i]);
			return 4;
		}
	}
	if (argc < 3) {
		return 2;
	}
	missing_name = argc > 3 ? argv[3] : NULL;
	old_library = is_missing("rwa_module_reflect");
	BOOL archive_ws = strcmp(argv[2], "archive-ws") == 0;
	if (archive_ws) {
		setprogname("WindowServer");
	}
	@autoreleasepool {
		NSError *error = nil;
		NSURL *url = [NSURL fileURLWithPath:@(argv[1])];
		bool ours = strcmp(argv[2], "driver") == 0 || strcmp(argv[2], "missing") == 0 ||
			    strcmp(argv[2], "archive") == 0 || archive_ws;
		id<MTLDevice> device =
		    ours ? (id<MTLDevice>)[[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL]
			 : MTLCreateSystemDefaultDevice();
		id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];

		if (library == nil) {
			printf("no library: %s\n", error.localizedDescription.UTF8String);
			return 1;
		}
		void *handle = dlopen(getenv("TEST_AIR_LIBRARY"), RTLD_NOW);

		*(void **)&calls.read = dlsym(handle, "rwa_module_reflect");
		*(void **)&calls.free = dlsym(handle, "rwa_reflection_free");
		if (calls.read == NULL || calls.free == NULL) {
			printf("no rwa_module_reflect\n");
			return 1;
		}
		if (strcmp(argv[2], "compare") == 0) {
			compare(library);
		} else if (strcmp(argv[2], "functions") == 0) {
			functions(library);
		} else if (strcmp(argv[2], "driver") == 0) {
			check_device(device, library);
		} else if (strcmp(argv[2], "archive") == 0 || archive_ws) {
			check_archives(device, library, archive_ws);
		} else if (strcmp(argv[2], "missing") == 0) {
			MTLRenderPipelineDescriptor *d =
			    render(named(library, @"partly"), named(library, @"flat_fragment"));
			id reflection = d;

			d.vertexDescriptor = corners();
			for (unsigned i = 0; i < 2; i++) {   /* the second says nothing more */
				id state = [device newRenderPipelineStateWithDescriptor:d
										options:3
									     reflection:&reflection
										  error:&error];
				check(state != nil && reflection == nil, "a pipeline without a reflection");
				[state release];
			}
		} else {
			return 2;
		}
	}
	printf("%d checks, %d failed\n", checks, failures);
	return failures != 0;
}
