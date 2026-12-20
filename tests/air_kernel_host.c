/* tests/air_kernel_host.c — dispatch one compute kernel and write its output buffer to a file.
 *
 * air_metal_test fills its buffers with a fixed pattern and prints a few words; these tests need
 * to choose the input bytes and compare every output byte, so this harness takes them from files.
 * It is the smallest program that does that, against tools/gpu/air/air_metal.h and a
 * libdtv-air.dylib: it includes the header and the C library only, and knows nothing of the GPU
 * under it, so the same source builds for the host (softpipe, or the V3D over the fake kernel)
 * and for the Pi.
 *
 * usage: air_kernel_host FILE.bc FUNCTION THREADS IN.bin OUT.bin
 *
 * FILE.bc is one function's module, cut out of a .metallib. Buffer 0 is IN.bin's bytes, buffer 1
 * is 1 << 18 zero bytes written to OUT.bin after the dispatch. The kernel gets 64 bytes of
 * threadgroup memory at index 0, and THREADS threadgroups of one thread each are dispatched. The
 * first line on stdout is the device's name; an error is one line on stderr and exit 1.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#define WHY 1024
#define OUT_BYTES (1 << 18)
#define THREADGROUP_BYTES 64

static char why[WHY];

static void die(const char *what)
{
	fprintf(stderr, "air_kernel_host: %s: %s\n", what, why);
	exit(1);
}

static void *read_file(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		snprintf(why, sizeof(why), "%s: cannot open", path);
		die("read");
	}
	fseek(f, 0, SEEK_END);
	long length = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (length < 0) {
		snprintf(why, sizeof(why), "%s: cannot size", path);
		fclose(f);
		die("read");
	}
	void *bytes = malloc((size_t)length ? (size_t)length : 1);
	if (!bytes || fread(bytes, 1, (size_t)length, f) != (size_t)length) {
		snprintf(why, sizeof(why), "%s: short read", path);
		fclose(f);
		free(bytes);
		die("read");
	}
	fclose(f);
	*size = (size_t)length;
	return bytes;
}

int main(int argc, char **argv)
{
	if (argc != 6) {
		fprintf(stderr, "usage: %s FILE.bc FUNCTION THREADS IN.bin OUT.bin\n", argv[0]);
		return 1;
	}

	size_t bitcode_size, input_size;
	void *bitcode = read_file(argv[1], &bitcode_size);
	void *input = read_file(argv[4], &input_size);
	unsigned threads = (unsigned)strtoul(argv[3], NULL, 0);

	struct rwa_device *device = rwa_device_open(why, sizeof(why));
	if (!device)
		die("rwa_device_open");
	printf("%s\n", rwa_device_name(device));

	struct rwa_compute_info info = {0};
	struct rwa_compute *compute =
	    rwa_compute_create(device, bitcode, bitcode_size, argv[2], &info, why, sizeof(why));
	free(bitcode);
	if (!compute)
		die("rwa_compute_create");

	/* buffer 0 is the input, buffer 1 the output, zeroed so a kernel that writes less than it
	 * should leaves zeros where the test expects them */
	const size_t sizes[2] = {input_size, OUT_BYTES};
	struct rwa_buffer *buffers[2];
	for (int i = 0; i < 2; i++) {
		buffers[i] = rwa_buffer_create(device, sizes[i], why, sizeof(why));
		if (!buffers[i])
			die("rwa_buffer_create");
		memset(rwa_buffer_map(buffers[i]), 0, sizes[i]);
	}
	memcpy(rwa_buffer_map(buffers[0]), input, input_size);
	free(input);

	/* the length only the dispatch can give, at the index the kernel's threadgroup buffer
	 * argument named */
	rwa_threadgroup_memory_at(compute, 0, THREADGROUP_BYTES);

	const struct rwa_bindings bindings = {.buffers = buffers, .buffer_count = 2};
	const unsigned groups[3] = {threads, 1, 1};
	const unsigned group_size[3] = {1, 1, 1};
	if (rwa_dispatch(compute, &bindings, groups, group_size, why, sizeof(why)) != 0)
		die("rwa_dispatch");
	if (rwa_finish(device, why, sizeof(why)) != 0)
		die("rwa_finish");

	FILE *out = fopen(argv[5], "wb");
	if (!out) {
		snprintf(why, sizeof(why), "%s: cannot open", argv[5]);
		die("write");
	}
	if (fwrite(rwa_buffer_map(buffers[1]), 1, OUT_BYTES, out) != OUT_BYTES) {
		snprintf(why, sizeof(why), "%s: short write", argv[5]);
		fclose(out);
		die("write");
	}
	fclose(out);

	for (int i = 0; i < 2; i++)
		rwa_buffer_destroy(buffers[i]);
	rwa_compute_destroy(compute);
	rwa_device_close(device);
	return 0;
}
