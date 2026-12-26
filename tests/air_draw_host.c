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

#include <dlfcn.h>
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
#define PIXEL_FORMAT_RG11B10_FLOAT 92u
#define PIXEL_FORMAT_RGBA16_FLOAT 115u
#define PIXEL_FORMAT_RGBA32_UINT 123u
#define PIXEL_FORMAT_RGBA32_SINT 124u
#define PIXEL_FORMAT_RGBA32_FLOAT 125u
#define PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8 260u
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
#define MAX_STAGE_BUFFERS 8u
#define DEFAULT_BUF_BYTES 4096u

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

static bool parse_buf_spec(const char *spec, unsigned *index, const char **path)
{
	const char *colon = strchr(spec, ':');

	if (!colon || colon == spec || colon[1] == '\0')
		return false;
	char num[16];
	size_t nlen = (size_t)(colon - spec);

	if (nlen >= sizeof(num))
		return false;
	memcpy(num, spec, nlen);
	num[nlen] = '\0';
	if (!number(num, index) || *index >= MAX_STAGE_BUFFERS)
		return false;
	*path = colon + 1;
	return true;
}

int main(int argc, char **argv)
{
	const char *args[9];
	unsigned nargs = 0;
	bool no_clear = false, resolve = false, no_attrs = false;
	unsigned vertex_format, stride, pixel_format;
	unsigned attr0_format = VERTEX_FORMAT_FLOAT4, attr1_offset = ATTRIBUTE_1_OFFSET;
	unsigned samples = 1, target_size = TARGET_SIZE;
	unsigned primitive = PRIMITIVE_TRIANGLE_STRIP, index_bits = 16, index_count = 0;
	unsigned draw_verts = VERTICES, draw_count = 1;
	unsigned depth_format = 0, depth_compare = 7 /* Always */;
	const char *pre_draw_path = NULL;
	bool use_query = false;
	const char *depth_out_path = NULL;
	const char *vs_buf_paths[MAX_STAGE_BUFFERS] = {0};
	const char *fs_buf_paths[MAX_STAGE_BUFFERS] = {0};
	const char *vs_out_path = NULL;
	unsigned vs_out_idx = 0;
	bool has_vs_out = false;
	const char *fs_tex_path = NULL;
	unsigned fs_tex_fmt = 0, fs_tex_w = 0, fs_tex_h = 0;
	bool has_blend = false;
	unsigned blend_factors[4] = {0};
	uint32_t index_list[MOST_INDICES];
	float clear_color[4] = {0.5f, 0.5f, 0.5f, 0.5f};
	size_t vs_size, fs_size, vertices_size = 0;
	uint8_t *vs, *fs, *vertices_bytes = NULL;
	char why[WHY] = "";

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--no-clear") == 0) {
			no_clear = true;
		} else if (strcmp(argv[i], "--resolve") == 0) {
			resolve = true;
		} else if (strcmp(argv[i], "--no-attrs") == 0) {
			no_attrs = true;
		} else if (strcmp(argv[i], "--attr0-format") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &attr0_format))
				return 1;
		} else if (strcmp(argv[i], "--attr1-offset") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &attr1_offset))
				return 1;
		} else if (strcmp(argv[i], "--vs-buf") == 0) {
			unsigned idx;
			const char *p;
			if (i + 1 >= argc || !parse_buf_spec(argv[++i], &idx, &p)) {
				fprintf(stderr, "--vs-buf needs N:PATH\n");
				return 1;
			}
			vs_buf_paths[idx] = p;
		} else if (strcmp(argv[i], "--vs-out") == 0) {
			if (i + 1 >= argc ||
			    !parse_buf_spec(argv[++i], &vs_out_idx, &vs_out_path)) {
				fprintf(stderr, "--vs-out needs N:PATH\n");
				return 1;
			}
			has_vs_out = true;
		} else if (strcmp(argv[i], "--fs-buf") == 0) {
			unsigned idx;
			const char *p;
			if (i + 1 >= argc || !parse_buf_spec(argv[++i], &idx, &p)) {
				fprintf(stderr, "--fs-buf needs N:PATH\n");
				return 1;
			}
			fs_buf_paths[idx] = p;
		} else if (strcmp(argv[i], "--fs-tex") == 0) {
			if (i + 1 >= argc)
				return 1;
			static char fs_tex_buf[1024];
			const char *spec = argv[++i];
			const char *c1 = strrchr(spec, ':');
			if (!c1)
				return 1;
			const char *c2 = c1 - 1;
			while (c2 > spec && *c2 != ':')
				c2--;
			if (*c2 != ':')
				return 1;
			const char *c3 = c2 - 1;
			while (c3 > spec && *c3 != ':')
				c3--;
			if (*c3 != ':')
				return 1;
			size_t plen = (size_t)(c3 - spec);
			if (plen == 0 || plen >= sizeof(fs_tex_buf))
				return 1;
			memcpy(fs_tex_buf, spec, plen);
			fs_tex_buf[plen] = '\0';
			if (sscanf(c3 + 1, "%u:%u:%u", &fs_tex_fmt, &fs_tex_w, &fs_tex_h) != 3)
				return 1;
			fs_tex_path = fs_tex_buf;
		} else if (strcmp(argv[i], "--depth-format") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &depth_format))
				return 1;
		} else if (strcmp(argv[i], "--depth-compare") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &depth_compare))
				return 1;
		} else if (strcmp(argv[i], "--pre-draw") == 0) {
			if (i + 1 >= argc)
				return 1;
			pre_draw_path = argv[++i];
		} else if (strcmp(argv[i], "--vertex-count") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &draw_verts) || draw_verts == 0)
				return 1;
		} else if (strcmp(argv[i], "--draws") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &draw_count))
				return 1;
		} else if (strcmp(argv[i], "--query") == 0) {
			use_query = true;
		} else if (strcmp(argv[i], "--depth-out") == 0) {
			if (i + 1 >= argc)
				return 1;
			depth_out_path = argv[++i];
		} else if (strcmp(argv[i], "--blend") == 0) {
			if (i + 1 >= argc ||
			    sscanf(argv[++i], "%u,%u,%u,%u", &blend_factors[0], &blend_factors[1],
				   &blend_factors[2], &blend_factors[3]) != 4) {
				fprintf(stderr, "--blend needs SRC_RGB,DST_RGB,SRC_A,DST_A\n");
				return 1;
			}
			has_blend = true;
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
	if (!no_attrs) {
		vertices_bytes = read_file(args[5], &vertices_size);
		if (!vertices_bytes)
			return perr(args[5]);
		if (vertices_size < (size_t)stride * draw_verts) {
			fprintf(stderr, "%s: %zu bytes, less than %u vertices of %u\n", args[5],
				vertices_size, draw_verts, stride);
			return 1;
		}
	}

	struct rwa_device *device = rwa_device_open(why, sizeof(why));

	if (!device) {
		fprintf(stderr, "rwa_device_open: %s\n", why);
		return 1;
	}
	printf("%s\n", rwa_device_name(device));

	struct rwa_render_shape shape = {
	    .color_format = {pixel_format},
	    .color_count = 1,
	    .depth_format = depth_format,
	    .stencil_format =
		depth_format == PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8 ? depth_format : 0,
	    .sample_count = samples,
	};
	if (!no_attrs) {
		shape.vertex_attribute[0] = (struct rwa_vertex_attribute){
		    .format = attr0_format, .offset = 0, .buffer_index = 0};
		shape.vertex_attribute[1] = (struct rwa_vertex_attribute){
		    .format = vertex_format, .offset = attr1_offset, .buffer_index = 0};
		shape.vertex_layout[0] = (struct rwa_vertex_layout){
		    .stride = stride, .step_function = STEP_FUNCTION_PER_VERTEX, .step_rate = 1};
	}
	if (has_blend) {
		shape.color_blend_count = 1;
		shape.color_blend[0] = (struct rwa_color_blend){
		    .blending_enabled = 1,
		    .rgb_blend_operation = 0,
		    .alpha_blend_operation = 0,
		    .source_rgb_blend_factor = blend_factors[0],
		    .destination_rgb_blend_factor = blend_factors[1],
		    .source_alpha_blend_factor = blend_factors[2],
		    .destination_alpha_blend_factor = blend_factors[3],
		    .write_mask = 0xf,
		};
	}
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
			printf("argument %s %s type %u index %d active %u\n",
			       fragment ? "fragment" : "vertex", a.name, a.type, (int)a.index,
			       a.active);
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

	struct rwa_texture *depth_tex = NULL;

	if (depth_format) {
		const struct rwa_texture_shape depth_shape = {
		    .pixel_format = depth_format,
		    .type = samples > 1 ? TEXTURE_TYPE_2D_MULTISAMPLE : TEXTURE_TYPE_2D,
		    .width = target_size,
		    .height = target_size,
		    .depth = 1,
		    .array_length = 1,
		    .mip_levels = 1,
		    .sample_count = samples,
		    .usage = TEXTURE_USAGE_READ_AND_TARGET,
		};
		depth_tex = rwa_texture_create(device, &depth_shape, why, sizeof(why));
		if (!depth_tex) {
			fprintf(stderr, "rwa_texture_create (depth): %s\n", why);
			return 1;
		}
	}

	struct rwa_buffer *vertices = NULL;

	if (!no_attrs) {
		vertices = rwa_buffer_create(device, vertices_size, why, sizeof(why));
		if (!vertices) {
			fprintf(stderr, "rwa_buffer_create: %s\n", why);
			return 1;
		}
		memcpy(rwa_buffer_map(vertices), vertices_bytes, vertices_size);
	}

	struct rwa_buffer *vs_bufs[MAX_STAGE_BUFFERS] = {0};
	unsigned vs_buf_count = 0;

	for (unsigned i = 0; i < MAX_STAGE_BUFFERS; i++) {
		if (!vs_buf_paths[i])
			continue;
		if (i + 1 > vs_buf_count)
			vs_buf_count = i + 1;
		if (strcmp(vs_buf_paths[i], "-") == 0) {
			vs_bufs[i] = rwa_buffer_create(device, DEFAULT_BUF_BYTES, why, sizeof(why));
			if (!vs_bufs[i]) {
				fprintf(stderr, "rwa_buffer_create (vs): %s\n", why);
				return 1;
			}
			memset(rwa_buffer_map(vs_bufs[i]), 0, DEFAULT_BUF_BYTES);
		} else {
			size_t bsz;
			uint8_t *bb = read_file(vs_buf_paths[i], &bsz);
			if (!bb)
				return perr(vs_buf_paths[i]);
			vs_bufs[i] = rwa_buffer_create(device, bsz, why, sizeof(why));
			if (!vs_bufs[i]) {
				fprintf(stderr, "rwa_buffer_create (vs): %s\n", why);
				return 1;
			}
			memcpy(rwa_buffer_map(vs_bufs[i]), bb, bsz);
			free(bb);
		}
	}

	struct rwa_buffer *fs_bufs[MAX_STAGE_BUFFERS] = {0};
	unsigned fs_buf_count = 0;

	for (unsigned i = 0; i < MAX_STAGE_BUFFERS; i++) {
		if (!fs_buf_paths[i])
			continue;
		if (i + 1 > fs_buf_count)
			fs_buf_count = i + 1;
		if (strcmp(fs_buf_paths[i], "-") == 0) {
			fs_bufs[i] = rwa_buffer_create(device, DEFAULT_BUF_BYTES, why, sizeof(why));
			if (!fs_bufs[i]) {
				fprintf(stderr, "rwa_buffer_create (fs): %s\n", why);
				return 1;
			}
			memset(rwa_buffer_map(fs_bufs[i]), 0, DEFAULT_BUF_BYTES);
		} else {
			size_t bsz;
			uint8_t *bb = read_file(fs_buf_paths[i], &bsz);
			if (!bb)
				return perr(fs_buf_paths[i]);
			fs_bufs[i] = rwa_buffer_create(device, bsz, why, sizeof(why));
			if (!fs_bufs[i]) {
				fprintf(stderr, "rwa_buffer_create (fs): %s\n", why);
				return 1;
			}
			memcpy(rwa_buffer_map(fs_bufs[i]), bb, bsz);
			free(bb);
		}
	}

	struct rwa_texture *fs_tex = NULL;

	if (fs_tex_path) {
		size_t tsz;
		uint8_t *tb = read_file(fs_tex_path, &tsz);
		if (!tb)
			return perr(fs_tex_path);
		const struct rwa_texture_shape ts = {
		    .pixel_format = fs_tex_fmt,
		    .type = TEXTURE_TYPE_2D,
		    .width = fs_tex_w,
		    .height = fs_tex_h,
		    .depth = 1,
		    .array_length = 1,
		    .mip_levels = 1,
		    .sample_count = 1,
		    .usage = 1 /* MTLTextureUsageShaderRead */,
		};
		fs_tex = rwa_texture_create(device, &ts, why, sizeof(why));
		if (!fs_tex) {
			fprintf(stderr, "rwa_texture_create (fs_tex): %s\n", why);
			return 1;
		}
		const unsigned origin[3] = {0, 0, 0};
		const unsigned size[3] = {fs_tex_w, fs_tex_h, 1};
		if (rwa_texture_write(fs_tex, 0, 0, origin, size, tb, 0, why, sizeof(why)) != 0) {
			fprintf(stderr, "rwa_texture_write (fs_tex): %s\n", why);
			return 1;
		}
		free(tb);
	}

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

	float clear_depth_val = 1.0f;
	unsigned clear_stencil_val = 0;
	struct rwa_depth_stencil *ds_state = NULL;

	if (depth_format) {
		struct rwa_depth_stencil_state dss = {
		    .depth_compare_function = depth_compare,
		    .depth_write_enabled = 1,
		    .front = {.compare_function = 7,
			      .stencil_fail_operation = 0,
			      .depth_fail_operation = 0,
			      .depth_stencil_pass_operation = 2 /* Replace */,
			      .read_mask = 0xff,
			      .write_mask = 0xff},
		    .back = {.compare_function = 7,
			     .stencil_fail_operation = 0,
			     .depth_fail_operation = 0,
			     .depth_stencil_pass_operation = 2 /* Replace */,
			     .read_mask = 0xff,
			     .write_mask = 0xff},
		};
		ds_state = rwa_depth_stencil_create(device, &dss, why, sizeof(why));
		if (!ds_state) {
			fprintf(stderr, "rwa_depth_stencil_create: %s\n", why);
			return 1;
		}
	}

	const struct rwa_vertex_stream stream = {.buffer = vertices, .offset = 0};
	struct rwa_texture *fs_textures[1] = {fs_tex};
	struct rwa_draw draw = {
	    .color = &target,
	    .color_count = 1,
	    .clear_color = no_clear ? NULL : clear_color,
	    .depth = depth_tex,
	    .clear_depth = (depth_tex && !no_clear) ? &clear_depth_val : NULL,
	    .clear_stencil =
		(depth_tex && !no_clear && depth_format == PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8)
		    ? &clear_stencil_val
		    : NULL,
	    .depth_stencil = ds_state,
	    .vertex = {.buffers = vs_buf_count ? vs_bufs : NULL, .buffer_count = vs_buf_count},
	    .fragment = {.buffers = fs_buf_count ? fs_bufs : NULL,
			 .buffer_count = fs_buf_count,
			 .textures = fs_tex ? fs_textures : NULL,
			 .texture_count = fs_tex ? 1 : 0},
	    .primitive = primitive,
	    .vertex_start = 0,
	    .vertex_count = index_count ? index_count : draw_verts,
	    .index_buffer = indices,
	    .index_type = index_count && index_bits == 32,
	    .vertex_streams = no_attrs ? NULL : &stream,
	    .vertex_stream_count = no_attrs ? 0 : 1,
	};

	if (pre_draw_path && !no_attrs) {
		size_t pre_size = 0;
		uint8_t *pre_bytes = read_file(pre_draw_path, &pre_size);

		if (!pre_bytes)
			return perr(pre_draw_path);
		struct rwa_buffer *pre_vbuf = rwa_buffer_create(device, pre_size, why, sizeof(why));

		if (!pre_vbuf) {
			fprintf(stderr, "rwa_buffer_create (pre-draw): %s\n", why);
			free(pre_bytes);
			return 1;
		}
		memcpy(rwa_buffer_map(pre_vbuf), pre_bytes, pre_size);
		free(pre_bytes);
		const struct rwa_vertex_stream pre_stream = {.buffer = pre_vbuf, .offset = 0};
		struct rwa_draw pre = draw;

		pre.vertex_streams = &pre_stream;
		pre.vertex_stream_count = 1;
		pre.vertex_count = (unsigned)(pre_size / stride);
		pre.index_buffer = NULL;
		pre.index_type = 0;
		if (rwa_render_draw(render, &pre, why, sizeof(why)) != 0) {
			fprintf(stderr, "rwa_render_draw (pre-draw): %s\n", why);
			return 1;
		}
		/* load actions already ran on the pre-draw */
		draw.clear_color = NULL;
		draw.clear_depth = NULL;
		draw.clear_stencil = NULL;
	}

	struct rwa_query *(*q_begin)(struct rwa_device *, char *, size_t) = NULL;
	void (*q_end)(struct rwa_query *) = NULL;
	int (*q_result)(struct rwa_query *, uint64_t *, char *, size_t) = NULL;
	struct rwa_query *query = NULL;

	if (use_query) {
		*(void **)&q_begin = dlsym(RTLD_DEFAULT, "rwa_query_begin");
		*(void **)&q_end = dlsym(RTLD_DEFAULT, "rwa_query_end");
		*(void **)&q_result = dlsym(RTLD_DEFAULT, "rwa_query_result");
		if (!q_begin || !q_end || !q_result) {
			fprintf(stderr, "rwa_query_* symbols not exported\n");
			return 1;
		}
		query = q_begin(device, why, sizeof(why));
		if (!query) {
			fprintf(stderr, "rwa_query_begin: %s\n", why);
			return 1;
		}
	}

	for (unsigned d = 0; d < draw_count; d++) {
		if (rwa_render_draw(render, &draw, why, sizeof(why)) != 0) {
			fprintf(stderr, "rwa_render_draw: %s\n", why);
			return 1;
		}
		/* only the first draw clears */
		draw.clear_color = NULL;
		draw.clear_depth = NULL;
		draw.clear_stencil = NULL;
	}
	if (query) {
		uint64_t passed = 0;

		q_end(query);
		if (q_result(query, &passed, why, sizeof(why)) != 0) {
			fprintf(stderr, "rwa_query_result: %s\n", why);
			return 1;
		}
		printf("samples %llu\n", (unsigned long long)passed);
	}
	if (rwa_finish(device, why, sizeof(why)) != 0) {
		fprintf(stderr, "rwa_finish: %s\n", why);
		return 1;
	}

	if (has_vs_out && vs_out_idx < vs_buf_count && vs_bufs[vs_out_idx]) {
		size_t bsz = rwa_buffer_size(vs_bufs[vs_out_idx]);
		FILE *vo = fopen(vs_out_path, "wb");
		if (!vo)
			return perr(vs_out_path);
		if (fwrite(rwa_buffer_map(vs_bufs[vs_out_idx]), 1, bsz, vo) != bsz) {
			fclose(vo);
			return perr(vs_out_path);
		}
		if (fclose(vo) != 0)
			return perr(vs_out_path);
	}

	if (depth_out_path && depth_tex) {
		float dval = 0.0f;
		uint8_t sval = 0;
		const unsigned dorigin[3] = {PIXEL_X, PIXEL_Y, 0};
		const unsigned dregion[3] = {1, 1, 1};
		uint8_t *sp = depth_format == PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8 ? &sval : NULL;
		if (rwa_depth_read(depth_tex, 0, 0, dorigin, dregion, &dval, sp, why,
				   sizeof(why)) != 0) {
			fprintf(stderr, "rwa_depth_read: %s\n", why);
			return 1;
		}
		uint32_t s32 = sval;
		FILE *dout = fopen(depth_out_path, "wb");
		if (!dout)
			return perr(depth_out_path);
		if (fwrite(&dval, sizeof(dval), 1, dout) != 1 ||
		    fwrite(&s32, sizeof(s32), 1, dout) != 1) {
			fclose(dout);
			return perr(depth_out_path);
		}
		if (fclose(dout) != 0)
			return perr(depth_out_path);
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
	size_t raw_bytes = 0;

	switch (pixel_format) {
	case PIXEL_FORMAT_RGBA32_FLOAT:
	case PIXEL_FORMAT_RGBA16_FLOAT:
		break;
	case PIXEL_FORMAT_RGBA32_UINT:
	case PIXEL_FORMAT_RGBA32_SINT:
		raw_bytes = 16;
		break;
	case PIXEL_FORMAT_RG11B10_FLOAT:
		raw_bytes = 4;
		break;
	default:
		fprintf(stderr,
			"pixel format %u: this program reads back RGBA8Unorm (70) as a whole "
			"grid, and only RGBA32Float (125), RGBA16Float (115), RGBA32Uint (123), "
			"RGBA32Sint (124) and RG11B10Float (92) as one pixel\n",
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
	if (raw_bytes) {
		FILE *out = fopen(args[8], "wb");

		if (!out)
			return perr(args[8]);
		if (fwrite(texel, 1, raw_bytes, out) != raw_bytes) {
			fclose(out);
			return perr(args[8]);
		}
		if (fclose(out) != 0)
			return perr(args[8]);
		return 0;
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
