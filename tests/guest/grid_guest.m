/*
 * grid_guest: compute jobs whose every thread says where it was, in its grid and in its group.
 *
 *   xcrun --sdk macosx clang -arch arm64e -mmacosx-version-min=13.0 -O2 -fobjc-arc \
 *       -framework Foundation -framework Metal -o grid_guest grid_guest.m
 *
 *   grid_guest           every case
 *   grid_guest long      grids that take the board's GPU 0.1 to 1 s each. With dtvgpu_slice=N the
 *                        kernel runs such a job in parts, each started at an offset in the grid
 *                        (docs/boot-profiles.md): a part that runs twice, or not at all, or with
 *                        the places of another one leaves a wrong word
 *   grid_guest edges     grids whose last groups are partial: what a thread there is told of the
 *                        size of its group, and its index in it; and, for a kernel whose
 *                        workgroups meet at a barrier, everything a thread is told of its grid
 *                        (on the board such a kernel is run as pieces of whole groups)
 *   A second argument divides the long grids and their work, for a slower device.
 *
 * One line per case, "ok" or "FAILED" with the first wrong word, then "grid: N cases, M failed";
 * the exit status is 0 when none failed. tests/test_metal_grid.py runs this same program on a Mac's
 * own GPU and over tools/gpu/metal/DtvMetalDevice.m on softpipe.
 *
 * SPDX-License-Identifier: MIT
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* What a kernel is told of the dispatch besides Metal's own arguments. */
struct told {
	uint32_t work, across, down, deep; /* the rounds of burn(), the threads asked of a group */
};

/* the rounds of looped's loop, each a word for each group */
#define ROUNDS 3
#define STR_(n) #n
#define STR(n) STR_(n)

static const char kernels[] =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct told { uint work; packed_uint3 group; };\n"
    "static uint burn(uint h, uint work) {\n"
    "    for (uint i = 0; i < work; i++) h = h * 1664525u + 1013904223u;\n"
    "    return h | 1u; }\n"
    /* a word for each thread, added to: once and no more */
    "kernel void places(device atomic_uint *out [[buffer(0)]], constant told &t [[buffer(1)]],\n"
    "    uint3 at [[thread_position_in_grid]], uint3 grid [[threads_per_grid]],\n"
    "    uint3 group [[threadgroup_position_in_grid]],\n"
    "    uint3 in [[thread_position_in_threadgroup]]) {\n"
    "    uint n = at.x + grid.x * (at.y + grid.y * at.z);\n"
    "    uint h = all(group * uint3(t.group) + in == at) ? burn(n, t.work) : 0x80000000u;\n"
    "    atomic_fetch_add_explicit(&out[n], h, memory_order_relaxed); }\n"
    /* a word for each group, made of all its threads through the group's memory */
    "kernel void sums(device atomic_uint *out [[buffer(0)]], constant told &t [[buffer(1)]],\n"
    "    threadgroup uint *mine [[threadgroup(0)]], uint at [[thread_index_in_threadgroup]],\n"
    "    uint3 group [[threadgroup_position_in_grid]], uint3 groups [[threadgroups_per_grid]],\n"
    "    uint3 size [[threads_per_threadgroup]]) {\n"
    "    uint n = group.x + groups.x * (group.y + groups.y * group.z), sum = 0;\n"
    "    mine[at] = burn(n * 7u + at, t.work);\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    if (at != 0) return;\n"
    "    for (uint i = 0; i < size.x * size.y * size.z; i++) sum += mine[i];\n"
    "    atomic_fetch_add_explicit(&out[n], sum, memory_order_relaxed); }\n"
    /* what a thread is told, eight words each */
    "kernel void edges(device uint *out [[buffer(0)]], uint3 at [[thread_position_in_grid]],\n"
    "    uint3 grid [[threads_per_grid]], uint3 size [[threads_per_threadgroup]],\n"
    "    uint3 asked [[dispatch_threads_per_threadgroup]],\n"
    "    uint3 groups [[threadgroups_per_grid]], uint index [[thread_index_in_threadgroup]]) {\n"
    "    device uint *p = out + 8 * (at.x + grid.x * (at.y + grid.y * at.z));\n"
    "    p[0] = size.x; p[1] = size.y; p[2] = size.z; p[3] = index;\n"
    "    p[4] = asked.x; p[5] = asked.y; p[6] = asked.z;\n"
    "    p[7] = groups.x | groups.y << 10 | groups.z << 20; }\n"
    /* the same, the workgroup meeting at a barrier first, and told where it is: everything a
     * thread is told of the dispatch, twelve words each -- edges' eight, its place in its group,
     * and its group's place in the grid. On the board the barrier has this run in pieces of whole
     * groups, each launched with the size of its own groups: what it is told stays the grid's */
    "kernel void walls(device uint *out [[buffer(0)]], uint3 at [[thread_position_in_grid]],\n"
    "    uint3 grid [[threads_per_grid]], uint3 size [[threads_per_threadgroup]],\n"
    "    uint3 asked [[dispatch_threads_per_threadgroup]],\n"
    "    uint3 group [[threadgroup_position_in_grid]], uint3 groups [[threadgroups_per_grid]],\n"
    "    uint index [[thread_index_in_threadgroup]], uint3 in [[thread_position_in_threadgroup]]) "
    "{\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    device uint *p = out + 12 * (at.x + grid.x * (at.y + grid.y * at.z));\n"
    "    p[0] = size.x; p[1] = size.y; p[2] = size.z; p[3] = index;\n"
    "    p[4] = asked.x; p[5] = asked.y; p[6] = asked.z;\n"
    "    p[7] = groups.x | groups.y << 10 | groups.z << 20;\n"
    "    p[8] = in.x; p[9] = in.y; p[10] = in.z;\n"
    "    p[11] = group.x | group.y << 10 | group.z << 20; }\n"
    /* a barrier in a loop, the group's memory read across threads on both sides of it: a word
     * for each group and round, each thread adding its neighbour's value of the round to seven
     * times its own index -- so that the count of a partial group's threads shows */
    "kernel void looped(device atomic_uint *out [[buffer(0)]], constant told &t [[buffer(1)]],\n"
    "    threadgroup uint *mine [[threadgroup(0)]], uint index [[thread_index_in_threadgroup]],\n"
    "    uint3 size [[threads_per_threadgroup]], uint3 group [[threadgroup_position_in_grid]],\n"
    "    uint3 groups [[threadgroups_per_grid]]) {\n"
    "    uint n = group.x + groups.x * (group.y + groups.y * group.z);\n"
    "    uint count = size.x * size.y * size.z;\n"
    "    for (uint round = 0; round < " STR(
	ROUNDS) "u; round++) {\n"
		"        mine[index] = burn(index * 31u + round, t.work);\n"
		"        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
		"        uint other = mine[(index + 1u) % count];\n"
		"        atomic_fetch_add_explicit(&out[" STR(
		    ROUNDS) "u * n + round], index * 7u + other, "
			    "memory_order_relaxed);\n"
			    "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
			    "    }\n"
			    "    }\n";

struct shape {
	const char *kernel;
	unsigned grid[3], group[3]; /* in threads */
	unsigned work;
};

static const struct shape longs[] = {
    {"places", {960, 1088, 1}, {16, 16, 1}, 400}, /* 60x68 groups of 256, an animated wallpaper's */
    {"places", {512, 1024, 2}, {8, 8, 1}, 400},	  /* 64x128x2, the photo analysis's */
    {"places", {1048576, 1, 1}, {64, 1, 1}, 400}, /* one row */
    {"places", {3, 7, 40000}, {1, 1, 1}, 400},	  /* many planes, one thread a group */
    {"places", {1000, 37, 29}, {32, 4, 2}, 400},  /* the last groups partial in each direction */
    {"places", {1920, 1080, 1}, {240, 1, 1}, 100}, /* wide groups */
    {"places", {64, 64, 1}, {8, 8, 1}, 10},	   /* a short one */
    {"sums", {960, 1088, 1}, {16, 16, 1}, 400},	   /* the memory of a group, and its barriers */
    {"sums", {65536, 4, 2}, {64, 2, 1}, 400},
};
static const struct shape edges[] = {
    {"edges", {64, 8, 4}, {8, 4, 2}, 0}, /* whole groups */
    {"edges", {100, 5, 1}, {64, 4, 1}, 0},
    {"edges", {65, 1, 1}, {64, 1, 1}, 0},
    {"edges", {13, 11, 7}, {4, 4, 4}, 0},
    {"edges", {30, 9, 2}, {32, 4, 1}, 0},
    {"sums", {100, 50, 1}, {16, 8, 1}, 5},
    {"sums", {13, 11, 7}, {4, 4, 4}, 5},
    /* a workgroup that meets at a barrier, told everything: the last groups partial in one
     * direction, in two, in three, and a grid smaller than one group */
    {"walls", {100, 8, 1}, {16, 8, 1}, 0},
    {"walls", {13, 8, 4}, {4, 4, 4}, 0},
    {"walls", {100, 50, 1}, {16, 8, 1}, 0},
    {"walls", {30, 9, 4}, {32, 4, 1}, 0},
    {"walls", {13, 11, 7}, {4, 4, 4}, 0},
    {"walls", {5, 3, 2}, {8, 4, 2}, 0},
    /* the barrier in a loop, the group's memory read across threads on both sides of it */
    {"looped", {100, 50, 1}, {16, 8, 1}, 5},
    {"looped", {13, 11, 7}, {4, 4, 4}, 5},
    {"looped", {5, 3, 1}, {8, 4, 1}, 5},
};

static uint32_t burn(uint32_t h, unsigned work)
{
	for (unsigned i = 0; i < work; i++) {
		h = h * 1664525u + 1013904223u;
	}
	return h | 1u;
}

static unsigned least(unsigned a, unsigned b)
{
	return a < b ? a : b;
}

static bool is(const struct shape *s, const char *kernel)
{
	return strcmp(s->kernel, kernel) == 0;
}

/* The words the kernel has to leave. */
static uint32_t *expected(const struct shape *s, const unsigned groups[3], size_t *words)
{
	const bool sums = is(s, "sums"), edges = is(s, "edges"), walls = is(s, "walls"),
		   looped = is(s, "looped");
	const unsigned *g = s->grid, *each = s->group;
	const size_t threads = (size_t)g[0] * g[1] * g[2],
		     all = (size_t)groups[0] * groups[1] * groups[2];

	*words = sums ? all : looped ? ROUNDS * all : threads * (walls ? 12u : edges ? 8u : 1u);
	uint32_t *want = calloc(*words, sizeof(*want));

	if (want == NULL) {
		abort();
	}
	for (size_t n = 0; n < threads; n++) {
		const unsigned at[3] = {(unsigned)(n % g[0]), (unsigned)(n / g[0] % g[1]),
					(unsigned)(n / g[0] / g[1])};
		unsigned in[3], of[3], size[3];

		for (int i = 0; i < 3; i++) {
			of[i] = at[i] / each[i];
			in[i] = at[i] % each[i];
			size[i] = least(each[i], g[i] - of[i] * each[i]);
		}
		/* counted in the group as it is, not as it was asked for */
		const unsigned index = in[0] + size[0] * (in[1] + size[1] * in[2]);
		const uint32_t group = of[0] + groups[0] * (of[1] + groups[1] * of[2]);

		if (sums) {
			want[group] += burn(group * 7u + index, s->work);
		} else if (looped) {
			/* its neighbour: the thread after it in the group as it is, round to the
			 * first */
			const unsigned count = size[0] * size[1] * size[2];

			for (unsigned round = 0; round < ROUNDS; round++) {
				want[ROUNDS * group + round] +=
				    index * 7u +
				    burn(((index + 1u) % count) * 31u + round, s->work);
			}
		} else if (edges || walls) {
			const uint32_t told[12] = {
			    size[0], size[1],
			    size[2], index,
			    each[0], each[1],
			    each[2], groups[0] | groups[1] << 10 | groups[2] << 20,
			    in[0],   in[1],
			    in[2],   of[0] | of[1] << 10 | of[2] << 20};
			const size_t words_each = walls ? 12u : 8u;

			memcpy(want + words_each * n, told, words_each * sizeof(uint32_t));
		} else {
			want[n] = burn((uint32_t)n, s->work);
		}
	}
	return want;
}

static bool run(id<MTLCommandQueue> queue, id<MTLLibrary> library, const struct shape *s)
{
	id<MTLDevice> device = queue.device;
	const unsigned *g = s->grid, *each = s->group;
	const unsigned groups[3] = {(g[0] + each[0] - 1) / each[0], (g[1] + each[1] - 1) / each[1],
				    (g[2] + each[2] - 1) / each[2]};
	const struct told told = {s->work, each[0], each[1], each[2]};
	size_t words = 0, wrong = 0, first = 0;
	uint32_t *want = expected(s, groups, &words);
	NSError *error = nil;
	id<MTLComputePipelineState> state =
	    [device newComputePipelineStateWithFunction:[library newFunctionWithName:@(s->kernel)]
						  error:&error];
	id<MTLBuffer> out = [device newBufferWithLength:words * 4
						options:MTLResourceStorageModeShared];
	id<MTLCommandBuffer> buffer = [queue commandBuffer];
	id<MTLComputeCommandEncoder> encoder = [buffer computeCommandEncoder];

	if (state != nil) {
		memset(out.contents, 0, words * 4);
		[encoder setComputePipelineState:state];
		[encoder setBuffer:out offset:0 atIndex:0];
		[encoder setBytes:&told length:sizeof(told) atIndex:1];
		if (is(s, "sums") || is(s, "looped")) {
			[encoder
			    setThreadgroupMemoryLength:(each[0] * each[1] * each[2] * 4 + 15) & ~15u
					       atIndex:0];
		}
		[encoder dispatchThreads:MTLSizeMake(g[0], g[1], g[2])
		    threadsPerThreadgroup:MTLSizeMake(each[0], each[1], each[2])];
	}
	[encoder endEncoding];
	const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	[buffer commit];
	[buffer waitUntilCompleted];
	const double ms = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e6;
	const uint32_t *got = out.contents;

	for (size_t i = 0; state != nil && i < words; i++) {
		if (got[i] != want[i] && wrong++ == 0) {
			first = i;
		}
	}
	const bool ok = state != nil && wrong == 0 && buffer.error == nil;

	printf("%s %s %ux%ux%u in groups of %ux%ux%u: %.0f ms", ok ? "ok    " : "FAILED", s->kernel,
	       g[0], g[1], g[2], each[0], each[1], each[2], ms);
	if (wrong != 0) {
		printf(", %zu of %zu words wrong, the first %zu: 0x%x for 0x%x", wrong, words,
		       first, got[first], want[first]);
	}
	error = error ?: buffer.error;
	printf("%s%s\n", error != nil ? ": " : "",
	       error != nil ? error.description.UTF8String : "");
	fflush(stdout);
	free(want);
	return ok;
}

int main(int argc, char **argv)
{
	const char *what = argc > 1 ? argv[1] : "";
	const unsigned by = argc > 2 ? (unsigned)atoi(argv[2]) : 1;
	unsigned cases = 0, failed = 0;

	if (by == 0) {
		return 2;
	}
	@autoreleasepool {
		id<MTLDevice> device = MTLCreateSystemDefaultDevice();
		NSError *error = nil;

		if (device == nil) {
			printf("no Metal device\n");
			return 3;
		}
		id<MTLLibrary> library = [device newLibraryWithSource:@(kernels)
							      options:nil
								error:&error];
		id<MTLCommandQueue> queue = [device newCommandQueue];

		if (library == nil) {
			printf("FAILED no library: %s\n", error.description.UTF8String);
			return 1;
		}
		for (size_t i = 0;
		     strcmp(what, "long") != 0 && i < sizeof(edges) / sizeof(edges[0]);
		     i++, cases++) {
			failed += !run(queue, library, &edges[i]);
		}
		for (size_t i = 0;
		     strcmp(what, "edges") != 0 && i < sizeof(longs) / sizeof(longs[0]);
		     i++, cases++) {
			struct shape s = longs[i];

			for (int k = 0; k < 3; k++) {
				s.grid[k] = s.grid[k] / by > 0 ? s.grid[k] / by : 1;
			}
			s.work = s.work / by + 1;
			failed += !run(queue, library, &s);
		}
	}
	printf("grid: %u cases, %u failed\n", cases, failed);
	return failed != 0;
}
