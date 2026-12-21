/*
 * heap_probe.m — exercise this driver's MTLHeap on the board (tools/gpu/metal/README.md).
 *
 * Built by scripts/build-metal-macos.sh as <dir>/heap-probe (MH_EXECUTE, the same -target as
 * the bundle, so --arch arm64e writes the slice the board's userland runs). It cannot run on
 * a Mac against this driver -- MTLCreateSystemDefaultDevice there answers Apple's own GPU --
 * so it says so and exits 1; on the board, where DtvMetal.bundle is registered, it works a
 * heap of 4 MiB: three buffers written and read back, usedSize checked, one freed and the
 * space allocated again, a texture from the heap, and an over-commit refused. One ok/FAIL
 * line per check and a summary; exit 0 when every check passed.
 *
 * Manual reference counting, like dtv_metal_probe.m (the build uses -fno-objc-arc).
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, failed;

static void
check(BOOL cond, const char *name)
{
	checks++;
	if (!cond) {
		failed++;
	}
	printf("%s %s\n", cond ? "ok" : "FAIL", name);
}

int
main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		const char *cls = device != nil ? class_getName(object_getClass(device)) : NULL;

		if (device == nil) {
			printf("FAIL no Metal device at all\n");
			return 1;
		}
		if (cls == NULL || strcmp(cls, "DtvMetalDevice") != 0) {
			printf("FAIL this probe must run against DtvMetalDevice, not %s\n",
			       cls != NULL ? cls : "(null)");
			[device release];
			return 1;
		}

		MTLHeapDescriptor *desc = [MTLHeapDescriptor new];

		desc.size = 4 * 1024 * 1024;
		desc.storageMode = MTLStorageModeShared;
		id<MTLHeap> heap = [device newHeapWithDescriptor:desc];
		[desc release];
		check(heap != nil, "heap of 4 MiB");
		if (heap == nil) {
			printf("FAIL cannot continue without a heap\n");
			[device release];
			return 1;
		}
		check([heap size] >= 4 * 1024 * 1024, "heap size answers at least what was asked");
		check([heap usedSize] == 0, "a new heap has usedSize 0");
		check([heap device] == device, "the heap answers its device");
		check([heap type] == MTLHeapTypeAutomatic, "the heap is automatic");
		check([heap maxAvailableSizeWithAlignment:256] > 0, "a new heap has room available");

		/* three buffers, written and read back */
		NSUInteger len = 64 * 1024;
		MTLSizeAndAlign sa = [device heapBufferSizeAndAlignWithLength:len options:0];
		id<MTLBuffer> b1, b2, b3;

		check(sa.size >= len && sa.align != 0, "the device answers a buffer size and align");
		b1 = [heap newBufferWithLength:len options:0];
		b2 = [heap newBufferWithLength:len options:0];
		b3 = [heap newBufferWithLength:len options:0];
		check(b1 != nil && b2 != nil && b3 != nil, "three buffers from the heap");
		if (b1 == nil || b2 == nil || b3 == nil) {
			printf("FAIL cannot continue without the buffers\n");
			[heap release];
			[device release];
			return 1;
		}
		check([b1 heap] == heap && [b2 heap] == heap && [b3 heap] == heap,
		      "the buffers answer their heap");
		check([heap usedSize] == 3 * sa.size, "usedSize accounts the three buffers");

		memset([b1 contents], 0x11, len);
		memset([b2 contents], 0x22, len);
		memset([b3 contents], 0x33, len);
		const unsigned char *p1 = [b1 contents], *p2 = [b2 contents], *p3 = [b3 contents];

		check(p1[0] == 0x11 && p1[len - 1] == 0x11, "buffer 1 reads back what was written");
		check(p2[0] == 0x22 && p2[len - 1] == 0x22, "buffer 2 reads back what was written");
		check(p3[0] == 0x33 && p3[len - 1] == 0x33, "buffer 3 reads back what was written");

		/* free one, allocate again: the space comes back and is reused */
		NSUInteger offset2 = [b2 heapOffset];

		[b2 release];
		check([heap usedSize] == 2 * sa.size, "usedSize gives the freed buffer's space back");
		id<MTLBuffer> b4 = [heap newBufferWithLength:len options:0];

		check(b4 != nil, "a buffer fits again once one is freed");
		check(b4 != nil && [b4 heapOffset] == offset2, "the freed space is reused first");
		check([heap usedSize] == 3 * sa.size, "usedSize accounts the new buffer");

		/* a texture from the heap */
		MTLTextureDescriptor *td =
			[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
								     width:64 height:64 mipmapped:NO];
		MTLSizeAndAlign tsa = [device heapTextureSizeAndAlignWithDescriptor:td];
		id<MTLTexture> t;

		check(tsa.size != 0 && tsa.align != 0, "the device answers a texture size and align");
		t = [heap newTextureWithDescriptor:td];
		check(t != nil, "a texture from the heap");
		check(t != nil && [t heap] == heap, "the texture answers its heap");
		check([heap usedSize] == 3 * sa.size + tsa.size, "usedSize accounts the texture");

		/* an allocation that does not fit what is left is refused, as Metal does */
		id<MTLBuffer> tooBig = [heap newBufferWithLength:[heap size] options:0];

		check(tooBig == nil, "an allocation larger than what is left is refused");
		[tooBig release];
		check([heap maxAvailableSizeWithAlignment:256] <= [heap size] - [heap usedSize],
		      "maxAvailableSizeWithAlignment: answers no more than what is left");

		[b1 release];
		[b3 release];
		[b4 release];
		[t release];
		check([heap usedSize] == 0, "usedSize returns to 0 when every resource is released");
		[heap release];
		[device release];

		printf("%u checks, %u failed\n", checks, failed);
		return failed == 0 ? 0 : 1;
	}
}
