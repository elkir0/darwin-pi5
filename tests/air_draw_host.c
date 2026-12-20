/* tests/air_draw_host.c — one draw of a triangle strip whose second vertex attribute is an
 * integer format, against air_metal.h and libdtv-air.dylib.
 *
 * air_metal_test's draw modes configure only the float layouts of their own measurements,
 * so a Metal vertex descriptor with an integer format (MTLVertexFormatUShort2 and the
 * like) has no harness that takes the format from the command line. This program is the
 * smallest one that makes such a draw: it knows nothing of the GPU under the library, only
 * of Metal's own numbers, so the same source builds against the softpipe library
 * (build/gpu/host) and against the V3D one over the fake kernel (build/gpu/host-v3d), and
 * against the library on the Pi.
 *
 * usage: air_draw_host [--no-clear] VS.bc VSNAME FS.bc FSNAME VERTEXFORMAT VERTICES.bin
 *                      STRIDE PIXELFORMAT OUT.bin
 *
 * VS.bc and FS.bc are one function's module each (cut out of a .metallib), named by VSNAME
 * and FSNAME. The draw is a triangle strip of 4 vertices read from VERTICES.bin, fetched
 * from buffer index 0 of the vertex descriptor at stride STRIDE: attribute 0 is a float4
 * (MTLVertexFormatFloat4, 31) at offset 0 and attribute 1 is VERTEXFORMAT at offset 16. The
 * target is 8x8 of PIXELFORMAT, cleared to 0.5 in each channel so that a draw covering
 * nothing is seen; --no-clear keeps what the target holds instead, because on the fake
 * kernel a clear colour trips Mesa's assert(!stores_pending) in v3dx_rcl.c. The pixel
 * (4, 4) is read back as a float4 and written to OUT.bin (16 bytes). The first line on
 * stdout is the device's name; any error is one line on stderr and exit 1.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

/* Metal's own numbers (MTLVertexFormat, MTLPixelFormat, MTLTextureType, MTLTextureUsage,
 * MTLPrimitiveType, MTLVertexStepFunction). */
#define VERTEX_FORMAT_FLOAT4 31u
#define PIXEL_FORMAT_RGBA16_FLOAT 115u
#define PIXEL_FORMAT_RGBA32_FLOAT 125u
#define TEXTURE_TYPE_2D 2u
#define TEXTURE_USAGE_READ_AND_TARGET 5u
#define PRIMITIVE_TRIANGLE_STRIP 4u
#define STEP_FUNCTION_PER_VERTEX 1u

#define TARGET_SIZE 8u
#define PIXEL_X 4u
#define PIXEL_Y 4u
#define ATTRIBUTE_1_OFFSET 16u
#define VERTICES 4u

#define WHY 512

static int usage(const char *program)
{
	fprintf(stderr,
		"usage: %s [--no-clear] VS.bc VSNAME FS.bc FSNAME VERTEXFORMAT VERTICES.bin "
		"STRIDE PIXELFORMAT OUT.bin\n",
		program);
	return 1;
}

static int perr(const char *path)
{
	fprintf(stderr, "%s: %s\n", path, strerror(errno));
	return 1;
}

static uint8_t *read_file(const char *path, size_t *size_out)
{
	uint8_t *bytes = NULL;
	size_t size = 0;
	FILE *f;

	errno = 0;
	f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) == 0) {
		long length = ftell(f);

		if (length > 0 && fseek(f, 0, SEEK_SET) == 0) {
			bytes = malloc((size_t)length);
			if (bytes) {
				size = fread(bytes, 1, (size_t)length, f);
				if (size != (size_t)length) {
					free(bytes);
					bytes = NULL;
					errno = EIO;
				}
			}
		}
	}
	{
		int saved = errno;

		fclose(f);
		errno = saved;
	}
	if (!bytes) {
		if (errno == 0)
			errno = EIO; /* empty, or a seek that failed without saying why */
		return NULL;
	}
	*size_out = size;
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

/* A half of an RGBA16Float texel as the float it names. */
static float half_to_float(uint16_t half)
{
	unsigned sign = half & 0x8000u;
	unsigned exponent = (half >> 10) & 0x1fu;
	unsigned mantissa = half & 0x03ffu;
	float value;

	if (exponent == 0)
		value = ldexpf((float)mantissa, -24);
	else if (exponent == 31)
		value = mantissa ? NAN : INFINITY;
	else
		value = ldexpf((float)(mantissa | 0x400u), (int)exponent - 25);
	return sign ? -value : value;
}

int main(int argc, char **argv)
{
	const char *args[9];
	unsigned nargs = 0;
	bool no_clear = false;
	unsigned vertex_format, stride, pixel_format;
	size_t vs_size, fs_size, vertices_size;
	uint8_t *vs, *fs, *vertices_bytes;
	char why[WHY] = "";

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--no-clear") == 0)
			no_clear = true;
		else if (nargs < 9)
			args[nargs++] = argv[i];
		else
			return usage(argv[0]);
	}
	if (nargs != 9)
		return usage(argv[0]);
	if (!number(args[4], &vertex_format) || !number(args[6], &stride) ||
	    !number(args[7], &pixel_format)) {
		fprintf(stderr, "VERTEXFORMAT, STRIDE and PIXELFORMAT are whole numbers\n");
		return 1;
	}

	vs = read_file(args[0], &vs_size);
	if (!vs)
		return perr(args[0]);
	fs = read_file(args[2], &fs_size);
	if (!fs)
		return perr(args[2]);
	vertices_bytes = read_file(args[5], &vertices_size);
	if (!vertices_bytes)
		return perr(args[5]);
	if (vertices_size < (size_t)stride * VERTICES) {
		fprintf(stderr, "%s: %zu bytes, less than %u vertices of %u\n", args[5],
			vertices_size, VERTICES, stride);
		return 1;
	}

	struct rwa_device *device = rwa_device_open(why, sizeof(why));

	if (!device) {
		fprintf(stderr, "rwa_device_open: %s\n", why);
		return 1;
	}
	printf("%s\n", rwa_device_name(device));

	const struct rwa_render_shape shape = {
	    .color_format = {pixel_format},
	    .color_count = 1,
	    .sample_count = 1,
	    .vertex_attribute =
		{
		    {.format = VERTEX_FORMAT_FLOAT4, .offset = 0, .buffer_index = 0},
		    {.format = vertex_format, .offset = ATTRIBUTE_1_OFFSET, .buffer_index = 0},
		},
	    .vertex_layout =
		{
		    {.stride = stride, .step_function = STEP_FUNCTION_PER_VERTEX, .step_rate = 1},
		},
	};
	struct rwa_render_info info = {0};
	struct rwa_render *render = rwa_render_create(device, vs, vs_size, args[1], fs, fs_size,
						      args[3], &shape, &info, why, sizeof(why));

	if (!render) {
		fprintf(stderr, "rwa_render_create: %s\n", why);
		return 1;
	}

	const struct rwa_texture_shape target_shape = {
	    .pixel_format = pixel_format,
	    .type = TEXTURE_TYPE_2D,
	    .width = TARGET_SIZE,
	    .height = TARGET_SIZE,
	    .depth = 1,
	    .array_length = 1,
	    .mip_levels = 1,
	    .sample_count = 1,
	    .usage = TEXTURE_USAGE_READ_AND_TARGET,
	};
	struct rwa_texture *target = rwa_texture_create(device, &target_shape, why, sizeof(why));

	if (!target) {
		fprintf(stderr, "rwa_texture_create: %s\n", why);
		return 1;
	}

	struct rwa_buffer *vertices = rwa_buffer_create(device, vertices_size, why, sizeof(why));

	if (!vertices) {
		fprintf(stderr, "rwa_buffer_create: %s\n", why);
		return 1;
	}
	memcpy(rwa_buffer_map(vertices), vertices_bytes, vertices_size);

	const float clear[4] = {0.5f, 0.5f, 0.5f, 0.5f};
	const struct rwa_vertex_stream stream = {.buffer = vertices, .offset = 0};
	const struct rwa_draw draw = {
	    .color = &target,
	    .color_count = 1,
	    .clear_color = no_clear ? NULL : clear,
	    .primitive = PRIMITIVE_TRIANGLE_STRIP,
	    .vertex_start = 0,
	    .vertex_count = VERTICES,
	    .vertex_streams = &stream,
	    .vertex_stream_count = 1,
	};

	if (rwa_render_draw(render, &draw, why, sizeof(why)) != 0) {
		fprintf(stderr, "rwa_render_draw: %s\n", why);
		return 1;
	}
	if (rwa_finish(device, why, sizeof(why)) != 0) {
		fprintf(stderr, "rwa_finish: %s\n", why);
		return 1;
	}

	/* One texel of PIXELFORMAT is what rwa_texture_read gives back (16 bytes for
	 * RGBA32Float, 8 for RGBA16Float), and the float4 it names. Only the two float
	 * formats this program is asked for, named rather than approximated. */
	switch (pixel_format) {
	case PIXEL_FORMAT_RGBA32_FLOAT:
	case PIXEL_FORMAT_RGBA16_FLOAT:
		break;
	default:
		fprintf(stderr,
			"pixel format %u: this program reads back only RGBA32Float (125) and "
			"RGBA16Float (115)\n",
			pixel_format);
		return 1;
	}
	uint8_t texel[16];
	const unsigned origin[3] = {PIXEL_X, PIXEL_Y, 0};
	const unsigned region[3] = {1, 1, 1};

	if (rwa_texture_read(target, 0, 0, origin, region, texel, 0, why, sizeof(why)) != 0) {
		fprintf(stderr, "rwa_texture_read: %s\n", why);
		return 1;
	}
	float pixel[4];

	if (pixel_format == PIXEL_FORMAT_RGBA32_FLOAT) {
		memcpy(pixel, texel, sizeof(pixel));
	} else {
		for (unsigned i = 0; i < 4; i++)
			pixel[i] = half_to_float((uint16_t)(texel[2 * i] | texel[2 * i + 1] << 8));
	}

	FILE *out = fopen(args[8], "wb");

	if (!out)
		return perr(args[8]);
	if (fwrite(pixel, sizeof(float), 4, out) != 4) {
		fclose(out);
		return perr(args[8]);
	}
	if (fclose(out) != 0)
		return perr(args[8]);
	return 0;
}
