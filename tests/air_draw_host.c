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
 * usage: air_draw_host [--no-clear] [--samples N] [--size N] [--resolve]
 *                      [--clear r,g,b,a] [--primitive N] [--indices N,N,... [--index-bits 32]]
 *                      VS.bc VSNAME FS.bc FSNAME VERTEXFORMAT VERTICES.bin
 *                      STRIDE PIXELFORMAT OUT.bin
 *
 * VS.bc and FS.bc are one function's module each (cut out of a .metallib), named by VSNAME
 * and FSNAME. The draw is a triangle strip of 4 vertices read from VERTICES.bin (or, with
 * --indices, of the vertices those name, out of a buffer of 16-bit indices or of 32-bit ones;
 * --primitive N is another MTLPrimitiveType), fetched
 * from buffer index 0 of the vertex descriptor at stride STRIDE: attribute 0 is a float4
 * (MTLVertexFormatFloat4, 31) at offset 0 and attribute 1 is VERTEXFORMAT at offset 16. The
 * target is 8x8 of PIXELFORMAT (--size N makes it NxN), cleared to 0.5 in each channel so
 * that a draw covering nothing is seen (--clear r,g,b,a chooses another clear colour);
 * --no-clear keeps what the target holds instead, because on the fake kernel a clear colour
 * trips Mesa's assert(!stores_pending) in v3dx_rcl.c. --samples N makes the pipeline and the
 * target N-sample (the target is then a MTLTextureType2DMultisample), and --resolve copies
 * the target into a fresh one-sample texture of the same format with rwa_texture_copy after
 * the draw and reads THAT back -- the render-and-resolve path of a multisample pass. The
 * pixel (4, 4) is read back as a float4 and written to OUT.bin (16 bytes) for the float
 * formats; for RGBA8Unorm (70) the WHOLE target is read back as raw texels (N*N*4 bytes),
 * which is what a test that analyzes the grid needs. The first line on stdout is the
 * device's name; any error is one line on stderr and exit 1.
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
#define PIXEL_FORMAT_RGBA8_UNORM 70u
#define PIXEL_FORMAT_RGBA16_FLOAT 115u
#define PIXEL_FORMAT_RGBA32_FLOAT 125u
#define TEXTURE_TYPE_2D 2u
#define TEXTURE_TYPE_2D_MULTISAMPLE 4u
#define TEXTURE_USAGE_READ_AND_TARGET 5u
#define PRIMITIVE_TRIANGLE_STRIP 4u
#define STEP_FUNCTION_PER_VERTEX 1u

#define TARGET_SIZE 8u
#define PIXEL_X 4u
#define PIXEL_Y 4u
#define ATTRIBUTE_1_OFFSET 16u
#define VERTICES 4u
#define MOST_INDICES 64u

#define WHY 512

static int usage(const char *program)
{
	fprintf(stderr,
		"usage: %s [--no-clear] [--samples N] [--size N] [--resolve] [--clear r,g,b,a] "
		"[--primitive N] [--indices N,N,... [--index-bits 32]] "
		"VS.bc VSNAME FS.bc FSNAME VERTEXFORMAT VERTICES.bin STRIDE PIXELFORMAT OUT.bin\n",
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

/* "0,1,2" into at most MOST_INDICES numbers; how many, or 0 for a list that is not one. */
static unsigned number_list(const char *text, uint32_t *out)
{
	for (unsigned count = 0; count < MOST_INDICES; text++) {
		char *end;
		unsigned long value;

		errno = 0;
		value = strtoul(text, &end, 0);
		if (errno || end == text || value > UINT32_MAX)
			return 0;
		out[count++] = (uint32_t)value;
		text = end;
		if (*text == '\0')
			return count;
		if (*text != ',')
			return 0;
	}
	return 0;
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
	bool no_clear = false, resolve = false;
	unsigned vertex_format, stride, pixel_format;
	unsigned samples = 1, target_size = TARGET_SIZE;
	unsigned primitive = PRIMITIVE_TRIANGLE_STRIP, index_bits = 16, index_count = 0;
	uint32_t index_list[MOST_INDICES];
	float clear_color[4] = {0.5f, 0.5f, 0.5f, 0.5f};
	size_t vs_size, fs_size, vertices_size;
	uint8_t *vs, *fs, *vertices_bytes;
	char why[WHY] = "";

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--no-clear") == 0) {
			no_clear = true;
		} else if (strcmp(argv[i], "--resolve") == 0) {
			resolve = true;
		} else if (strcmp(argv[i], "--samples") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &samples) || samples == 0) {
				fprintf(stderr, "--samples needs a whole number above zero\n");
				return 1;
			}
		} else if (strcmp(argv[i], "--size") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &target_size) || target_size == 0) {
				fprintf(stderr, "--size needs a whole number above zero\n");
				return 1;
			}
		} else if (strcmp(argv[i], "--primitive") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &primitive)) {
				fprintf(stderr, "--primitive needs a whole number\n");
				return 1;
			}
		} else if (strcmp(argv[i], "--indices") == 0) {
			if (i + 1 >= argc || !(index_count = number_list(argv[++i], index_list))) {
				fprintf(stderr, "--indices needs 1 to %u numbers, N,N,...\n",
					MOST_INDICES);
				return 1;
			}
		} else if (strcmp(argv[i], "--index-bits") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &index_bits) ||
			    (index_bits != 16 && index_bits != 32)) {
				fprintf(stderr, "--index-bits is 16 or 32\n");
				return 1;
			}
		} else if (strcmp(argv[i], "--clear") == 0) {
			if (i + 1 >= argc ||
			    sscanf(argv[++i], "%f,%f,%f,%f", &clear_color[0], &clear_color[1],
				   &clear_color[2], &clear_color[3]) != 4) {
				fprintf(stderr, "--clear needs four numbers, r,g,b,a\n");
				return 1;
			}
		} else if (nargs < 9) {
			args[nargs++] = argv[i];
		} else {
			return usage(argv[0]);
		}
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
	    .sample_count = samples,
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

	/* what the reflection of the pipeline would list, one line each */
	for (int fragment = 0; fragment < 2; fragment++) {
		struct rwa_argument a;

		for (unsigned i = 0; rwa_render_argument(render, fragment, i, &a); i++)
			printf("argument %s %s type %u index %d active %u\n", fragment ? "fragment" : "vertex",
			       a.name, a.type, (int)a.index, a.active);
	}

	const struct rwa_texture_shape target_shape = {
	    .pixel_format = pixel_format,
	    .type = samples > 1 ? TEXTURE_TYPE_2D_MULTISAMPLE : TEXTURE_TYPE_2D,
	    .width = target_size,
	    .height = target_size,
	    .depth = 1,
	    .array_length = 1,
	    .mip_levels = 1,
	    .sample_count = samples,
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

	struct rwa_buffer *indices = NULL;

	if (index_count) {
		indices = rwa_buffer_create(device, sizeof(index_list), why, sizeof(why));
		if (!indices) {
			fprintf(stderr, "rwa_buffer_create (indices): %s\n", why);
			return 1;
		}
		for (unsigned i = 0; i < index_count; i++) {
			if (index_bits == 32)
				((uint32_t *)rwa_buffer_map(indices))[i] = index_list[i];
			else
				((uint16_t *)rwa_buffer_map(indices))[i] = (uint16_t)index_list[i];
		}
	}

	const struct rwa_vertex_stream stream = {.buffer = vertices, .offset = 0};
	const struct rwa_draw draw = {
	    .color = &target,
	    .color_count = 1,
	    .clear_color = no_clear ? NULL : clear_color,
	    .primitive = primitive,
	    .vertex_start = 0,
	    .vertex_count = index_count ? index_count : VERTICES,
	    .index_buffer = indices,
	    .index_type = index_count && index_bits == 32,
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

	/* --resolve: the resolve of a multisample pass, which is what
	 * MTLStoreActionMultisampleResolve becomes in the plug-in -- rwa_texture_copy
	 * from the attachment into a one-sample texture of the same format and size,
	 * and that texture is what is read back. */
	struct rwa_texture *read_back = target;

	if (resolve) {
		const struct rwa_texture_shape resolve_shape = {
		    .pixel_format = pixel_format,
		    .type = TEXTURE_TYPE_2D,
		    .width = target_size,
		    .height = target_size,
		    .depth = 1,
		    .array_length = 1,
		    .mip_levels = 1,
		    .sample_count = 1,
		    .usage = TEXTURE_USAGE_READ_AND_TARGET,
		};
		struct rwa_texture *resolved =
		    rwa_texture_create(device, &resolve_shape, why, sizeof(why));
		const unsigned origin[3] = {0, 0, 0};
		const unsigned region[3] = {target_size, target_size, 1};

		if (!resolved) {
			fprintf(stderr, "rwa_texture_create (resolve): %s\n", why);
			return 1;
		}
		if (rwa_texture_copy(target, 0, 0, origin, region, resolved, 0, 0, origin, why,
				     sizeof(why)) != 0) {
			fprintf(stderr, "rwa_texture_copy: %s\n", why);
			return 1;
		}
		if (rwa_finish(device, why, sizeof(why)) != 0) {
			fprintf(stderr, "rwa_finish: %s\n", why);
			return 1;
		}
		read_back = resolved;
	}

	/* What rwa_texture_read gives back depends on the format, named rather than
	 * approximated: RGBA8Unorm comes back as the WHOLE target, raw texels, because
	 * a test that analyzes a grid -- the MSAA resolve test -- needs every pixel;
	 * the float formats come back as the one texel at (4, 4), the float4 the old
	 * tests name (16 bytes for RGBA32Float, 8 for RGBA16Float). */
	if (pixel_format == PIXEL_FORMAT_RGBA8_UNORM) {
		uint8_t *texels = malloc((size_t)target_size * target_size * 4);
		const unsigned origin[3] = {0, 0, 0};
		const unsigned region[3] = {target_size, target_size, 1};
		FILE *out;

		if (!texels) {
			fprintf(stderr, "out of memory reading back %ux%u\n", target_size,
				target_size);
			return 1;
		}
		if (rwa_texture_read(read_back, 0, 0, origin, region, texels, 0, why,
				     sizeof(why)) != 0) {
			fprintf(stderr, "rwa_texture_read: %s\n", why);
			free(texels);
			return 1;
		}
		out = fopen(args[8], "wb");
		if (!out) {
			free(texels);
			return perr(args[8]);
		}
		if (fwrite(texels, 4, (size_t)target_size * target_size, out) !=
		    (size_t)target_size * target_size) {
			fclose(out);
			free(texels);
			return perr(args[8]);
		}
		free(texels);
		if (fclose(out) != 0)
			return perr(args[8]);
		return 0;
	}
	switch (pixel_format) {
	case PIXEL_FORMAT_RGBA32_FLOAT:
	case PIXEL_FORMAT_RGBA16_FLOAT:
		break;
	default:
		fprintf(stderr,
			"pixel format %u: this program reads back RGBA8Unorm (70) as a whole "
			"grid, and only RGBA32Float (125) and RGBA16Float (115) as one "
			"pixel\n",
			pixel_format);
		return 1;
	}
	uint8_t texel[16];
	const unsigned origin[3] = {PIXEL_X, PIXEL_Y, 0};
	const unsigned region[3] = {1, 1, 1};

	if (rwa_texture_read(read_back, 0, 0, origin, region, texel, 0, why, sizeof(why)) != 0) {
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
