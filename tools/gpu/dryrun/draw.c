/*
 * draw.c (v3d-dryrun): one draw of two functions of a .metallib on the Pi 5's V3D, with no
 * GPU. Mesa's v3d driver compiles the shaders and builds the command lists of the draw over
 * the fake kernel (fake_kernel.c); V3D_DEBUG prints them.
 *
 * Usage: v3d-dryrun FILE.metallib VERTEX FRAGMENT [--constants-vertex "0=1 3=0"]
 *                   [--constants-fragment "..."] [--format N[,M]] [--draws N] [--vary-config]
 *                   [--configs FILE] [--sample-target INDEX]
 *
 * Exits 0 when the draw reached the kernel and passed its checks; otherwise 1, with a
 * sentence on stderr. Writes no file of its own (the disk cache, off unless
 * RWA_SHADER_CACHE=1, writes its own directory).
 *
 * SPDX-License-Identifier: MIT
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "air_metal.h"
#include "fake_kernel.h"

/* Metal's own numbers (MTLPixelFormat, MTLTextureType, MTLTextureUsage, MTLPrimitiveType). */
#define PIXEL_FORMAT_RGBA8_UNORM 70u
#define PIXEL_FORMAT_RGBA8_UINT 73u
#define PIXEL_FORMAT_RGBA8_SINT 74u
#define PIXEL_FORMAT_BGRA8_UNORM 80u
#define PIXEL_FORMAT_DEPTH32_FLOAT 252u
#define TEXTURE_TYPE_1D 0u
#define TEXTURE_TYPE_1D_ARRAY 1u
#define TEXTURE_TYPE_2D 2u
#define TEXTURE_TYPE_2D_MULTISAMPLE 4u
#define TEXTURE_TYPE_3D 7u
#define TEXTURE_TYPE_2D_MULTISAMPLE_ARRAY 8u
#define TEXTURE_USAGE_READ_AND_TARGET 5u
#define PRIMITIVE_TRIANGLE_STRIP 4u

/* The target is the size of the screen the board drives: the tile lists depend on it. */
#define TARGET_WIDTH 1920u
#define TARGET_HEIGHT 1080u

/* What is bound where a shader wants something. No shader runs, so the sizes matter only to
 * the library's checks: a buffer longer than any constant block, a small texture. */
#define BUFFER_SIZE (256u * 1024u)
#define TEXTURE_SIZE 64u
#define MAX_BUFFERS 31u
#define MAX_TEXTURES 16u
#define MAX_SAMPLERS 16u
#define MAX_DRAWS 200u
#define MAX_CONFIGS 4096u
#define CONFIG_SIZE 64u

/* The sizes of a .metallib's pieces (tools/gpu/air/air_metallib.c reads the same ones). */
#define FAT_HEADER_SIZE 8u
#define FAT_ENTRY_SIZE 20u
#define FAT_CPU_TYPE_AIR 0x01000017u
#define MTLB_HEADER_SIZE 0x58u
#define FIELD_HEADER_SIZE 6u

static const char g_usage[] =
    "Usage: v3d-dryrun FILE.metallib VERTEX FRAGMENT [options]\n"
    "\n"
    "Draw a strip of 4 vertices with the two functions, on the Pi 5's V3D with no GPU.\n"
    "\n"
    "  --constants-vertex \"0=1 3=0\"    the vertex function's constants, INDEX=VALUE: whole\n"
    "                                  numbers (a float is given as its bits, 0x3f800000)\n"
    "  --constants-fragment \"...\"      the fragment function's\n"
    "  --format N[,M]                  the target's MTLPixelFormat (default: 80, BGRA8Unorm), and\n"
    "                                  that of a second target\n"
    "  --draws N                       draw N times into the target, waited for once; the number\n"
    "                                  of jobs the GPU gets for it is printed (default: 1)\n"
    "  --sample-target INDEX           the fragment function's texture INDEX is the target itself\n"
    "  --vary-config                   before draw i, write a per-draw pattern into the fragment\n"
    "                                  stage's buffer 0 (byte k = i*31 + k*7 + 13, 64 bytes), so "
    "a\n"
    "                                  shader with a run-time configuration makes a different\n"
    "                                  variant at each draw\n"
    "  --configs FILE                  one draw for each line of FILE, which is what the fragment\n"
    "                                  stage's buffer 0 holds for it: up to 64 bytes in hex\n"
    "\n"
    "V3D_DEBUG=cl prints the command lists, V3D_DEBUG=shaderdb the cost of each shader.\n";

/* What the command line asks of one stage. */
struct stage {
	const char *name;
	const char *constants; /* or NULL */
	void *bitcode;
	size_t size;
};

static void __attribute__((format(printf, 1, 2))) complain(const char *format, ...)
{
	va_list args;

	fputs("v3d-dryrun: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
}

/* --- The .metallib: an input file, so nothing read from it is trusted --- */

static uint64_t read_le(const uint8_t *p, unsigned bytes)
{
	uint64_t value = 0;

	while (bytes-- > 0)
		value = value << 8 | p[bytes];
	return value;
}

static uint32_t read_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Whether [offset, offset + length) lies in [0, size): without the sum, which can wrap. */
static bool inside(uint64_t offset, uint64_t length, uint64_t size)
{
	return offset <= size && length <= size - offset;
}

static uint8_t *read_file(const char *path, size_t *size_out)
{
	uint8_t *bytes = NULL;
	size_t size = 0;
	struct stat st;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || fstat(fd, &st) != 0) {
		complain("%s: %s", path, strerror(errno));
		goto fail;
	}
	if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
		complain("%s is empty or not a file", path);
		goto fail;
	}
	bytes = malloc((size_t)st.st_size);
	if (!bytes) {
		complain("no memory for the %lld bytes of %s", (long long)st.st_size, path);
		goto fail;
	}
	while (size < (size_t)st.st_size) {
		ssize_t got = read(fd, bytes + size, (size_t)st.st_size - size);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0) {
			complain("%s: %s", path, got < 0 ? strerror(errno) : "it got shorter");
			goto fail;
		}
		size += (size_t)got;
	}
	close(fd);
	*size_out = size;
	return bytes;

fail:
	free(bytes);
	if (fd >= 0)
		close(fd);
	return NULL;
}

/* The AIR slice of a fat file, as Darwin 26 and 27 ship QuartzCore's library (big-endian
 * headers, like Mach-O's); any other file is taken whole. */
static bool take_air_slice(const char *path, const uint8_t **lib, size_t *size)
{
	const uint8_t *b = *lib;

	if (*size < FAT_HEADER_SIZE || read_be32(b) != 0xcafebabeu)
		return true;

	uint32_t count = read_be32(b + 4);
	for (uint32_t i = 0; i < count; i++) {
		uint64_t at = FAT_HEADER_SIZE + (uint64_t)FAT_ENTRY_SIZE * i;
		if (!inside(at, FAT_ENTRY_SIZE, *size))
			break;
		if (read_be32(b + at) != FAT_CPU_TYPE_AIR)
			continue;
		uint32_t offset = read_be32(b + at + 8), length = read_be32(b + at + 12);
		if (!inside(offset, length, *size)) {
			complain("%s is cut short: its AIR slice runs past the end of the file",
				 path);
			return false;
		}
		*lib = b + offset;
		*size = length;
		return true;
	}
	complain("%s is a fat file with no AIR slice", path);
	return false;
}

/* One entry of the function list, [at, end) of the library: its name, and where its module is
 * in the bitcode section. False when a field runs past the entry. */
static bool read_entry(const uint8_t *lib, uint64_t at, uint64_t end, const char **name,
		       uint16_t *name_size, uint64_t *offset, uint64_t *size)
{
	*name = NULL;
	*name_size = 0;
	*offset = *size = 0;
	while (inside(at, FIELD_HEADER_SIZE, end) && memcmp(lib + at, "ENDT", 4) != 0) {
		const uint8_t *value = lib + at + FIELD_HEADER_SIZE;
		uint16_t length = (uint16_t)read_le(lib + at + 4, 2);

		if (!inside(at + FIELD_HEADER_SIZE, length, end))
			return false;
		if (!memcmp(lib + at, "NAME", 4)) {
			*name = (const char *)value;
			*name_size = length;
		} else if (!memcmp(lib + at, "OFFT", 4) && length >= 24) {
			*offset = read_le(value + 16, 8);
		} else if (!memcmp(lib + at, "MDSZ", 4) && length >= 8) {
			*size = read_le(value, 8);
		}
		at += FIELD_HEADER_SIZE + length;
	}
	return true;
}

/* Copy a function's module out of the library, into stage->bitcode. */
static bool find_function(const char *path, const uint8_t *lib, size_t size, struct stage *stage)
{
	size_t wanted = strlen(stage->name);

	if (size < MTLB_HEADER_SIZE || memcmp(lib, "MTLB", 4) != 0) {
		complain("%s is not a .metallib, or is cut short", path);
		return false;
	}

	uint64_t total = read_le(lib + 0x10, 8), list = read_le(lib + 0x18, 8);
	uint64_t code = read_le(lib + 0x48, 8), code_size = read_le(lib + 0x50, 8);
	if (total > size || !inside(list, 4, size) || !inside(code, code_size, size)) {
		complain("%s is cut short: its header describes more than its %zu bytes", path,
			 size);
		return false;
	}

	uint32_t count = (uint32_t)read_le(lib + list, 4);
	uint64_t at = list + 4;
	for (uint32_t i = 0; i < count; i++) {
		const char *name;
		uint16_t name_size;
		uint64_t module, module_size;
		/* (an entry's length counts its own four bytes) */
		uint64_t length = inside(at, 4, size) ? read_le(lib + at, 4) : 0;

		if (length < 4 || !inside(at, length, size) ||
		    !read_entry(lib, at + 4, at + length, &name, &name_size, &module,
				&module_size)) {
			complain("%s is damaged: function %u of %u runs past its place", path, i,
				 count);
			return false;
		}
		at += length;

		/* (the name is stored with its final zero) */
		if (!name || strnlen(name, name_size) != wanted ||
		    memcmp(name, stage->name, wanted) != 0)
			continue;
		if (module_size == 0 || !inside(module, module_size, code_size)) {
			complain("%s is damaged: the code of %s is outside the file", path,
				 stage->name);
			return false;
		}
		/* Its own copy for each stage: the library knows a function's constants by the
		 * address of its bytes, and one function may be asked for twice. */
		stage->bitcode = malloc(module_size);
		if (!stage->bitcode) {
			complain("no memory for the code of %s", stage->name);
			return false;
		}
		memcpy(stage->bitcode, lib + code + module, module_size);
		stage->size = module_size;
		return true;
	}
	complain("%s has no function named %s", path, stage->name);
	return false;
}

static bool load_stages(const char *path, struct stage *vertex, struct stage *fragment)
{
	size_t size;
	uint8_t *file = read_file(path, &size);
	const uint8_t *lib = file;
	bool ok = file && take_air_slice(path, &lib, &size) &&
		  find_function(path, lib, size, vertex) &&
		  find_function(path, lib, size, fragment);

	free(file);
	return ok;
}

/* --- The command line --- */

static bool parse_number(const char *text, char **end, uint64_t max, uint64_t *value)
{
	errno = 0;
	*value = strtoull(text, end, 0);
	return *end != text && errno == 0 && *value <= max;
}

/* The bytes of a constant in hexadecimal, as a "fcvals" line of the Metal plug-in has them. */
static bool parse_bytes(const char *text, char **end, struct rwa_constant *constant)
{
	unsigned count = 0, byte;

	while (count < sizeof(constant->bytes) && isxdigit((unsigned char)text[0]) &&
	       isxdigit((unsigned char)text[1]) && sscanf(text, "%2x", &byte) == 1) {
		constant->bytes[count++] = (uint8_t)byte;
		text += 2;
	}
	*end = (char *)text;
	constant->size = count;
	return count > 0;
}

/* "0=1 3=0", or "0=x0403" for bytes, handed to the library for the stage's module. A constant that
 * is not named is undefined there, as in Metal; with no list at all, every constant is zero. */
static bool register_constants(const struct stage *stage)
{
	static const char spaces[] = " \t\n";
	struct rwa_constant *values = NULL;
	unsigned count = 0;

	if (!stage->constants)
		return true;

	for (const char *p = stage->constants + strspn(stage->constants, spaces); *p;
	     p += strspn(p, spaces)) {
		struct rwa_constant constant = {.size = 8};
		uint64_t index, value;
		char *end;
		bool good = parse_number(p, &end, UINT32_MAX, &index) && *end == '=';

		if (good && end[1] == 'x') {
			good = parse_bytes(end + 2, &end, &constant);
		} else if (good) {
			good = parse_number(end + 1, &end, UINT64_MAX, &value);
			memcpy(constant.bytes, &value, sizeof(value));
		}
		if (!good || (*end && !strchr(spaces, *end))) {
			complain("the constants of %s, \"%s\": expected INDEX=VALUE, whole "
				 "numbers or xBYTES, at \"%s\"",
				 stage->name, stage->constants, p);
			free(values);
			return false;
		}
		p = end;

		struct rwa_constant *next = realloc(values, (count + 1u) * sizeof(*values));
		if (!next) {
			complain("no memory for the constants of %s", stage->name);
			free(values);
			return false;
		}
		values = next;
		constant.index = (unsigned)index;
		values[count++] = constant;
	}
	rwa_constants_register(stage->bitcode, stage->size, values, count);
	free(values);
	return true;
}

/* 0 to go on, or the program's exit code plus one. */
static int parse_command_line(int argc, char **argv, const char **path, struct stage *vertex,
			      struct stage *fragment, unsigned formats[2], unsigned *draws,
			      bool *vary_config, const char **configs, int *sample_target)
{
	const char *names[3];
	unsigned count = 0;

	*vary_config = false;
	for (int i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
			fputs(g_usage, stdout);
			return 1;
		}
		if (strncmp(arg, "--", 2) != 0) {
			if (count == 3) {
				complain("one argument too many, \"%s\"", arg);
				return 2;
			}
			names[count++] = arg;
			continue;
		}
		/* A flag, not an option with a value: it takes no next argument. */
		if (!strcmp(arg, "--vary-config")) {
			*vary_config = true;
			continue;
		}
		const char *value = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(arg, "--constants-vertex") && value) {
			vertex->constants = value;
		} else if (!strcmp(arg, "--constants-fragment") && value) {
			fragment->constants = value;
		} else if (!strcmp(arg, "--configs") && value) {
			*configs = value;
		} else if (!strcmp(arg, "--format") && value) {
			uint64_t number;
			char *end;
			uint64_t second = 0;
			if (!parse_number(value, &end, UINT32_MAX, &number) ||
			    (*end == ',' &&
			     (!parse_number(end + 1, &end, UINT32_MAX, &second) || second == 0)) ||
			    *end) {
				complain(
				    "--format takes the number of an MTLPixelFormat, or two with a "
				    "comma, not \"%s\"",
				    value);
				return 2;
			}
			formats[0] = (unsigned)number;
			formats[1] = (unsigned)second;
		} else if (!strcmp(arg, "--draws") && value) {
			uint64_t number;
			char *end;
			if (!parse_number(value, &end, MAX_DRAWS, &number) || *end || number == 0) {
				complain("--draws takes a number from 1 to %u, not \"%s\"",
					 MAX_DRAWS, value);
				return 2;
			}
			*draws = (unsigned)number;
		} else if (!strcmp(arg, "--sample-target") && value) {
			uint64_t number;
			char *end;
			if (!parse_number(value, &end, MAX_TEXTURES - 1, &number) || *end) {
				complain(
				    "--sample-target takes a texture index up to %u, not \"%s\"",
				    MAX_TEXTURES - 1, value);
				return 2;
			}
			*sample_target = (int)number;
		} else {
			complain("%s is not an option, or lacks its value", arg);
			return 2;
		}
		i++;
	}
	if (count < 3) {
		fputs(g_usage, stderr);
		return 2;
	}
	*path = names[0];
	vertex->name = names[1];
	fragment->name = names[2];
	return 0;
}

/* The configurations of --configs: one for each line, CONFIG_SIZE bytes each, the ones a line
 * does not give being zero. NULL, said, when the file is not that. */
static uint8_t *read_configs(const char *path, unsigned *count)
{
	size_t size;
	char *text = (char *)read_file(path, &size);
	uint8_t *configs = text ? calloc(MAX_CONFIGS, CONFIG_SIZE) : NULL;
	unsigned line = 0, digits = 0;

	if (!configs)
		goto fail;
	for (size_t i = 0; i < size; i++) {
		static const char hex[] = "0123456789abcdef";
		const char *digit = text[i] ? strchr(hex, text[i]) : NULL;

		if (text[i] == '\n' && digits > 0 && digits % 2 == 0) {
			line++;
			digits = 0;
			continue;
		}
		if (!digit || digits == 2 * CONFIG_SIZE || line == MAX_CONFIGS) {
			complain("%s: line %u is not up to %u bytes in hex, or is one too many",
				 path, line + 1, CONFIG_SIZE);
			goto fail;
		}
		configs[line * CONFIG_SIZE + digits / 2] |=
		    (uint8_t)((digit - hex) << (digits % 2 ? 0 : 4));
		digits++;
	}
	if (line == 0 || digits > 0) {
		complain("%s: no line, or a last one that does not end", path);
		goto fail;
	}
	free(text);
	*count = line;
	return configs;

fail:
	free(text);
	free(configs);
	return NULL;
}

/* --- The draw --- */

/* Make a texture of the kind the shader declares, for each slot it declares. */
static bool make_textures(struct rwa_device *device, const struct stage *stage,
			  struct rwa_texture *textures[MAX_TEXTURES], char *why, size_t why_size)
{
	struct rwa_texture_decl slots[MAX_TEXTURES];
	unsigned count = 0;

	if (rwa_module_textures(device, stage->bitcode, stage->size, stage->name, slots,
				MAX_TEXTURES, &count, why, why_size) != 0)
		return false;

	for (unsigned i = 0; i < count; i++) {
		const struct rwa_texture_decl *slot = &slots[i];
		unsigned type = slot->type_known ? slot->type : TEXTURE_TYPE_2D;
		bool flat = type == TEXTURE_TYPE_1D || type == TEXTURE_TYPE_1D_ARRAY;
		bool multisample = type == TEXTURE_TYPE_2D_MULTISAMPLE ||
				   type == TEXTURE_TYPE_2D_MULTISAMPLE_ARRAY;
		unsigned format = PIXEL_FORMAT_RGBA8_UNORM;

		if (!strncmp(slot->metal_type, "depth", 5))
			format = PIXEL_FORMAT_DEPTH32_FLOAT;
		else if (slot->element == RWA_ELEMENT_INT)
			format = PIXEL_FORMAT_RGBA8_SINT;
		else if (slot->element == RWA_ELEMENT_UINT)
			format = PIXEL_FORMAT_RGBA8_UINT;

		const struct rwa_texture_shape shape = {
		    .pixel_format = format,
		    .type = type,
		    .width = TEXTURE_SIZE,
		    .height = flat ? 1 : TEXTURE_SIZE,
		    .depth = type == TEXTURE_TYPE_3D ? 4 : 1,
		    .array_length = 1,
		    .mip_levels = 1,
		    .sample_count = multisample ? 4 : 1,
		    .usage = slot->usage,
		};
		textures[slot->index] = rwa_texture_create(device, &shape, why, why_size);
		if (!textures[slot->index])
			return false;
	}
	return true;
}

static bool make_buffers(struct rwa_device *device, unsigned count,
			 struct rwa_buffer *buffers[MAX_BUFFERS], char *why, size_t why_size)
{
	if (count > MAX_BUFFERS) {
		snprintf(why, why_size, "a stage binds %u buffers, and Metal has %u", count,
			 MAX_BUFFERS);
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		buffers[i] = rwa_buffer_create(device, BUFFER_SIZE, why, why_size);
		if (!buffers[i])
			return false;
	}
	return true;
}

/* Make the pipeline and draw a strip of 4 vertices with it, `draws` times into the same target,
 * waited for once as the Metal plug-in does (rwa_draw_wait). The process ends right after, so
 * nothing is given back. With vary_config, each draw first writes its own pattern into the
 * fragment stage's buffer 0 -- the run-time configuration a CoreAnimation-like shader reads --
 * so that every draw makes a different variant; the fake kernel runs nothing, so no job is
 * reading the buffer while the processor writes it. With `configs`, `draws` of them, what is
 * written is the draw's own. With a sample_target that is not negative, the fragment stage's
 * texture of that index is the first target. */
static bool draw(struct rwa_device *device, const struct stage *vertex,
		 const struct stage *fragment, const unsigned formats[2], unsigned draws,
		 bool vary_config, const uint8_t *configs, int sample_target, char *why,
		 size_t why_size)
{
	struct rwa_buffer *vertex_buffers[MAX_BUFFERS] = {0}, *fragment_buffers[MAX_BUFFERS] = {0};
	struct rwa_texture *vertex_textures[MAX_TEXTURES] = {0};
	struct rwa_texture *fragment_textures[MAX_TEXTURES] = {0};
	struct rwa_sampler *samplers[MAX_SAMPLERS];
	struct rwa_render_info info = {0};
	const unsigned color_count = formats[1] ? 2 : 1;

	const struct rwa_render_shape pipeline_shape = {
	    .color_format = {formats[0], formats[1]},
	    .color_count = color_count,
	    .sample_count = 1,
	};
	struct rwa_render *pipeline = rwa_render_create(
	    device, vertex->bitcode, vertex->size, vertex->name, fragment->bitcode, fragment->size,
	    fragment->name, &pipeline_shape, &info, why, why_size);
	if (!pipeline)
		return false;

	if (!make_buffers(device, info.vertex_buffers, vertex_buffers, why, why_size) ||
	    !make_buffers(device, info.fragment_buffers, fragment_buffers, why, why_size) ||
	    !make_textures(device, vertex, vertex_textures, why, why_size) ||
	    !make_textures(device, fragment, fragment_textures, why, why_size))
		return false;

	/* The library does not say how many samplers a vertex function wants, and takes no
	 * notice of one that is not: every slot has the same. */
	const struct rwa_sampler_state state = {
	    .min_filter = 1, .mag_filter = 1, .normalized_coordinates = 1, .lod_max = 1000.0f};
	samplers[0] = rwa_sampler_create(device, &state, why, why_size);
	if (!samplers[0])
		return false;
	for (unsigned i = 1; i < MAX_SAMPLERS; i++)
		samplers[i] = samplers[0];

	struct rwa_texture_shape target_shape = {
	    .pixel_format = formats[0],
	    .type = TEXTURE_TYPE_2D,
	    .width = TARGET_WIDTH,
	    .height = TARGET_HEIGHT,
	    .depth = 1,
	    .array_length = 1,
	    .mip_levels = 1,
	    .sample_count = 1,
	    .usage = TEXTURE_USAGE_READ_AND_TARGET,
	};
	struct rwa_texture *targets[2] = {0};
	for (unsigned i = 0; i < color_count; i++) {
		target_shape.pixel_format = formats[i];
		targets[i] = rwa_texture_create(device, &target_shape, why, why_size);
		if (!targets[i])
			return false;
	}

	if (sample_target >= 0)
		fragment_textures[sample_target] = targets[0];

	const struct rwa_draw call = {
	    .color = targets,
	    .color_count = color_count,
	    .vertex = {.buffers = vertex_buffers,
		       .buffer_count = MAX_BUFFERS,
		       .textures = vertex_textures,
		       .texture_count = MAX_TEXTURES,
		       .samplers = samplers,
		       .sampler_count = MAX_SAMPLERS},
	    .fragment = {.buffers = fragment_buffers,
			 .buffer_count = MAX_BUFFERS,
			 .textures = fragment_textures,
			 .texture_count = MAX_TEXTURES,
			 .samplers = samplers,
			 .sampler_count = MAX_SAMPLERS},
	    .primitive = PRIMITIVE_TRIANGLE_STRIP,
	    .vertex_count = 4,
	};
	rwa_draw_wait(false);
	for (unsigned i = 0; i < draws; i++) {
		if (vary_config && fragment_buffers[0]) {
			uint8_t *map = rwa_buffer_map(fragment_buffers[0]);
			for (unsigned k = 0; k < 64; k++)
				map[k] = (uint8_t)(i * 31 + k * 7 + 13);
		}
		if (configs && fragment_buffers[0])
			memcpy(rwa_buffer_map(fragment_buffers[0]), configs + i * CONFIG_SIZE,
			       CONFIG_SIZE);
		if (rwa_render_draw(pipeline, &call, why, why_size) != 0)
			return false;
	}
	return rwa_finish(device, why, why_size) == 0;
}

int main(int argc, char **argv)
{
	struct stage vertex = {0}, fragment = {0};
	unsigned formats[2] = {PIXEL_FORMAT_BGRA8_UNORM, 0}, draws = 1;
	bool vary_config = false;
	int sample_target = -1;
	const char *path = NULL, *configs_path = NULL;
	uint8_t *configs = NULL;
	char why[512] = "";

	int done = parse_command_line(argc, argv, &path, &vertex, &fragment, formats, &draws,
				      &vary_config, &configs_path, &sample_target);
	if (done)
		return done - 1;
	if (configs_path) {
		configs = read_configs(configs_path, &draws);
		if (!configs)
			return 1;
	}
	if (!load_stages(path, &vertex, &fragment) || !register_constants(&vertex) ||
	    !register_constants(&fragment))
		return 1;

	struct rwa_device *device = rwa_device_open(why, sizeof(why));
	if (!device) {
		complain("no device: %s", why);
		return 1;
	}
	/* (RWA_SOFTWARE=1, or a driver that does not know the chip: softpipe would draw, and
	 * prove nothing) */
	if (strncmp(rwa_device_name(device), "V3D", 3) != 0) {
		complain("the device is %s, not a V3D", rwa_device_name(device));
		return 1;
	}

	bool drawn = draw(device, &vertex, &fragment, formats, draws, vary_config, configs,
			  sample_target, why, sizeof(why));
	if (!drawn)
		complain("%s", why);

	/* Mesa goes on after a job the kernel refused, and drops a draw whose shader it could
	 * not compile with a line in its log: neither is a failure to rwa_render_draw(). */
	if (rwa_dryrun_faults() > 0)
		return 1;
	if (drawn && rwa_dryrun_draw_jobs() == 0) {
		complain("no draw reached the kernel: Mesa dropped it (its log says why)");
		return 1;
	}
	if (!drawn)
		return 1;
	printf("drawn on %s: %s, %s\n", rwa_device_name(device), vertex.name, fragment.name);
	printf("%u draws, %u jobs\n", draws, rwa_dryrun_draw_jobs());
	/* The disk cache's counters (dtvmetal_cache=1, RWA_SHADER_CACHE=1): V3D_DEBUG=cache
	 * says nothing in this build (mesa_logd is compiled out without MESA_DEBUG), so the
	 * bench prints the library's own totals -- "cache 0 hits 0 misses" when the cache is
	 * off proves no lookup happened at all. */
	uint64_t cache_hits = 0, cache_misses = 0;
	rwa_shader_cache_stats(&cache_hits, &cache_misses);
	printf("cache %llu hits %llu misses\n", (unsigned long long)cache_hits,
	       (unsigned long long)cache_misses);
	/* Close the device before exiting: a shader the disk cache took is stored by
	 * Mesa's queue thread, and a process that exits with the device open loses
	 * the stores still queued -- the next run would miss what this one wrote.
	 * rwa_device_close destroys the screen, which waits for the queue. */
	rwa_device_close(device);
	return 0;
}
