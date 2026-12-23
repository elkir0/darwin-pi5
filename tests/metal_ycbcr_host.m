/*
 * metal_ycbcr_host.m: tests/guest/ycbcr_guest.m over the Metal plug-in's own objects.
 *
 * Built by tests/test_metal_ycbcr.py. It includes DtvMetalDevice.m, as metal_steps_host.m does, and
 * gives the program its device in the place of the system's.
 *
 * "metal_ycbcr_host driver" is what only the driver can be asked: how much it loads and stores, and
 * what it keeps in memory.
 *
 * TEST_BOOT_ARGS stands for the boot arguments, and TEST_QUEUE says that the device queues its
 * jobs, which dtvmetal_fence=1 asks for.
 *
 * It must stay without a window, a layer or a connection to WindowServer: like metal_device_host.m
 * it runs only in a sandbox that refuses WindowServer's services, and stops at once anywhere else.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int test_sysctlbyname(const char *name, void *old, size_t *size, void *new, size_t new_size)
{
	const char *args = getenv("TEST_BOOT_ARGS");

	if (strcmp(name, "kern.bootargs") != 0) {
		return sysctlbyname(name, old, size, new, new_size);
	}
	*size = strlcpy(old, args != NULL ? args : "", *size) + 1;
	return 0;
}

#define sysctlbyname test_sysctlbyname
#include "DtvMetalDevice.m"
#undef sysctlbyname

static int test_queued(const struct rwa_device *d)
{
	(void)d;
	return 1;
}

static id<MTLDevice> test_device(void)
{
	id<MTLDevice> made =
	    (id<MTLDevice>)[[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL];

	if ([(DtvMetalDevice *)made mesaDevice] == NULL) {
		return nil;
	}
	if (getenv("TEST_QUEUE") != NULL) {
		mesa.queued = test_queued;
	}
	return made;
}

#define MTLCreateSystemDefaultDevice test_device
#define main guest_main
#include "guest/ycbcr_guest.m"
#undef main

static id ivar_of(id object, const char *name)
{
	return object_getIvar(object, class_getInstanceVariable(object_getClass(object), name));
}

/* The texture a target draws into now, or nil. */
static id picture_of(id<MTLTexture> texture)
{
	return ivar_of(ivar_of(((DtvMetalYCbCrTexture *)texture)->_target, "_picture"), "texture");
}

static void draw_part(id<MTLCommandBuffer> work, id<MTLTexture> target, MTLScissorRect box)
{
	id<MTLRenderCommandEncoder> to = pass(work, target, nil, NULL);

	[to setScissorRect:box];
	[to setFragmentTexture:texture_on(NULL, 125, 0, 62, 32) atIndex:0];
	triangle(to, pipeline(@"pixels", 500, 0, false));
	[to endEncoding];
}

/* The works of a command buffer that are not the program's: each its pipeline and its box. */
static NSString *works(id<MTLCommandBuffer> work, NSUInteger since)
{
	NSMutableString *all = [NSMutableString string];
	NSArray *recorded = ivar_of(work, "_work");

	for (NSUInteger i = since; i < recorded.count; i++) {
		DtvMetalWork *w = recorded[i];
		const char *name = w->render != nil ? w->render->_traceLabel : "";

		[all appendFormat:@"%s%s", i > since ? "; " : "",
				  strncmp(name, "rw_ycbcr_", 9) == 0 ? name + 9
				  : w->clearOnly		     ? "clear"
								     : "draw"];
		if (w->hasScissor) {
			[all appendFormat:@" %u,%u %ux%u", w->scissor[0], w->scissor[1],
					  w->scissor[2], w->scissor[3]];
		}
	}
	return all;
}

static void did(id<MTLCommandBuffer> work, NSUInteger since, NSString *want, const char *name)
{
	NSString *got = works(work, since);

	said([got isEqual:want] ? NULL : got.UTF8String, "%s", name);
}

static void driver_cases(void)
{
	const struct format *f = &formats[0];
	IOSurfaceRef surface = surface_of(f, 62, 32, NULL);
	const MTLScissorRect part = {11, 5, 34, 20};
	const double grey[5] = {0.5, 0.5, 0, 0, 1};

	@autoreleasepool {
		id<MTLTexture> target = texture_on(surface, 500, 0, 62, 32);
		id<MTLCommandBuffer> work = [queue commandBuffer];
		NSUInteger since = 0;

		draw_part(work, target, part);
		did(work, since,
		    @"load_fragment 10,4 36x22; draw 11,5 34x20; luma_fragment 11,5 34x20; "
		    @"chroma_fragment 5,2 18x11",
		    "a pass loads and stores what its draws reach, and whole chroma samples");
		since = [(id)work dtvWorkCount];
		draw_part(work, target, part);
		did(work, since,
		    @"draw 11,5 34x20; luma_fragment 11,5 34x20; chroma_fragment 5,2 18x11",
		    "a second pass there loads nothing");
		since = [(id)work dtvWorkCount];
		draw_part(work, target, (MTLScissorRect){0, 0, 12, 12});
		did(work, since,
		    @"load_fragment 0,0 12x12; draw 0,0 12x12; luma_fragment 0,0 12x12; "
		    @"chroma_fragment 0,0 6x6",
		    "one elsewhere does");
		/* the surface written behind the target's back, through a texture of its luma */
		id<MTLTexture> luma = [texture_on(surface, 10, 0, 62, 32) autorelease];

		[pass(work, luma, nil, grey) endEncoding];
		since = [(id)work dtvWorkCount];
		draw_part(work, target, (MTLScissorRect){0, 0, 12, 12});
		did(work, since,
		    @"load_fragment 0,0 12x12; draw 0,0 12x12; luma_fragment 0,0 12x12; "
		    @"chroma_fragment 0,0 6x6",
		    "and one after the surface was drawn into otherwise");
		since = [(id)work dtvWorkCount];
		[pass(work, target, nil, NULL) endEncoding];
		did(work, since, @"", "a pass that does nothing is nothing");
		[pass(work, target, nil, grey) endEncoding];
		did(work, since, @"clear; luma_fragment; chroma_fragment",
		    "one that clears stores everything, and loads nothing");
		said(finish(work), "all of it runs");

		since = 0;
		work = [queue commandBuffer];
		draw_part(work, target, part);
		did(work, since,
		    @"load_fragment 10,4 36x22; draw 11,5 34x20; luma_fragment 11,5 34x20; "
		    @"chroma_fragment 5,2 18x11",
		    "another command buffer loads again");
		since = [(id)work dtvWorkCount];
		id<MTLBlitCommandEncoder> copy = [work blitCommandEncoder];

		[copy copyFromTexture:target
			  sourceSlice:0
			  sourceLevel:0
			 sourceOrigin:MTLOriginMake(0, 0, 0)
			   sourceSize:MTLSizeMake(62, 32, 1)
			    toTexture:texture_on(NULL, 115, 0, 62, 32)
		     destinationSlice:0
		     destinationLevel:0
		    destinationOrigin:MTLOriginMake(0, 0, 0)];
		[copy endEncoding];
		did(work, since, @"", "a copy from a target is left out");
		said(finish(work), "and the buffer ends well");

		uint8_t bytes[16] = {7};

		[target getBytes:bytes
		     bytesPerRow:16
		      fromRegion:MTLRegionMake2D(0, 0, 2, 1)
		     mipmapLevel:0];
		[target replaceRegion:MTLRegionMake2D(0, 0, 2, 1)
			  mipmapLevel:0
			    withBytes:bytes
			  bytesPerRow:16];
		said([target newTextureViewWithPixelFormat:115] != nil || bytes[0] != 7 ? "it has"
											: NULL,
		     "a target has no bytes and no view");
		said(target.iosurface != surface || target.iosurfacePlane != 0 ? "it does not"
									       : NULL,
		     "it names its surface");

		said(picture_of(target) == nil ? "it has none" : NULL,
		     "a target in use has a picture");
		sleep(4);
		said(picture_of(target) != nil ? "it has it still" : NULL,
		     "and gives it back 3 seconds later");
		work = [queue commandBuffer];
		draw_part(work, target, part);
		said(finish(work)
			 ?: picture_of(target) == nil ? "it has none"
						      : NULL,
		     "until it is drawn into again");
		/* a pass that is open for longer than that ends as any other */
		work = [queue commandBuffer];
		id<MTLRenderCommandEncoder> to = pass(work, target, nil, grey);

		[((DtvMetalYCbCrTexture *)target)->_target forgetAfter:0];
		[to endEncoding];
		said(finish(work), "a pass whose picture was given back ends");
		struct samples got = samples_of(f, 62, 32);

		move(surface, f, &got, false);
		/* (half of 219, over 16) */
		said(abs(got.luma[0] - 126) > 1 ? "it was not stored" : NULL, "and is stored");
		samples_free(&got);
		[target release];
	}
	said(CFGetRetainCount(surface) != 1 ? "something keeps it" : NULL,
	     "a target that is released keeps no surface");
	CFRelease(surface);
}

/* libsystem_sandbox's, which no header declares */
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

int main(int argc, char **argv)
{
	static const char *const services[] = {
	    "com.apple.windowserver.active", "com.apple.windowserver", "com.apple.CARenderServer"};

	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		if (sandbox_check(getpid(), "mach-lookup", GLOBAL_NAME_QUIETLY, services[i]) != 1) {
			printf("%s can be reached: nothing is run\n", services[i]);
			return 4;
		}
	}
	const int failed = guest_main(argc, argv);

	if (argc > 1 && strcmp(argv[1], "driver") == 0) {
		cases = failures = 0;
		driver_cases();
		printf("ycbcr: %d cases, %d failed\n", cases, failures);
		return failures != 0;
	}
	return failed;
}
