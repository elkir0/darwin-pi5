/* tests/air_config_host.c — a fragment function with a run-time configuration, drawn once for
 * each configuration of a list, against air_metal.h and libdtv-air.dylib (softpipe).
 *
 * CoreAnimation's generic shader reads what it must do from `config_buffer` at buffer 0, and the
 * library makes a variant of the shader for each content (tools/gpu/air/air_specialize.c). This
 * draws them, so that a test can compare the pixels of two ways of making a variant.
 *
 * usage: air_config_host LIBRARY OFFSET SIZE NAME CONSTANTS CONFIGS SEED OUT.bin
 *
 * The function NAME is the SIZE bytes at OFFSET of the file LIBRARY, read where they are: a test
 * finds them and writes no copy of a shader that is not ours. CONSTANTS is "INDEX=VALUE ...".
 * CONFIGS has one configuration a line, in hex. Every other buffer and every texture holds
 * numbers made from SEED: buffers of floats and halves between 0.1 and 2, textures of any
 * colour. Each draw covers a cleared 8x8 RGBA16Float target with the library's own quad, and
 * its 512 bytes are written to OUT.bin, one configuration after the other. The first line on
 * stdout is the device's name; an error is one line on stderr and exit 1.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

/* Metal's own numbers (MTLPixelFormat, MTLTextureType, MTLTextureUsage, MTLPrimitiveType). */
#define PIXEL_FORMAT_RGBA8_UNORM 70u
#define PIXEL_FORMAT_RGBA16_FLOAT 115u
#define TEXTURE_TYPE_2D 2u
#define TEXTURE_USAGE_READ_AND_TARGET 5u
#define PRIMITIVE_TRIANGLE_STRIP 4u

#define TARGET_SIZE 8u
#define TEXTURE_SIZE 32u
#define BUFFER_SIZE (256u * 1024u)
#define CONFIG_SIZE 64u
#define MAX_BUFFERS 31u
#define MAX_TEXTURES 16u
#define MAX_CONSTANTS 64u

static uint32_t g_seed;

/* xorshift32 */
static uint32_t next_random(void)
{
	g_seed ^= g_seed << 13;
	g_seed ^= g_seed >> 17;
	g_seed ^= g_seed << 5;
	return g_seed;
}

static int fail(const char *what, const char *why)
{
	fprintf(stderr, "%s: %s\n", what, why);
	return 1;
}

static unsigned read_constants(const char *text, struct rwa_constant *values)
{
	unsigned count = 0;
	unsigned index;
	int used;
	unsigned long long value;

	while (count < MAX_CONSTANTS && sscanf(text, " %u=%llu%n", &index, &value, &used) == 2) {
		values[count] = (struct rwa_constant){.index = index, .size = 8};
		memcpy(values[count].bytes, &value, sizeof(value));
		count++;
		text += used;
	}
	return count;
}

int main(int argc, char **argv)
{
	char why[512] = "";

	if (argc != 9)
		return fail(argv[0], "LIBRARY OFFSET SIZE NAME CONSTANTS CONFIGS SEED OUT.bin");
	size_t size = strtoull(argv[3], NULL, 0);
	uint8_t *code = malloc(size);
	FILE *in = fopen(argv[1], "rb");

	if (!code || !in || fseek(in, strtol(argv[2], NULL, 0), SEEK_SET) != 0 ||
	    fread(code, 1, size, in) != size)
		return fail(argv[1], "cannot read the function");
	fclose(in);
	g_seed = (uint32_t)strtoul(argv[7], NULL, 0) * 2654435761u + 1u;

	struct rwa_constant constants[MAX_CONSTANTS];
	unsigned constant_count = read_constants(argv[5], constants);

	rwa_constants_register(code, size, constants, constant_count);

	struct rwa_device *device = rwa_device_open(why, sizeof(why));

	if (!device)
		return fail("rwa_device_open", why);
	printf("%s\n", rwa_device_name(device));

	const struct rwa_render_shape shape = {
	    .color_format = {PIXEL_FORMAT_RGBA16_FLOAT},
	    .color_count = 1,
	    .sample_count = 1,
	};
	struct rwa_render_info info = {0};
	struct rwa_render *render = rwa_render_create(device, NULL, 0, NULL, code, size, argv[4],
						      &shape, &info, why, sizeof(why));

	if (!render)
		return fail("rwa_render_create", why);

	struct rwa_buffer *buffers[MAX_BUFFERS] = {0};

	for (unsigned i = 0; i < info.fragment_buffers && i < MAX_BUFFERS; i++) {
		buffers[i] = rwa_buffer_create(device, BUFFER_SIZE, why, sizeof(why));
		if (!buffers[i])
			return fail("rwa_buffer_create", why);
		uint32_t *words = rwa_buffer_map(buffers[i]);
		/* The high half of a word is the high half of a float32 between 0.125 and 1.99,
		 * and a half between 1.5 and 1.98; the low one a half between 0.1 and 1.99. */
		for (unsigned k = 0; k < BUFFER_SIZE / 4; k++)
			words[k] = (0x3e00u + next_random() % 0x1ffu) << 16 |
				   (0x2e66u + next_random() % 0x1199u);
	}

	struct rwa_texture *textures[MAX_TEXTURES] = {0};
	struct rwa_texture_decl slots[MAX_TEXTURES];
	unsigned slot_count = 0;
	const unsigned origin[3] = {0, 0, 0};
	const unsigned texture_region[3] = {TEXTURE_SIZE, TEXTURE_SIZE, 1};
	static uint32_t texels[TEXTURE_SIZE * TEXTURE_SIZE];

	if (rwa_module_textures(device, code, size, argv[4], slots, MAX_TEXTURES, &slot_count, why,
				sizeof(why)) != 0)
		return fail("rwa_module_textures", why);
	for (unsigned i = 0; i < slot_count; i++) {
		const struct rwa_texture_shape texture_shape = {
		    .pixel_format = PIXEL_FORMAT_RGBA8_UNORM,
		    .type = slots[i].type_known ? slots[i].type : TEXTURE_TYPE_2D,
		    .width = TEXTURE_SIZE,
		    .height = TEXTURE_SIZE,
		    .depth = 1,
		    .array_length = 1,
		    .mip_levels = 1,
		    .sample_count = 1,
		    .usage = TEXTURE_USAGE_READ_AND_TARGET,
		};
		struct rwa_texture *texture =
		    rwa_texture_create(device, &texture_shape, why, sizeof(why));

		if (!texture)
			return fail("rwa_texture_create", why);
		for (unsigned k = 0; k < TEXTURE_SIZE * TEXTURE_SIZE; k++)
			texels[k] = next_random();
		if (rwa_texture_write(texture, 0, 0, origin, texture_region, texels, 0, why,
				      sizeof(why)) != 0)
			return fail("rwa_texture_write", why);
		textures[slots[i].index] = texture;
	}

	const struct rwa_sampler_state state = {
	    .min_filter = 1, .mag_filter = 1, .normalized_coordinates = 1, .lod_max = 1000.0f};
	struct rwa_sampler *samplers[MAX_TEXTURES];

	samplers[0] = rwa_sampler_create(device, &state, why, sizeof(why));
	if (!samplers[0])
		return fail("rwa_sampler_create", why);
	for (unsigned i = 1; i < MAX_TEXTURES; i++)
		samplers[i] = samplers[0];

	const struct rwa_texture_shape target_shape = {
	    .pixel_format = PIXEL_FORMAT_RGBA16_FLOAT,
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

	if (!target)
		return fail("rwa_texture_create", why);

	const float clear[4] = {0.25f, 0.5f, 0.75f, 0.625f};
	const struct rwa_draw draw = {
	    .color = &target,
	    .color_count = 1,
	    .clear_color = clear,
	    .fragment = {.buffers = buffers,
			 .buffer_count = MAX_BUFFERS,
			 .textures = textures,
			 .texture_count = MAX_TEXTURES,
			 .samplers = samplers,
			 .sampler_count = MAX_TEXTURES},
	    .primitive = PRIMITIVE_TRIANGLE_STRIP,
	    .vertex_count = 4,
	};
	const unsigned region[3] = {TARGET_SIZE, TARGET_SIZE, 1};
	static uint16_t pixels[TARGET_SIZE * TARGET_SIZE * 4];
	char line[2 * CONFIG_SIZE + 2];
	FILE *configs = fopen(argv[6], "r"), *out = fopen(argv[8], "wb");

	if (!configs || !out || !buffers[0])
		return fail(argv[6], "no configurations, no buffer 0 or no output file");
	while (fgets(line, sizeof(line), configs)) {
		uint8_t *bytes = rwa_buffer_map(buffers[0]);
		unsigned byte;

		memset(bytes, 0, CONFIG_SIZE);
		for (unsigned k = 0; k < CONFIG_SIZE && sscanf(line + 2 * k, "%2x", &byte) == 1;
		     k++)
			bytes[k] = (uint8_t)byte;
		if (rwa_render_draw(render, &draw, why, sizeof(why)) != 0)
			return fail(line, why);
		if (rwa_finish(device, why, sizeof(why)) != 0 ||
		    rwa_texture_read(target, 0, 0, origin, region, pixels, 0, why, sizeof(why)) !=
			0)
			return fail("reading back", why);
		if (fwrite(pixels, 1, sizeof(pixels), out) != sizeof(pixels))
			return fail(argv[8], "cannot write");
	}
	fclose(configs);
	if (fclose(out) != 0)
		return fail(argv[8], "cannot write");
	/* (the pipeline first: it says what it still has to say of its variants) */
	rwa_render_destroy(render);
	return 0;
}
