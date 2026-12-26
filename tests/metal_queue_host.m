/*
 * metal_queue_host.m: the Metal plug-in's own objects over libdtv-air, Mesa's v3d driver and the
 * fake kernel with its queue of jobs (DTV_FAKE_QUEUE, tools/gpu/dryrun/fake_kernel.c).
 *
 * Built by tests/test_metal_queue.py. It includes DtvMetalDevice.m itself, makes its device without
 * the system's discovery and drives it as a program does. The GPU computes nothing here, so a
 * buffer holds what the processor last put there; the fake kernel stops the program when the
 * processor touches what a job still uses.
 *
 * It must stay without a window, a layer or a connection to WindowServer: like gldrawable_host.m it
 * runs only in a sandbox that refuses WindowServer's services, and stops at once anywhere else.
 *
 *   metal_queue_host FILE.metallib bytes          the bytes the processor touches inside a run
 *   metal_queue_host FILE.metallib swap           a frame as WindowServer ends it
 *   metal_queue_host FILE.metallib early          ... and dtvmetal_early=1: which frames leave before
 *                                                 they are drawn
 *   metal_queue_host FILE.metallib fence          dtvmetal_fence=1: who waits for what, and errors
 *   metal_queue_host FILE.metallib commit         ... and what -commit itself waits for
 *   metal_queue_host FILE.metallib gpuout         dtvmetal_gpuout=1: the GPU writes the surfaces
 * back metal_queue_host FILE.metallib random SEED N  ... and N command buffers over a few surfaces
 *   metal_queue_host FILE.metallib order          -enqueue ordering, held buffers, drops and waits
 *   metal_queue_host FILE.metallib await          Swift's -__waitUntil{Scheduled,Completed}Async:
 *
 * TEST_BOOT_ARGS stands for the boot arguments, and TEST_WITHOUT names functions of the library
 * (separated by spaces) that dlsym does not find, as in a library older than the plug-in.
 *
 * SPDX-License-Identifier: MIT
 */

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>

struct rwa_reading;
struct rwa_texture;
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static int test_sysctlbyname(const char *name, void *old, size_t *size, void *new, size_t new_size)
{
	if (strcmp(name, "kern.bootargs") != 0) {
		return sysctlbyname(name, old, size, new, new_size);
	}
	const char *args = getenv("TEST_BOOT_ARGS");

	*size = strlcpy(old, args != NULL ? args : "", *size) + 1;
	return 0;
}

/* The framebuffer's service and the surfaces it says it was given (DtvShownSurfaces). */
#include <IOKit/IOKitLib.h>
static uint32_t shown_surfaces[4];
static unsigned shown_asked;

static io_service_t test_matching(mach_port_t port, CFDictionaryRef match)
{
	CFTypeRef name = CFDictionaryGetValue(match, CFSTR("IOProviderClass"));
	bool ours = name != NULL && CFEqual(name, CFSTR("DtvMobileFramebuffer"));

	if (ours) {
		CFRelease(match);
		return (io_service_t)1;
	}
	return IOServiceGetMatchingService(port, match);
}

static CFTypeRef test_property(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef allocator,
			       IOOptionBits options)
{
	if (entry != (io_registry_entry_t)1) {
		return IORegistryEntryCreateCFProperty(entry, key, allocator, options);
	}
	shown_asked++;
	return CFEqual(key, CFSTR("DtvShownSurfaces"))
		   ? CFDataCreate(allocator, (const UInt8 *)shown_surfaces, sizeof(shown_surfaces))
		   : NULL;
}

/* The GPU's end held back: rwa_fence_wait returns only while the gate is open. */
struct rwa_fence;
static int (*real_fence_wait)(struct rwa_fence *, char *, size_t);
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_moved = PTHREAD_COND_INITIALIZER;
static bool gate_closed;

/* What somebody else does while the GPU's copy is on its way: `meanwhile` runs once, before the
 * second of the waits that follow (the drawing's, then the copy's), or where the copy is ordered,
 * with the context's lock. */
struct rwa_device;
static void (^meanwhile)(void);
static int meanwhile_waits; /* waits still to come before it; 0: at the order */
static int (*real_finish)(struct rwa_device *, char *, size_t);
static int (*real_copy_out)(struct rwa_texture *, struct rwa_texture *, char *, size_t);
static int (*real_copy_out_changed)(struct rwa_texture *, struct rwa_texture *, char *, size_t);

static void a_wait(void)
{
	if (meanwhile != NULL && meanwhile_waits > 0 && --meanwhile_waits == 0) {
		meanwhile();
		meanwhile = NULL;
	}
}

static int watched_finish(struct rwa_device *of, char *why, size_t size)
{
	a_wait();
	return real_finish(of, why, size);
}

static int somebody_else(int rc)
{
	if (meanwhile != NULL && meanwhile_waits == 0) {
		meanwhile();
		meanwhile = NULL;
	}
	return rc;
}

static int watched_copy_out(struct rwa_texture *from, struct rwa_texture *to, char *why,
			    size_t size)
{
	return somebody_else(real_copy_out(from, to, why, size));
}

static int watched_copy_out_changed(struct rwa_texture *from, struct rwa_texture *to, char *why,
				    size_t size)
{
	return somebody_else(real_copy_out_changed(from, to, why, size));
}

static int gated_fence_wait(struct rwa_fence *fence, char *why, size_t size)
{
	a_wait();
	pthread_mutex_lock(&gate_lock);
	while (gate_closed) {
		pthread_cond_wait(&gate_moved, &gate_lock);
	}
	pthread_mutex_unlock(&gate_lock);
	return real_fence_wait(fence, why, size);
}

static void gate(bool closed)
{
	pthread_mutex_lock(&gate_lock);
	gate_closed = closed;
	pthread_cond_broadcast(&gate_moved);
	pthread_mutex_unlock(&gate_lock);
}

static struct rwa_reading *no_reading(struct rwa_texture *texture)
{
	(void)texture;
	return NULL;
}

/* Stubbed occlusion queries for the `visible` test mode (TEST_STUB_QUERY=1), so the driver's
 * sharing, accumulation, refusals, ordering and lifetime are checked without a GPU. */
struct rwa_query;
struct rwa_render;
struct rwa_draw;
struct rwa_compute;
struct rwa_bindings;
struct rwa_buffer_bind;

struct stub_query {
	uint64_t samples;
	BOOL ended;
};

static unsigned stub_q_begins, stub_q_ends, stub_q_results, stub_q_live;
static struct stub_query *stub_q_current;
static uint64_t stub_draw_samples[64];
static unsigned stub_draw_idx, stub_draw_count;
static BOOL stub_fail_begin, stub_fail_result;
static const void *stub_watch_ptr;
static uint64_t stub_val_at_dispatch;
static BOOL stub_saw_dispatch;
static int (*real_render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
static int (*real_dispatch_buffers)(struct rwa_compute *, const struct rwa_bindings *,
				    const struct rwa_buffer_bind *, unsigned, const unsigned[3],
				    const unsigned[3], char *, size_t);

static struct rwa_query *stub_query_begin(struct rwa_device *dev, char *why, size_t why_size)
{
	(void)dev;
	stub_q_begins++;
	if (stub_fail_begin) {
		strlcpy(why, "stub begin failure", why_size);
		return NULL;
	}
	struct stub_query *q = calloc(1, sizeof(*q));

	stub_q_live++;
	stub_q_current = q;
	return (struct rwa_query *)q;
}

static void stub_query_end(struct rwa_query *rq)
{
	struct stub_query *q = (struct stub_query *)rq;

	if (q == NULL || q->ended) {
		return;
	}
	q->ended = YES;
	stub_q_ends++;
	if (stub_q_current == q) {
		stub_q_current = NULL;
	}
}

static int stub_query_result(struct rwa_query *rq, uint64_t *samples, char *why, size_t why_size)
{
	struct stub_query *q = (struct stub_query *)rq;

	if (q == NULL) {
		strlcpy(why, "null query", why_size);
		return -1;
	}
	if (!q->ended) {
		stub_query_end(rq);
	}
	stub_q_results++;
	uint64_t val = q->samples;

	free(q);
	stub_q_live--;
	if (stub_fail_result) {
		strlcpy(why, "stub result failure", why_size);
		return -1;
	}
	if (samples != NULL) {
		*samples = val;
	}
	return 0;
}

static int watched_render_draw(struct rwa_render *render, const struct rwa_draw *draw, char *why,
			       size_t why_size)
{
	if (stub_q_current != NULL && stub_draw_idx < stub_draw_count) {
		stub_q_current->samples += stub_draw_samples[stub_draw_idx++];
	}
	return real_render_draw(render, draw, why, why_size);
}

static int watched_dispatch_buffers(struct rwa_compute *c, const struct rwa_bindings *b,
				    const struct rwa_buffer_bind *t, unsigned tc,
				    const unsigned g[3], const unsigned s[3], char *why,
				    size_t why_size)
{
	if (stub_watch_ptr != NULL) {
		memcpy(&stub_val_at_dispatch, stub_watch_ptr, sizeof(stub_val_at_dispatch));
		stub_saw_dispatch = YES;
	}
	return real_dispatch_buffers(c, b, t, tc, g, s, why, why_size);
}

static void *test_dlsym(void *handle, const char *name)
{
	const char *without = getenv("TEST_WITHOUT");

	if (without != NULL && strstr(without, name) != NULL) {
		return NULL;
	}
	if (getenv("TEST_STUB_QUERY") != NULL) {
		if (strcmp(name, "rwa_query_begin") == 0) {
			return (void *)stub_query_begin;
		}
		if (strcmp(name, "rwa_query_end") == 0) {
			return (void *)stub_query_end;
		}
		if (strcmp(name, "rwa_query_result") == 0) {
			return (void *)stub_query_result;
		}
		if (strcmp(name, "rwa_render_draw") == 0) {
			*(void **)&real_render_draw = dlsym(handle, name);
			return real_render_draw != NULL ? (void *)watched_render_draw : NULL;
		}
		if (strcmp(name, "rwa_dispatch_buffers") == 0) {
			*(void **)&real_dispatch_buffers = dlsym(handle, name);
			return real_dispatch_buffers != NULL ? (void *)watched_dispatch_buffers
							     : NULL;
		}
	}
	if (strcmp(name, "rwa_fence_wait") == 0) {
		*(void **)&real_fence_wait = dlsym(handle, name);
		return real_fence_wait != NULL ? (void *)gated_fence_wait : NULL;
	}
	if (strcmp(name, "rwa_finish") == 0) {
		*(void **)&real_finish = dlsym(handle, name);
		return real_finish != NULL ? (void *)watched_finish : NULL;
	}
	if (strcmp(name, "rwa_texture_copy_out") == 0) {
		*(void **)&real_copy_out = dlsym(handle, name);
		return real_copy_out != NULL ? (void *)watched_copy_out : NULL;
	}
	if (strcmp(name, "rwa_texture_copy_out_changed") == 0) {
		*(void **)&real_copy_out_changed = dlsym(handle, name);
		return real_copy_out_changed != NULL ? (void *)watched_copy_out_changed : NULL;
	}
	if (strcmp(name, "rwa_reading_create") == 0 && getenv("TEST_NO_READING") != NULL) {
		return (void *)no_reading;
	}
	return dlsym(handle, name);
}

#define sysctlbyname test_sysctlbyname
#define dlsym test_dlsym
#define IOServiceGetMatchingService test_matching
#define IORegistryEntryCreateCFProperty test_property
#define DTV_AIR_LIBRARY getenv("TEST_AIR_LIBRARY")
#include "DtvMetalDevice.m"
#undef IORegistryEntryCreateCFProperty
#undef IOServiceGetMatchingService
#undef sysctlbyname
#undef dlsym

#include "fake_kernel.h"

extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

#define BYTES 24576u /* (no size of Mesa's upload buffers: fake_kernel.c, is_upload) */
#define WIDTH 64u
#define HEIGHT 64u

static int checks, failures;
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> add, paint, look;
static id<MTLRenderPipelineState> shade;
static id<MTLLibrary> look_library;
static struct {
	unsigned (*jobs)(void), (*faults)(void);
	void (*fail)(unsigned), (*only_read)(const void *, int);
	void (*surface)(unsigned, void *, unsigned long long, unsigned (*)(unsigned),
			unsigned char);
	void (*wrote)(unsigned);
	unsigned (*held)(void), (*imports)(void), (*surface_jobs)(void);
	unsigned (*surface_seed)(unsigned);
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
	id<MTLBuffer> b = [[device newBufferWithLength:BYTES options:0] autorelease];

	memset(b.contents, fill, BYTES);
	return b;
}

static BOOL holds(const void *bytes, uint8_t fill, size_t length)
{
	const uint8_t *at = bytes;

	for (size_t i = 0; i < length; i++) {
		if (at[i] != fill) {
			return NO;
		}
	}
	return YES;
}

/* out = in + k, by the GPU, which here writes nothing */
static void encode_add(id<MTLCommandBuffer> work, id<MTLBuffer> out, id<MTLBuffer> in,
		       id<MTLBuffer> groups)
{
	id<MTLComputeCommandEncoder> to = [work computeCommandEncoder];
	uint32_t k[4] = {1, 2, 3, 4};

	[to setComputePipelineState:add];
	[to setBuffer:out offset:0 atIndex:0];
	[to setBuffer:in offset:0 atIndex:1];
	[to setBytes:k length:sizeof(k) atIndex:2];
	if (groups != nil) {
		[to dispatchThreadgroupsWithIndirectBuffer:groups
				      indirectBufferOffset:0
				     threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
	} else {
		[to dispatchThreadgroups:MTLSizeMake(8, 1, 1)
		    threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
	}
	[to endEncoding];
}

/* a kernel that writes the texture (paint), or reads it (look) */
static void encode_texture(id<MTLCommandBuffer> work, id<MTLComputePipelineState> state,
			   id<MTLTexture> texture, id<MTLBuffer> out)
{
	id<MTLComputeCommandEncoder> to = [work computeCommandEncoder];

	[to setComputePipelineState:state];
	[to setTexture:texture atIndex:0];
	if (out != nil) {
		[to setBuffer:out offset:0 atIndex:0];
	}
	[to dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
	[to endEncoding];
}

static BOOL done(id<MTLCommandBuffer> work)
{
	[work waitUntilCompleted];
	return work.status == MTLCommandBufferStatusCompleted && work.error == nil;
}

/* The bytes the processor reads or writes inside a run, each while a job that uses them may not
 * have ended. */
static void check_bytes(void)
{
	id<MTLBuffer> in = buffer(1), out = buffer(2), groups = buffer(0);
	id<MTLCommandBuffer> work = [queue commandBuffer];
	unsigned jobs = fake.jobs();
	/* (the fake kernel counts them only then) */
	const BOOL queued = getenv("DTV_FAKE_QUEUE") != NULL && atoi(getenv("DTV_FAKE_QUEUE")) != 0;

	for (int i = 0; i < 3; i++) {
		((uint32_t *)groups.contents)[i] = i == 0 ? 8 : 1;
	}
	encode_add(work, groups, in, nil);
	encode_add(work, out, in, groups);
	[work commit];
	check(done(work), "an indirect dispatch reads what the dispatch before it writes");
	check(!queued || fake.jobs() - jobs == 2, "both were jobs");

	/* a no-copy buffer, whose pages the program fills again for the next command buffer */
	uint8_t *pages = valloc(32768);
	id<MTLBuffer> over, texel = buffer(3);

	memset(pages, 5, 32768);
	over = [[device newBufferWithBytesNoCopy:pages length:32768 options:0
				     deallocator:nil] autorelease];
	work = [queue commandBuffer];
	encode_add(work, out, over, nil);
	[work commit];
	memset(pages, 6, 32768);
	id<MTLCommandBuffer> next = [queue commandBuffer];
	encode_add(next, out, over, nil);
	[next commit];
	memset(pages, 7, 32768); /* (after the -commit: not for this one) */
	check(done(work) && done(next),
	      "a no-copy buffer filled again between two command buffers");
	check(holds(over.contents, 6, 32768), "holds what its pages did at the second -commit");
	/* indirect arguments in such a buffer: 1 group, then 0 after the first -commit */
	jobs = fake.jobs();
	for (int i = 0; i < 2; i++) {
		for (int j = 0; j < 3; j++) {
			((uint32_t *)pages)[j] = i == 0;
		}
		next = [queue commandBuffer];
		encode_add(next, out, in, over);
		[next commit];
		(void)done(next);
	}
	check(!queued || fake.jobs() - jobs == 1,
	      "indirect arguments are what the pages held at the -commit");
	for (int i = 8; i < 48; i++) {
		memset(pages, i, 32768);
		next = [queue commandBuffer];
		encode_add(next, out, over, nil);
		[next commit];
	}
	check(done(next) && holds(over.contents, 47, 32768),
	      "and so through forty of them, none waited for");

	/* a texture over a buffer: read after a job that writes the buffer, then written itself */
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];
	shape.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	id<MTLTexture> texture = [[texel newTextureWithDescriptor:shape
							   offset:0
						      bytesPerRow:WIDTH * 4] autorelease];

	work = [queue commandBuffer];
	encode_add(work, texel, in, nil);
	encode_texture(work, look, texture, out);
	[work commit];
	check(done(work), "a texture over a buffer that a job writes");
	fake.only_read(texel.contents, 1);
	work = [queue commandBuffer];
	encode_add(work, out, texel, nil);
	encode_texture(work, paint, texture, nil);
	[work commit];
	check(done(work), "written itself, while a job reads the buffer");
	check(holds(texel.contents, 3, BYTES), "and the buffer keeps its bytes");
	free(pages);
}

@protocol WindowServerFlush
- (BOOL)commitAndWaitUntilSubmitted; /* (Metal's own; no header declares it) */
@end

/* A frame as MetalContext::Flush(true) of macOS 27.2.1's SkyLight ends it, then the swap: the
 * display copies the surface at once, so the frame has to be in it. The seed says so: the GPU draws
 * nothing here. */
static void check_swap(void)
{
	NSDictionary *shape = @{
		(id)kIOSurfaceWidth : @(WIDTH),
		(id)kIOSurfaceHeight : @(HEIGHT),
		(id)kIOSurfaceBytesPerElement : @4,
		(id)kIOSurfaceBytesPerRow : @(WIDTH * 4),
		(id)kIOSurfacePixelFormat : @(0x42475241)
	};
	IOSurfaceRef surface = IOSurfaceCreate((CFDictionaryRef)shape);
	MTLTextureDescriptor *as =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];
	as.usage = MTLTextureUsageRenderTarget;
	id<MTLTexture> texture = [[device newTextureWithDescriptor:as iosurface:surface
							     plane:0] autorelease];
	unsigned late = 0, waits = 0;

	for (int frame = 0; frame < 8; frame++) {
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		id<MTLCommandBuffer> work = [queue commandBuffer];
		uint32_t before = IOSurfaceGetSeed(surface);

		pass.colorAttachments[0].texture = texture;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		[work addScheduledHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		}];
		[[work renderCommandEncoderWithDescriptor:pass] endEncoding];
		/* what the submission thread still has to do when the frame comes */
		dispatch_async(rw_submit_queue(), ^{
		  usleep(20000);
		});
		if (![(id<WindowServerFlush>)work commitAndWaitUntilSubmitted] &&
		    work.status == MTLCommandBufferStatusCommitted) {
			[work waitUntilScheduled];
			waits++;
		}
		late += IOSurfaceGetSeed(surface) == before || IOSurfaceIsInUse(surface);
		(void)done(work);
	}
	printf("%u of 8 frames swapped before they were in their surface, %u waited for\n", late,
	       waits);
	check(late == 0, "a frame is in its surface when it is swapped");
	CFRelease(surface);
}

/*
 * dtvmetal_early=1: the call returns with the GPU still drawing when all the buffer leaves behind is in
 * surfaces the display takes, and lasts until the end for any other. `early`: what the arguments ask.
 */
static uint32_t held_seed; /* the surface's seed when the call returned or was given up on ... */
static uint32_t held_told; /* and the one the kernel was told last */
static BOOL held_use;	   /* ... and whether it was in use */

static BOOL leaves_early(id<MTLCommandBuffer> work, IOSurfaceRef seen)
{
	__block BOOL back = NO;
	dispatch_semaphore_t returned = dispatch_semaphore_create(0);

	gate(true);
	dispatch_async(dispatch_get_global_queue(0, 0), ^{
	  (void)[(id<WindowServerFlush>)work commitAndWaitUntilSubmitted];
	  dispatch_semaphore_signal(returned);
	});
	back = dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 300000000)) == 0;
	held_seed = IOSurfaceGetSeed(seen);
	held_told = fake.surface_seed != NULL ? fake.surface_seed(IOSurfaceGetID(seen)) : 0;
	held_use = IOSurfaceIsInUse(seen);
	gate(false);
	if (!back) {
		dispatch_semaphore_wait(returned, DISPATCH_TIME_FOREVER);
	}
	return back;
}

static IOSurfaceRef surface(void);
static id<MTLTexture> over(IOSurfaceRef s);
static void recolor(IOSurfaceRef s, uint8_t color);

/* a buffer that clears one texture, or two */
static id<MTLCommandBuffer> frame_of(id<MTLTexture> one, id<MTLTexture> two)
{
	id<MTLCommandBuffer> work = [queue commandBuffer];

	for (int i = 0; i < (two != nil ? 2 : 1); i++) {
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

		pass.colorAttachments[0].texture = i == 0 ? one : two;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		[[work renderCommandEncoderWithDescriptor:pass] endEncoding];
	}
	return work;
}

static void check_early(BOOL early)
{
	IOSurfaceRef screen = surface(), capture = surface();
	id<MTLTexture> front = over(screen), copy = over(capture);
	id<MTLCommandBuffer> work;

	recolor(screen, 1);
	recolor(capture, 2);
	work = frame_of(front, nil);
	check(!leaves_early(work, screen), "a surface the display was never given is waited for");
	check(work.status == MTLCommandBufferStatusCompleted, "to the end");
	shown_surfaces[2] = IOSurfaceGetID(screen);
	work = frame_of(front, nil);
	check(leaves_early(work, screen) == early, "one it was given is swapped while the GPU draws");
	check(done(work), "and is drawn");
	check(leaves_early(frame_of(front, nil), screen) == early, "again, and nobody asks the display again");
	check(shown_asked == (early ? 2 : 0), "(asked once more after a no, never after a yes)");
	check(!leaves_early(frame_of(copy, nil), capture), "a capture is waited for");
	check(!leaves_early(frame_of(front, copy), screen), "with a frame of the screen beside it too");

	/* the seed, by which the display knows a frame it has already */
	uint32_t before = IOSurfaceGetSeed(screen);

	work = frame_of(front, nil);
	held_told = 0;
	(void)leaves_early(work, screen);
	const char *damage = getenv("DTV_FAKE_DAMAGE");
	const BOOL follows = damage != NULL && strcmp(damage, "1") == 0;
	check(!early || !follows || held_told == held_seed, "the kernel is told of the first move");
	check((held_seed != before) == early && held_use,
	      "the seed has moved when the frame is swapped, and the surface is in use");
	check(done(work), "the frame ends");
	usleep(20000);
	check(IOSurfaceGetSeed(screen) != held_seed && !IOSurfaceIsInUse(screen),
	      "and the seed has moved again");
	check(!follows || fake.surface_seed(IOSurfaceGetID(screen)) == IOSurfaceGetSeed(screen),
	      "and the kernel is told of that too");

	/* two frames under way over two surfaces, as the display has them */
	shown_surfaces[1] = IOSurfaceGetID(capture);
	id<MTLTexture> back = over(capture);
	unsigned gone = 0;

	for (int n = 0; n < 40; n++) {
		work = frame_of(n % 2 ? front : back, nil);
		gone += [(id<WindowServerFlush>)work commitAndWaitUntilSubmitted];
	}
	check(gone == 40 && done(work), "forty frames in a row end");
	CFRelease(screen);
	CFRelease(capture);
}

/* ---- dtvmetal_fence ----------------------------------------------------------------------------
 */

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

/* the program's processor writes the whole surface, as its owner does: under its lock */
static void fill(IOSurfaceRef s, uint8_t with)
{
	IOSurfaceLock(s, 0, NULL);
	memset(IOSurfaceGetBaseAddress(s), with, IOSurfaceGetBytesPerRow(s) * HEIGHT);
	IOSurfaceUnlock(s, 0, NULL);
}

static BOOL shows(IOSurfaceRef s, uint8_t what)
{
	BOOL same = YES;

	IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
	for (size_t y = 0; y < HEIGHT; y++) {
		same = same &&
		       holds((uint8_t *)IOSurfaceGetBaseAddress(s) + y * IOSurfaceGetBytesPerRow(s),
			     what, WIDTH * 4);
	}
	IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
	return same;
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

static BOOL texture_holds(id<MTLTexture> texture, uint8_t what)
{
	static uint8_t bytes[WIDTH * HEIGHT * 4];

	[texture getBytes:bytes
	      bytesPerRow:WIDTH * 4
	       fromRegion:MTLRegionMake2D(0, 0, WIDTH, HEIGHT)
	      mipmapLevel:0];
	return holds(bytes, what, sizeof(bytes));
}

/* a pass that keeps what the target holds and draws one strip over it, sampling `from` */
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

/* whether the count of jobs gets there within a second, or (`still`) stays below it for a fifth of
 * one */
static BOOL jobs_reach(unsigned count, BOOL still)
{
	for (int i = 0; i < (still ? 200 : 1000) && fake.jobs() < count; i++) {
		usleep(1000);
	}
	return fake.jobs() >= count;
}

static void check_fence(void)
{
	IOSurfaceRef s = surface(), t = surface();
	id<MTLTexture> a = over(s), b, other = over(t);
	id<MTLBuffer> out = buffer(0), in = buffer(1);
	id<MTLCommandBuffer> work[5];
	unsigned jobs;

	fill(s, 0x11);
	fill(t, 0x22);
	/* one buffer drawn while another is encoded, and what each has said meanwhile */
	__block unsigned said = 0;
	__block BOOL shown = NO;

	gate(true);
	jobs = fake.jobs();
	work[0] = [queue commandBuffer];
	encode_draw(work[0], a, other);
	[work[0] addScheduledHandler:^(id<MTLCommandBuffer> of) {
	  shown = shows(s, 0x11) && of.status >= MTLCommandBufferStatusScheduled;
	  said = said * 10 + 1;
	}];
	[work[0] addCompletedHandler:^(id<MTLCommandBuffer> of) {
	  (void)of;
	  said = said * 10 + 2;
	}];
	[work[0] commit];
	check(jobs_reach(jobs + 1, NO), "a draw into a copy of a surface is submitted");
	fill(s, 0x33); /* (the surface older than the copy, and different) */
	work[1] = [queue commandBuffer];
	encode_draw(work[1], other, a);
	[work[1] addCompletedHandler:^(id<MTLCommandBuffer> of) {
	  (void)of;
	  said = said * 10 + 3;
	}];
	[work[1] commit];
	check(jobs_reach(jobs + 2, NO),
	      "the next buffer samples the same texture before the first has ended");
	check(work[0].status == MTLCommandBufferStatusCommitted && said == 0 && shows(s, 0x33),
	      "which is neither scheduled nor written back yet");
	check(IOSurfaceIsInUse(s), "and its surface is in use");
	gate(false);
	check(done(work[1]) && done(work[0]), "both end");
	for (int i = 0; i < 1000 && said < 100; i++) {
		usleep(1000);
	}
	check(said == 123 && shown,
	      "the surface is written, then the handlers run, in the order of the commits");
	check(shows(s, 0x11) && texture_holds(a, 0x11),
	      "with what was drawn, not what the surface held meanwhile");
	check(!IOSurfaceIsInUse(s), "and is no longer in use");

	/* rule 2: another object over the surface, and the same one drawn into again */
	for (int again = 0; again < 2; again++) {
		b = over(s);
		gate(true);
		jobs = fake.jobs();
		work[0] = [queue commandBuffer];
		encode_draw(work[0], a, other);
		[work[0] commit];
		(void)jobs_reach(jobs + 1, NO);
		fill(s, 0x44);
		work[1] = [queue commandBuffer];
		if (again) {
			encode_draw(work[1], a, other);
		} else {
			encode_texture(work[1], look, b, out);
		}
		[work[1] commit];
		check(!jobs_reach(jobs + 2, YES),
		      again ? "a texture drawn into again waits for its write-back"
			    : "another texture over the surface waits for the write-back");
		gate(false);
		check(done(work[1]) && fake.jobs() == jobs + 2, "and is used then");
		check(again || texture_holds(b, 0x11), "with what was drawn");
		check(shows(s, 0x11), "which the surface shows");
	}

	/* the program's own processor: the surface read by a new texture and by an argument
	 * encoder, and the texture written, while the write-back is to come */
	id<MTLFunction> held = [look_library newFunctionWithName:@"look_held"];
	id<MTLArgumentEncoder> encoder = [[held newArgumentEncoderWithBufferIndex:0] autorelease];
	id<MTLBuffer> arguments = [[device newBufferWithLength:MAX(encoder.encodedLength, 256u)
						       options:0] autorelease];

	[encoder setArgumentBuffer:arguments offset:0];
	b = over(s);
	for (int how = 0; how < 3; how++) {
		static const char *const waits[] = {
		    "a new texture over the surface waits for the write-back",
		    "so does an argument encoder that takes the surface in",
		    "and the processor's write into the texture",
		};
		dispatch_group_t returned = dispatch_group_create();
		static uint8_t bytes[WIDTH * HEIGHT * 4];
		__block id<MTLTexture> made = nil;

		fill(s, 0x11);
		gate(true);
		jobs = fake.jobs();
		work[0] = [queue commandBuffer];
		encode_draw(work[0], a, other);
		[work[0] commit];
		(void)jobs_reach(jobs + 1, NO);
		fill(s, 0x44);
		memset(bytes, 0x77, sizeof(bytes));
		dispatch_group_async(returned, dispatch_get_global_queue(0, 0), ^{
		  if (how == 0) {
			  made = [over(s) retain];
		  } else if (how == 1) {
			  [encoder setTexture:b atIndex:0];
		  } else {
			  [a replaceRegion:MTLRegionMake2D(0, 0, WIDTH, HEIGHT)
			       mipmapLevel:0
				 withBytes:bytes
			       bytesPerRow:WIDTH * 4];
		  }
		});
		check(dispatch_group_wait(
			  returned, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0,
		      waits[how]);
		gate(false);
		dispatch_group_wait(returned, DISPATCH_TIME_FOREVER);
		check(how == 0	 ? texture_holds(made, 0x11)
		      : how == 1 ? texture_holds(b, 0x11)
				 : shows(s, 0x11) && texture_holds(a, 0x77),
		      "and has what was drawn");
		(void)done(work[0]);
		[made release];
		dispatch_release(returned);
	}
	[held release];

	/* a buffer under a texture that was drawn into: its bytes are written back too */
	MTLTextureDescriptor *shape =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];
	id<MTLBuffer> under = buffer(0x55);

	shape.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
	b = [[under newTextureWithDescriptor:shape offset:0 bytesPerRow:WIDTH * 4] autorelease];
	gate(true);
	jobs = fake.jobs();
	work[0] = [queue commandBuffer];
	encode_texture(work[0], paint, b, nil);
	[work[0] commit];
	(void)jobs_reach(jobs + 1, NO);
	memset(under.contents, 0x66, BYTES);
	work[1] = [queue commandBuffer];
	encode_add(work[1], out, under, nil);
	[work[1] commit];
	check(!jobs_reach(jobs + 2, YES), "a buffer waits for the write-back of a texture over it");
	gate(false);
	check(done(work[1]) && holds(under.contents, 0x55, WIDTH * HEIGHT * 4),
	      "and has what was drawn");

	/* the bound */
	gate(true);
	jobs = fake.jobs();
	for (int i = 0; i < 5; i++) {
		work[i] = [queue commandBuffer];
		encode_add(work[i], out, in, nil);
		[work[i] commit];
	}
	check(jobs_reach(jobs + 3, NO) && !jobs_reach(jobs + 4, YES),
	      "three buffers of a queue are under way at most");
	gate(false);
	check(done(work[4]) && fake.jobs() == jobs + 5, "and the others follow");

	/* a job that fails */
	unsigned errors = 0;
	__block unsigned ends = 0;

	fake.fail(2);
	for (int i = 0; i < 5; i++) {
		work[i] = [queue commandBuffer];
		encode_draw(work[i], i == 1 ? a : other, i == 1 ? other : a);
		[work[i] addCompletedHandler:^(id<MTLCommandBuffer> of) {
		  (void)of;
		  (void)__atomic_add_fetch(&ends, 1, __ATOMIC_RELAXED);
		}];
		[work[i] commit];
	}
	for (int i = 0; i < 5; i++) {
		[work[i] waitUntilCompleted];
		errors += work[i].error != nil && work[i].status == MTLCommandBufferStatusError;
	}
	check(errors == 1 && work[4].status == MTLCommandBufferStatusCompleted,
	      "a failed job is told by one buffer");
	for (int i = 0; i < 1000 && __atomic_load_n(&ends, __ATOMIC_RELAXED) < 5; i++) {
		usleep(1000);
	}
	check(ends == 5, "and every buffer ends");
	work[0] = [queue commandBuffer];
	[work[0] commit];
	check(done(work[0]), "an empty one too");
	CFRelease(s);
	CFRelease(t);
}

/*
 * dtvmetal_async=2: -commit of a buffer that writes a surface lasts until the surface is written,
 * for a program that has never called -waitUntilScheduled; that call lasts as long, and from then
 * on -commit returns at once.
 */
static void check_commit(void)
{
	IOSurfaceRef s = surface(), t = surface();
	id<MTLTexture> a = over(s), other = over(t);
	dispatch_queue_t caller = dispatch_queue_create("caller", DISPATCH_QUEUE_SERIAL);

	fill(t, 0x22);
	/* -commit alone, WindowServer's own way, -waitUntilScheduled */
	for (int how = 0; how < 3; how++) {
		dispatch_group_t returned = dispatch_group_create();
		id<MTLCommandBuffer> work = [queue commandBuffer];
		__block BOOL shown = NO;
		unsigned jobs = fake.jobs();

		fill(s, 0x33);
		encode_draw(work, a, other);
		gate(true);
		if (how != 0) {
			[work addScheduledHandler:^(id<MTLCommandBuffer> of) {
			  (void)of;
			}];
		}
		if (how == 2) {
			[work commit]; /* (a scheduled handler: it does not wait) */
		}
		dispatch_group_async(returned, caller, ^{
		  if (how == 2) {
			  [work waitUntilScheduled];
		  } else if (how == 1) {
			  (void)[(id<WindowServerFlush>)work commitAndWaitUntilSubmitted];
		  } else {
			  [work commit];
		  }
		  shown = shows(s, 0x33);
		});
		(void)jobs_reach(jobs + 1, NO);
		fill(s, 0x44); /* (the GPU here leaves every byte: the surface is made different
				  from the copy) */
		check(dispatch_group_wait(
			  returned, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)) != 0 &&
			  fake.jobs() == jobs + 1 && shows(s, 0x44),
		      how == 2	 ? "-waitUntilScheduled lasts while the GPU draws"
		      : how == 1 ? "-commitAndWaitUntilSubmitted lasts while the GPU draws"
				 : "-commit lasts while the GPU draws");
		gate(false);
		dispatch_group_wait(returned, DISPATCH_TIME_FOREVER);
		check(shown, "and until the surface is written");
		dispatch_release(returned);
	}
	id<MTLCommandBuffer> work = [queue commandBuffer];

	encode_draw(work, a, other);
	gate(true);
	[work commit];
	check(work.status == MTLCommandBufferStatusCommitted, "then -commit returns at once");
	gate(false);
	check(done(work), "and the buffer ends");
	dispatch_release(caller);
	CFRelease(s);
	CFRelease(t);
}

static unsigned seed_of(unsigned surface_id)
{
	IOSurfaceRef s = IOSurfaceLookup(surface_id);
	unsigned seed = s != NULL ? IOSurfaceGetSeed(s) : 0;

	if (s != NULL) {
		CFRelease(s);
	}
	return seed;
}

/* a surface of the test below: with dtvmetal_gpuout the GPU's copy leaves its colour too */
static void recolor(IOSurfaceRef s, uint8_t color)
{
	if (rw_gpuout_mode() != 0) {
		fake.surface(IOSurfaceGetID(s), IOSurfaceGetBaseAddress(s),
			     IOSurfaceGetAllocSize(s), seed_of, color);
		fake.wrote(IOSurfaceGetID(s));
	}
	fill(s, color);
}

/*
 * Command buffers over four surfaces, two texture objects each, on two queues, some waited for. The
 * GPU leaves every byte as it is, so each surface shows its own colour at each write-back, whatever
 * the order; the processor changes one's colour only when nothing is under way.
 */
static void check_random(unsigned seed, int count)
{
	enum { kSurfaces = 4 };
	IOSurfaceRef s[kSurfaces];
	id<MTLTexture> t[kSurfaces][2];
	uint8_t color[kSurfaces];
	id<MTLCommandQueue> queues[2] = {queue, [device newCommandQueue]};
	id<MTLBuffer> out = buffer(0);
	id<MTLCommandBuffer> last = nil;
	__block unsigned ended = 0;
	__block BOOL ordered = YES;
	BOOL right = YES;

	srandom(seed);
	for (int i = 0; i < kSurfaces; i++) {
		s[i] = surface();
		color[i] = (uint8_t)(i + 1);
		recolor(s[i], color[i]);
		t[i][0] = over(s[i]);
		t[i][1] = over(s[i]);
	}
	for (int n = 0; n < count; n++) {
		@autoreleasepool {
			id<MTLCommandBuffer> work = [queues[random() % 2] commandBuffer];

			for (long k = random() % 4; k >= 0; k--) {
				int to = random() % kSurfaces,
				    from = (to + 1 + random() % (kSurfaces - 1)) % kSurfaces;

				if (random() % 3 == 0) {
					encode_texture(work, look, t[from][random() % 2], out);
				} else if (random() % 3 == 0) {
					encode_texture(work, paint, t[to][random() % 2], nil);
				} else {
					encode_draw(work, t[to][random() % 2],
						    t[from][random() % 2]);
				}
			}
			[work addCompletedHandler:^(id<MTLCommandBuffer> of) {
			  ordered = ordered && ended == (unsigned)n && of.error == nil;
			  ended++;
			}];
			[work commit];
			[last release];
			last = [work retain];
			if (random() % 16 == 0) {
				int i = random() % kSurfaces;

				[last waitUntilCompleted];
				right = right && shows(s[i], color[i]);
				color[i] = (uint8_t)random();
				recolor(s[i], color[i]);
			}
		}
	}
	[last waitUntilCompleted];
	for (int i = 0; i < 2000 && ended < (unsigned)count; i++) {
		usleep(1000);
	}
	for (int i = 0; i < kSurfaces; i++) {
		right = right && shows(s[i], color[i]) && !IOSurfaceIsInUse(s[i]);
	}
	check(ended == (unsigned)count && ordered,
	      "every buffer ends, in the order of the commits");
	check(right, "and every surface shows what it should");
}

/* ---- dtvmetal_gpuout ---------------------------------------------------------------------------
 */

#define BY_GPU                                                                                     \
	0xa5 /* what the fake GPU leaves in a surface; the processor's copy leaves the image's */

static IOSurfaceRef surface_of(size_t width, size_t row, uint32_t format)
{
	NSDictionary *shape = @{
		@"IOSurfaceWidth" : @(width),
		@"IOSurfaceHeight" : @(HEIGHT),
		@"IOSurfaceBytesPerElement" : @4,
		@"IOSurfaceBytesPerRow" : @(row),
		@"IOSurfacePixelFormat" : @(format)
	};
	IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)shape);

	fake.surface(IOSurfaceGetID(s), IOSurfaceGetBaseAddress(s), IOSurfaceGetAllocSize(s),
		     seed_of, BY_GPU);
	return s;
}

/* the owner's processor writes it all, and its caches hold that */
static void write_all(IOSurfaceRef s, uint8_t with)
{
	fill(s, with);
	fake.wrote(IOSurfaceGetID(s));
}

static id<MTLCommandBuffer> draw_once(id<MTLTexture> into, id<MTLTexture> from)
{
	id<MTLCommandBuffer> work = [queue commandBuffer];

	encode_draw(work, into, from);
	[work commit];
	[work waitUntilCompleted];
	return work;
}

static void end_surface(IOSurfaceRef s)
{
	fake.surface(IOSurfaceGetID(s), NULL, 0, NULL, 0);
	CFRelease(s);
}

/* The surface and the GPU's copy into it, with somebody else at work meanwhile. */
static void check_gpuout_meanwhile(IOSurfaceRef s, id<MTLTexture> from)
{
	static const struct {
		BOOL ours; /* the GPU wrote the surface last */
		int waits;
		const char *what;
	} writes[] = {
	    {NO, 0, "written once the copy is ordered: the frame is the processor's"},
	    {YES, 0, "and so when the GPU had written the frame before"},
	    {YES, 2, "written while the copy runs: the frame is the processor's"},
	};
	const BOOL queued = strcmp(getenv("DTV_FAKE_QUEUE"), "0") != 0;
	const BOOL fenced = queued && strstr(getenv("TEST_BOOT_ARGS"), "dtvmetal_fence=1") != NULL;
	id<MTLTexture> a = over(s);
	unsigned jobs, imports;

	for (unsigned i = 0; i < 3; i++) {
		write_all(s, 0x33);
		if (writes[i].ours) {
			(void)draw_once(a, from);
		}
		jobs = fake.surface_jobs();
		meanwhile_waits = writes[i].waits;
		/* (the fake kernel is not told: it would count a fault, and rightly) */
		meanwhile = ^{
		  fill(s, 0x55);
		};
		(void)draw_once(a, from);
		/* (a texture not used for 100 ms has taken the surface in again) */
		uint8_t frame = texture_holds(a, 0x33) ? 0x33 : BY_GPU;
		check(meanwhile == nil && fake.surface_jobs() == jobs + 1 &&
			  texture_holds(a, frame) && shows(s, frame),
		      writes[i].what);
		fake.wrote(IOSurfaceGetID(s));
		(void)draw_once(a, from);
		check(fake.surface_jobs() == jobs + 2 && fake.faults() == 0 && shows(s, BY_GPU),
		      "for that frame only, and the kernel hears of it");
	}

	if (queued) {
		uint32_t seed = IOSurfaceGetSeed(s);
		MTLTextureDescriptor *shape = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
						 width:WIDTH
						height:HEIGHT
					     mipmapped:NO];
		id<MTLCommandBuffer> work = [queue commandBuffer];

		shape.usage = MTLTextureUsageShaderWrite;
		/* (and another written texture, over no surface) */
		encode_texture(work, paint,
			       [[buffer(0) newTextureWithDescriptor:shape
							     offset:0
							bytesPerRow:WIDTH * 4] autorelease],
			       nil);
		encode_draw(work, a, from);
		jobs = fake.surface_jobs();
		imports = fake.imports();
		fake.fail(1);
		[work commit];
		check(!done(work) && work.error != nil && (fake.surface_jobs() != jobs) == fenced &&
			  (IOSurfaceGetSeed(s) != seed) == fenced,
		      "the drawing fails: the seed says whether the GPU has written");
		check(draw_once(a, from).error == nil && fake.imports() == imports &&
			  fake.faults() == 0 && shows(s, BY_GPU),
		      "and the next frame starts from there");
	}

	/* the surface taken in by a thread that found no copy to wait for, and then waited for
	 * the context while the copy was ordered */
	id<MTLFunction> held = [[look_library newFunctionWithName:@"look_held"] autorelease];
	id<MTLArgumentEncoder> encoder = [[held newArgumentEncoderWithBufferIndex:0] autorelease];
	id<MTLBuffer> arguments = [[device newBufferWithLength:MAX(encoder.encodedLength, 256u)
						       options:0] autorelease];

	[encoder setArgumentBuffer:arguments offset:0];
	for (int how = 0; fenced && how < 2; how++) {
		dispatch_group_t returned = dispatch_group_create();
		dispatch_semaphore_t ordered = dispatch_semaphore_create(0);
		id<MTLTexture> b = over(s);
		__block id<MTLTexture> made = nil;
		id<MTLCommandBuffer> work = [queue commandBuffer];

		write_all(s, 0x33);
		gate(true);
		meanwhile_waits = 0;
		meanwhile = ^{
		  dispatch_semaphore_signal(ordered);
		  usleep(100000);
		};
		encode_draw(work, a, from);
		[work commit];
		dispatch_semaphore_wait(ordered, DISPATCH_TIME_FOREVER);
		dispatch_group_async(returned, dispatch_get_global_queue(0, 0), ^{
		  if (how == 0) {
			  made = [over(s) retain];
		  } else {
			  [encoder setTexture:b atIndex:0];
		  }
		});
		check(dispatch_group_wait(
			  returned, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC)) != 0,
		      how == 0 ? "a new texture made while the copy is ordered waits for it"
			       : "so does an argument encoder");
		gate(false);
		dispatch_group_wait(returned, DISPATCH_TIME_FOREVER);
		check(done(work) && texture_holds(how == 0 ? made : b, BY_GPU),
		      "and has what the GPU wrote");
		[made release];
		dispatch_release(ordered);
		dispatch_release(returned);
	}
}

static void check_gpuout(void)
{
	IOSurfaceRef s = surface_of(WIDTH, WIDTH * 4, 'BGRA'), t = surface();
	id<MTLTexture> from = over(t);
	unsigned imports, jobs;

	fill(t, 0x22);
	@autoreleasepool {
		id<MTLTexture> a = over(s), b = over(s);

		write_all(s, 0x33);
		uint32_t seed = IOSurfaceGetSeed(s);
		id<MTLCommandBuffer> work = draw_once(a, from);

		check(work.status == MTLCommandBufferStatusCompleted && shows(s, BY_GPU),
		      "the GPU writes the surface, and the processor does not");
		/* (and a kernel that follows what is written is told that this move is the driver's) */
		const char *damage = getenv("DTV_FAKE_DAMAGE");
		const BOOL follows = damage != NULL && strcmp(damage, "1") == 0;
		check(IOSurfaceGetSeed(s) != seed && !IOSurfaceIsInUse(s) &&
			  (fake.surface_seed == NULL ||
			   fake.surface_seed(IOSurfaceGetID(s)) == (follows ? IOSurfaceGetSeed(s) : 0)),
		      "the seed says so");
		check(fake.surface_jobs() == 1 && fake.held() == 1, "with one job");
		imports = fake.imports();
		(void)draw_once(a, from);
		(void)draw_once(a, from);
		check(fake.surface_jobs() == 3 && fake.imports() == imports,
		      "the next frames import nothing");
		(void)draw_once(b, from);
		check(fake.surface_jobs() == 4 && fake.held() == 1,
		      "another texture over the surface has the same handle");
		/* (the fake kernel counts a fault for a line left dirty) */
		write_all(s, 0x44);
		(void)draw_once(a, from);
		write_all(s, 0x45);
		(void)draw_once(b, from);
		(void)draw_once(a, from);
		check(fake.surface_jobs() == 7 && fake.faults() == 0 && shows(s, BY_GPU),
		      "the kernel hears of what the processor wrote in between");
		/* two textures over it in one buffer: in order, by the processor */
		work = [queue commandBuffer];
		encode_draw(work, a, from);
		encode_draw(work, b, from);
		[work commit];
		check(done(work) && fake.surface_jobs() == 7,
		      "two over one surface are not ordered");
	}
	check(fake.held() == 0, "the textures gone, the surface is given back");

	/* a frame that comes late: nobody has written the surface since the GPU's copy, so it is not taken
	 * in again. (The fake GPU leaves BY_GPU in the surface, which would show in the texture.) */
	@autoreleasepool {
		MTLTextureDescriptor *shape = [MTLTextureDescriptor
		    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
						 width:WIDTH
						height:HEIGHT
					     mipmapped:NO];
		shape.usage = MTLTextureUsageRenderTarget;
		id<MTLTexture> a = over(s);
		/* a draw that reads `a` is a look at its surface */
		id<MTLTexture> look = [[device newTextureWithDescriptor:shape] autorelease];

		write_all(s, 0x33);
		(void)draw_once(a, from);
		usleep(120000);
		(void)draw_once(look, a);
		check(texture_holds(a, 0x33) && shows(s, BY_GPU),
		      "what only the GPU wrote is not taken in again");
		memset(IOSurfaceGetBaseAddress(s), 0x46, IOSurfaceGetBytesPerRow(s) * HEIGHT);
		fake.wrote(IOSurfaceGetID(s));
		usleep(120000);
		(void)draw_once(look, a);
		check(texture_holds(a, 0x46), "a write without a lock is found by the next look");
		write_all(s, 0x33);
		(void)draw_once(a, from);
		write_all(s, 0x47);
		(void)draw_once(look, a);
		check(texture_holds(a, 0x47), "and one with a lock at once");
	}

	/* memory that may be taken away, and back */
	@autoreleasepool {
		id<MTLTexture> a = over(s);

		write_all(s, 0x33);
		jobs = fake.surface_jobs();
		(void)IOSurfaceSetPurgeable(s, kIOSurfacePurgeableVolatile, NULL);
		(void)draw_once(a, from);
		check(fake.surface_jobs() == jobs, "no job into memory that may be taken away");
		(void)IOSurfaceSetPurgeable(s, kIOSurfacePurgeableNonVolatile, NULL);
		write_all(s, 0x33);
		(void)draw_once(a, from);
		check(fake.surface_jobs() == jobs + 1 && shows(s, BY_GPU),
		      "one when it is kept again");
	}

	/* a copy that fails: the processor's, for this frame and the next, and no error */
	if (strcmp(getenv("DTV_FAKE_QUEUE"), "0") != 0) {
		@autoreleasepool {
			id<MTLTexture> a = over(s);

			write_all(s, 0x33);
			(void)[a getBytes:&(uint32_t){0}
			      bytesPerRow:4
			       fromRegion:MTLRegionMake2D(0, 0, 1, 1)
			      mipmapLevel:0];
			jobs = fake.surface_jobs();
			fake.fail(2);
			id<MTLCommandBuffer> work = draw_once(a, from);

			check(work.error == nil && work.status == MTLCommandBufferStatusCompleted &&
				  fake.surface_jobs() == jobs + 1 && shows(s, 0x33),
			      "a copy that fails is made again by the processor");
			write_all(s, 0x34);
			(void)draw_once(a, from);
			(void)draw_once(over(s), from);
			check(fake.surface_jobs() == jobs + 1 && shows(s, 0x34) && fake.held() == 0,
			      "and the GPU never writes that surface again");
		}
		/* the drawing that fails is the buffer's error, and not the copy's */
		IOSurfaceRef u = surface_of(WIDTH, WIDTH * 4, 'BGRA');
		@autoreleasepool {
			id<MTLTexture> a = over(u);

			write_all(u, 0x33);
			fake.fail(1);
			check(draw_once(a, from).error != nil && draw_once(a, from).error == nil,
			      "a drawing that fails is told once");
			check(shows(u, BY_GPU), "and the GPU writes the next frame");
		}
		end_surface(u);
	}

	/* what the GPU cannot take */
	struct {
		size_t width, row;
		uint32_t format;
		const char *what;
	} shapes[] = {
	    {WIDTH, WIDTH * 4 + 16, 'BGRA', "rows of no multiple of 64 bytes: the processor"},
	    {WIDTH * 2, WIDTH * 8, 'BGRA', "a surface larger than the texture: the processor"},
	};
	for (unsigned i = 0; i < 2; i++) {
		IOSurfaceRef u = surface_of(shapes[i].width, shapes[i].row, shapes[i].format);

		@autoreleasepool {
			write_all(u, 0x33);
			jobs = fake.surface_jobs();
			(void)draw_once(over(u), from);
			check(fake.surface_jobs() == jobs && shows(u, 0x33), shapes[i].what);
		}
		end_surface(u);
	}
	/* one the kernel does not import */
	IOSurfaceRef u = surface();
	@autoreleasepool {
		write_all(u, 0x33);
		jobs = fake.surface_jobs();
		(void)draw_once(over(u), from);
		check(fake.surface_jobs() == jobs && shows(u, 0x33),
		      "a surface the kernel refuses: the processor");
	}
	CFRelease(u);
	u = surface_of(WIDTH, WIDTH * 4, 'BGRA');
	@autoreleasepool {
		check_gpuout_meanwhile(u, from);
	}
	end_surface(u);
	check(fake.held() == 0, "and no handle is left");
	CFRelease(s);
	CFRelease(t);
}

/* ---- -enqueue order ----------------------------------------------------------------------------
 */

static void check_order(void)
{
	IOSurfaceRef s = surface(), t = surface();
	id<MTLTexture> a = over(s), other = over(t);

	fill(s, 0x11);
	fill(t, 0x22);

	/* status transitions: NotEnqueued -> Enqueued (idempotent) -> Committed (enqueue ignored) */
	{
		id<MTLCommandBuffer> head = [queue commandBuffer];
		id<MTLCommandBuffer> held = [queue commandBuffer];
		BOOL ok = head.status == MTLCommandBufferStatusNotEnqueued &&
			  held.status == MTLCommandBufferStatusNotEnqueued;

		[head enqueue];
		ok = ok && head.status == MTLCommandBufferStatusEnqueued;
		[head enqueue]; /* second enqueue does nothing */
		ok = ok && head.status == MTLCommandBufferStatusEnqueued;
		[held enqueue];
		ok = ok && held.status == MTLCommandBufferStatusEnqueued;
		encode_draw(held, a, other);
		[held commit];
		ok = ok && held.status == MTLCommandBufferStatusCommitted;
		[held enqueue]; /* enqueue after commit does nothing */
		ok = ok && held.status == MTLCommandBufferStatusCommitted;
		[head commit];
		ok = ok && done(head) && done(held);
		check(ok, "status is NotEnqueued, Enqueued after -enqueue, Committed after -commit");
	}

	/* all six commit orders of three enqueued buffers (with surface writes so a held buffer
	 * must skip rw_commit_waits in dtvmetal_async=2) */
	{
		static const int perms[6][3] = {
		    {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0},
		};
		BOOL ok = YES;

		for (int p = 0; p < 6; p++) {
			id<MTLCommandBuffer> cbs[3];
			dispatch_group_t done_g = dispatch_group_create();
			__block unsigned seq = 0;

			for (int i = 0; i < 3; i++) {
				cbs[i] = [queue commandBuffer];
				[cbs[i] enqueue];
				encode_draw(cbs[i], a, other);
				dispatch_group_enter(done_g);
				int tag = i + 1;

				[cbs[i] addCompletedHandler:^(id<MTLCommandBuffer> of) {
				  (void)of;
				  seq = seq * 10 + (unsigned)tag;
				  dispatch_group_leave(done_g);
				}];
			}
			for (int k = 0; k < 3; k++) {
				[cbs[perms[p][k]] commit];
			}
			BOOL finished =
			    dispatch_group_wait(
				done_g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
			ok = ok && finished && seq == 123 && done(cbs[2]);
			dispatch_release(done_g);
		}
		check(ok, "three enqueued buffers run in enqueue order in all six commit orders");
	}

	/* two committing threads racing over six enqueued buffers */
	{
		BOOL ok = YES;
		dispatch_queue_t q1 = dispatch_queue_create("order.t1", DISPATCH_QUEUE_SERIAL);
		dispatch_queue_t q2 = dispatch_queue_create("order.t2", DISPATCH_QUEUE_SERIAL);

		for (int round = 0; round < 12 && ok; round++) {
			id<MTLCommandBuffer> cbs[6];
			dispatch_group_t done_g = dispatch_group_create();
			dispatch_group_t committers = dispatch_group_create();
			dispatch_semaphore_t go = dispatch_semaphore_create(0);
			__block unsigned seq = 0;
			__block pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;

			for (int i = 0; i < 6; i++) {
				cbs[i] = [queue commandBuffer];
				[cbs[i] enqueue];
				encode_draw(cbs[i], a, other);
				dispatch_group_enter(done_g);
				int tag = i + 1;

				[cbs[i] addCompletedHandler:^(id<MTLCommandBuffer> of) {
				  (void)of;
				  pthread_mutex_lock(&seq_lock);
				  seq = seq * 10 + (unsigned)tag;
				  pthread_mutex_unlock(&seq_lock);
				  dispatch_group_leave(done_g);
				}];
			}
			id<MTLCommandBuffer> c0 = [cbs[0] retain], c1 = [cbs[1] retain],
					     c2 = [cbs[2] retain], c3 = [cbs[3] retain],
					     c4 = [cbs[4] retain], c5 = [cbs[5] retain];
			BOOL rev = (round & 1) != 0;

			dispatch_group_async(committers, q1, ^{
			  dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER);
			  if (rev) {
				  [c4 commit];
				  [c2 commit];
				  [c0 commit];
			  } else {
				  [c0 commit];
				  [c2 commit];
				  [c4 commit];
			  }
			});
			dispatch_group_async(committers, q2, ^{
			  dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER);
			  if (rev) {
				  [c5 commit];
				  [c3 commit];
				  [c1 commit];
			  } else {
				  [c5 commit];
				  [c1 commit];
				  [c3 commit];
			  }
			});
			dispatch_semaphore_signal(go);
			dispatch_semaphore_signal(go);
			dispatch_group_wait(committers, DISPATCH_TIME_FOREVER);
			BOOL finished =
			    dispatch_group_wait(
				done_g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
			ok = ok && finished && seq == 123456 && done(cbs[5]);
			[c0 release];
			[c1 release];
			[c2 release];
			[c3 release];
			[c4 release];
			[c5 release];
			pthread_mutex_destroy(&seq_lock);
			dispatch_release(go);
			dispatch_release(committers);
			dispatch_release(done_g);
		}
		dispatch_release(q1);
		dispatch_release(q2);
		check(ok, "two committing threads never swap enqueued buffers");
	}

	/* a buffer enqueued and dropped without a commit frees what waited behind it */
	{
		id<MTLCommandBuffer> b = nil, c = nil;
		dispatch_group_t done_g = dispatch_group_create();
		__block unsigned seq = 0;

		@autoreleasepool {
			id<MTLCommandBuffer> dropped = [queue commandBuffer];

			[dropped enqueue];
			b = [[queue commandBuffer] retain];
			c = [[queue commandBuffer] retain];
			[b enqueue];
			[c enqueue];
			encode_draw(b, a, other);
			encode_draw(c, a, other);
			dispatch_group_enter(done_g);
			dispatch_group_enter(done_g);
			[b addCompletedHandler:^(id<MTLCommandBuffer> of) {
			  (void)of;
			  seq = seq * 10 + 2;
			  dispatch_group_leave(done_g);
			}];
			[c addCompletedHandler:^(id<MTLCommandBuffer> of) {
			  (void)of;
			  seq = seq * 10 + 3;
			  dispatch_group_leave(done_g);
			}];
			[c commit];
			[b commit];
			usleep(30000);
			check(seq == 0 && b.status == MTLCommandBufferStatusCommitted &&
				  c.status == MTLCommandBufferStatusCommitted,
			      "held buffers wait while the enqueued head is alive");
		}
		BOOL finished =
		    dispatch_group_wait(done_g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
		    0;
		check(finished && seq == 23 && done(b) && done(c),
		      "dropping the head without commit runs the held buffers in order");
		[b release];
		[c release];
		dispatch_release(done_g);
	}

	/* dropping a middle enqueued buffer */
	{
		id<MTLCommandBuffer> first = [[queue commandBuffer] retain];
		id<MTLCommandBuffer> third = nil;
		dispatch_group_t done_g = dispatch_group_create();
		__block unsigned seq = 0;

		[first enqueue];
		@autoreleasepool {
			id<MTLCommandBuffer> middle = [queue commandBuffer];

			[middle enqueue];
			third = [[queue commandBuffer] retain];
			[third enqueue];
			encode_draw(first, a, other);
			encode_draw(third, a, other);
			dispatch_group_enter(done_g);
			dispatch_group_enter(done_g);
			[first addCompletedHandler:^(id<MTLCommandBuffer> of) {
			  (void)of;
			  seq = seq * 10 + 1;
			  dispatch_group_leave(done_g);
			}];
			[third addCompletedHandler:^(id<MTLCommandBuffer> of) {
			  (void)of;
			  seq = seq * 10 + 3;
			  dispatch_group_leave(done_g);
			}];
			[third commit];
		}
		[first commit];
		BOOL finished =
		    dispatch_group_wait(done_g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
		    0;
		check(finished && seq == 13 && done(third),
		      "dropping a middle enqueued buffer lets what followed run after the head");
		[first release];
		[third release];
		dispatch_release(done_g);
	}

	/* mix with buffers that are only committed (enqueued at the end on -commit) */
	{
		id<MTLCommandBuffer> cb1 = [queue commandBuffer];
		id<MTLCommandBuffer> cb2 = [queue commandBuffer];
		id<MTLCommandBuffer> cb3 = [queue commandBuffer];
		id<MTLCommandBuffer> cb4 = [queue commandBuffer];
		dispatch_group_t done_g = dispatch_group_create();
		__block unsigned seq = 0;
		id<MTLCommandBuffer> all[4] = {cb1, cb2, cb3, cb4};

		[cb1 enqueue];
		[cb2 enqueue];
		for (int i = 0; i < 4; i++) {
			encode_draw(all[i], a, other);
			dispatch_group_enter(done_g);
			int tag = i + 1;

			[all[i] addCompletedHandler:^(id<MTLCommandBuffer> of) {
			  (void)of;
			  seq = seq * 10 + (unsigned)tag;
			  dispatch_group_leave(done_g);
			}];
		}
		[cb3 commit]; /* not enqueued -> appended after cb2 */
		[cb2 commit];
		[cb4 commit]; /* not enqueued -> appended after cb3 */
		[cb1 commit];
		BOOL finished =
		    dispatch_group_wait(done_g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
		    0;
		check(finished && seq == 1234 && done(cb4),
		      "un-enqueued buffers committed behind enqueued ones run at the end");
		dispatch_release(done_g);
	}

	/* waitUntilCompleted, waitUntilScheduled, commitAndWaitUntilSubmitted on a held buffer */
	for (int how = 0; how < 3; how++) {
		static const char *const wait_names[3] = {
		    "-waitUntilCompleted on a held buffer waits for the head",
		    "-waitUntilScheduled on a held buffer waits for the head",
		    "-commitAndWaitUntilSubmitted on a held buffer waits for the head",
		};
		id<MTLCommandBuffer> head = [[queue commandBuffer] retain];
		id<MTLCommandBuffer> held = [[queue commandBuffer] retain];
		dispatch_semaphore_t returned = dispatch_semaphore_create(0);
		dispatch_group_t done_g = dispatch_group_create();
		__block unsigned seq = 0;

		[head enqueue];
		[held enqueue];
		encode_draw(head, a, other);
		encode_draw(held, a, other);
		dispatch_group_enter(done_g);
		dispatch_group_enter(done_g);
		[head addCompletedHandler:^(id<MTLCommandBuffer> of) {
		  (void)of;
		  seq = seq * 10 + 1;
		  dispatch_group_leave(done_g);
		}];
		[held addCompletedHandler:^(id<MTLCommandBuffer> of) {
		  (void)of;
		  seq = seq * 10 + 2;
		  dispatch_group_leave(done_g);
		}];
		if (how != 2) {
			[held commit];
		}
		dispatch_async(dispatch_get_global_queue(0, 0), ^{
		  if (how == 0) {
			  [held waitUntilCompleted];
		  } else if (how == 1) {
			  [held waitUntilScheduled];
		  } else {
			  (void)[(id<WindowServerFlush>)held commitAndWaitUntilSubmitted];
		  }
		  dispatch_semaphore_signal(returned);
		});
		BOOL still_waiting = dispatch_semaphore_wait(
					 returned, dispatch_time(DISPATCH_TIME_NOW,
								 80 * NSEC_PER_MSEC)) != 0;
		check(still_waiting, wait_names[how]);
		[head commit];
		BOOL woke = dispatch_semaphore_wait(
				returned, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
		BOOL handlers =
		    dispatch_group_wait(done_g, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
		    0;
		check(woke && handlers && seq == 12 &&
			  (how != 0 || held.status == MTLCommandBufferStatusCompleted),
		      "and unblocks once the head commits");
		[head release];
		[held release];
		dispatch_release(returned);
		dispatch_release(done_g);
	}

	CFRelease(s);
	CFRelease(t);
}

/* ---- Swift await (-__waitUntilScheduledAsync: / -__waitUntilCompletedAsync:) ------------------
 */

@protocol DtvCommandBufferAwait
- (void)__waitUntilScheduledAsync:(void (^)(id<MTLCommandBuffer>))block;
- (void)__waitUntilCompletedAsync:(void (^)(id<MTLCommandBuffer>))block;
@end

static void check_await(void)
{
	id<MTLBuffer> in = buffer(1), out = buffer(2);

	/* before -commit: runs after every handler of that kind, including one added later,
	 * never on the submission thread */
	{
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		NSMutableArray *words = [[NSMutableArray alloc] init];
		__block pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
		dispatch_semaphore_t awaited = dispatch_semaphore_create(0);
		__block BOOL on_submit = NO;
		__block unsigned calls = 0;

		void (^say)(NSString *) = ^(NSString *w) {
		  pthread_mutex_lock(&log_lock);
		  [words addObject:w];
		  pthread_mutex_unlock(&log_lock);
		};

		encode_add(cb, out, in, nil);
		[cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  say(@"S1");
		}];
		[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  usleep(40000);
		  say(@"H1");
		}];
		[(id<DtvCommandBufferAwait>)cb __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
		  if (rw_on_submission_thread) {
			  on_submit = YES;
		  }
		  calls++;
		  say([NSString stringWithFormat:@"completed(%lu)", (unsigned long)b.status]);
		  dispatch_semaphore_signal(awaited);
		}];
		[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  say(@"H2");
		}];
		usleep(20000);
		check([words count] == 0, "completed await waits for -commit");
		[cb commit];
		BOOL woke = dispatch_semaphore_wait(
				awaited, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
		NSString *joined = [words componentsJoinedByString:@" "];
		check(woke && calls == 1 && !on_submit &&
			  [joined isEqualToString:@"S1 H1 H2 completed(4)"] &&
			  cb.status == MTLCommandBufferStatusCompleted && cb.error == nil,
		      "completed await runs once after every completed handler (including later ones), "
		      "off the submission thread");
		pthread_mutex_destroy(&log_lock);
		[words release];
		dispatch_release(awaited);
	}

	/* scheduled await runs after scheduled handlers (also later ones) and before a slow
	 * completed handler finishes */
	{
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		NSMutableArray *words = [[NSMutableArray alloc] init];
		__block pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
		dispatch_semaphore_t sched_done = dispatch_semaphore_create(0);
		dispatch_semaphore_t comp_done = dispatch_semaphore_create(0);
		__block BOOL on_submit = NO;

		void (^say)(NSString *) = ^(NSString *w) {
		  pthread_mutex_lock(&log_lock);
		  [words addObject:w];
		  pthread_mutex_unlock(&log_lock);
		};

		encode_add(cb, out, in, nil);
		[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  usleep(120000);
		  say(@"H1");
		  dispatch_semaphore_signal(comp_done);
		}];
		[(id<DtvCommandBufferAwait>)cb __waitUntilScheduledAsync:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  if (rw_on_submission_thread) {
			  on_submit = YES;
		  }
		  say(@"scheduled");
		  dispatch_semaphore_signal(sched_done);
		}];
		[cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  say(@"S1");
		}];
		[cb commit];
		BOOL s_woke = dispatch_semaphore_wait(
				  sched_done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
			      0;
		BOOL c_woke = dispatch_semaphore_wait(
				  comp_done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ==
			      0;
		NSString *joined = [words componentsJoinedByString:@" "];
		check(s_woke && c_woke && !on_submit &&
			  [joined isEqualToString:@"S1 scheduled H1"],
		      "scheduled await runs after scheduled handlers and before completed handlers");
		pthread_mutex_destroy(&log_lock);
		[words release];
		dispatch_release(sched_done);
		dispatch_release(comp_done);
	}

	/* already completed buffer (no handlers at all): both awaits fire at once with status 4 */
	{
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		__block BOOL s_now = NO, c_now = NO;
		__block NSUInteger c_status = 0;

		encode_add(cb, out, in, nil);
		[cb commit];
		[cb waitUntilCompleted];
		[(id<DtvCommandBufferAwait>)cb __waitUntilScheduledAsync:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  s_now = YES;
		}];
		[(id<DtvCommandBufferAwait>)cb __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
		  c_now = YES;
		  c_status = b.status;
		}];
		check(s_now && c_now && c_status == MTLCommandBufferStatusCompleted,
		      "both awaits run at once on an already completed buffer");
	}

	/* zero handlers, awaited before -commit */
	{
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		dispatch_semaphore_t s_done = dispatch_semaphore_create(0);
		dispatch_semaphore_t c_done = dispatch_semaphore_create(0);
		__block BOOL on_submit = NO;
		__block NSUInteger c_status = 0;

		encode_add(cb, out, in, nil);
		[(id<DtvCommandBufferAwait>)cb __waitUntilScheduledAsync:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  if (rw_on_submission_thread) {
			  on_submit = YES;
		  }
		  dispatch_semaphore_signal(s_done);
		}];
		[(id<DtvCommandBufferAwait>)cb __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
		  if (rw_on_submission_thread) {
			  on_submit = YES;
		  }
		  c_status = b.status;
		  dispatch_semaphore_signal(c_done);
		}];
		[cb commit];
		BOOL ok = dispatch_semaphore_wait(
			      s_done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 &&
			  dispatch_semaphore_wait(
			      c_done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
		check(ok && !on_submit && c_status == MTLCommandBufferStatusCompleted,
		      "both awaits work with zero handlers and report Completed");
		dispatch_release(s_done);
		dispatch_release(c_done);
	}

	/* a completed handler still running on another thread: await waits for it to finish */
	{
		id<MTLCommandQueue> cq = [device newCommandQueue];
		dispatch_queue_t delivery =
		    dispatch_queue_create("await.delivery", DISPATCH_QUEUE_SERIAL);
		[(DtvMetalCommandQueue *)cq setCompletionQueue:delivery];
		id<MTLCommandBuffer> cb = [cq commandBuffer];
		NSMutableArray *words = [[NSMutableArray alloc] init];
		__block pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
		dispatch_semaphore_t started = dispatch_semaphore_create(0);
		dispatch_semaphore_t awaited = dispatch_semaphore_create(0);

		void (^say)(NSString *) = ^(NSString *w) {
		  pthread_mutex_lock(&log_lock);
		  [words addObject:w];
		  pthread_mutex_unlock(&log_lock);
		};

		encode_add(cb, out, in, nil);
		[cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
		  (void)b;
		  say(@"starts");
		  dispatch_semaphore_signal(started);
		  usleep(120000);
		  say(@"ends");
		}];
		[cb commit];
		dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
		[(id<DtvCommandBufferAwait>)cb __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
		  say([NSString stringWithFormat:@"completed(%lu)", (unsigned long)b.status]);
		  dispatch_semaphore_signal(awaited);
		}];
		BOOL woke = dispatch_semaphore_wait(
				awaited, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
		NSString *joined = [words componentsJoinedByString:@" "];
		check(woke && [joined isEqualToString:@"starts ends completed(4)"],
		      "await started while a completed handler runs waits for it to end");
		pthread_mutex_destroy(&log_lock);
		[words release];
		dispatch_release(started);
		dispatch_release(awaited);
		dispatch_release(delivery);
		[cq release];
	}

	/* failed buffer (error): both awaits still fire and see status Error */
	{
		BOOL ok = YES;
		const BOOL queued =
		    getenv("DTV_FAKE_QUEUE") != NULL && atoi(getenv("DTV_FAKE_QUEUE")) != 0;

		if (queued) {
			for (int late = 0; late < 2; late++) {
				fake.fail(1);
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				dispatch_semaphore_t s_done = dispatch_semaphore_create(0);
				dispatch_semaphore_t c_done = dispatch_semaphore_create(0);
				__block NSUInteger seen_status = 0;
				__block BOOL has_err = NO;

				encode_add(cb, out, in, nil);
				if (late) {
					[cb commit];
					[cb waitUntilCompleted];
				}
				[(id<DtvCommandBufferAwait>)cb
				    __waitUntilScheduledAsync:^(id<MTLCommandBuffer> b) {
				      (void)b;
				      dispatch_semaphore_signal(s_done);
				    }];
				[(id<DtvCommandBufferAwait>)cb
				    __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
				      seen_status = b.status;
				      has_err = b.error != nil;
				      dispatch_semaphore_signal(c_done);
				    }];
				if (!late) {
					[cb commit];
				}
				ok = ok &&
				     dispatch_semaphore_wait(
					 s_done, dispatch_time(DISPATCH_TIME_NOW,
							       5 * NSEC_PER_SEC)) == 0 &&
				     dispatch_semaphore_wait(
					 c_done, dispatch_time(DISPATCH_TIME_NOW,
							       5 * NSEC_PER_SEC)) == 0 &&
				     seen_status == MTLCommandBufferStatusError && has_err;
				dispatch_release(s_done);
				dispatch_release(c_done);
			}
		}
		check(ok, "both awaits fire on a failed buffer and see status Error");
	}

	/* held buffer (enqueued behind another) */
	{
		id<MTLCommandBuffer> head = [queue commandBuffer];
		id<MTLCommandBuffer> held = [queue commandBuffer];
		dispatch_semaphore_t done_s = dispatch_semaphore_create(0);
		__block BOOL on_submit = NO;

		[head enqueue];
		[held enqueue];
		encode_add(head, out, in, nil);
		encode_add(held, out, in, nil);
		[(id<DtvCommandBufferAwait>)held
		    __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
		      (void)b;
		      if (rw_on_submission_thread) {
			      on_submit = YES;
		      }
		      dispatch_semaphore_signal(done_s);
		    }];
		[held commit];
		BOOL still_waiting = dispatch_semaphore_wait(
					 done_s, dispatch_time(DISPATCH_TIME_NOW,
							       40 * NSEC_PER_MSEC)) != 0;
		[head commit];
		BOOL woke = dispatch_semaphore_wait(
				done_s, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
		check(still_waiting && woke && !on_submit,
		      "await on a held buffer waits for the head and fires once it runs");
		dispatch_release(done_s);
	}

	/* race: committing on one thread while another starts awaits */
	{
		unsigned lost = 0, dup = 0;
		__block BOOL on_submit = NO;
		dispatch_queue_t racer = dispatch_queue_create("await.racer", DISPATCH_QUEUE_SERIAL);

		for (int i = 0; i < 300 && lost == 0 && dup == 0; i++) {
			@autoreleasepool {
				id<MTLCommandBuffer> cb = [[queue commandBuffer] retain];
				dispatch_semaphore_t s_done = dispatch_semaphore_create(0);
				dispatch_semaphore_t c1_done = dispatch_semaphore_create(0);
				dispatch_semaphore_t c2_done = dispatch_semaphore_create(0);
				__block int sc = 0, c1c = 0, c2c = 0;

				encode_add(cb, out, in, nil);
				dispatch_async(racer, ^{
				  [(id<DtvCommandBufferAwait>)cb
				      __waitUntilScheduledAsync:^(id<MTLCommandBuffer> b) {
					(void)b;
					if (rw_on_submission_thread) {
						on_submit = YES;
					}
					__atomic_add_fetch(&sc, 1, __ATOMIC_RELAXED);
					dispatch_semaphore_signal(s_done);
				      }];
				  [(id<DtvCommandBufferAwait>)cb
				      __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
					(void)b;
					if (rw_on_submission_thread) {
						on_submit = YES;
					}
					__atomic_add_fetch(&c1c, 1, __ATOMIC_RELAXED);
					dispatch_semaphore_signal(c1_done);
				      }];
				  [(id<DtvCommandBufferAwait>)cb
				      __waitUntilCompletedAsync:^(id<MTLCommandBuffer> b) {
					(void)b;
					if (rw_on_submission_thread) {
						on_submit = YES;
					}
					__atomic_add_fetch(&c2c, 1, __ATOMIC_RELAXED);
					dispatch_semaphore_signal(c2_done);
				      }];
				});
				if (i % 3 == 0) {
					usleep((unsigned)(i % 30));
				}
				[cb commit];
				dispatch_time_t limit =
				    dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC);
				if (dispatch_semaphore_wait(s_done, limit) != 0 ||
				    dispatch_semaphore_wait(c1_done, limit) != 0 ||
				    dispatch_semaphore_wait(c2_done, limit) != 0) {
					lost++;
				}
				if (sc != 1 || c1c != 1 || c2c != 1) {
					dup++;
				}
				[cb waitUntilCompleted];
				dispatch_sync(racer, ^{
				});
				[cb release];
				dispatch_release(s_done);
				dispatch_release(c1_done);
				dispatch_release(c2_done);
			}
		}
		dispatch_release(racer);
		check(lost == 0 && dup == 0 && !on_submit,
		      "no await is lost or run twice next to -commit");
	}
}

static void vis_reset_stub(const uint64_t *vals, unsigned count)
{
	stub_q_begins = stub_q_ends = stub_q_results = 0;
	stub_draw_idx = 0;
	stub_draw_count = count;
	for (unsigned i = 0; i < count && i < 64; i++) {
		stub_draw_samples[i] = vals[i];
	}
	stub_fail_begin = NO;
	stub_fail_result = NO;
	stub_watch_ptr = NULL;
	stub_val_at_dispatch = 0;
	stub_saw_dispatch = NO;
}

static MTLRenderPassDescriptor *vis_pass(id<MTLTexture> rt, id<MTLBuffer> vis, NSUInteger type)
{
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];

	rp.colorAttachments[0].texture = rt;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	rp.visibilityResultBuffer = vis;
	if (type != 0) {
		SEL setType = sel_registerName("setVisibilityResultType:");
		if ([rp respondsToSelector:setType]) {
			((void (*)(id, SEL, NSUInteger))objc_msgSend)(rp, setType, type);
		}
	}
	return rp;
}

static void vis_draw(id<MTLRenderCommandEncoder> e, id<MTLTexture> src)
{
	float color[4] = {1, 1, 1, 1};

	[e setRenderPipelineState:shade];
	[e setFragmentBytes:color length:sizeof(color) atIndex:0];
	[e setFragmentTexture:src atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

/* Driver occlusion query logic: sharing, drawless places, same place twice, accumulate,
 * ordering before compute, refusals, release, zero cost when unused, error handling. */
static void check_visible(void)
{
	static const uint64_t SENTINEL = 0xaaaaaaaaaaaaaaaaULL;
	MTLTextureDescriptor *td =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	id<MTLTexture> rt = [[device newTextureWithDescriptor:td] autorelease];
	id<MTLTexture> src = [[device newTextureWithDescriptor:td] autorelease];
	id<MTLBuffer> vis = [[device newBufferWithLength:64 options:0] autorelease];
	uint64_t *v = (uint64_t *)vis.contents;

	/* 1. Sharing: three neighbouring draws of same pass/buffer/offset/mode share one query */
	{
		const uint64_t s[] = {10, 20, 30};
		vis_reset_stub(s, 3);
		memset(v, 0xaa, 64);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		vis_draw(e, src);
		vis_draw(e, src);
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_begins == 1 && stub_q_ends == 1 && stub_q_results == 1 &&
			  stub_q_live == 0 && v[0] == 60 && v[1] == SENTINEL,
		      "neighbouring draws of same pass/buffer/offset/mode share one query");
	}

	/* 2. Split on different offset, mode, disabled, and same offset revisited */
	{
		const uint64_t s[] = {100, 50, 77, 42, 25};
		vis_reset_stub(s, 5);
		memset(v, 0xaa, 64);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
		vis_draw(e, src); /* uncounted */
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src); /* adds 25 to offset 0 */
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_begins == 4 && stub_q_ends == 4 && stub_q_results == 4 &&
			  stub_q_live == 0 && v[0] == 175 && v[1] == 77 && v[2] == 1 &&
			  v[3] == SENTINEL,
		      "query splits on offset, mode, disabled, and same place adds");
	}

	/* 3. Named places without a draw (mixed with draws, and a pass with no draws at all) */
	{
		const uint64_t s[] = {12};
		vis_reset_stub(s, 1);
		memset(v, 0xaa, 64);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_begins == 1 && v[0] == 12 && v[1] == 0 && v[2] == 0 &&
			  v[3] == SENTINEL,
		      "named places without a draw become 0; unnamed keep their bytes");

		vis_reset_stub(NULL, 0);
		memset(v, 0xaa, 64);
		cb = [queue commandBuffer];
		e = [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:56];
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_begins == 0 && v[0] == 0 && v[7] == 0 && v[1] == SENTINEL,
		      "pass with named places and no draw writes zeros with no query");
	}

	/* 4. Accumulate (MTLVisibilityResultTypeAccumulate = 1) */
	{
		const uint64_t s[] = {50, 50, 50};
		vis_reset_stub(s, 3);
		v[0] = 10;
		v[1] = 10;
		v[2] = 0;
		v[3] = 2;
		v[4] = 5;
		v[5] = SENTINEL;
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 1)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:24];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:32];
		[e endEncoding];
		[cb commit];
		check(done(cb) && v[0] == 60 && v[1] == 10 && v[2] == 1 && v[3] == 3 && v[4] == 5 &&
			  v[5] == SENTINEL,
		      "accumulate adds counts, ORs booleans, preserves drawless and unnamed");
	}

	/* 5. Pass results are written BEFORE a compute pass in the same command buffer */
	{
		const uint64_t s[] = {123};
		vis_reset_stub(s, 1);
		memset(v, 0xaa, 64);
		stub_watch_ptr = v;
		id<MTLBuffer> out = buffer(0);
		id<MTLBuffer> in = buffer(1);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		[e endEncoding];
		encode_add(cb, out, in, nil);
		[cb commit];
		check(done(cb) && stub_saw_dispatch && stub_val_at_dispatch == 123,
		      "pass results are written before a later compute dispatch runs");
	}

	/* 6. Refusals: unaligned, out-of-bounds, overflow, bad mode, missing buffer */
	{
		const uint64_t s[] = {99};
		vis_reset_stub(s, 1);
		memset(v, 0xaa, 64);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:4];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:64];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:60];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:~(NSUInteger)7];
		vis_draw(e, src);
		[e setVisibilityResultMode:(MTLVisibilityResultMode)3 offset:0];
		vis_draw(e, src);
		[e endEncoding];
		[cb commit];
		BOOL untouched = YES;
		for (int i = 0; i < 8; i++) {
			untouched = untouched && v[i] == SENTINEL;
		}
		check(done(cb) && stub_q_begins == 0 && untouched,
		      "unaligned, OOB, overflow and unknown mode are refused and touch nothing");

		vis_reset_stub(s, 1);
		cb = [queue commandBuffer];
		e = [cb renderCommandEncoderWithDescriptor:vis_pass(rt, nil, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
		[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
		vis_draw(e, src);
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_begins == 0,
		      "mode without buffer is refused; disabled without buffer is fine");
	}

	/* 7. Retain/release: work retains the buffer across commit, and releases it after */
	{
		const uint64_t s[] = {7};
		vis_reset_stub(s, 1);
		id<MTLBuffer> owned = [device newBufferWithLength:64 options:0];
		NSUInteger rc_before = [owned retainCount];
		NSUInteger rc_encoded = 0;
		@autoreleasepool {
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, owned, 0)];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			vis_draw(e, src);
			[e endEncoding];
			rc_encoded = [owned retainCount];
			[cb commit];
			(void)done(cb);
		}
		NSUInteger rc_after = [owned retainCount];
		/* Dropped (uncommitted) command buffer also releases the buffer */
		@autoreleasepool {
			id<MTLCommandBuffer> dropped = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [dropped renderCommandEncoderWithDescriptor:vis_pass(rt, owned, 0)];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			vis_draw(e, src);
			[e endEncoding];
		}
		NSUInteger rc_dropped = [owned retainCount];
		check(rc_encoded > rc_before && rc_after == rc_before && rc_dropped == rc_before &&
			  *(uint64_t *)owned.contents == 7,
		      "visibilityResultBuffer is retained by recorded work and released after");
		[owned release];
	}

	/* 8. Unused path pays nothing */
	{
		vis_reset_stub(NULL, 0);
		memset(v, 0xaa, 64);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		vis_draw(e, src);
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_begins == 0 && v[0] == SENTINEL,
		      "pass that never calls setVisibilityResultMode pays nothing");
	}

	/* 9. Failure handling: query_begin NULL and query_result -1 never crash or leak */
	{
		const uint64_t s[] = {11, 22};
		vis_reset_stub(s, 2);
		stub_fail_begin = YES;
		memset(v, 0xaa, 64);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		id<MTLRenderCommandEncoder> e =
		    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_live == 0 && v[0] == 0,
		      "query_begin failure does not crash and writes 0");

		vis_reset_stub(s, 2);
		stub_fail_result = YES;
		memset(v, 0xaa, 64);
		cb = [queue commandBuffer];
		e = [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
		vis_draw(e, src);
		[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
		vis_draw(e, src);
		[e endEncoding];
		[cb commit];
		check(done(cb) && stub_q_results == 2 && stub_q_live == 0,
		      "query_result failure still frees every query of the pass");
	}
}

/* Older library without rwa_query_* or WindowServer: ignored cleanly, zero queries. */
static void check_visible_ignored(void)
{
	static const uint64_t SENTINEL = 0xaaaaaaaaaaaaaaaaULL;
	MTLTextureDescriptor *td =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
							       width:WIDTH
							      height:HEIGHT
							   mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	id<MTLTexture> rt = [[device newTextureWithDescriptor:td] autorelease];
	id<MTLTexture> src = [[device newTextureWithDescriptor:td] autorelease];
	id<MTLBuffer> vis = [[device newBufferWithLength:64 options:0] autorelease];
	uint64_t *v = (uint64_t *)vis.contents;
	const uint64_t s[] = {99};

	vis_reset_stub(s, 1);
	memset(v, 0xaa, 64);
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLRenderCommandEncoder> e =
	    [cb renderCommandEncoderWithDescriptor:vis_pass(rt, vis, 0)];
	[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
	vis_draw(e, src);
	[e endEncoding];
	[cb commit];
	check(done(cb) && stub_q_begins == 0 && v[0] == SENTINEL,
	      "ignored cleanly with zero queries and buffer untouched");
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
	if (strcmp(argv[2], "early") == 0 || strcmp(argv[2], "visible_ws") == 0) {
		setprogname("WindowServer"); /* the only program the argument is for */
	}
	@autoreleasepool {
		NSError *error = nil;

		device =
		    (id<MTLDevice>)[[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL];
		if (device == nil || [(DtvMetalDevice *)device mesaDevice] == NULL) {
			printf("no device\n");
			return 1;
		}
		*(void **)&fake.jobs = dlsym(mesa.handle, "rwa_dryrun_jobs");
		*(void **)&fake.faults = dlsym(mesa.handle, "rwa_dryrun_faults");
		*(void **)&fake.fail = dlsym(mesa.handle, "rwa_dryrun_fail");
		*(void **)&fake.only_read = dlsym(mesa.handle, "rwa_dryrun_only_read");
		*(void **)&fake.surface = dlsym(mesa.handle, "rwa_dryrun_surface");
		*(void **)&fake.wrote = dlsym(mesa.handle, "rwa_dryrun_surface_wrote");
		*(void **)&fake.held = dlsym(mesa.handle, "rwa_dryrun_surfaces_held");
		*(void **)&fake.imports = dlsym(mesa.handle, "rwa_dryrun_imports");
		*(void **)&fake.surface_jobs = dlsym(mesa.handle, "rwa_dryrun_surface_jobs");
		*(void **)&fake.surface_seed = dlsym(mesa.handle, "rwa_dryrun_surface_seed");
		id<MTLLibrary> library =
		    [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];

		if (library == nil) {
			printf("no library: %s\n", error.localizedDescription.UTF8String);
			return 1;
		}
		add = kernel(library, @"add");
		paint = kernel(library, @"paint");
		look = kernel(library, @"look");
		look_library = library;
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
		if (strcmp(argv[2], "fence") == 0) {
			check_fence();
		} else if (strcmp(argv[2], "swap") == 0) {
			check_swap();
		} else if (strcmp(argv[2], "early") == 0) {
			check_early(strstr(getenv("TEST_BOOT_ARGS"), "dtvmetal_early=1") != NULL);
		} else if (strcmp(argv[2], "commit") == 0) {
			check_commit();
		} else if (strcmp(argv[2], "gpuout") == 0) {
			check_gpuout();
		} else if (strcmp(argv[2], "order") == 0) {
			check_order();
		} else if (strcmp(argv[2], "await") == 0) {
			check_await();
		} else if (strcmp(argv[2], "visible") == 0) {
			check_visible();
		} else if (strcmp(argv[2], "visible_old") == 0 ||
			   strcmp(argv[2], "visible_ws") == 0) {
			check_visible_ignored();
		} else if (strcmp(argv[2], "random") == 0 && argc == 5) {
			check_random((unsigned)atoi(argv[3]), atoi(argv[4]));
		} else {
			check_bytes();
		}
	}
	check(fake.faults() == 0, "the kernel refused no job");
	printf("%d checks, %d failed\n", checks, failures);
	return failures != 0;
}
