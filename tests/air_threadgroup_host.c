/* tests/air_threadgroup_host.c — dispatch a kernel that takes a threadgroup buffer.
 *
 * air_metal_test never calls rwa_threadgroup_memory_at, so a kernel with a threadgroup
 * buffer argument cannot be dispatched through it: rwa_dispatch refuses with "takes a
 * threadgroup buffer at index %u whose size only the dispatch can give (Metal's
 * -setThreadgroupMemoryLength:atIndex:), and none was given". This harness is the
 * smallest program that gives the length and reads the buffers back, against
 * tools/gpu/air/air_metal.h and build/gpu/host/libdtv-air.dylib. It fills the buffers
 * and prints the words exactly as air_metal_test's compute mode does, so a test can
 * read the same numbers from either.
 *
 * usage: air_threadgroup_host FILE.bc FUNCTION THREADGROUP_BYTES
 *
 * FILE.bc is one module (assembled from tools/gpu/air/tests/as_threadgroup.ll), the
 * threadgroup buffer is index 0 and THREADGROUP_BYTES its length in bytes. Buffers are
 * 4096 bytes of 0xa5, the dispatch is one threadgroup of 4x4x1 threads, and each
 * buffer's first six words are printed after rwa_finish.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#define WHY 512
#define NO_BUFFERS 16
#define BUFFER_BYTES 4096
#define FILL 0xa5

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: %s FILE.bc FUNCTION THREADGROUP_BYTES\n", argv[0]);
		return 2;
	}
	const char *path = argv[1];
	const char *function = argv[2];
	unsigned tg_bytes = (unsigned)strtoul(argv[3], NULL, 0);

	FILE *f = fopen(path, "rb");
	if (!f) {
		perror(path);
		return 1;
	}
	fseek(f, 0, SEEK_END);
	long length = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (length <= 0) {
		fprintf(stderr, "%s: empty\n", path);
		fclose(f);
		return 1;
	}
	uint8_t *bitcode = malloc((size_t)length);
	if (!bitcode || fread(bitcode, 1, (size_t)length, f) != (size_t)length) {
		fprintf(stderr, "%s: short read\n", path);
		fclose(f);
		free(bitcode);
		return 1;
	}
	fclose(f);

	/* softpipe, as air_metal_test sets it: this machine has no GPU of its own */
	setenv("RWA_SOFTWARE", "1", 0);

	char why[WHY] = "";
	struct rwa_device *device = rwa_device_open(why, sizeof(why));
	if (!device) {
		printf("rwa_device_open: %s\n", why);
		free(bitcode);
		return 1;
	}
	printf("device is \"%s\"\n", rwa_device_name(device));

	struct rwa_compute_info info = {0};
	struct rwa_compute *compute =
	    rwa_compute_create(device, bitcode, (size_t)length, function, &info, why, sizeof(why));
	free(bitcode);
	if (!compute) {
		printf("rwa_compute_create: %s\n", why);
		rwa_device_close(device);
		return 1;
	}
	printf("pipeline: %u buffers, %u bytes of threadgroup memory\n", info.buffers,
	       info.static_shared_bytes);

	/* the length only the dispatch can give, at the index the kernel's threadgroup
	 * buffer argument named */
	rwa_threadgroup_memory_at(compute, 0, tg_bytes);

	struct rwa_buffer *buffers[NO_BUFFERS] = {0};
	unsigned count = info.buffers < NO_BUFFERS ? info.buffers : NO_BUFFERS;
	for (unsigned i = 0; i < count; i++) {
		buffers[i] = rwa_buffer_create(device, BUFFER_BYTES, why, sizeof(why));
		if (!buffers[i]) {
			printf("rwa_buffer_create: %s\n", why);
			return 1;
		}
		memset(rwa_buffer_map(buffers[i]), FILL, rwa_buffer_size(buffers[i]));
	}
	printf("%u buffers of %u bytes, filled with 0x%02x\n", count, BUFFER_BYTES, FILL);

	const struct rwa_bindings bindings = {.buffers = buffers, .buffer_count = count};
	const unsigned groups[3] = {1, 1, 1};
	const unsigned group_size[3] = {4, 4, 1};
	if (rwa_dispatch(compute, &bindings, groups, group_size, why, sizeof(why)) != 0) {
		printf("rwa_dispatch: %s\n", why);
		return 1;
	}
	if (rwa_finish(device, why, sizeof(why)) != 0) {
		printf("rwa_finish: %s\n", why);
		return 1;
	}
	printf("dispatched %ux%ux%u threadgroups of %ux%ux%u threads\n", groups[0], groups[1],
	       groups[2], group_size[0], group_size[1], group_size[2]);

	for (unsigned i = 0; i < count; i++) {
		const uint32_t *words = rwa_buffer_map(buffers[i]);
		uint32_t as_went_in = FILL * 0x01010101u;
		bool changed = false;
		for (unsigned w = 0; w < rwa_buffer_size(buffers[i]) / 4 && !changed; w++)
			changed = words[w] != as_went_in;
		printf("buffer %u %s; first six words %08x %08x %08x %08x %08x %08x\n", i,
		       changed ? "was written" : "came back as it went in", words[0], words[1],
		       words[2], words[3], words[4], words[5]);
	}

	for (unsigned i = 0; i < count; i++)
		rwa_buffer_destroy(buffers[i]);
	rwa_compute_destroy(compute);
	rwa_device_close(device);
	return 0;
}
