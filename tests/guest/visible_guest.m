/*
 * visible_guest: occlusion queries (setVisibilityResultMode:offset:) offscreen, for this Mac and
 * the Pi.
 *
 *   xcrun --sdk macosx clang -arch arm64 -O2 -fobjc-arc \
 *       -framework Foundation -framework Metal -framework CoreGraphics \
 *       -o visible_guest visible_guest.m
 *
 * One line per case, "right (...)" or "WRONG (...)", then "N case(s) wrong"; the exit status is
 * 0 when none failed.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char shaders[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Out { float4 position [[position]]; };\n"
    "vertex Out vs(uint i [[vertex_id]], constant float4 *p [[buffer(0)]]) {\n"
    "    Out o; o.position = p[i]; return o;\n"
    "}\n"
    "fragment float4 fs() { return float4(1.0, 0.0, 0.0, 1.0); }\n"
    "kernel void read_vis(device const uint *vis [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "    uint i [[thread_position_in_grid]]) {\n"
    "    out[i] = (i % 2 == 0) ? (vis[i] + 1000u) : vis[i];\n"
    "}\n";

static const float full_tri[3][4] = {
    {-1.0f, -1.0f, 0.5f, 1.0f},
    {3.0f, -1.0f, 0.5f, 1.0f},
    {-1.0f, 3.0f, 0.5f, 1.0f},
};

static const float half_quad[6][4] = {
    {-1.0f, -1.0f, 0.5f, 1.0f}, {0.0f, -1.0f, 0.5f, 1.0f}, {-1.0f, 1.0f, 0.5f, 1.0f},
    {0.0f, -1.0f, 0.5f, 1.0f},	{0.0f, 1.0f, 0.5f, 1.0f},  {-1.0f, 1.0f, 0.5f, 1.0f},
};

static const float near_half_quad[6][4] = {
    {-1.0f, -1.0f, 0.25f, 1.0f}, {0.0f, -1.0f, 0.25f, 1.0f}, {-1.0f, 1.0f, 0.25f, 1.0f},
    {0.0f, -1.0f, 0.25f, 1.0f},	 {0.0f, 1.0f, 0.25f, 1.0f},  {-1.0f, 1.0f, 0.25f, 1.0f},
};

static const uint64_t SENTINEL = 0xaaaaaaaaaaaaaaaaULL;

static id<MTLDevice> dev;
static id<MTLLibrary> lib;
static id<MTLCommandQueue> queue;
static int bad;

static void say(const char *what, BOOL ok, const char *detail, id<MTLCommandBuffer> cb)
{
	BOOL failed = !ok || (cb != nil && cb.error != nil);

	printf("%-16s %s (%s)%s%s\n", what, failed ? "WRONG" : "right", detail,
	       (cb != nil && cb.error != nil) ? " " : "",
	       (cb != nil && cb.error != nil) ? cb.error.localizedDescription.UTF8String : "");
	bad += failed ? 1 : 0;
}

static id<MTLRenderPipelineState> make_pso(MTLPixelFormat depthFmt, NSUInteger samples)
{
	NSError *error = nil;
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];

	pd.vertexFunction = [lib newFunctionWithName:@"vs"];
	pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	pd.depthAttachmentPixelFormat = depthFmt;
	pd.rasterSampleCount = samples;
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];

	if (pso == nil) {
		printf("pipeline failed: %s\n",
		       error != nil ? error.localizedDescription.UTF8String : "unknown");
		bad++;
	}
	return pso;
}

static id<MTLTexture> make_rt(MTLPixelFormat fmt, NSUInteger samples)
{
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
										      width:16
										     height:16
										  mipmapped:NO];

	td.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
	td.sampleCount = samples;
	td.usage = MTLTextureUsageRenderTarget;
	return [dev newTextureWithDescriptor:td];
}

static MTLRenderPassDescriptor *make_pass(id<MTLTexture> rt, id<MTLTexture> depth,
					  id<MTLBuffer> vis, NSUInteger visType)
{
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];

	rp.colorAttachments[0].texture = rt;
	rp.colorAttachments[0].loadAction = MTLLoadActionClear;
	rp.colorAttachments[0].storeAction = MTLStoreActionStore;
	if (depth != nil) {
		rp.depthAttachment.texture = depth;
		rp.depthAttachment.loadAction = MTLLoadActionClear;
		rp.depthAttachment.storeAction = MTLStoreActionDontCare;
		rp.depthAttachment.clearDepth = 1.0;
	}
	rp.visibilityResultBuffer = vis;
	if (visType != 0) {
		SEL setType = sel_registerName("setVisibilityResultType:");
		if ([rp respondsToSelector:setType]) {
			((void (*)(id, SEL, NSUInteger))objc_msgSend)(rp, setType, visType);
		}
	}
	return rp;
}

static void draw_verts(id<MTLRenderCommandEncoder> e, const float (*verts)[4], NSUInteger count)
{
	[e setVertexBytes:verts length:count * sizeof(float[4]) atIndex:0];
	[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:count];
}

int main(void)
{
	@autoreleasepool {
		setbuf(stdout, NULL);
		dev = MTLCreateSystemDefaultDevice();
		if (dev == nil) {
			printf("no Metal device\n");
			return 2;
		}
		NSError *error = nil;
		printf("device %s\n", dev.name.UTF8String);
		lib = [dev newLibraryWithSource:@(shaders) options:nil error:&error];
		if (lib == nil) {
			printf("no library: %s\n", error.description.UTF8String);
			return 2;
		}
		queue = [dev newCommandQueue];

		id<MTLRenderPipelineState> pso = make_pso(MTLPixelFormatInvalid, 1);
		id<MTLRenderPipelineState> psoDepth = make_pso(MTLPixelFormatDepth32Float, 1);
		id<MTLRenderPipelineState> psoMsaa = make_pso(MTLPixelFormatInvalid, 4);
		id<MTLComputePipelineState> comp =
		    [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"read_vis"]
						       error:&error];
		if (pso == nil || psoDepth == nil || psoMsaa == nil || comp == nil) {
			printf("pipeline setup failed\n");
			return 2;
		}

		id<MTLTexture> rt = make_rt(MTLPixelFormatRGBA8Unorm, 1);
		id<MTLTexture> depth = make_rt(MTLPixelFormatDepth32Float, 1);
		id<MTLTexture> rtMsaa = make_rt(MTLPixelFormatRGBA8Unorm, 4);
		id<MTLBuffer> vis = [dev newBufferWithLength:128
						     options:MTLResourceStorageModeShared];
		uint64_t *v = (uint64_t *)vis.contents;
		char msg[160];

		/* 1. counting */
		{
			memset(v, 0xaa, 128);
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[e setRenderPipelineState:pso];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e, full_tri, 3);
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			snprintf(msg, sizeof(msg), "got %llu, want 256",
				 (unsigned long long)v[0]);
			say("counting", v[0] == 256, msg, cb);
		}

		/* 2. boolean */
		{
			memset(v, 0xaa, 128);
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[e setRenderPipelineState:pso];
			[e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
			draw_verts(e, full_tri, 3);
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];
			snprintf(msg, sizeof(msg), "got %llu, want 1",
				 (unsigned long long)v[0]);
			say("boolean", v[0] == 1, msg, cb);
		}

		/* 3. two places, 4. place without a draw, 5. place not named */
		{
			memset(v, 0xaa, 128);
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[e setRenderPipelineState:pso];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e, full_tri, 3);
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
			draw_verts(e, half_quad, 6);
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
			/* offset 16 named without a draw; offset 24 never named */
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];

			snprintf(msg, sizeof(msg), "got %llu and %llu, want 256 and 128",
				 (unsigned long long)v[0], (unsigned long long)v[1]);
			say("two_places", v[0] == 256 && v[1] == 128, msg, cb);

			snprintf(msg, sizeof(msg), "got %llu, want 0", (unsigned long long)v[2]);
			say("no_draw", v[2] == 0, msg, cb);

			snprintf(msg, sizeof(msg), "got 0x%llx, want 0x%llx",
				 (unsigned long long)v[3], (unsigned long long)SENTINEL);
			say("not_named", v[3] == SENTINEL, msg, cb);
		}

		/* 6. the same place twice (disabled between, interleaved, then named with no draw) */
		{
			memset(v, 0xaa, 128);
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[e setRenderPipelineState:pso];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e, full_tri, 3);
			[e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e, half_quad, 6);

			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
			draw_verts(e, full_tri, 3);
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
			draw_verts(e, half_quad, 6);
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
			draw_verts(e, half_quad, 6);

			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:24];
			draw_verts(e, full_tri, 3);
			[e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:24];
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];

			snprintf(msg, sizeof(msg), "got %llu %llu %llu %llu, want 384 384 128 256",
				 (unsigned long long)v[0], (unsigned long long)v[1],
				 (unsigned long long)v[2], (unsigned long long)v[3]);
			say("same_twice", v[0] == 384 && v[1] == 384 && v[2] == 128 && v[3] == 256,
			    msg, cb);
		}

		/* 7. accumulate (MTLVisibilityResultTypeAccumulate = 1) */
		{
			MTLRenderPassDescriptor *probe =
			    [MTLRenderPassDescriptor renderPassDescriptor];
			if ([probe respondsToSelector:sel_registerName("setVisibilityResultType:")]) {
				memset(v, 0, 128);
				v[0] = 10;
				v[1] = 10;
				v[2] = 0;
				v[3] = 2;
				v[4] = 5;
				v[5] = SENTINEL;
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				id<MTLRenderCommandEncoder> e =
				    [cb renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis,
										     1)];
				[e setRenderPipelineState:pso];
				[e setVisibilityResultMode:MTLVisibilityResultModeCounting
						    offset:0];
				draw_verts(e, half_quad, 6);
				[e setVisibilityResultMode:MTLVisibilityResultModeCounting
						    offset:8];
				[e setVisibilityResultMode:MTLVisibilityResultModeBoolean
						    offset:16];
				draw_verts(e, half_quad, 6);
				[e setVisibilityResultMode:MTLVisibilityResultModeBoolean
						    offset:24];
				draw_verts(e, half_quad, 6);
				[e setVisibilityResultMode:MTLVisibilityResultModeBoolean
						    offset:32];
				[e endEncoding];
				[cb commit];
				[cb waitUntilCompleted];

				snprintf(msg, sizeof(msg),
					 "got %llu %llu %llu %llu %llu 0x%llx, want 138 10 1 3 5 "
					 "0x%llx",
					 (unsigned long long)v[0], (unsigned long long)v[1],
					 (unsigned long long)v[2], (unsigned long long)v[3],
					 (unsigned long long)v[4], (unsigned long long)v[5],
					 (unsigned long long)SENTINEL);
				say("accumulate",
				    v[0] == 138 && v[1] == 10 && v[2] == 1 && v[3] == 3 &&
					v[4] == 5 && v[5] == SENTINEL,
				    msg, cb);
			} else {
				say("accumulate", YES, "no visibilityResultType on this OS", nil);
			}
		}

		/* 8. depth hiding half */
		{
			memset(v, 0xaa, 128);
			MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
			dsd.depthCompareFunction = MTLCompareFunctionLess;
			dsd.depthWriteEnabled = YES;
			id<MTLDepthStencilState> dss =
			    [dev newDepthStencilStateWithDescriptor:dsd];

			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rt, depth, vis, 0)];
			[e setRenderPipelineState:psoDepth];
			[e setDepthStencilState:dss];
			/* left half at z=0.25, uncounted */
			draw_verts(e, near_half_quad, 6);
			/* full screen at z=0.5: only right half passes z < 1.0 */
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e, full_tri, 3);
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];

			snprintf(msg, sizeof(msg), "got %llu, want 128",
				 (unsigned long long)v[0]);
			say("depth_half", v[0] == 128, msg, cb);
		}

		/* 9. 4 samples a pixel (MSAA 4x) */
		{
			memset(v, 0xaa, 128);
			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rtMsaa, nil, vis, 0)];
			[e setRenderPipelineState:psoMsaa];
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e, full_tri, 3);
			[e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
			draw_verts(e, half_quad, 6);
			[e endEncoding];
			[cb commit];
			[cb waitUntilCompleted];

			snprintf(msg, sizeof(msg), "got %llu and %llu, want 1024 and 512",
				 (unsigned long long)v[0], (unsigned long long)v[1]);
			say("msaa4", v[0] == 1024 && v[1] == 512, msg, cb);
		}

		/* 10. a compute pass of the same command buffer that reads the result */
		{
			memset(v, 0xaa, 128);
			id<MTLBuffer> out = [dev newBufferWithLength:64
							     options:MTLResourceStorageModeShared];
			uint32_t *ov = (uint32_t *)out.contents;
			memset(ov, 0, 64);

			id<MTLCommandBuffer> cb = [queue commandBuffer];
			id<MTLRenderCommandEncoder> re =
			    [cb renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[re setRenderPipelineState:pso];
			[re setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(re, full_tri, 3);
			[re setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
			draw_verts(re, half_quad, 6);
			[re endEncoding];

			id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
			[ce setComputePipelineState:comp];
			[ce setBuffer:vis offset:0 atIndex:0];
			[ce setBuffer:out offset:0 atIndex:1];
			[ce dispatchThreads:MTLSizeMake(4, 1, 1)
			    threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
			[ce endEncoding];

			[cb commit];
			[cb waitUntilCompleted];

			snprintf(msg, sizeof(msg), "got %u,%u %u,%u, want 1256,0 1128,0", ov[0],
				 ov[1], ov[2], ov[3]);
			say("compute_read", ov[0] == 1256 && ov[1] == 0 && ov[2] == 1128 && ov[3] == 0,
			    msg, cb);
		}

		/* 11. two command buffers in a row */
		{
			memset(v, 0xaa, 128);
			id<MTLCommandBuffer> cb1 = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e1 =
			    [cb1 renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[e1 setRenderPipelineState:pso];
			[e1 setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
			draw_verts(e1, full_tri, 3);
			[e1 endEncoding];

			id<MTLCommandBuffer> cb2 = [queue commandBuffer];
			id<MTLRenderCommandEncoder> e2 =
			    [cb2 renderCommandEncoderWithDescriptor:make_pass(rt, nil, vis, 0)];
			[e2 setRenderPipelineState:pso];
			[e2 setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
			draw_verts(e2, half_quad, 6);
			[e2 endEncoding];

			[cb1 commit];
			[cb2 commit];
			[cb2 waitUntilCompleted];

			snprintf(msg, sizeof(msg), "got %llu and %llu, want 256 and 128",
				 (unsigned long long)v[0], (unsigned long long)v[1]);
			say("two_cbs", v[0] == 256 && v[1] == 128, msg, cb2);
		}

		printf("%d case(s) wrong\n", bad);
		return bad != 0;
	}
}
