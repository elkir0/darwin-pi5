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
 *        air_kernel_host FILE.bc FUNCTION THREADS IN.bin OUT.bin TEX.bin PIXELFORMAT WIDTH HEIGHT
 * SWIZZLE
 *
 * FILE.bc is one function's module, cut out of a .metallib. Buffer 0 is IN.bin's bytes, buffer 1
 * is 1 << 18 zero bytes written to OUT.bin after the dispatch. The kernel gets 64 bytes of
 * threadgroup memory at index 0, and THREADS threadgroups of one thread each are dispatched. The
 * first line on stdout is the device's name; an error is one line on stderr and exit 1.
 *
 * With the five extra arguments a texture is bound at texture index 0 as well: TEX.bin's bytes
 * are written into a WIDTH x HEIGHT one-level 2D texture of PIXELFORMAT (MTLPixelFormat's
 * number) made with MTLTextureUsageShaderRead, and a VIEW of it in the same format is bound.
 * SWIZZLE names the view's four channels, one character each -- r, g, b, a for the texel's own
 * channels as the format decodes them, 0 and 1 for the constants; the identity "rgba" goes
 * through rwa_texture_view, as every caller before swizzles had it, and any other through
 * rwa_texture_view_swizzled.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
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

static bool number(const char *text, unsigned *out)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 0);
	if (errno || end == text || *end || value > UINT32_MAX)
		return false;
	*out = (unsigned)value;
	return true;
}

/* One character of a view's swizzle, in Metal's MTLTextureSwizzle encoding. */
static bool swizzle_channel(char c, unsigned *out)
{
	switch (c) {
	case '0':
		*out = 0;
		return true; /* MTLTextureSwizzleZero */
	case '1':
		*out = 1;
		return true; /* MTLTextureSwizzleOne */
	case 'r':
		*out = 2;
		return true; /* MTLTextureSwizzleRed */
	case 'g':
		*out = 3;
		return true; /* MTLTextureSwizzleGreen */
	case 'b':
		*out = 4;
		return true; /* MTLTextureSwizzleBlue */
	case 'a':
		*out = 5;
		return true; /* MTLTextureSwizzleAlpha */
	}
	return false;
}

int main(int argc, char **argv)
{
	if (argc != 6 && argc != 11) {
		fprintf(stderr,
			"usage: %s FILE.bc FUNCTION THREADS IN.bin OUT.bin "
			"[TEX.bin PIXELFORMAT WIDTH HEIGHT SWIZZLE]\n",
			argv[0]);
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

	/* the optional texture and the view of it, bound at texture index 0 */
	struct rwa_texture *texture = NULL, *view = NULL;

	if (argc == 11) {
		size_t texels_size;
		void *texels = read_file(argv[6], &texels_size);
		unsigned pixel_format, width, height, swizzle[4];

		if (texels_size == 0) {
			fprintf(stderr, "%s: empty\n", argv[6]);
			return 1;
		}
		if (!number(argv[7], &pixel_format) || !number(argv[8], &width) ||
		    !number(argv[9], &height) || strlen(argv[10]) != 4) {
			fprintf(stderr, "PIXELFORMAT, WIDTH and HEIGHT are whole numbers and "
					"SWIZZLE is four characters of rgba01\n");
			return 1;
		}
		for (int i = 0; i < 4; i++) {
			if (!swizzle_channel(argv[10][i], &swizzle[i])) {
				fprintf(stderr, "SWIZZLE character '%c' is not one of rgba01\n",
					argv[10][i]);
				return 1;
			}
		}
		const struct rwa_texture_shape shape = {
		    .pixel_format = pixel_format,
		    .type = 2 /* MTLTextureType2D */,
		    .width = width,
		    .height = height,
		    .depth = 1,
		    .array_length = 1,
		    .mip_levels = 1,
		    .sample_count = 1,
		    .usage = 1 /* MTLTextureUsageShaderRead */,
		};
		texture = rwa_texture_create(device, &shape, why, sizeof(why));
		if (!texture)
			die("rwa_texture_create");
		const unsigned origin[3] = {0, 0, 0};
		const unsigned size[3] = {width, height, 1};

		if (rwa_texture_write(texture, 0, 0, origin, size, texels, 0, why, sizeof(why)) !=
		    0)
			die("rwa_texture_write");
		free(texels);
		if (strcmp(argv[10], "rgba") == 0)
			view = rwa_texture_view(texture, pixel_format, why, sizeof(why));
		else
			view = rwa_texture_view_swizzled(texture, pixel_format, swizzle, why,
							 sizeof(why));
		if (!view)
			die("rwa_texture_view");
	}
	struct rwa_texture *textures[1] = {view};
	const struct rwa_bindings bindings = {.buffers = buffers,
					      .buffer_count = 2,
					      .textures = textures,
					      .texture_count = view ? 1 : 0};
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
	if (view)
		rwa_texture_destroy(view);
	if (texture)
		rwa_texture_destroy(texture);
	rwa_compute_destroy(compute);
	rwa_device_close(device);
	return 0;
}
