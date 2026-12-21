/*
 * msaa_probe.m — exercise 4x MSAA and its resolve on the board (tools/gpu/metal/README.md).
 *
 * Built by scripts/build-metal-macos.sh as <dir>/msaa-probe (MH_EXECUTE, the same -target as
 * the bundle, so --arch arm64e writes the slice the board's userland runs). It asks the device
 * whether it supports 4 samples, makes a four-sample MTLTextureType2DMultisample RGBA8
 * texture and a one-sample one, compiles a triangle and a flat colour at run time with
 * newLibraryWithSource:, draws the triangle into the four-sample attachment with
 * MTLStoreActionMultisampleResolve into the one-sample texture, and reads the result back:
 * a pixel well inside the triangle must be the triangle's colour, a pixel well outside must
 * be the clear colour, and at least one pixel on the edge must be strictly between the two --
 * the proof that four samples were taken and resolved. One ok/FAIL line per check, with the
 * values; exit 0 when every check passed.
 *
 * It runs against whatever device MTLCreateSystemDefaultDevice answers: on the board that is
 * DtvMetalDevice (which answers yes to four samples only when dtvmetal_msaa= names this
 * program), on a Mac it is Apple's own GPU, where every check must pass too.
 *
 * Manual reference counting, like dtv_metal_probe.m (the build uses -fno-objc-arc).
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

#define TARGET_SIZE 64u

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

/* The shader, compiled at run time: a triangle whose hypotenuse crosses pixel interiors
 * (on a 64x64 target its edge is the line row = column + 6.4 in pixel-corner
 * coordinates), and a flat opaque red. */
static const char kShaders[] =
	"#include <metal_stdlib>\n"
	"using namespace metal;\n"
	"vertex float4 vs_triangle(uint vid [[vertex_id]]) {\n"
	"    float2 p = vid == 0 ? float2(-0.9, -0.9)\n"
	"		: (vid == 1 ? float2(0.7, -0.9) : float2(-0.9, 0.7));\n"
	"    return float4(p, 0.0, 1.0);\n"
	"}\n"
	"fragment float4 fs_flat() {\n"
	"    return float4(1.0, 0.0, 0.0, 1.0);\n"
	"}\n";

int
main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();

		if (device == nil) {
			printf("FAIL no Metal device at all\n");
			return 1;
		}
		printf("device: %s\n", [[device name] UTF8String]);
		check([device supportsTextureSampleCount:4], "the device supports 4 samples");

		/* The four-sample attachment and the one-sample texture it resolves into. */
		MTLTextureDescriptor *msaaDesc =
			[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
								     width:TARGET_SIZE
								    height:TARGET_SIZE
								 mipmapped:NO];
		msaaDesc.textureType = MTLTextureType2DMultisample;
		msaaDesc.sampleCount = 4;
		msaaDesc.usage = MTLTextureUsageRenderTarget;
		/* texture2DDescriptorWithPixelFormat: is a convenience constructor: the
		 * descriptor is autoreleased under -fno-objc-arc, like the encoder and the
		 * command buffer below */
		id<MTLTexture> msaa = [device newTextureWithDescriptor:msaaDesc];
		check(msaa != nil, "a 4-sample RGBA8 multisample texture");
		if (msaa == nil) {
			printf("FAIL cannot continue without the attachment\n");
			[device release];
			return 1;
		}

		MTLTextureDescriptor *oneDesc =
			[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
								     width:TARGET_SIZE
								    height:TARGET_SIZE
								 mipmapped:NO];
		oneDesc.usage = MTLTextureUsageRenderTarget;
		oneDesc.storageMode = MTLStorageModeShared;
		id<MTLTexture> one = [device newTextureWithDescriptor:oneDesc];
		check(one != nil, "a 1-sample RGBA8 texture to resolve into");
		if (one == nil) {
			printf("FAIL cannot continue without the resolve texture\n");
			[msaa release];
			[device release];
			return 1;
		}

		/* The triangle and its flat colour, compiled now. */
		NSError *error = nil;
		id<MTLLibrary> library =
			[device newLibraryWithSource:[NSString stringWithUTF8String:kShaders]
					   options:nil
						     error:&error];
		check(library != nil, "newLibraryWithSource: compiles the triangle and the colour");
		if (library == nil) {
			printf("FAIL %s\n", [[error localizedDescription] UTF8String]);
			[one release];
			[msaa release];
			[device release];
			return 1;
		}
		id<MTLFunction> vs = [library newFunctionWithName:@"vs_triangle"];
		id<MTLFunction> fs = [library newFunctionWithName:@"fs_flat"];
		check(vs != nil && fs != nil, "both functions are in the library");

		MTLRenderPipelineDescriptor *pipeDesc = [MTLRenderPipelineDescriptor new];
		pipeDesc.vertexFunction = vs;
		pipeDesc.fragmentFunction = fs;
		pipeDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
		/* The pipeline's own sample count (default 1) must match the pass's
		 * attachment, or the draw rasterizes one sample and the resolve
		 * averages four. */
		pipeDesc.rasterSampleCount = 4;
		id<MTLRenderPipelineState> pipe =
			[device newRenderPipelineStateWithDescriptor:pipeDesc error:&error];
		[pipeDesc release];
		[vs release];
		[fs release];
		[library release];
		check(pipe != nil, "a render pipeline for the pair");
		if (pipe == nil) {
			printf("FAIL %s\n", [[error localizedDescription] UTF8String]);
			[one release];
			[msaa release];
			[device release];
			return 1;
		}

		/* The draw, resolved into the one-sample texture at the end of the pass. */
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
		pass.colorAttachments[0].texture = msaa;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
		pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
		pass.colorAttachments[0].resolveTexture = one;
		id<MTLCommandQueue> queue = [device newCommandQueue];
		id<MTLCommandBuffer> buffer = [queue commandBuffer];
		id<MTLRenderCommandEncoder> encoder =
			[buffer renderCommandEncoderWithDescriptor:pass];
		[pass release];
		[encoder setRenderPipelineState:pipe];
		[encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
		[encoder endEncoding];
		/* the encoder and the command buffer come from convenience methods and are
		 * autoreleased under -fno-objc-arc: the pool releases them, not us */
		[buffer commit];
		[buffer waitUntilCompleted];
		check([buffer status] == MTLCommandBufferStatusCompleted,
		      "the draw and its resolve completed");
		[queue release];
		[pipe release];

		/* Read the resolved texture back and find the three kinds of pixel. */
		unsigned char *pixels = malloc(TARGET_SIZE * TARGET_SIZE * 4);

		if (pixels == NULL) {
			printf("FAIL out of memory reading back the target\n");
			[one release];
			[msaa release];
			[device release];
			return 1;
		}
		[one getBytes:pixels
		    bytesPerRow:TARGET_SIZE * 4
		    fromRegion:MTLRegionMake2D(0, 0, TARGET_SIZE, TARGET_SIZE)
		    mipmapLevel:0];
		[one release];
		[msaa release];
		[device release];

		const unsigned char triangle[4] = {255, 0, 0, 255};
		const unsigned char clear[4] = {0, 0, 0, 255};
		int inside = -1, outside = -1, between = 0;
		unsigned char insideValue[4] = {0, 0, 0, 0}, outsideValue[4] = {0, 0, 0, 0};
		unsigned char betweenValue[4] = {0, 0, 0, 0};
		unsigned insideX = 0, insideY = 0, outsideX = 0, outsideY = 0;

		for (unsigned y = 0; y < TARGET_SIZE; y++) {
			for (unsigned x = 0; x < TARGET_SIZE; x++) {
				const unsigned char *p = &pixels[(y * TARGET_SIZE + x) * 4];
				/* strictly between: every channel inside the two endpoints'
				 * range and at least one strictly inside it -- a pixel merely
				 * different from both (all zeros, say) is not between */
				BOOL within = YES;
				BOOL strictly = NO;

				for (unsigned c = 0; c < 4; c++) {
					unsigned char lo = triangle[c] < clear[c] ? triangle[c] : clear[c];
					unsigned char hi = triangle[c] < clear[c] ? clear[c] : triangle[c];

					if (p[c] < lo || p[c] > hi) {
						within = NO;
					}
					if (p[c] > lo && p[c] < hi) {
						strictly = YES;
					}
				}
				if (memcmp(p, triangle, 4) != 0 && memcmp(p, clear, 4) != 0 && within &&
				    strictly) {
					between++;
					if (between == 1) {
						memcpy(betweenValue, p, 4);
					}
					continue;
				}
				/* "well inside" / "well outside": the pixel and all eight of its
				 * neighbours agree, so it is not within one pixel of an edge. */
				BOOL surrounded = YES;
				for (int dy = -1; dy <= 1 && surrounded; dy++) {
					for (int dx = -1; dx <= 1 && surrounded; dx++) {
						int nx = (int)x + dx, ny = (int)y + dy;

						if (nx < 0 || ny < 0 || nx >= (int)TARGET_SIZE ||
						    ny >= (int)TARGET_SIZE) {
							surrounded = NO;
							break;
						}
						if (memcmp(&pixels[(ny * TARGET_SIZE + nx) * 4], p, 4) !=
						    0) {
							surrounded = NO;
						}
					}
				}
				if (!surrounded) {
					continue;
				}
				if (inside < 0 && memcmp(p, triangle, 4) == 0) {
					inside = (int)(y * TARGET_SIZE + x);
					insideX = x;
					insideY = y;
					memcpy(insideValue, p, 4);
				}
				if (outside < 0 && memcmp(p, clear, 4) == 0) {
					outside = (int)(y * TARGET_SIZE + x);
					outsideX = x;
					outsideY = y;
					memcpy(outsideValue, p, 4);
				}
			}
		}
		free(pixels);

		check(inside >= 0, "a pixel well inside the triangle is its colour");
		if (inside >= 0) {
			printf("     inside pixel %u,%u: %u,%u,%u,%u\n", insideX, insideY,
			       insideValue[0], insideValue[1], insideValue[2], insideValue[3]);
		}
		check(outside >= 0, "a pixel well outside the triangle is the clear colour");
		if (outside >= 0) {
			printf("     outside pixel %u,%u: %u,%u,%u,%u\n", outsideX, outsideY,
			       outsideValue[0], outsideValue[1], outsideValue[2], outsideValue[3]);
		}
		check(between > 0, "at least one pixel on the edge is strictly between the two");
		if (between > 0) {
			printf("     %d edge pixel%s strictly between, the first %u,%u,%u,%u\n",
			       between, between == 1 ? "" : "s", betweenValue[0], betweenValue[1],
			       betweenValue[2], betweenValue[3]);
		}

		printf("%u checks, %u failed\n", checks, failed);
		return failed == 0 ? 0 : 1;
	}
}
