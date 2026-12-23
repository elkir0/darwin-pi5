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

static void *test_dlsym(void *handle, const char *name)
{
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
		} else {
			return 2;
		}
	}
	check(fake.faults == NULL || fake.faults() == 0, "the kernel refused no job");
	printf("%d checks, %d failed\n", checks, failures);
	return failures != 0;
}
