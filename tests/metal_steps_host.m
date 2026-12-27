/*
 * metal_steps_host.m: runs a list of Metal steps -- copies, and draws that blend -- and prints the
 * bytes they leave.
 *
 * Built twice by tests/metal_steps.py: over tools/gpu/metal/DtvMetalDevice.m, which it includes,
 * and with TEST_SYSTEM_DEVICE over this Mac's own GPU, whose bytes are the reference.
 *
 *   metal_steps_host FILE.metallib STEPS
 *
 * STEPS is a text file of one step a line. X Y W H are texels, ROW is bytes, OPT is MTLBlitOption
 * or
 * "-" for the method without options:
 *
 *   tex T FORMAT WIDTH HEIGHT LEVELS SLICES SAMPLES     buf B HEX
 *   replace T LEVEL SLICE X Y W H ROW B OFFSET          get T LEVEL SLICE X Y W H ROW B OFFSET
 *   b2t B OFFSET ROW T SLICE LEVEL X Y W H OPT          t2b T SLICE LEVEL X Y W H B OFFSET ROW OPT
 *   t2t T SLICE LEVEL X Y W H T SLICE LEVEL X Y OPT
 *   pipe P FORMAT RGB_SOURCE RGB_DESTINATION RGB_OPERATION ALPHA_SOURCE ALPHA_DESTINATION
 * ALPHA_OPERATION pass T R G B A | pass T                             color R G B A draw P R G B A
 * end commit                                              dump B
 *
 * Textures of every type, what they are made on, and views of a part of them (TYPE is
 * MTLTextureType, USAGE MTLTextureUsage, STORAGE MTLStorageMode, R G B A MTLTextureSwizzle):
 *
 *   make T TYPE FORMAT WIDTH HEIGHT DEPTH LEVELS SLICES SAMPLES USAGE STORAGE
 *   onbuf T B FORMAT WIDTH HEIGHT OFFSET ROW USAGE      poke B HEX
 *   surface S FORMAT WIDTH HEIGHT BYTES                 onsurf T S FORMAT USAGE
 *   surfput S HEX                                       surfget S B
 *   view V T FORMAT TYPE LEVEL LEVELS SLICE SLICES [R G B A]   view V T FORMAT
 *   props T                                             answers SELECTOR
 *
 * and what uses them:
 *
 *   kernel K FUNCTION [INDEX=VALUE ...]                 run K X Y Z [t:T | b:B | a:B ...]
 *   argtex B FUNCTION INDEX ID T                        mips T
 *   whole T T                                           passat T LEVEL SLICE [R G B A]
 *   resolve T T LEVEL SLICE R G B A                     zpass T LEVEL SLICE DEPTH
 *   shade P FORMAT FUNCTION                             bind T
 *   send
 *
 * and passes as macOS's OpenGL makes them (MODE 1 is MTLRenderPassDescriptor's private
 * openGLModeEnabled), over a surface of video:
 *
 *   planes S WIDTH HEIGHT                               planeput S PLANE HEX
 *   planeget S PLANE B
 *   onplane T S PLANE FORMAT USAGE                      viewport X Y W H NEAR FAR
 *   stages P FORMAT DEPTH_FORMAT VERTEX FRAGMENT        bindat T INDEX
 *   glpass MODE T Z R G B A DEPTH                       glpass MODE T - R G B A
 *   vbuf B INDEX                                        fbuf B INDEX
 *   indexed P COUNT B                                   strip P COUNT
 *
 * `run` dispatches X Y Z threads and binds textures and buffers in the order they are given, a:B
 * being an argument buffer that `argtex` filled; INDEX=VALUE gives a kernel a uint function
 * constant. A `view` that is nil prints "view V nil", `props` one line of what a texture says of
 * itself, `answers` whether the device responds to a selector. `shade` makes a pipeline of a
 * fragment function of the library, with no blending, and `bind` gives the pass that is open its
 * texture 0. `send` commits and does not wait: the next `commit` does, for all of them. `planes`
 * makes a '420v' surface, `glpass` clears what it draws into and keeps the depth, `bindat` binds a
 * sampler of texels, not normalized, with the texture, and `indexed` draws triangles of 16-bit
 * indices.
 *
 * Blits, passes and kernels go into one command buffer until `commit`, which prints "commit ok" or
 * the error. `dump` prints "B HEX".
 *
 * It must stay without a window, a layer or a connection to WindowServer: like metal_device_host.m
 * it runs only in a sandbox that refuses WindowServer's services, and stops at once anywhere else.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef TEST_SYSTEM_DEVICE
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#else
#include <sys/sysctl.h>

/* the plug-in reads its switches from the boot arguments: TEST_BOOT_ARGS here, whatever this Mac
 * has */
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

/* TEST_QUEUE: softpipe's fences are enough for dtvmetal_fence=1, which asks for the V3D's queue */
static int test_queued(const struct rwa_device *d)
{
	(void)d;
	return 1;
}
#endif

/* libsystem_sandbox's, which no header declares */
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

#define WORDS 16

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
static id<MTLCommandBuffer> work;
static id<MTLRenderCommandEncoder> pass;
static NSMutableDictionary<NSString *, id> *made;

static void bad(const char *line)
{
	printf("bad step: %.200s\n", line);
	exit(2);
}

static id<MTLCommandBuffer> current(void)
{
	if (work == nil) {
		work = [[queue commandBuffer] retain];
	}
	return work;
}

static void make_texture(char **w)
{
	MTLTextureDescriptor *d = [[[MTLTextureDescriptor alloc] init] autorelease];
	const int slices = atoi(w[6]), samples = atoi(w[7]);

	d.textureType = samples > 1  ? MTLTextureType2DMultisample
			: slices > 1 ? MTLTextureType2DArray
				     : MTLTextureType2D;
	d.pixelFormat = (MTLPixelFormat)atoi(w[2]);
	d.width = (NSUInteger)atoi(w[3]);
	d.height = (NSUInteger)atoi(w[4]);
	d.mipmapLevelCount = (NSUInteger)atoi(w[5]);
	d.arrayLength = (NSUInteger)slices;
	d.sampleCount = (NSUInteger)samples;
	d.storageMode = samples > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
	d.usage = MTLTextureUsageRenderTarget;
	id<MTLTexture> texture = [[device newTextureWithDescriptor:d] autorelease];

	if (texture == nil) {
		bad(w[1]);
	}
	made[@(w[1])] = texture;
}

static void make_buffer(char **w)
{
	const size_t size = strlen(w[2]) / 2;
	id<MTLBuffer> buffer =
	    [[device newBufferWithLength:size options:MTLResourceStorageModeShared] autorelease];
	uint8_t *bytes = buffer.contents;

	for (size_t i = 0; i < size; i++) {
		unsigned byte = 0;

		sscanf(w[2] + 2 * i, "%2x", &byte);
		bytes[i] = (uint8_t)byte;
	}
	made[@(w[1])] = buffer;
}

static void make_pipeline(char **w)
{
	MTLRenderPipelineDescriptor *d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
	NSError *error = nil;

	d.vertexFunction = [[library newFunctionWithName:@"corner"] autorelease];
	d.fragmentFunction = [[library newFunctionWithName:@"flat_color"] autorelease];
	c.pixelFormat = (MTLPixelFormat)atoi(w[2]);
	c.blendingEnabled = YES;
	c.sourceRGBBlendFactor = (MTLBlendFactor)atoi(w[3]);
	c.destinationRGBBlendFactor = (MTLBlendFactor)atoi(w[4]);
	c.rgbBlendOperation = (MTLBlendOperation)atoi(w[5]);
	c.sourceAlphaBlendFactor = (MTLBlendFactor)atoi(w[6]);
	c.destinationAlphaBlendFactor = (MTLBlendFactor)atoi(w[7]);
	c.alphaBlendOperation = (MTLBlendOperation)atoi(w[8]);
	id<MTLRenderPipelineState> state =
	    [[device newRenderPipelineStateWithDescriptor:d error:&error] autorelease];

	if (state == nil) {
		printf("pipe %s refused: %s\n", w[1], error.localizedDescription.UTF8String);
		return;
	}
	made[@(w[1])] = state;
}

/* The words from `at`: X Y W H, or X Y alone for the end a copy goes to. */
static MTLOrigin origin_at(char **at)
{
	return MTLOriginMake((NSUInteger)atoi(at[0]), (NSUInteger)atoi(at[1]), 0);
}

static MTLSize size_at(char **at)
{
	return MTLSizeMake((NSUInteger)atoi(at[2]), (NSUInteger)atoi(at[3]), 1);
}

static void copy_by_processor(char **w, BOOL write)
{
	id<MTLTexture> texture = made[@(w[1])];
	const MTLRegion region = {origin_at(w + 4), size_at(w + 4)};
	const NSUInteger level = (NSUInteger)atoi(w[2]), slice = (NSUInteger)atoi(w[3]);
	const NSUInteger row = (NSUInteger)atoi(w[8]);
	uint8_t *bytes = (uint8_t *)[(id<MTLBuffer>)made[@(w[9])] contents] + atoi(w[10]);

	if (write) {
		[texture replaceRegion:region
			   mipmapLevel:level
				 slice:slice
			     withBytes:bytes
			   bytesPerRow:row
			 bytesPerImage:0];
	} else {
		[texture getBytes:bytes
		      bytesPerRow:row
		    bytesPerImage:0
		       fromRegion:region
		      mipmapLevel:level
			    slice:slice];
	}
}

static void copy_from_buffer(char **w)
{
	id<MTLBlitCommandEncoder> blit = [current() blitCommandEncoder];
	const MTLSize size = size_at(w + 7);
	const NSUInteger row = (NSUInteger)atoi(w[3]);

	if (strcmp(w[11], "-") == 0) {
		[blit copyFromBuffer:made[@(w[1])]
			   sourceOffset:(NSUInteger)atoi(w[2])
		      sourceBytesPerRow:row
		    sourceBytesPerImage:row * size.height
			     sourceSize:size
			      toTexture:made[@(w[4])]
		       destinationSlice:(NSUInteger)atoi(w[5])
		       destinationLevel:(NSUInteger)atoi(w[6])
		      destinationOrigin:origin_at(w + 7)];
	} else {
		[blit copyFromBuffer:made[@(w[1])]
			   sourceOffset:(NSUInteger)atoi(w[2])
		      sourceBytesPerRow:row
		    sourceBytesPerImage:row * size.height
			     sourceSize:size
			      toTexture:made[@(w[4])]
		       destinationSlice:(NSUInteger)atoi(w[5])
		       destinationLevel:(NSUInteger)atoi(w[6])
		      destinationOrigin:origin_at(w + 7)
				options:(MTLBlitOption)atoi(w[11])];
	}
	[blit endEncoding];
}

static void copy_to_buffer(char **w)
{
	id<MTLBlitCommandEncoder> blit = [current() blitCommandEncoder];
	const MTLSize size = size_at(w + 4);
	const NSUInteger row = (NSUInteger)atoi(w[10]);

	if (strcmp(w[11], "-") == 0) {
		[blit copyFromTexture:made[@(w[1])]
				 sourceSlice:(NSUInteger)atoi(w[2])
				 sourceLevel:(NSUInteger)atoi(w[3])
				sourceOrigin:origin_at(w + 4)
				  sourceSize:size
				    toBuffer:made[@(w[8])]
			   destinationOffset:(NSUInteger)atoi(w[9])
		      destinationBytesPerRow:row
		    destinationBytesPerImage:row * size.height];
	} else {
		[blit copyFromTexture:made[@(w[1])]
				 sourceSlice:(NSUInteger)atoi(w[2])
				 sourceLevel:(NSUInteger)atoi(w[3])
				sourceOrigin:origin_at(w + 4)
				  sourceSize:size
				    toBuffer:made[@(w[8])]
			   destinationOffset:(NSUInteger)atoi(w[9])
		      destinationBytesPerRow:row
		    destinationBytesPerImage:row * size.height
				     options:(MTLBlitOption)atoi(w[11])];
	}
	[blit endEncoding];
}

/* the method with options is <MTLBlitCommandEncoderSPI>'s */
@protocol TestTextureCopyOptions
- (void)copyFromTexture:(id<MTLTexture>)source
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	      toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
		options:(MTLBlitOption)options;
@end

static void copy_between_textures(char **w)
{
	id<MTLBlitCommandEncoder> blit = [current() blitCommandEncoder];

	if (strcmp(w[13], "-") == 0) {
		[blit copyFromTexture:made[@(w[1])]
			  sourceSlice:(NSUInteger)atoi(w[2])
			  sourceLevel:(NSUInteger)atoi(w[3])
			 sourceOrigin:origin_at(w + 4)
			   sourceSize:size_at(w + 4)
			    toTexture:made[@(w[8])]
		     destinationSlice:(NSUInteger)atoi(w[9])
		     destinationLevel:(NSUInteger)atoi(w[10])
		    destinationOrigin:origin_at(w + 11)];
	} else {
		[(id<TestTextureCopyOptions>)blit copyFromTexture:made[@(w[1])]
						      sourceSlice:(NSUInteger)atoi(w[2])
						      sourceLevel:(NSUInteger)atoi(w[3])
						     sourceOrigin:origin_at(w + 4)
						       sourceSize:size_at(w + 4)
							toTexture:made[@(w[8])]
						 destinationSlice:(NSUInteger)atoi(w[9])
						 destinationLevel:(NSUInteger)atoi(w[10])
						destinationOrigin:origin_at(w + 11)
							  options:(MTLBlitOption)atoi(w[13])];
	}
	[blit endEncoding];
}

static void begin_pass(char **w, int words)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];

	d.colorAttachments[0].texture = made[@(w[1])];
	d.colorAttachments[0].storeAction = MTLStoreActionStore;
	d.colorAttachments[0].loadAction = words > 2 ? MTLLoadActionClear : MTLLoadActionLoad;
	if (words > 2) {
		d.colorAttachments[0].clearColor =
		    MTLClearColorMake(atof(w[2]), atof(w[3]), atof(w[4]), atof(w[5]));
	}
	pass = [[current() renderCommandEncoderWithDescriptor:d] retain];
}

static void draw(char **w)
{
	const float color[4] = {strtof(w[2], NULL), strtof(w[3], NULL), strtof(w[4], NULL),
				strtof(w[5], NULL)};

	[pass setRenderPipelineState:made[@(w[1])]];
	[pass setFragmentBytes:color length:sizeof(color) atIndex:0];
	[pass drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

static void make_any_texture(char **w)
{
	MTLTextureDescriptor *d = [[[MTLTextureDescriptor alloc] init] autorelease];

	d.textureType = (MTLTextureType)atoi(w[2]);
	d.pixelFormat = (MTLPixelFormat)atoi(w[3]);
	d.width = (NSUInteger)atoi(w[4]);
	d.height = (NSUInteger)atoi(w[5]);
	d.depth = (NSUInteger)atoi(w[6]);
	d.mipmapLevelCount = (NSUInteger)atoi(w[7]);
	d.arrayLength = (NSUInteger)atoi(w[8]);
	d.sampleCount = (NSUInteger)atoi(w[9]);
	d.usage = (MTLTextureUsage)atoi(w[10]);
	d.storageMode = (MTLStorageMode)atoi(w[11]);
	id<MTLTexture> texture = [[device newTextureWithDescriptor:d] autorelease];

	if (texture == nil) {
		bad(w[1]);
	}
	made[@(w[1])] = texture;
}

static MTLTextureDescriptor *flat_descriptor(char **w)
{
	MTLTextureDescriptor *d = [[[MTLTextureDescriptor alloc] init] autorelease];

	d.pixelFormat = (MTLPixelFormat)atoi(w[0]);
	d.width = (NSUInteger)atoi(w[1]);
	d.height = (NSUInteger)atoi(w[2]);
	d.storageMode = MTLStorageModeShared;
	return d;
}

static void make_texture_on_buffer(char **w)
{
	id<MTLBuffer> buffer = made[@(w[2])];
	MTLTextureDescriptor *d = flat_descriptor(w + 3);

	d.usage = (MTLTextureUsage)atoi(w[8]);
	id<MTLTexture> texture =
	    [[buffer newTextureWithDescriptor:d
				       offset:(NSUInteger)atoi(w[6])
				  bytesPerRow:(NSUInteger)atoi(w[7])] autorelease];

	if (texture == nil) {
		bad(w[1]);
	}
	made[@(w[1])] = texture;
}

static void bytes_of_hex(uint8_t *to, const char *hex, size_t room)
{
	for (size_t i = 0; i < room && hex[2 * i] != '\0'; i++) {
		unsigned byte = 0;

		sscanf(hex + 2 * i, "%2x", &byte);
		to[i] = (uint8_t)byte;
	}
}

static void make_surface(char **w)
{
	const NSDictionary *d = @{
		(id)kIOSurfaceWidth : @(atoi(w[3])),
		(id)kIOSurfaceHeight : @(atoi(w[4])),
		(id)kIOSurfaceBytesPerElement : @(atoi(w[5])),
		(id)kIOSurfacePixelFormat : @(atoi(w[2])),
	};
	IOSurfaceRef surface = IOSurfaceCreate((CFDictionaryRef)d);

	if (surface == NULL) {
		bad(w[1]);
	}
	made[@(w[1])] = [(id)surface autorelease];
}

/* The surface's rows, packed, from or to a buffer's bytes. */
static void copy_surface(IOSurfaceRef surface, uint8_t *bytes, BOOL write)
{
	const size_t row = IOSurfaceGetWidth(surface) * IOSurfaceGetBytesPerElement(surface);
	const IOSurfaceLockOptions how = write ? 0 : kIOSurfaceLockReadOnly;

	IOSurfaceLock(surface, how, NULL);
	for (size_t y = 0; y < IOSurfaceGetHeight(surface); y++) {
		uint8_t *at = (uint8_t *)IOSurfaceGetBaseAddress(surface) +
			      y * IOSurfaceGetBytesPerRow(surface);

		memcpy(write ? at : bytes + y * row, write ? bytes + y * row : at, row);
	}
	IOSurfaceUnlock(surface, how, NULL);
}

static void fill_surface(char **w)
{
	const size_t size = strlen(w[2]) / 2;
	uint8_t *bytes = calloc(1, size);

	bytes_of_hex(bytes, w[2], size);
	copy_surface((IOSurfaceRef)made[@(w[1])], bytes, YES);
	free(bytes);
}

static void make_texture_on_surface(char **w)
{
	IOSurfaceRef surface = (IOSurfaceRef)made[@(w[2])];
	MTLTextureDescriptor *d = [[[MTLTextureDescriptor alloc] init] autorelease];

	d.pixelFormat = (MTLPixelFormat)atoi(w[3]);
	d.width = IOSurfaceGetWidth(surface);
	d.height = IOSurfaceGetHeight(surface);
	d.storageMode = MTLStorageModeShared;
	d.usage = (MTLTextureUsage)atoi(w[4]);
	id<MTLTexture> texture = [[device newTextureWithDescriptor:d iosurface:surface
							     plane:0] autorelease];

	if (texture == nil) {
		bad(w[1]);
	}
	made[@(w[1])] = texture;
}

static NSRange range_at(char **at)
{
	return NSMakeRange((NSUInteger)atoi(at[0]), (NSUInteger)atoi(at[1]));
}

static void make_view(char **w, int words)
{
	id<MTLTexture> of = made[@(w[2])], view;
	const MTLPixelFormat format = (MTLPixelFormat)atoi(w[3]);

	if (words == 4) {
		view = [of newTextureViewWithPixelFormat:format];
	} else if (words == 9) {
		view = [of newTextureViewWithPixelFormat:format
					     textureType:(MTLTextureType)atoi(w[4])
						  levels:range_at(w + 5)
						  slices:range_at(w + 7)];
	} else {
		view = [of newTextureViewWithPixelFormat:format
					     textureType:(MTLTextureType)atoi(w[4])
						  levels:range_at(w + 5)
						  slices:range_at(w + 7)
						 swizzle:MTLTextureSwizzleChannelsMake(
							     (MTLTextureSwizzle)atoi(w[9]),
							     (MTLTextureSwizzle)atoi(w[10]),
							     (MTLTextureSwizzle)atoi(w[11]),
							     (MTLTextureSwizzle)atoi(w[12]))];
	}
	if (view == nil) {
		printf("view %s nil\n", w[1]);
		return;
	}
	made[@(w[1])] = [view autorelease];
}

/* the name a step gave an object, "nil", or "?" for one that no step made */
static const char *name_of(id object)
{
	if (object == nil) {
		return "nil";
	}
	for (NSString *name in made) {
		if (made[name] == object) {
			return name.UTF8String;
		}
	}
	return "?";
}

@protocol TestResourceSPI
- (id)rootResource;
- (NSUInteger)numFaces;
@end

static void say_properties(char **w)
{
	id<MTLTexture> t = made[@(w[1])];
	const MTLTextureSwizzleChannels swizzle = t.swizzle;

	printf("props %s type=%lu format=%lu size=%lux%lux%lu levels=%lu slices=%lu samples=%lu "
	       "faces=%lu parent=%s@%lu,%lu root=%s buffer=%s@%lu,%lu swizzle=%d,%d,%d,%d\n",
	       w[1], (unsigned long)t.textureType, (unsigned long)t.pixelFormat,
	       (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth,
	       (unsigned long)t.mipmapLevelCount, (unsigned long)t.arrayLength,
	       (unsigned long)t.sampleCount, (unsigned long)[(id<TestResourceSPI>)t numFaces],
	       name_of(t.parentTexture), (unsigned long)t.parentRelativeLevel,
	       (unsigned long)t.parentRelativeSlice, name_of([(id<TestResourceSPI>)t rootResource]),
	       name_of(t.buffer), (unsigned long)t.bufferOffset, (unsigned long)t.bufferBytesPerRow,
	       swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
}

static void make_kernel(char **w, int words)
{
	NSError *error = nil;
	MTLFunctionConstantValues *values = [[[MTLFunctionConstantValues alloc] init] autorelease];

	for (int i = 3; i < words; i++) {
		unsigned index = 0, value = 0;

		if (sscanf(w[i], "%u=%u", &index, &value) != 2) {
			bad(w[i]);
		}
		[values setConstantValue:&value type:MTLDataTypeUInt atIndex:index];
	}
	id<MTLFunction> function = words > 3 ? [library newFunctionWithName:@(w[2])
							     constantValues:values
								      error:&error]
					     : [library newFunctionWithName:@(w[2])];
	id<MTLComputePipelineState> state = nil;
	if (function != nil) {
		state = [[device newComputePipelineStateWithFunction:[function autorelease]
							       error:&error] autorelease];
	}

	if (state == nil) {
		printf("pipe %s refused: %s\n", w[1], error.localizedDescription.UTF8String);
		return;
	}
	made[@(w[1])] = state;
}

static void run_kernel(char **w, int words)
{
	id<MTLComputeCommandEncoder> encoder = [current() computeCommandEncoder];
	NSUInteger textures = 0, buffers = 0;

	[encoder setComputePipelineState:made[@(w[1])]];
	for (int i = 5; i < words; i++) {
		id object = made[@(w[i] + 2)];

		if (w[i][0] == 't') {
			[encoder setTexture:object atIndex:textures++];
			continue;
		}
		[encoder setBuffer:object offset:0 atIndex:buffers++];
		if (w[i][0] == 'a') {
			for (NSString *name in made) {
				if ([made[name] conformsToProtocol:@protocol(MTLTexture)]) {
					[encoder useResource:made[name] usage:MTLResourceUsageRead];
				}
			}
		}
	}
	[encoder dispatchThreads:MTLSizeMake((NSUInteger)atoi(w[2]), (NSUInteger)atoi(w[3]),
					     (NSUInteger)atoi(w[4]))
	    threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
	[encoder endEncoding];
}

/* texture T at [[id(ID)]] of the argument buffer that FUNCTION reads at buffer INDEX */
static void encode_texture(char **w)
{
	id<MTLFunction> function = [[library newFunctionWithName:@(w[2])] autorelease];
	id<MTLArgumentEncoder> encoder =
	    [[function newArgumentEncoderWithBufferIndex:(NSUInteger)atoi(w[3])] autorelease];

	if (encoder == nil) {
		bad(w[2]);
	}
	[encoder setArgumentBuffer:made[@(w[1])] offset:0];
	[encoder setTexture:made[@(w[5])] atIndex:(NSUInteger)atoi(w[4])];
}

static void make_shading_pipeline(char **w)
{
	MTLRenderPipelineDescriptor *d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	NSError *error = nil;

	d.vertexFunction = [[library newFunctionWithName:@"corner"] autorelease];
	d.fragmentFunction = [[library newFunctionWithName:@(w[3])] autorelease];
	d.colorAttachments[0].pixelFormat = (MTLPixelFormat)atoi(w[2]);
	id<MTLRenderPipelineState> state =
	    [[device newRenderPipelineStateWithDescriptor:d error:&error] autorelease];

	if (state == nil) {
		printf("pipe %s refused: %s\n", w[1], error.localizedDescription.UTF8String);
		return;
	}
	made[@(w[1])] = state;
}

static void begin_pass_at(char **w, int words)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];

	d.colorAttachments[0].texture = made[@(w[1])];
	d.colorAttachments[0].level = (NSUInteger)atoi(w[2]);
	d.colorAttachments[0].slice = (NSUInteger)atoi(w[3]);
	d.colorAttachments[0].storeAction = MTLStoreActionStore;
	d.colorAttachments[0].loadAction = words > 4 ? MTLLoadActionClear : MTLLoadActionLoad;
	if (words > 4) {
		d.colorAttachments[0].clearColor =
		    MTLClearColorMake(atof(w[4]), atof(w[5]), atof(w[6]), atof(w[7]));
	}
	pass = [[current() renderCommandEncoderWithDescriptor:d] retain];
}

/* a multisample texture cleared, and resolved into a level and slice of another */
static void clear_and_resolve(char **w)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];

	d.colorAttachments[0].texture = made[@(w[1])];
	d.colorAttachments[0].resolveTexture = made[@(w[2])];
	d.colorAttachments[0].resolveLevel = (NSUInteger)atoi(w[3]);
	d.colorAttachments[0].resolveSlice = (NSUInteger)atoi(w[4]);
	d.colorAttachments[0].loadAction = MTLLoadActionClear;
	d.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
	d.colorAttachments[0].clearColor =
	    MTLClearColorMake(atof(w[5]), atof(w[6]), atof(w[7]), atof(w[8]));
	[[current() renderCommandEncoderWithDescriptor:d] endEncoding];
}

/* a pass of a depth attachment alone, cleared */
static void clear_depth(char **w)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];

	d.depthAttachment.texture = made[@(w[1])];
	d.depthAttachment.level = (NSUInteger)atoi(w[2]);
	d.depthAttachment.slice = (NSUInteger)atoi(w[3]);
	d.depthAttachment.loadAction = MTLLoadActionClear;
	d.depthAttachment.storeAction = MTLStoreActionStore;
	d.depthAttachment.clearDepth = atof(w[4]);
	[[current() renderCommandEncoderWithDescriptor:d] endEncoding];
}

static void make_planes(char **w)
{
	const int width = atoi(w[2]), height = atoi(w[3]);
	NSDictionary *luma = @{
		(id)kIOSurfacePlaneWidth : @(width),
		(id)kIOSurfacePlaneHeight : @(height),
		(id)kIOSurfacePlaneBytesPerElement : @1,
	};
	NSDictionary *chroma = @{
		(id)kIOSurfacePlaneWidth : @(width / 2),
		(id)kIOSurfacePlaneHeight : @(height / 2),
		(id)kIOSurfacePlaneBytesPerElement : @2,
	};
	IOSurfaceRef surface = IOSurfaceCreate((CFDictionaryRef) @{
		(id)kIOSurfaceWidth : @(width),
		(id)kIOSurfaceHeight : @(height),
		(id)kIOSurfacePixelFormat : @((uint32_t)'420v'),
		(id)kIOSurfacePlaneInfo : @[ luma, chroma ],
	});

	if (surface == NULL) {
		bad(w[1]);
	}
	made[@(w[1])] = [(id)surface autorelease];
}

/* A plane's rows, packed: from HEX, or to a buffer. */
static void copy_plane(char **w, BOOL write)
{
	IOSurfaceRef surface = (IOSurfaceRef)made[@(w[1])];
	const size_t plane = (size_t)atoi(w[2]);
	const IOSurfaceLockOptions how = write ? 0 : kIOSurfaceLockReadOnly;
	uint8_t *bytes = write ? NULL : [(id<MTLBuffer>)made[@(w[3])] contents];

	IOSurfaceLock(surface, how, NULL);
	const size_t row = IOSurfaceGetWidthOfPlane(surface, plane) *
			   IOSurfaceGetBytesPerElementOfPlane(surface, plane);
	for (size_t y = 0; y < IOSurfaceGetHeightOfPlane(surface, plane); y++) {
		uint8_t *at = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, plane) +
			      y * IOSurfaceGetBytesPerRowOfPlane(surface, plane);

		if (write) {
			bytes_of_hex(at, w[3] + 2 * y * row, row);
		} else {
			memcpy(bytes + y * row, at, row);
		}
	}
	IOSurfaceUnlock(surface, how, NULL);
}

static void make_texture_on_plane(char **w)
{
	IOSurfaceRef surface = (IOSurfaceRef)made[@(w[2])];
	const size_t plane = (size_t)atoi(w[3]);
	MTLTextureDescriptor *d = [[[MTLTextureDescriptor alloc] init] autorelease];

	d.pixelFormat = (MTLPixelFormat)atoi(w[4]);
	d.width = IOSurfaceGetWidthOfPlane(surface, plane);
	d.height = IOSurfaceGetHeightOfPlane(surface, plane);
	d.storageMode = MTLStorageModeShared;
	d.usage = (MTLTextureUsage)atoi(w[5]);
	id<MTLTexture> texture = [[device newTextureWithDescriptor:d iosurface:surface
							     plane:plane] autorelease];

	if (texture == nil) {
		bad(w[1]);
	}
	made[@(w[1])] = texture;
}

static void make_pipeline_of_stages(char **w)
{
	MTLRenderPipelineDescriptor *d = [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	NSError *error = nil;

	d.vertexFunction = [[library newFunctionWithName:@(w[4])] autorelease];
	d.fragmentFunction = [[library newFunctionWithName:@(w[5])] autorelease];
	d.colorAttachments[0].pixelFormat = (MTLPixelFormat)atoi(w[2]);
	d.depthAttachmentPixelFormat = (MTLPixelFormat)atoi(w[3]);
	id<MTLRenderPipelineState> state =
	    [[device newRenderPipelineStateWithDescriptor:d error:&error] autorelease];

	if (state == nil) {
		printf("pipe %s refused: %s\n", w[1], error.localizedDescription.UTF8String);
		return;
	}
	made[@(w[1])] = state;
}

@protocol TestPassSPI
- (void)setOpenGLModeEnabled:(BOOL)enabled;
@end

static void begin_opengl_pass(char **w, int words)
{
	MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];

	[(id<TestPassSPI>)d setOpenGLModeEnabled:atoi(w[1]) != 0];
	d.colorAttachments[0].texture = made[@(w[2])];
	d.colorAttachments[0].storeAction = MTLStoreActionStore;
	d.colorAttachments[0].loadAction = MTLLoadActionClear;
	d.colorAttachments[0].clearColor =
	    MTLClearColorMake(atof(w[4]), atof(w[5]), atof(w[6]), atof(w[7]));
	if (words == 9) {
		d.depthAttachment.texture = made[@(w[3])];
		d.depthAttachment.storeAction = MTLStoreActionStore;
		d.depthAttachment.loadAction = MTLLoadActionClear;
		d.depthAttachment.clearDepth = atof(w[8]);
	}
	pass = [[current() renderCommandEncoderWithDescriptor:d] retain];
	if (words == 9) {
		MTLDepthStencilDescriptor *z =
		    [[[MTLDepthStencilDescriptor alloc] init] autorelease];

		z.depthCompareFunction = MTLCompareFunctionAlways;
		z.depthWriteEnabled = YES;
		made[@"depth kept"] = [[device newDepthStencilStateWithDescriptor:z] autorelease];
		[pass setDepthStencilState:made[@"depth kept"]];
	}
}

static void bind_texels(char **w)
{
	MTLSamplerDescriptor *d = [[[MTLSamplerDescriptor alloc] init] autorelease];
	NSString *kept = [@"sampler of " stringByAppendingString:@(w[1])];
	const NSUInteger index = (NSUInteger)atoi(w[2]);

	d.normalizedCoordinates = NO;
	made[kept] = [[device newSamplerStateWithDescriptor:d] autorelease];
	[pass setFragmentTexture:made[@(w[1])] atIndex:index];
	[pass setFragmentSamplerState:made[kept] atIndex:index];
}

/* The steps of OpenGL's passes; NO for another step. */
static BOOL step_of_opengl(char **w, int words)
{
	if (strcmp(w[0], "planes") == 0 && words == 4) {
		make_planes(w);
	} else if (strcmp(w[0], "planeput") == 0 && words == 4) {
		copy_plane(w, YES);
	} else if (strcmp(w[0], "planeget") == 0 && words == 4) {
		copy_plane(w, NO);
	} else if (strcmp(w[0], "onplane") == 0 && words == 6) {
		make_texture_on_plane(w);
	} else if (strcmp(w[0], "stages") == 0 && words == 6) {
		make_pipeline_of_stages(w);
	} else if (strcmp(w[0], "glpass") == 0 && (words == 8 || words == 9)) {
		begin_opengl_pass(w, words);
	} else if (strcmp(w[0], "viewport") == 0 && words == 7) {
		[pass setViewport:(MTLViewport){atof(w[1]), atof(w[2]), atof(w[3]), atof(w[4]),
						atof(w[5]), atof(w[6])}];
	} else if (strcmp(w[0], "vbuf") == 0 && words == 3) {
		[pass setVertexBuffer:made[@(w[1])] offset:0 atIndex:(NSUInteger)atoi(w[2])];
	} else if (strcmp(w[0], "fbuf") == 0 && words == 3) {
		[pass setFragmentBuffer:made[@(w[1])] offset:0 atIndex:(NSUInteger)atoi(w[2])];
	} else if (strcmp(w[0], "bindat") == 0 && words == 3) {
		bind_texels(w);
	} else if (strcmp(w[0], "indexed") == 0 && words == 4) {
		[pass setRenderPipelineState:made[@(w[1])]];
		[pass drawIndexedPrimitives:MTLPrimitiveTypeTriangle
				 indexCount:(NSUInteger)atoi(w[2])
				  indexType:MTLIndexTypeUInt16
				indexBuffer:made[@(w[3])]
			  indexBufferOffset:0];
	} else if (strcmp(w[0], "strip") == 0 && words == 3) {
		[pass setRenderPipelineState:made[@(w[1])]];
		[pass drawPrimitives:MTLPrimitiveTypeTriangleStrip
			 vertexStart:0
			 vertexCount:(NSUInteger)atoi(w[2])];
	} else {
		return NO;
	}
	return YES;
}

/* The steps of textures made on something, of views and of what uses them; NO for another step. */
static BOOL step_of_views(char **w, int words)
{
	if (strcmp(w[0], "make") == 0 && words == 12) {
		make_any_texture(w);
	} else if (strcmp(w[0], "onbuf") == 0 && words == 9) {
		make_texture_on_buffer(w);
	} else if (strcmp(w[0], "poke") == 0 && words == 3) {
		id<MTLBuffer> buffer = made[@(w[1])];

		bytes_of_hex(buffer.contents, w[2], buffer.length);
	} else if (strcmp(w[0], "surface") == 0 && words == 6) {
		make_surface(w);
	} else if (strcmp(w[0], "onsurf") == 0 && words == 5) {
		make_texture_on_surface(w);
	} else if (strcmp(w[0], "surfput") == 0 && words == 3) {
		fill_surface(w);
	} else if (strcmp(w[0], "surfget") == 0 && words == 3) {
		copy_surface((IOSurfaceRef)made[@(w[1])], [(id<MTLBuffer>)made[@(w[2])] contents],
			     NO);
	} else if (strcmp(w[0], "view") == 0 && (words == 4 || words == 9 || words == 13)) {
		make_view(w, words);
	} else if (strcmp(w[0], "props") == 0 && words == 2) {
		say_properties(w);
	} else if (strcmp(w[0], "answers") == 0 && words == 2) {
		printf("answers %s %d\n", w[1],
		       [(NSObject *)device respondsToSelector:sel_registerName(w[1])]);
	} else if (strcmp(w[0], "kernel") == 0 && words >= 3) {
		make_kernel(w, words);
	} else if (strcmp(w[0], "run") == 0 && words >= 5) {
		run_kernel(w, words);
	} else if (strcmp(w[0], "argtex") == 0 && words == 6) {
		encode_texture(w);
	} else if (strcmp(w[0], "mips") == 0 && words == 2) {
		id<MTLBlitCommandEncoder> blit = [current() blitCommandEncoder];

		[blit generateMipmapsForTexture:made[@(w[1])]];
		[blit endEncoding];
	} else if (strcmp(w[0], "whole") == 0 && words == 3) {
		id<MTLBlitCommandEncoder> blit = [current() blitCommandEncoder];

		[blit copyFromTexture:made[@(w[1])] toTexture:made[@(w[2])]];
		[blit endEncoding];
	} else if (strcmp(w[0], "passat") == 0 && (words == 4 || words == 8)) {
		begin_pass_at(w, words);
	} else if (strcmp(w[0], "resolve") == 0 && words == 9) {
		clear_and_resolve(w);
	} else if (strcmp(w[0], "zpass") == 0 && words == 5) {
		clear_depth(w);
	} else if (strcmp(w[0], "shade") == 0 && words == 4) {
		make_shading_pipeline(w);
	} else if (strcmp(w[0], "bind") == 0 && words == 2) {
		[pass setFragmentTexture:made[@(w[1])] atIndex:0];
	} else if (strcmp(w[0], "send") == 0 && words == 1) {
		[current() commit];
		[work release];
		work = nil;
	} else {
		return NO;
	}
	return YES;
}

static void commit(void)
{
	[current() commit];
	[work waitUntilCompleted];
	if (work.status == MTLCommandBufferStatusCompleted) {
		printf("commit ok\n");
	} else {
		printf("commit error: %s\n", work.error.localizedDescription.UTF8String);
	}
	[work release];
	work = nil;
}

static void dump(char **w)
{
	id<MTLBuffer> buffer = made[@(w[1])];
	const uint8_t *bytes = buffer.contents;

	printf("%s ", w[1]);
	for (NSUInteger i = 0; i < buffer.length; i++) {
		printf("%02x", bytes[i]);
	}
	printf("\n");
}

static void step(char *line)
{
	char *w[WORDS] = {0};
	int words = 0;

	for (char *at = strtok(line, " \n"); at != NULL && words < WORDS;
	     at = strtok(NULL, " \n")) {
		w[words++] = at;
	}
	if (words == 0) {
		return;
	}
	if (strcmp(w[0], "tex") == 0 && words == 8) {
		make_texture(w);
	} else if (strcmp(w[0], "buf") == 0 && words == 3) {
		make_buffer(w);
	} else if (strcmp(w[0], "replace") == 0 && words == 11) {
		copy_by_processor(w, YES);
	} else if (strcmp(w[0], "get") == 0 && words == 11) {
		copy_by_processor(w, NO);
	} else if (strcmp(w[0], "b2t") == 0 && words == 12) {
		copy_from_buffer(w);
	} else if (strcmp(w[0], "t2b") == 0 && words == 12) {
		copy_to_buffer(w);
	} else if (strcmp(w[0], "t2t") == 0 && words == 14) {
		copy_between_textures(w);
	} else if (strcmp(w[0], "pipe") == 0 && words == 9) {
		make_pipeline(w);
	} else if (strcmp(w[0], "pass") == 0 && (words == 2 || words == 6)) {
		begin_pass(w, words);
	} else if (strcmp(w[0], "color") == 0 && words == 5) {
		[pass setBlendColorRed:strtof(w[1], NULL)
				 green:strtof(w[2], NULL)
				  blue:strtof(w[3], NULL)
				 alpha:strtof(w[4], NULL)];
	} else if (strcmp(w[0], "draw") == 0 && words == 6) {
		draw(w);
	} else if (strcmp(w[0], "end") == 0) {
		[pass endEncoding];
		[pass release];
		pass = nil;
	} else if (strcmp(w[0], "commit") == 0) {
		commit();
	} else if (strcmp(w[0], "dump") == 0 && words == 2) {
		dump(w);
	} else if (!step_of_views(w, words) && !step_of_opengl(w, words)) {
		bad(line);
	}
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
	if (argc != 3) {
		return 2;
	}
	@autoreleasepool {
		NSError *error = nil;
		char *line = NULL;
		size_t room = 0;
		FILE *steps = fopen(argv[2], "r");

#ifdef TEST_SYSTEM_DEVICE
		device = MTLCreateSystemDefaultDevice();
#else
		device =
		    (id<MTLDevice>)[[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL];
		if ([(DtvMetalDevice *)device mesaDevice] == NULL) {
			device = nil;
		}
		if (getenv("TEST_QUEUE") != NULL) {
			mesa.queued = test_queued;
		}
#endif
		if (device == nil) {
			printf("no device\n");
			return 3;
		}
		library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])]
					      error:&error];
		if (library == nil || steps == NULL) {
			printf("no library or no steps: %s\n",
			       error.localizedDescription.UTF8String);
			return 1;
		}
		queue = [device newCommandQueue];
		made = [[NSMutableDictionary alloc] init];
		while (getline(&line, &room, steps) > 0) {
			@autoreleasepool {
				step(line);
			}
		}
		free(line);
		fclose(steps);
	}
	printf("end\n");
	return 0;
}
