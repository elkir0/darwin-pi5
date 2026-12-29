/*
 * metal_device_host.m: the Metal plug-in's device answers, render pipelines and surface holds,
 * driven through DtvMetalDevice.m itself over libdtv-air.dylib (Mesa's v3d driver and the fake
 * kernel, as tests/metal_queue_host.m does).
 *
 * Built by tests/test_metal_device.py. It includes DtvMetalDevice.m itself, makes its device
 * without the system's discovery and asks it the three things the plug-in's own tests cannot
 * reach from outside: the memory sizes it answers, what it hands the compiler library for a
 * render pipeline, and when it takes an IOSurface's use count up and down.
 *
 *   metal_device_host FILE.metallib memory     the device's memory answers
 *   metal_device_host FILE.metallib pipeline   what a pipeline's creation hands the library
 *   metal_device_host FILE.metallib surfaces   when a surface's use count moves
 *   metal_device_host FILE.metallib compute    a compute pipeline is made and no draw waits
 *   metal_device_host FILE.metallib sampler    a sampler's border colour reaches the library
 *   metal_device_host FILE.metallib heap       a heap gives again what was made aliasable
 *   metal_device_host FILE.metallib levels     a picture over a program's memory has its mipmaps
 *   metal_device_host FILE.metallib keeps      an encoder keeps what it is given until it ends
 *
 * TEST_BOOT_ARGS stands for kern.bootargs and TEST_MEMSIZE for hw.memsize (bytes), both read
 * through the interposed sysctlbyname; TEST_AIR_LIBRARY names the compiler library.
 *
 * It must stay without a window, a layer or a connection to WindowServer: like
 * metal_queue_host.m it runs only in a sandbox that refuses WindowServer's services, and stops
 * at once anywhere else.
 *
 * SPDX-License-Identifier: MIT
 */

#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#include "air_metal.h" /* struct rwa_render_shape, for what the pipeline hands over */

/* ---- the machine's answers, as the test means them ----------------------------- */

static int test_sysctlbyname(const char *name, void *old, size_t *size, void *new, size_t new_size)
{
	if (strcmp(name, "kern.bootargs") == 0) {
		const char *args = getenv("TEST_BOOT_ARGS");

		*size = strlcpy(old, args != NULL ? args : "", *size) + 1;
		return 0;
	}
	if (strcmp(name, "hw.memsize") == 0 && getenv("TEST_MEMSIZE") != NULL) {
		*(uint64_t *)old = strtoull(getenv("TEST_MEMSIZE"), NULL, 10);
		*size = sizeof(uint64_t);
		return 0;
	}
	return sysctlbyname(name, old, size, new, new_size);
}

/* ---- what a render pipeline's creation hands the compiler library --------------- */

static unsigned render_creates;
static struct rwa_render_shape captured_shape;
static char captured_fragment[64], captured_vertex[64];
static struct rwa_render *(*real_render_create)(struct rwa_device *, const void *, size_t,
						const char *, const void *, size_t, const char *,
						const struct rwa_render_shape *,
						struct rwa_render_info *, char *, size_t);

static struct rwa_render *
watched_render_create(struct rwa_device *device, const void *vertex_bitcode, size_t vertex_size,
		      const char *vertex_entry, const void *fragment_bitcode, size_t fragment_size,
		      const char *fragment_entry, const struct rwa_render_shape *shape,
		      struct rwa_render_info *info, char *why, size_t why_size)
{
	render_creates++;
	captured_shape = *shape;
	strlcpy(captured_fragment, fragment_entry != NULL ? fragment_entry : "",
		sizeof(captured_fragment));
	strlcpy(captured_vertex, vertex_entry != NULL ? vertex_entry : "", sizeof(captured_vertex));
	return real_render_create(device, vertex_bitcode, vertex_size, vertex_entry,
				  fragment_bitcode, fragment_size, fragment_entry, shape, info, why,
				  why_size);
}

/*
 * A compute pipeline that is being made, stopped in the library until the test has used the
 * context from another thread -- or for two seconds, if it could not.
 */
static dispatch_semaphore_t compute_inside, compute_go;
static bool compute_gate, compute_gave_up;
static struct rwa_compute *(*real_compute_create)(struct rwa_device *, const void *, size_t,
						  const char *, struct rwa_compute_info *, char *,
						  size_t);

static struct rwa_compute *watched_compute_create(struct rwa_device *mesa_device,
						  const void *bitcode, size_t size,
						  const char *entry, struct rwa_compute_info *info,
						  char *why, size_t why_size)
{
	if (compute_gate) {
		dispatch_semaphore_signal(compute_inside);
		compute_gave_up = dispatch_semaphore_wait(
				      compute_go, dispatch_time(DISPATCH_TIME_NOW,
								2 * NSEC_PER_SEC)) != 0;
	}
	return real_compute_create(mesa_device, bitcode, size, entry, info, why, why_size);
}

static struct rwa_sampler_state captured_sampler;
static struct rwa_sampler *(*real_sampler_create)(struct rwa_device *,
						  const struct rwa_sampler_state *, char *, size_t);

static struct rwa_sampler *watched_sampler_create(struct rwa_device *mesa_device,
						  const struct rwa_sampler_state *state, char *why,
						  size_t why_size)
{
	captured_sampler = *state;
	return real_sampler_create(mesa_device, state, why, why_size);
}

static unsigned mipmaps_made;
static int (*real_generate_mipmaps)(struct rwa_texture *, char *, size_t);

static int watched_generate_mipmaps(struct rwa_texture *texture, char *why, size_t why_size)
{
	mipmaps_made++;
	return real_generate_mipmaps(texture, why, why_size);
}

static void *test_dlsym(void *handle, const char *name)
{
	if (strcmp(name, "rwa_texture_generate_mipmaps") == 0) {
		*(void **)&real_generate_mipmaps = dlsym(handle, name);
		return real_generate_mipmaps != NULL ? (void *)watched_generate_mipmaps : NULL;
	}
	if (strcmp(name, "rwa_sampler_create") == 0) {
		*(void **)&real_sampler_create = dlsym(handle, name);
		return real_sampler_create != NULL ? (void *)watched_sampler_create : NULL;
	}
	if (strcmp(name, "rwa_compute_create") == 0) {
		*(void **)&real_compute_create = dlsym(handle, name);
		return real_compute_create != NULL ? (void *)watched_compute_create : NULL;
	}
	if (strcmp(name, "rwa_render_create") == 0) {
		*(void **)&real_render_create = dlsym(handle, name);
		return real_render_create != NULL ? (void *)watched_render_create : NULL;
	}
	return dlsym(handle, name);
}

/* ---- the IOSurface use counts, counted ----------------------------------------- */

/*
 * Every call the plug-in makes is counted here, by the surface's ID, and the real call is made
 * too, so IOSurfaceIsInUse keeps answering what the kernel would say. The counts are what the
 * tests below read: when a surface goes in use and when it comes out.
 */
#define RW_TRACKED 64
static struct {
	uint32_t id;
	int count;
} tracked[RW_TRACKED];
static unsigned tracked_count;

static int *count_of(uint32_t id, BOOL create)
{
	for (unsigned i = 0; i < tracked_count; i++) {
		if (tracked[i].id == id) {
			return &tracked[i].count;
		}
	}
	if (!create || tracked_count == RW_TRACKED) {
		return NULL;
	}
	tracked[tracked_count].id = id;
	tracked[tracked_count].count = 0;
	return &tracked[tracked_count++].count;
}

static int use_count(IOSurfaceRef surface)
{
	int *count = count_of(IOSurfaceGetID(surface), NO);

	return count != NULL ? *count : 0;
}

static void test_increment_use(IOSurfaceRef surface)
{
	int *count = count_of(IOSurfaceGetID(surface), YES);

	if (count != NULL) {
		(*count)++;
	}
	IOSurfaceIncrementUseCount(surface);
}

static void test_decrement_use(IOSurfaceRef surface)
{
	int *count = count_of(IOSurfaceGetID(surface), NO);

	if (count != NULL) {
		(*count)--;
	}
	IOSurfaceDecrementUseCount(surface);
}

#define sysctlbyname test_sysctlbyname
#define dlsym test_dlsym
#define IOSurfaceIncrementUseCount test_increment_use
#define IOSurfaceDecrementUseCount test_decrement_use
#define DTV_AIR_LIBRARY getenv("TEST_AIR_LIBRARY")
#include "DtvMetalDevice.m"
#undef sysctlbyname
#undef dlsym
#undef IOSurfaceIncrementUseCount
#undef IOSurfaceDecrementUseCount

#include "fake_kernel.h"

extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

#define WIDTH 64u
#define HEIGHT 64u

static int checks, failures;
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> look;
static id<MTLRenderPipelineState> shade;
static struct {
	unsigned (*faults)(void);
	void (*fail)(unsigned);
} fake;

static void check(BOOL ok, const char *what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	checks++;
	failures += !ok;
}

static id<MTLComputePipelineState> kernel(id<MTLLibrary> library, NSString *name)
{
	NSError *error = nil;
	id<MTLFunction> function = [[library newFunctionWithName:name] autorelease];
	id<MTLComputePipelineState> state =
	    function != nil ? [device newComputePipelineStateWithFunction:function error:&error]
			    : nil;

	if (state == nil) {
		printf("%s: %s\n", name.UTF8String, error.localizedDescription.UTF8String);
		exit(1);
	}
	return state;
}

static id<MTLBuffer> buffer(uint8_t fill)
{
	id<MTLBuffer> b = [[device newBufferWithLength:4096 options:0] autorelease];

	memset(b.contents, fill, 4096);
	return b;
}

static IOSurfaceRef surface(void)
{
	NSDictionary *shape = @{
		@"IOSurfaceWidth" : @(WIDTH),
		@"IOSurfaceHeight" : @(HEIGHT),
		@"IOSurfaceBytesPerElement" : @4,
		@"IOSurfacePixelFormat" : @((uint32_t)'BGRA')
	};

	return IOSurfaceCreate((CFDictionaryRef)shape);
}

static id<MTLTexture> over(IOSurfaceRef s)
{
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];

	shape.usage =
	    MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	return [[device newTextureWithDescriptor:shape iosurface:s plane:0] autorelease];
}

/* what QuartzCore asks for a layer, and what anybody asks for a surface of his own */
static void check_drawable(void)
{
	IOSurfaceRef s = surface();
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];
	id<MTLTexture> of_a_layer;

	check(![(DtvMetalTexture *)over(s) isDrawable],
	      "a texture over somebody's surface is of no layer");
	check([over(s) usage] == (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
				  MTLTextureUsageRenderTarget),
	      "a usage that was asked for is answered as it was");
	shape.usage = MTLTextureUsageUnknown;
	[shape setIsDrawable:YES];
	of_a_layer = [[device newTextureWithDescriptor:shape iosurface:s plane:0] autorelease];
	check([(DtvMetalTexture *)of_a_layer isDrawable],
	      "the texture of a layer says so: Core Image draws upside down into another");
	check([of_a_layer usage] == 0x17,
	      "and with no usage asked for it may do anything: Core Image draws nothing into 0");
	CFRelease(s);
}

/* a kernel that reads the texture (look) */
static void encode_look(id<MTLCommandBuffer> work, id<MTLTexture> texture, id<MTLBuffer> out)
{
	id<MTLComputeCommandEncoder> to = [work computeCommandEncoder];

	[to setComputePipelineState:look];
	[to setTexture:texture atIndex:0];
	[to setBuffer:out offset:0 atIndex:0];
	[to dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[to endEncoding];
}

/* a pass that draws one strip into `into`, sampling `from` */
static void encode_draw(id<MTLCommandBuffer> work, id<MTLTexture> into, id<MTLTexture> from)
{
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	float color[4] = {1, 1, 1, 1};

	pass.colorAttachments[0].texture = into;
	pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> to = [work renderCommandEncoderWithDescriptor:pass];

	[to setRenderPipelineState:shade];
	[to setFragmentBytes:color length:sizeof(color) atIndex:0];
	[to setFragmentTexture:from atIndex:0];
	[to drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[to endEncoding];
}

static BOOL done(id<MTLCommandBuffer> work)
{
	[work waitUntilCompleted];
	return work.status == MTLCommandBufferStatusCompleted && work.error == nil;
}

/* ---- memory -------------------------------------------------------------------- */

/* The two answers are the plug-in's own methods, not MTLDevice's protocol, and its @interface
 * does not declare them: named here for the call. */
@protocol DtvMemoryAnswers
- (uint64_t)recommendedMaxWorkingSetSize;
- (uint64_t)sharedMemorySize;
@end

static void check_memory(void)
{
	id<DtvMemoryAnswers> answers = (id<DtvMemoryAnswers>)device;
	uint64_t recommended = [answers recommendedMaxWorkingSetSize];
	uint64_t shared = [answers sharedMemorySize];

	printf("memory %llu %llu %llu\n", (unsigned long long)recommended,
	       (unsigned long long)shared, (unsigned long long)[device maxBufferLength]);
	check(recommended == shared, "the two answers agree");
	check([device maxBufferLength] == 256ULL << 20, "maxBufferLength keeps its placeholder");
}

/* ---- pipeline ------------------------------------------------------------------ */

static BOOL masks_are(unsigned mask, unsigned blending)
{
	for (unsigned i = 0; i < 8; i++) {
		if (captured_shape.color_blend[i].write_mask != mask ||
		    captured_shape.color_blend[i].blending_enabled != blending) {
			return NO;
		}
	}
	return YES;
}

static void check_pipeline(id<MTLLibrary> library)
{
	NSError *error = nil;
	id<MTLFunction> corner = [[library newFunctionWithName:@"corner"] autorelease];
	id<MTLFunction> fragment = [[library newFunctionWithName:@"shade"] autorelease];

	/* no fragment function, with a colour attachment: Metal accepts it and nothing is
	 * written to the colour */
	MTLRenderPipelineDescriptor *d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];

	d.label = @"no-fragment-with-colour";
	d.vertexFunction = corner;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	unsigned before = render_creates;
	id<MTLRenderPipelineState> made = [device newRenderPipelineStateWithDescriptor:d
										 error:&error];
	check(made != nil,
	      "a pipeline with no fragment function but a colour attachment is accepted");
	check(render_creates == before + 1 && strcmp(captured_fragment, "rw_depth_fragment") == 0 &&
		  strcmp(captured_vertex, "corner") == 0,
	      "built on the stand-in fragment shader");
	check(masks_are(0, 0), "with every colour write mask off and blending off");
	check(captured_shape.color_count == 1 &&
		  captured_shape.color_format[0] == (unsigned)MTLPixelFormatBGRA8Unorm &&
		  captured_shape.color_blend_count == 8,
	      "and the attachment and its blend state still cross");
	[made release];

	/* no fragment function and no colour attachment: the depth-alone path it has had */
	d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	d.label = @"depth-alone";
	d.vertexFunction = corner;
	d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
	made = [device newRenderPipelineStateWithDescriptor:d error:&error];
	check(made != nil, "a pipeline that draws depth alone is still accepted");
	check(strcmp(captured_fragment, "rw_depth_fragment") == 0 && masks_are(0xf, 0),
	      "and keeps the write masks it is given, not forced off");
	check(captured_shape.depth_format == (unsigned)MTLPixelFormatDepth32Float &&
		  captured_shape.color_count == 0,
	      "with the depth format and no colour");
	[made release];

	/* neither function: refused, and the library is never asked */
	d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	d.label = @"no-functions";
	before = render_creates;
	made = [device newRenderPipelineStateWithDescriptor:d error:&error];
	check(made == nil && error != nil && render_creates == before,
	      "a descriptor with no vertex and no fragment function is refused");

	/* a normal pipeline: what the descriptor says crosses unchanged */
	d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	d.label = @"normal";
	d.vertexFunction = corner;
	d.fragmentFunction = fragment;
	d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	d.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
	d.colorAttachments[0].blendingEnabled = YES;
	d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
	d.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
	d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
	d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
	d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
	made = [device newRenderPipelineStateWithDescriptor:d error:&error];
	check(made != nil, "a pipeline with both functions is accepted");
	check(strcmp(captured_fragment, "shade") == 0 &&
		  captured_shape.color_blend[0].write_mask ==
		      (unsigned)(MTLColorWriteMaskRed | MTLColorWriteMaskBlue) &&
		  captured_shape.color_blend[0].blending_enabled == 1 &&
		  captured_shape.color_blend[0].source_rgb_blend_factor ==
		      (unsigned)MTLBlendFactorOne &&
		  captured_shape.color_blend[0].destination_rgb_blend_factor ==
		      (unsigned)MTLBlendFactorOneMinusSourceAlpha,
	      "and its write mask and blending cross unchanged");
	[made release];
}

/* ---- surfaces ----------------------------------------------------------------- */

static void check_surfaces(void)
{
	IOSurfaceRef s = surface(), t = surface(), u = surface();
	id<MTLTexture> a = over(s), b = over(t), c = over(u);
	id<MTLBuffer> out = buffer(0);
	__block int at_handler_s = -1, at_handler_t = -1;

	/* recorded, not yet committed: what is sampled is already in use */
	id<MTLCommandBuffer> work = [queue commandBuffer];

	encode_look(work, a, out);
	check(use_count(s) == 1,
	      "a sampled surface is in use from the recording, before the commit");
	encode_look(work, a, out);
	check(use_count(s) == 1, "and once, however many of the buffer's works name it");
	encode_draw(work, b, a);
	check(use_count(t) == 1 && use_count(s) == 1,
	      "what is drawn into is held too, and the sampled one still once");
	dispatch_semaphore_t handed = dispatch_semaphore_create(0);

	[work addCompletedHandler:^(id<MTLCommandBuffer> of) {
	  (void)of;
	  at_handler_s = use_count(s);
	  at_handler_t = use_count(t);
	  dispatch_semaphore_signal(handed);
	}];
	[work commit];
	check(done(work), "the buffer ends");
	check(dispatch_semaphore_wait(handed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
		  0,
	      "and its completed handler runs");
	check(at_handler_s == 0 && at_handler_t == 0,
	      "the counts are given back before the completed handlers run");
	check(use_count(s) == 0 && use_count(t) == 0 && !IOSurfaceIsInUse(s) &&
		  !IOSurfaceIsInUse(t),
	      "and stay given back");
	dispatch_release(handed);

	/* a blit between two surfaces: both ends held from the recording */
	work = [queue commandBuffer];
	id<MTLBlitCommandEncoder> blit = [work blitCommandEncoder];

	[blit copyFromTexture:a toTexture:c];
	[blit endEncoding];
	check(use_count(s) == 1 && use_count(u) == 1,
	      "a blit holds both of its surfaces from the recording");
	[work commit];
	check(done(work) && use_count(s) == 0 && use_count(u) == 0,
	      "and gives them back when it ends");

	/* a buffer dropped without ever being committed */
	@autoreleasepool {
		id<MTLCommandBuffer> dropped = [queue commandBuffer];

		encode_look(dropped, a, out);
		check(use_count(s) == 1, "a buffer never committed still holds its surface");
	}
	check(use_count(s) == 0, "and gives it back when it is dropped");

	/* a buffer whose job fails */
	fake.fail(1);
	work = [queue commandBuffer];
	encode_look(work, a, out);
	__block int at_bad = -1;
	handed = dispatch_semaphore_create(0);
	[work addCompletedHandler:^(id<MTLCommandBuffer> of) {
	  (void)of;
	  at_bad = use_count(s);
	  dispatch_semaphore_signal(handed);
	}];
	[work commit];
	[work waitUntilCompleted];
	check(work.status == MTLCommandBufferStatusError && work.error != nil,
	      "the failed job is the buffer's error");
	check(dispatch_semaphore_wait(handed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
		  0,
	      "and its completed handler runs all the same");
	check(at_bad == 0 && use_count(s) == 0,
	      "the surface is given back before the handlers of a failed buffer run");
	dispatch_release(handed);

	CFRelease(s);
	CFRelease(t);
	CFRelease(u);
}

/* ---- a compute pipeline is made while another thread uses the context ------------- */

static void check_compute(id<MTLLibrary> library)
{
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
							       width:8
							      height:8
							   mipmapped:NO];
	id<MTLTexture> texture = [[device newTextureWithDescriptor:shape] autorelease];
	uint8_t wrote[8 * 8 * 4], read[8 * 8 * 4] = {0};
	dispatch_group_t group = dispatch_group_create();
	__block id<MTLComputePipelineState> made = nil;

	memset(wrote, 0x5a, sizeof(wrote));
	compute_inside = dispatch_semaphore_create(0);
	compute_go = dispatch_semaphore_create(0);
	compute_gate = true;
	dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
	  made = kernel(library, @"look");
	});
	check(dispatch_semaphore_wait(compute_inside,
				      dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0,
	      "the pipeline is being made on another thread");
	/* what a draw of this thread would do: both go through the library's one context */
	[texture replaceRegion:MTLRegionMake2D(0, 0, 8, 8)
		   mipmapLevel:0
		     withBytes:wrote
		   bytesPerRow:8 * 4];
	[texture getBytes:read
	      bytesPerRow:8 * 4
	       fromRegion:MTLRegionMake2D(0, 0, 8, 8)
	      mipmapLevel:0];
	dispatch_semaphore_signal(compute_go);
	dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
	compute_gate = false;
	check(!compute_gave_up, "the context was free while the pipeline was being made");
	check(memcmp(wrote, read, sizeof(wrote)) == 0, "and what was done with it is right");
	check(made != nil && made.maxTotalThreadsPerThreadgroup > 0, "the pipeline is made");
	dispatch_release(group);
	dispatch_release(compute_inside);
	dispatch_release(compute_go);
}

static void check_sampler(void)
{
	static const MTLSamplerBorderColor colours[] = {MTLSamplerBorderColorTransparentBlack,
							MTLSamplerBorderColorOpaqueBlack,
							MTLSamplerBorderColorOpaqueWhite};

	for (unsigned i = 0; i < 3; i++) {
		MTLSamplerDescriptor *shape = [[[MTLSamplerDescriptor alloc] init] autorelease];

		shape.sAddressMode = shape.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
		shape.borderColor = colours[i];
		id<MTLSamplerState> made =
		    [[device newSamplerStateWithDescriptor:shape] autorelease];
		check(made != nil && captured_sampler.border_color == i &&
			  captured_sampler.address[0] == 5,
		      "a sampler's border colour is told to the library");
	}
}

/*
 * What a heap has left, asked step by step as of a Mac (an M-series Mac, macOS 27.0.1, answers
 * every one of these the same way): -makeAliasable gives a resource's space back at once and
 * once only, and the next resource there is another one, with its own memory.
 */
static void check_heap(void)
{
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:64
							      height:64
							   mipmapped:NO];
	MTLSizeAndAlign one = [device heapTextureSizeAndAlignWithDescriptor:shape];
	MTLHeapDescriptor *plan = [[[MTLHeapDescriptor alloc] init] autorelease];
	static uint32_t red[64 * 64], blue[64 * 64], read[64 * 64];
	MTLRegion all = MTLRegionMake2D(0, 0, 64, 64);

	plan.size = one.size;
	id<MTLHeap> heap = [device newHeapWithDescriptor:plan];
	NSUInteger size = heap.size;
	id<MTLTexture> first = [heap newTextureWithDescriptor:shape];

	check(first != nil && heap.usedSize == one.size && !first.isAliasable,
	      "a texture takes its space of the heap");
	check([heap newTextureWithDescriptor:shape] == nil, "a second one does not fit beside it");
	for (unsigned i = 0; i < 64 * 64; i++) {
		red[i] = 0xffff0000u;
		blue[i] = 0xff0000ffu;
	}
	[first replaceRegion:all mipmapLevel:0 withBytes:red bytesPerRow:256];
	[first makeAliasable];
	check(first.isAliasable && heap.usedSize == 0 &&
		  [heap maxAvailableSizeWithAlignment:256] == size,
	      "made aliasable, it gives the space back at once");
	id<MTLTexture> second = [heap newTextureWithDescriptor:shape];
	check(second != nil && second != first && heap.usedSize == one.size,
	      "and the next texture has it");
	[second replaceRegion:all mipmapLevel:0 withBytes:blue bytesPerRow:256];
	[first getBytes:read bytesPerRow:256 fromRegion:all mipmapLevel:0];
	check(memcmp(read, red, sizeof(red)) == 0, "the first one's memory is still its own");
	[first makeAliasable];
	check(heap.usedSize == one.size, "asked twice, it is given back once");
	[first release];
	check(heap.usedSize == one.size, "and not again when the texture is gone");
	[second release];
	check(heap.usedSize == 0 && [heap maxAvailableSizeWithAlignment:256] == size,
	      "a texture that was not made aliasable gives it back when it is gone");

	id<MTLBuffer> buffer = [heap newBufferWithLength:4096 options:0];
	check(buffer != nil && heap.usedSize == 4096 && !buffer.isAliasable,
	      "a buffer takes its space of the heap");
	[buffer makeAliasable];
	check(buffer.isAliasable && heap.usedSize == 0, "a buffer gives it back at once too");
	[buffer release];
	check(heap.usedSize == 0 && [heap maxAvailableSizeWithAlignment:256] == size,
	      "and once only");
	[heap release];

	id<MTLTexture> ordinary = [device newTextureWithDescriptor:shape];
	id<MTLBuffer> plain = [device newBufferWithLength:4096 options:0];
	[ordinary makeAliasable];
	[plain makeAliasable];
	check(!ordinary.isAliasable && !plain.isAliasable,
	      "what no heap made is never aliasable");
	[ordinary release];
	[plain release];
}

/*
 * QuartzCore asks whether a picture may stay in the memory of the program that drew it. Told yes, it
 * wants a texture of all the levels over the pixels of the first, and never has the others made: what
 * was drawn at less than half its size was noise. Apple's devices say no; and a texture over a buffer
 * that has levels all the same must have them right, also after the program has changed its pixels.
 */
static void check_levels(void)
{
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:64
							      height:64
							   mipmapped:YES];

	check(![(DtvMetalDevice *)device supportsBufferlessClientStorageTexture],
	      "a picture does not stay in the program's memory, as an M4 says");
	id<MTLBuffer> buffer = [device newBufferWithLength:64 * 256 options:0];
	mipmaps_made = 0;
	id<MTLTexture> levels = [buffer newTextureWithDescriptor:shape offset:0 bytesPerRow:256];
	check(levels.mipmapLevelCount == 7 && mipmaps_made == 1,
	      "a texture over a buffer has its other levels made from the first");
	memset(buffer.contents, 0x40, 64 * 256);
	(void)[(DtvMetalTexture *)levels didModifyData];
	(void)[(DtvMetalTexture *)levels mesaTexture];
	check(mipmaps_made == 2, "and made again when the bytes have changed");
	(void)[(DtvMetalTexture *)levels mesaTexture];
	check(mipmaps_made == 2, "and not when they have not");
	shape.mipmapLevelCount = 1;
	id<MTLTexture> plain = [buffer newTextureWithDescriptor:shape offset:0 bytesPerRow:256];
	check(plain != nil && mipmaps_made == 2, "one level alone needs nothing more");
	[plain release];
	[levels release];
	[buffer release];
}

/* Metal: what an encoder is given is held for the program, which may let go of it before the draw. */
static void check_keeps(void)
{
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:64
							      height:64
							   mipmapped:NO];
	shape.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	id<MTLTexture> target = [device newTextureWithDescriptor:shape];
	id<MTLTexture> picture = [device newTextureWithDescriptor:shape];
	id<MTLSamplerState> sampler = [device
	    newSamplerStateWithDescriptor:[[[MTLSamplerDescriptor alloc] init] autorelease]];
	id<MTLBuffer> colour = [device newBufferWithLength:256 options:0];
	id<MTLCommandBuffer> work = [queue commandBuffer];
	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	CFIndex before[] = {CFGetRetainCount(picture), CFGetRetainCount(sampler),
			       CFGetRetainCount(colour), CFGetRetainCount(shade)};

	pass.colorAttachments[0].texture = target;
	pass.colorAttachments[0].storeAction = MTLStoreActionStore;
	id<MTLRenderCommandEncoder> encoder = [work renderCommandEncoderWithDescriptor:pass];
	[encoder setRenderPipelineState:shade];
	[encoder setFragmentTexture:picture atIndex:0];
	[encoder setFragmentSamplerState:sampler atIndex:0];
	[encoder setFragmentBuffer:colour offset:0 atIndex:0];
	check(CFGetRetainCount(picture) == before[0] + 1 &&
		  CFGetRetainCount(sampler) == before[1] + 1 &&
		  CFGetRetainCount(colour) == before[2] + 1 &&
		  CFGetRetainCount(shade) == before[3] + 1,
	      "a render encoder keeps its texture, sampler, buffer and pipeline");
	[encoder setFragmentTexture:picture atIndex:0];
	[encoder setFragmentSamplerState:nil atIndex:0];
	check(CFGetRetainCount(picture) == before[0] + 1 && CFGetRetainCount(sampler) == before[1],
	      "once each, and lets go of what is replaced");
	/* the program lets go of its picture here: the draw that follows still has it */
	[picture release];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[encoder endEncoding];
	check(CFGetRetainCount(sampler) == before[1], "the end of the pass gives them back");

	id<MTLTexture> read = [device newTextureWithDescriptor:shape];
	CFIndex once = CFGetRetainCount(read), look_once = CFGetRetainCount(look);
	id<MTLComputeCommandEncoder> compute = [work computeCommandEncoder];
	[compute setComputePipelineState:look];
	[compute setTexture:read atIndex:0];
	[compute setBuffer:colour offset:0 atIndex:0];
	check(CFGetRetainCount(read) == once + 1 && CFGetRetainCount(look) == look_once + 1,
	      "a compute encoder keeps its texture and pipeline");
	[compute endEncoding];
	check(CFGetRetainCount(read) == once && CFGetRetainCount(look) == look_once,
	      "and gives them back at its end");
	[work commit];
	[work waitUntilCompleted];
	check(work.status == MTLCommandBufferStatusCompleted, "the work is done");
	[read release];
	[colour release];
	[sampler release];
	[target release];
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
	@autoreleasepool {
		NSError *error = nil;

		device =
		    (id<MTLDevice>)[[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL];
		if (device == nil || [(DtvMetalDevice *)device mesaDevice] == NULL) {
			printf("no device\n");
			return 1;
		}
		*(void **)&fake.faults = dlsym(mesa.handle, "rwa_dryrun_faults");
		*(void **)&fake.fail = dlsym(mesa.handle, "rwa_dryrun_fail");
		if (strcmp(argv[2], "memory") == 0) {
			check_memory();
			printf("%d checks, %d failed\n", checks, failures);
			return failures != 0;
		}
		id<MTLLibrary> library =
		    [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];

		if (library == nil) {
			printf("no library: %s\n", error.localizedDescription.UTF8String);
			return 1;
		}
		look = kernel(library, @"look");
		MTLRenderPipelineDescriptor *shape =
		    [[[MTLRenderPipelineDescriptor alloc] init] autorelease];

		shape.vertexFunction = [[library newFunctionWithName:@"corner"] autorelease];
		shape.fragmentFunction = [[library newFunctionWithName:@"shade"] autorelease];
		shape.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
		shade = [device newRenderPipelineStateWithDescriptor:shape error:&error];
		if (shade == nil) {
			printf("shade: %s\n", error.localizedDescription.UTF8String);
			return 1;
		}
		queue = [device newCommandQueue];
		if (strcmp(argv[2], "pipeline") == 0) {
			check_pipeline(library);
		} else if (strcmp(argv[2], "surfaces") == 0) {
			check_surfaces();
			check_drawable();
		} else if (strcmp(argv[2], "compute") == 0) {
			check_compute(library);
		} else if (strcmp(argv[2], "sampler") == 0) {
			check_sampler();
		} else if (strcmp(argv[2], "heap") == 0) {
			check_heap();
		} else if (strcmp(argv[2], "levels") == 0) {
			check_levels();
		} else if (strcmp(argv[2], "keeps") == 0) {
			check_keeps();
		} else {
			return 2;
		}
	}
	check(fake.faults == NULL || fake.faults() == 0, "the kernel refused no job");
	printf("%d checks, %d failed\n", checks, failures);
	return failures != 0;
}
