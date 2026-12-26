/*
 * order_guest: values read from memory in a loop and used after it, compare-exchange, the last
 * word of a buffer that fills its pages, and the execution order of -enqueue.
 *
 *   xcrun --sdk macosx clang -arch arm64 -O2 -fobjc-arc \
 *       -framework Foundation -framework Metal -framework CoreGraphics \
 *       -o order_guest order_guest.m
 *
 * One line per case, "right" or "WRONG" with the count of wrong words, then "N case(s) wrong";
 * the exit status is 0 when none failed.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char kernels[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    /* a value read from memory in a loop and used after it, by threads leaving at different times */
    "kernel void leave(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "    uint t [[thread_position_in_grid]]) {\n"
    "    uint v = 0, i = 0;\n"
    "    for (;; i++) { v = in[i]; if (i >= (t * 7) % 23) break; }\n"
    "    out[t] = v * 3 + i;\n"
    "}\n"
    /* the same address for all threads, memory unchanged in between: the value must stay */
    "kernel void leave_same(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "    constant uint &k [[buffer(2)]], uint t [[thread_position_in_grid]]) {\n"
    "    uint v = 0, s = 0;\n"
    "    for (uint i = 0;; i++) {\n"
    "        s += in[i & 31];\n"
    "        if (s == 0xffffffff) return;\n"
    "        v = in[k];\n"
    "        if (i >= t % 16) break;\n"
    "    }\n"
    "    out[t] = v + s;\n"
    "}\n"
    /* a value that the loop itself reads: read, leave, use */
    "kernel void leave_uniform(constant uint *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "    uint t [[thread_position_in_grid]]) {\n"
    "    uint v = 0;\n"
    "    for (uint i = 0; i < 40; i++) { v = in[i]; if (v % 16 == t % 16) break; }\n"
    "    out[t] = v;\n"
    "}\n"
    /* a sum by compare-exchange, with what each exchange returned */
    "kernel void cas(device atomic_uint *sum [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "    uint t [[thread_position_in_grid]]) {\n"
    "    uint seen = atomic_load_explicit(sum, memory_order_relaxed), n = 0;\n"
    "    while (!atomic_compare_exchange_weak_explicit(sum, &seen, seen + t + 1,\n"
    "           memory_order_relaxed, memory_order_relaxed) && n < 100000) n++;\n"
    "    out[t] = seen;\n"
    "}\n"
    /* the last word of a buffer that fills its pages */
    "kernel void last(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
    "    constant uint &n [[buffer(2)]], uint t [[thread_position_in_grid]]) {\n"
    "    out[t] = in[n - 1 - t] + 1;\n"
    "}\n"
    /* order-sensitive update: out[t] = out[t] * 10 + k */
    "kernel void add(device uint *out [[buffer(1)]], constant uint &k [[buffer(2)]],\n"
    "    uint t [[thread_position_in_grid]]) {\n"
    "    out[t] = out[t] * 10 + k;\n"
    "}\n";

static id<MTLDevice> dev;
static id<MTLLibrary> lib;
static id<MTLCommandQueue> queue;
static int bad;

static id<MTLComputePipelineState> kern_named(NSString *name)
{
	NSError *error = nil;
	id<MTLFunction> fn = [lib newFunctionWithName:name];
	id<MTLComputePipelineState> pso =
	    fn != nil ? [dev newComputePipelineStateWithFunction:fn error:&error] : nil;

	if (pso == nil) {
		printf("%-16s WRONG (no pipeline: %s)\n", name.UTF8String,
		       error != nil ? error.localizedDescription.UTF8String : "missing function");
		bad++;
	}
	return pso;
}

static void enc(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> pso, id<MTLBuffer> a,
		id<MTLBuffer> b, uint32_t k, NSUInteger n, NSUInteger g)
{
	id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];

	[e setComputePipelineState:pso];
	if (a != nil) {
		[e setBuffer:a offset:0 atIndex:0];
	}
	[e setBuffer:b offset:0 atIndex:1];
	[e setBytes:&k length:sizeof(k) atIndex:2];
	[e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(g, 1, 1)];
	[e endEncoding];
}

static void say(const char *what, int wrong, int total, id<MTLCommandBuffer> cb)
{
	BOOL failed = wrong != 0 || cb.error != nil;

	printf("%-16s %s (%d wrong of %d)%s%s\n", what, failed ? "WRONG" : "right", wrong, total,
	       cb.error != nil ? " " : "",
	       cb.error != nil ? cb.error.localizedDescription.UTF8String : "");
	bad += failed ? 1 : 0;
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
		lib = [dev newLibraryWithSource:@(kernels) options:nil error:&error];
		if (lib == nil) {
			printf("no library: %s\n", error.description.UTF8String);
			return 2;
		}
		queue = [dev newCommandQueue];
		enum { N = 256 };
		id<MTLBuffer> in = [dev newBufferWithLength:4096 options:0];
		id<MTLBuffer> out = [dev newBufferWithLength:N * sizeof(uint32_t) options:0];
		uint32_t *iv = in.contents, *ov = out.contents;

		for (uint32_t k = 0; k < 1024; k++) {
			iv[k] = k * 2654435761u;
		}

		for (NSUInteger g = 16; g <= 64; g *= 2) {
			char name[40];
			id<MTLComputePipelineState> p = kern_named(@"leave");

			if (p != nil) {
				memset(ov, 0xaa, N * sizeof(uint32_t));
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				enc(cb, p, in, out, 0, N, g);
				[cb commit];
				[cb waitUntilCompleted];
				int w = 0;
				for (uint32_t t = 0; t < N; t++) {
					uint32_t c = (t * 7) % 23;
					w += ov[t] != iv[c] * 3 + c;
				}
				snprintf(name, sizeof(name), "leave/%lu", (unsigned long)g);
				say(name, w, N, cb);
			}

			p = kern_named(@"leave_same");
			if (p != nil) {
				memset(ov, 0xaa, N * sizeof(uint32_t));
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				enc(cb, p, in, out, 5, N, g);
				[cb commit];
				[cb waitUntilCompleted];
				int w = 0;
				for (uint32_t t = 0; t < N; t++) {
					uint32_t s = 0;
					for (uint32_t j = 0; j <= t % 16; j++) {
						s += iv[j & 31];
					}
					w += ov[t] != iv[5] + s;
				}
				snprintf(name, sizeof(name), "leave_same/%lu", (unsigned long)g);
				say(name, w, N, cb);
			}

			p = kern_named(@"leave_uniform");
			if (p != nil) {
				memset(ov, 0xaa, N * sizeof(uint32_t));
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				enc(cb, p, in, out, 0, N, g);
				[cb commit];
				[cb waitUntilCompleted];
				int w = 0;
				for (uint32_t t = 0; t < N; t++) {
					uint32_t v = 0;
					for (int j = 0; j < 40; j++) {
						v = iv[j];
						if (v % 16 == t % 16) {
							break;
						}
					}
					w += ov[t] != v;
				}
				snprintf(name, sizeof(name), "leave_uniform/%lu", (unsigned long)g);
				say(name, w, N, cb);
			}
		}

		{
			id<MTLComputePipelineState> p = kern_named(@"cas");
			id<MTLBuffer> sum = [dev newBufferWithLength:4096 options:0];

			if (p != nil) {
				memset(sum.contents, 0, 4096);
				id<MTLCommandBuffer> cb = [queue commandBuffer];
				enc(cb, p, sum, out, 0, 64, 64);
				[cb commit];
				[cb waitUntilCompleted];
				uint32_t got = *(uint32_t *)sum.contents;
				int twice = 0;
				for (int a = 0; a < 64; a++) {
					for (int b = 0; b < a; b++) {
						twice += ov[a] == ov[b];
					}
				}
				say("cas", (got != 64 * 65 / 2) + twice, 64, cb);
			}
		}

		{
			id<MTLComputePipelineState> p = kern_named(@"last");
			int w = 0;
			id<MTLCommandBuffer> cb = nil;

			if (p != nil) {
				for (int r = 0; r < 24; r++) {
					uint32_t bytes = (uint32_t)(r % 6 + 1) * 65536u;
					id<MTLBuffer> b = [dev newBufferWithLength:bytes options:0];
					uint32_t *q = b.contents;
					for (uint32_t j = 0; j < bytes / 4; j++) {
						q[j] = j;
					}
					cb = [queue commandBuffer];
					enc(cb, p, b, out, bytes / 4, 64, 64);
					[cb commit];
					[cb waitUntilCompleted];
					if (cb.error != nil) {
						break;
					}
					for (uint32_t t = 0; t < 64; t++) {
						w += ov[t] != bytes / 4 - t;
					}
				}
				say("last", w, 24 * 64, cb);
			}
		}

		{
			id<MTLComputePipelineState> p = kern_named(@"add");
			int w = 0;
			id<MTLCommandBuffer> last = nil;

			if (p != nil) {
				for (int r = 0; r < 20; r++) {
					memset(ov, 0, N * sizeof(uint32_t));
					id<MTLCommandBuffer> a = [queue commandBuffer];
					id<MTLCommandBuffer> b = [queue commandBuffer];
					id<MTLCommandBuffer> c = [queue commandBuffer];
					[a enqueue];
					[b enqueue];
					[c enqueue];
					enc(c, p, nil, out, 3, N, 64);
					[c commit];
					enc(b, p, nil, out, 2, N, 64);
					[b commit];
					enc(a, p, nil, out, 1, N, 64);
					[a commit];
					[c waitUntilCompleted];
					last = c;
					for (int t = 0; t < N; t++) {
						w += ov[t] != 123;
					}
				}
				say("enqueue", w, 20 * N, last);
			}
		}

		printf("%d case(s) wrong\n", bad);
		return bad != 0;
	}
}
