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
#define MAX_BUFFERS 8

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
	if (!number(num, index) || *index >= MAX_BUFFERS)
		return false;
	*path = colon + 1;
	return true;
}

int main(int argc, char **argv)
{
	const char *pos[10];
	unsigned npos = 0;
	unsigned out_buf = 1;
	const char *buf_paths[MAX_BUFFERS] = {0};
	unsigned grid[3] = {0, 1, 1};
	bool has_grid = false;
	unsigned tex_type = 2 /* MTLTextureType2D */;
	unsigned tex_depth = 1, tex_layers = 1, tex_mips = 1, tex_samples = 1, tex_usage = 1;
	bool has_tex_write = false, no_tex_write = false, has_tex_clear = false;
	unsigned tw_level = 0, tw_layer = 0, tw_origin[3] = {0, 0, 0}, tw_size[3] = {0, 0, 0};
	float tex_clear[4] = {0};
	const char *tex_out_path = NULL;
	unsigned tex_out_bytes = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--out-buf") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &out_buf) ||
			    out_buf >= MAX_BUFFERS) {
				fprintf(stderr, "--out-buf needs 0..%u\n", MAX_BUFFERS - 1);
				return 1;
			}
		} else if (strcmp(argv[i], "--buf") == 0) {
			unsigned idx;
			const char *p;
			if (i + 1 >= argc || !parse_buf_spec(argv[++i], &idx, &p)) {
				fprintf(stderr, "--buf needs N:PATH (0..%u)\n", MAX_BUFFERS - 1);
				return 1;
			}
			buf_paths[idx] = p;
		} else if (strcmp(argv[i], "--grid") == 0) {
			if (i + 1 >= argc ||
			    sscanf(argv[++i], "%u,%u,%u", &grid[0], &grid[1], &grid[2]) != 3 ||
			    !grid[0] || !grid[1] || !grid[2]) {
				fprintf(stderr, "--grid needs X,Y,Z\n");
				return 1;
			}
			has_grid = true;
		} else if (strcmp(argv[i], "--tex-type") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &tex_type))
				return 1;
		} else if (strcmp(argv[i], "--tex-depth") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &tex_depth) || !tex_depth)
				return 1;
		} else if (strcmp(argv[i], "--tex-layers") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &tex_layers) || !tex_layers)
				return 1;
		} else if (strcmp(argv[i], "--tex-mips") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &tex_mips) || !tex_mips)
				return 1;
		} else if (strcmp(argv[i], "--tex-samples") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &tex_samples) || !tex_samples)
				return 1;
		} else if (strcmp(argv[i], "--tex-usage") == 0) {
			if (i + 1 >= argc || !number(argv[++i], &tex_usage))
				return 1;
		} else if (strcmp(argv[i], "--tex-write") == 0) {
			if (i + 1 >= argc ||
			    sscanf(argv[++i], "%u,%u,%u,%u,%u,%u,%u,%u", &tw_level, &tw_layer,
				   &tw_origin[0], &tw_origin[1], &tw_origin[2], &tw_size[0],
				   &tw_size[1], &tw_size[2]) != 8) {
				fprintf(stderr, "--tex-write needs LEVEL,LAYER,X,Y,Z,W,H,D\n");
				return 1;
			}
			has_tex_write = true;
		} else if (strcmp(argv[i], "--no-tex-write") == 0) {
			no_tex_write = true;
		} else if (strcmp(argv[i], "--tex-clear") == 0) {
			if (i + 1 >= argc ||
			    sscanf(argv[++i], "%f,%f,%f,%f", &tex_clear[0], &tex_clear[1],
				   &tex_clear[2], &tex_clear[3]) != 4) {
				fprintf(stderr, "--tex-clear needs r,g,b,a\n");
				return 1;
			}
			has_tex_clear = true;
			no_tex_write = true;
		} else if (strcmp(argv[i], "--tex-out") == 0) {
			if (i + 1 >= argc)
				return 1;
			const char *spec = argv[++i];
			const char *colon = strrchr(spec, ':');
			if (!colon || !number(colon + 1, &tex_out_bytes) || !tex_out_bytes) {
				fprintf(stderr, "--tex-out needs PATH:BYTES\n");
				return 1;
			}
			static char tex_out_buf[1024];
			size_t n = (size_t)(colon - spec);
			if (n >= sizeof(tex_out_buf))
				return 1;
			memcpy(tex_out_buf, spec, n);
			tex_out_buf[n] = '\0';
			tex_out_path = tex_out_buf;
		} else if (npos < 10) {
			pos[npos++] = argv[i];
		} else {
			npos = 11;
			break;
		}
	}

	if (npos != 5 && npos != 10) {
		fprintf(stderr,
			"usage: %s [options] FILE.bc FUNCTION THREADS IN.bin OUT.bin "
			"[TEX.bin PIXELFORMAT WIDTH HEIGHT SWIZZLE]\n",
			argv[0]);
		return 1;
	}

	size_t bitcode_size;
	void *bitcode = read_file(pos[0], &bitcode_size);
	unsigned threads = (unsigned)strtoul(pos[2], NULL, 0);

	if (out_buf != 0 && !buf_paths[0])
		buf_paths[0] = pos[3];

	unsigned buffer_count = 2;
	if (out_buf + 1 > buffer_count)
		buffer_count = out_buf + 1;
	for (unsigned i = 0; i < MAX_BUFFERS; i++) {
		if (buf_paths[i] && i + 1 > buffer_count)
			buffer_count = i + 1;
	}

	struct rwa_device *device = rwa_device_open(why, sizeof(why));
	if (!device)
		die("rwa_device_open");
	printf("%s\n", rwa_device_name(device));

	struct rwa_compute_info info = {0};
	struct rwa_compute *compute =
	    rwa_compute_create(device, bitcode, bitcode_size, pos[1], &info, why, sizeof(why));
	free(bitcode);
	if (!compute)
		die("rwa_compute_create");

	/* buffer 0 is the input (unless --out-buf 0 or --buf 0), out_buf the output, zeroed so a
	 * kernel that writes less than it should leaves zeros where the test expects them */
	struct rwa_buffer *buffers[MAX_BUFFERS] = {0};
	for (unsigned i = 0; i < buffer_count; i++) {
		if (i == out_buf) {
			buffers[i] = rwa_buffer_create(device, OUT_BYTES, why, sizeof(why));
			if (!buffers[i])
				die("rwa_buffer_create");
			memset(rwa_buffer_map(buffers[i]), 0, OUT_BYTES);
		} else if (buf_paths[i]) {
			size_t bsize;
			void *bytes = read_file(buf_paths[i], &bsize);
			size_t alloc = bsize ? bsize : 64;
			buffers[i] = rwa_buffer_create(device, alloc, why, sizeof(why));
			if (!buffers[i])
				die("rwa_buffer_create");
			memset(rwa_buffer_map(buffers[i]), 0, alloc);
			if (bsize)
				memcpy(rwa_buffer_map(buffers[i]), bytes, bsize);
			free(bytes);
		} else {
			buffers[i] = rwa_buffer_create(device, 64, why, sizeof(why));
			if (!buffers[i])
				die("rwa_buffer_create");
			memset(rwa_buffer_map(buffers[i]), 0, 64);
		}
	}

	/* the length only the dispatch can give, at the index the kernel's threadgroup buffer
	 * argument named */
	rwa_threadgroup_memory_at(compute, 0, THREADGROUP_BYTES);

	/* the optional texture and the view of it, bound at texture index 0 */
	struct rwa_texture *texture = NULL, *view = NULL;
	unsigned tex_width = 0, tex_height = 0;

	if (npos == 10) {
		unsigned pixel_format, width, height, swizzle[4];

		if (!number(pos[6], &pixel_format) || !number(pos[7], &width) ||
		    !number(pos[8], &height) || strlen(pos[9]) != 4) {
			fprintf(stderr, "PIXELFORMAT, WIDTH and HEIGHT are whole numbers and "
					"SWIZZLE is four characters of rgba01\n");
			return 1;
		}
		for (int i = 0; i < 4; i++) {
			if (!swizzle_channel(pos[9][i], &swizzle[i])) {
				fprintf(stderr, "SWIZZLE character '%c' is not one of rgba01\n",
					pos[9][i]);
				return 1;
			}
		}
		tex_width = width;
		tex_height = height;
		const struct rwa_texture_shape shape = {
		    .pixel_format = pixel_format,
		    .type = tex_type,
		    .width = width,
		    .height = height,
		    .depth = tex_depth,
		    .array_length = tex_layers,
		    .mip_levels = tex_mips,
		    .sample_count = tex_samples,
		    .usage = tex_usage,
		};
		texture = rwa_texture_create(device, &shape, why, sizeof(why));
		if (!texture)
			die("rwa_texture_create");
		if (has_tex_clear) {
			if (rwa_clear_pass(&texture, 1, 1, &tex_clear, NULL, NULL, NULL, why,
					   sizeof(why)) != 0)
				die("rwa_clear_pass");
		} else if (!no_tex_write) {
			size_t texels_size;
			void *texels = read_file(pos[5], &texels_size);
			if (texels_size == 0) {
				fprintf(stderr, "%s: empty\n", pos[5]);
				return 1;
			}
			const unsigned def_origin[3] = {0, 0, 0};
			const unsigned def_size[3] = {width, height, 1};
			const unsigned *origin = has_tex_write ? tw_origin : def_origin;
			const unsigned *size = has_tex_write ? tw_size : def_size;
			unsigned level = has_tex_write ? tw_level : 0;
			unsigned layer = has_tex_write ? tw_layer : 0;

			if (rwa_texture_write(texture, level, layer, origin, size, texels, 0, why,
					      sizeof(why)) != 0)
				die("rwa_texture_write");
			free(texels);
		}
		if (strcmp(pos[9], "rgba") == 0)
			view = rwa_texture_view(texture, pixel_format, why, sizeof(why));
		else
			view = rwa_texture_view_swizzled(texture, pixel_format, swizzle, why,
							 sizeof(why));
		if (!view)
			die("rwa_texture_view");
	}
	struct rwa_texture *textures[1] = {view};
	const struct rwa_bindings bindings = {.buffers = buffers,
					      .buffer_count = buffer_count,
					      .textures = textures,
					      .texture_count = view ? 1 : 0};
	const unsigned groups[3] = {has_grid ? grid[0] : threads, has_grid ? grid[1] : 1,
				    has_grid ? grid[2] : 1};
	const unsigned group_size[3] = {1, 1, 1};
	if (rwa_dispatch(compute, &bindings, groups, group_size, why, sizeof(why)) != 0)
		die("rwa_dispatch");
	if (rwa_finish(device, why, sizeof(why)) != 0)
		die("rwa_finish");

	FILE *out = fopen(pos[4], "wb");
	if (!out) {
		snprintf(why, sizeof(why), "%s: cannot open", pos[4]);
		die("write");
	}
	if (fwrite(rwa_buffer_map(buffers[out_buf]), 1, OUT_BYTES, out) != OUT_BYTES) {
		snprintf(why, sizeof(why), "%s: short write", pos[4]);
		fclose(out);
		die("write");
	}
	fclose(out);

	if (tex_out_path && texture) {
		void *tex_bytes = malloc(tex_out_bytes);
		const unsigned origin[3] = {0, 0, 0};
		const unsigned size[3] = {tex_width, tex_height, 1};
		if (!tex_bytes)
			die("malloc");
		if (rwa_texture_read(texture, 0, 0, origin, size, tex_bytes, 0, why, sizeof(why)) !=
		    0) {
			free(tex_bytes);
			die("rwa_texture_read");
		}
		FILE *tout = fopen(tex_out_path, "wb");
		if (!tout) {
			free(tex_bytes);
			snprintf(why, sizeof(why), "%s: cannot open", tex_out_path);
			die("write");
		}
		if (fwrite(tex_bytes, 1, tex_out_bytes, tout) != tex_out_bytes) {
			fclose(tout);
			free(tex_bytes);
			snprintf(why, sizeof(why), "%s: short write", tex_out_path);
			die("write");
		}
		fclose(tout);
		free(tex_bytes);
	}

	for (unsigned i = 0; i < buffer_count; i++)
		rwa_buffer_destroy(buffers[i]);
	if (view)
		rwa_texture_destroy(view);
	if (texture)
		rwa_texture_destroy(texture);
	rwa_compute_destroy(compute);
	rwa_device_close(device);
	return 0;
}
