/* tests/air_cache_host.c — pipelines made and run in one process, and where each translation came
 * from: for tests/test_air_cache.py, which runs it several times over one cache directory.
 *
 * usage: air_cache_host JOBS
 *
 * JOBS has a line per pipeline, in words:
 *
 *   compute FILE.bc FUNCTION [OPTION...]      buffer 0 is input, buffer 1 (256 bytes) the result
 *   draw VS.bc FUNCTION FS.bc FUNCTION [OPTION...]
 *                                             a strip of 4 vertices over an 8x8 RGBA32Float
 *                                             target; buffer 0 of each stage is the input
 *
 * and the options of the function whose module was named last, but for the last three:
 *
 *   c=INDEX:HEX            a function constant, its bytes as Metal stores them
 *   link=NAME:FILE.bc      a linked function, called by NAME (which is its own name too)
 *   stage_in=FORMAT        attribute 0 of the stage-in: this MTLAttributeFormat, 16 bytes apart
 *                          in buffer 3, an element for each thread
 *   argbuf                 buffer 2 is an argument buffer: id 0 the input, id 1 four bytes of a
 *                          float 3.0
 *   threads=N              N threads, not 16
 *
 * Two lines on stdout for each pipeline: its result in hex, then how many translations the disk
 * gave and how many were made for it, and the milliseconds of its making. Nothing is written to a
 * file, so that the tests can forbid it.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "air_metal.h"

#define WHY 512
#define INPUT_BYTES 1024u
#define RESULT_BYTES 256u
#define MOST_WORDS 64
#define PIXEL_FORMAT_RGBA32_FLOAT 125u
#define TARGET_SIZE 8u
#define MAX_DRAWS 32u
#define STEP_THREAD_POSITION_IN_GRID_X 5u

static char why[WHY];

static void die(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, why);
	exit(1);
}

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

struct module {
	void *bytes;
	size_t size;
};

/* (never freed: the library knows a module's constants by where its bytes are) */
static struct module read_module(const char *path)
{
	struct module m = {0};
	FILE *f = fopen(path, "rb");

	snprintf(why, sizeof(why), "%s", path);
	if (!f || fseek(f, 0, SEEK_END) != 0)
		die("cannot read");
	m.size = (size_t)ftell(f);
	rewind(f);
	m.bytes = malloc(m.size);
	if (!m.bytes || fread(m.bytes, 1, m.size, f) != m.size)
		die("cannot read");
	fclose(f);
	return m;
}

static struct rwa_buffer *buffer(struct rwa_device *device, size_t size)
{
	struct rwa_buffer *b = rwa_buffer_create(device, size, why, sizeof(why));

	if (!b)
		die("rwa_buffer_create");
	memset(rwa_buffer_map(b), 0, size);
	return b;
}

static void say_result(const void *bytes, size_t size)
{
	printf("result ");
	for (size_t i = 0; i < size; i++)
		printf("%02x", ((const uint8_t *)bytes)[i]);
	printf("\n");
}

struct options {
	unsigned stage_in, threads;
	bool argbuf;
};

/* What a job's words say of `module`, from `*at` until another module's name. */
static void read_options(char **words, int count, int *at, struct module module,
			 struct options *options)
{
	struct rwa_constant constants[16];
	struct rwa_linked_function linked[4];
	unsigned num_constants = 0, num_linked = 0;

	for (; *at < count && (strchr(words[*at], '=') || !strcmp(words[*at], "argbuf")); ++*at) {
		char *word = words[*at];
		char *colon = strchr(word, ':');

		if (!strncmp(word, "c=", 2) && colon && num_constants < 16) {
			struct rwa_constant *c = &constants[num_constants++];

			memset(c, 0, sizeof(*c));
			c->index = (unsigned)strtoul(word + 2, NULL, 0);
			c->size = (unsigned)strlen(colon + 1) / 2;
			for (unsigned i = 0; i < c->size && i < sizeof(c->bytes); i++) {
				unsigned byte = 0;

				sscanf(colon + 1 + 2 * i, "%2x", &byte);
				c->bytes[i] = (uint8_t)byte;
			}
		} else if (!strncmp(word, "link=", 5) && colon && num_linked < 4) {
			struct module of = read_module(colon + 1);

			*colon = 0;
			linked[num_linked++] = (struct rwa_linked_function){.name = word + 5,
									    .bitcode = of.bytes,
									    .size = of.size,
									    .entry = word + 5};
		} else if (!strncmp(word, "stage_in=", 9)) {
			options->stage_in = (unsigned)strtoul(word + 9, NULL, 0);
		} else if (!strncmp(word, "threads=", 8)) {
			options->threads = (unsigned)strtoul(word + 8, NULL, 0);
		} else if (!strcmp(word, "argbuf")) {
			options->argbuf = true;
		} else {
			snprintf(why, sizeof(why), "%s", word);
			die("no such option");
		}
	}
	if (num_constants)
		rwa_constants_register(module.bytes, module.size, constants, num_constants);
	if (num_linked)
		rwa_linked_register(module.bytes, module.size, linked, num_linked);
}

static struct rwa_buffer *argument_buffer(struct rwa_device *device, struct module m,
					  const char *entry, struct rwa_buffer *input)
{
	static struct rwa_argbuf_layout layouts[4];
	unsigned count = 0;
	const float value = 3.0f;

	if (rwa_module_argbufs(device, m.bytes, m.size, entry, layouts, 4, &count, why,
			       sizeof(why)) != 0)
		die("rwa_module_argbufs");
	if (count != 1 || layouts[0].metal_index != 2) {
		snprintf(why, sizeof(why), "%u argument buffers", count);
		die("argbuf");
	}

	struct rwa_buffer *b = buffer(device, layouts[0].encoded_length + 64);

	if (rwa_argbuf_encode_buffer(b, 0, 0, input, 0, why, sizeof(why)) != 0)
		die("rwa_argbuf_encode_buffer");
	for (unsigned i = 0; i < layouts[0].member_count; i++)
		if (layouts[0].members[i].id == 1)
			memcpy((uint8_t *)rwa_buffer_map(b) + layouts[0].members[i].offset, &value,
			       sizeof(value));
	return b;
}

static double compute_job(struct rwa_device *device, char **words, int count,
			  struct rwa_buffer *input)
{
	struct options options = {.threads = 16};
	struct module m = read_module(words[1]);
	int at = 3;

	read_options(words, count, &at, m, &options);
	if (options.stage_in) {
		struct rwa_stage_in layout = {0};

		layout.attribute[0].format = options.stage_in;
		layout.attribute[0].buffer_index = 3;
		layout.layout[3].stride = 16;
		layout.layout[3].step_function = STEP_THREAD_POSITION_IN_GRID_X;
		layout.layout[3].step_rate = 1;
		rwa_stage_in_register(m.bytes, m.size, &layout);
	}

	struct rwa_buffer *members =
	    options.argbuf ? argument_buffer(device, m, words[2], input) : NULL;
	struct rwa_buffer *result = buffer(device, RESULT_BYTES);
	double start = now_ms();
	struct rwa_compute_info info = {0};
	struct rwa_compute *compute =
	    rwa_compute_create(device, m.bytes, m.size, words[2], &info, why, sizeof(why));
	double made = now_ms() - start;

	if (!compute)
		die(words[2]);
	struct rwa_buffer *buffers[] = {input, result, members, input};
	const struct rwa_bindings bindings = {.buffers = buffers, .buffer_count = 4};
	const struct rwa_buffer_bind table[] = {{input, 0}, {result, 0}, {members, 0}, {input, 0}};
	const unsigned groups[3] = {options.threads, 1, 1}, group_size[3] = {1, 1, 1};

	if (rwa_dispatch_buffers(compute, &bindings, table, 4, groups, group_size, why,
				 sizeof(why)) != 0 ||
	    rwa_finish(device, why, sizeof(why)) != 0)
		die(words[2]);
	say_result(rwa_buffer_map(result), RESULT_BYTES);
	rwa_compute_destroy(compute);
	rwa_buffer_destroy(result);
	if (members)
		rwa_buffer_destroy(members);
	return made;
}

/* The pipelines drawn with, kept to the end. Mesa's draw module knows the vertex shader it has
 * bound by where its tokens are, and does not forget a deleted one (draw_vs_exec.c,
 * vs_exec_delete): one made afterwards at the same address would now and then draw as the one
 * before. */
static struct rwa_render *drawn[MAX_DRAWS];
static unsigned num_drawn;

static double draw_job(struct rwa_device *device, char **words, int count, struct rwa_buffer *input)
{
	struct options options = {0};
	int at = 3;
	struct module vs = read_module(words[1]);

	read_options(words, count, &at, vs, &options);
	if (at + 1 >= count) {
		snprintf(why, sizeof(why), "a draw names two functions");
		die("draw");
	}
	struct module fs = read_module(words[at]);
	const char *fragment = words[at + 1];

	at += 2;
	read_options(words, count, &at, fs, &options);

	const struct rwa_render_shape shape = {
	    .color_format = {PIXEL_FORMAT_RGBA32_FLOAT}, .color_count = 1, .sample_count = 1};
	struct rwa_render_info info = {0};
	double start = now_ms();
	struct rwa_render *render =
	    rwa_render_create(device, vs.bytes, vs.size, words[2], fs.bytes, fs.size, fragment,
			      &shape, &info, why, sizeof(why));
	double made = now_ms() - start;

	if (!render)
		die(fragment);
	if (num_drawn == MAX_DRAWS) {
		snprintf(why, sizeof(why), "more than %u draws", MAX_DRAWS);
		die(fragment);
	}
	drawn[num_drawn++] = render;

	const struct rwa_texture_shape target_shape = {
	    .pixel_format = PIXEL_FORMAT_RGBA32_FLOAT,
	    .type = 2 /* MTLTextureType2D */,
	    .width = TARGET_SIZE,
	    .height = TARGET_SIZE,
	    .depth = 1,
	    .array_length = 1,
	    .mip_levels = 1,
	    .sample_count = 1,
	    .usage = 5 /* read, and drawn into */,
	};
	struct rwa_texture *target = rwa_texture_create(device, &target_shape, why, sizeof(why));

	if (!target)
		die("rwa_texture_create");
	const float clear[4] = {0.5f, 0.25f, 0.125f, 1.0f};
	struct rwa_buffer *buffers[] = {input};
	const struct rwa_draw draw = {
	    .color = &target,
	    .color_count = 1,
	    .clear_color = clear,
	    .vertex = {.buffers = buffers, .buffer_count = 1},
	    .fragment = {.buffers = buffers, .buffer_count = 1},
	    .primitive = 4 /* MTLPrimitiveTypeTriangleStrip */,
	    .vertex_count = 4,
	};
	float texels[TARGET_SIZE * TARGET_SIZE * 4];
	const unsigned origin[3] = {0, 0, 0}, size[3] = {TARGET_SIZE, TARGET_SIZE, 1};

	if (rwa_render_draw(render, &draw, why, sizeof(why)) != 0 ||
	    rwa_finish(device, why, sizeof(why)) != 0 ||
	    rwa_texture_read(target, 0, 0, origin, size, texels, 0, why, sizeof(why)) != 0)
		die(fragment);
	say_result(texels, sizeof(texels));
	rwa_texture_destroy(target);
	return made;
}

int main(int argc, char **argv)
{
	char line[4096];

	if (argc != 2) {
		fprintf(stderr, "usage: %s JOBS\n", argv[0]);
		return 1;
	}
	FILE *jobs = fopen(argv[1], "r");

	if (!jobs) {
		perror(argv[1]);
		return 1;
	}
	struct rwa_device *device = rwa_device_open(why, sizeof(why));

	if (!device)
		die("rwa_device_open");

	/* small whole numbers as floats: what each function reads, whatever it makes of them */
	struct rwa_buffer *input = buffer(device, INPUT_BYTES);

	for (unsigned i = 0; i < INPUT_BYTES / 4; i++)
		((float *)rwa_buffer_map(input))[i] = (float)(i % 13) * 0.25f;

	while (fgets(line, sizeof(line), jobs)) {
		char *words[MOST_WORDS], *rest = line, *word;
		int count = 0;
		struct rwa_translation_stats before, after;

		while (count < MOST_WORDS && (word = strsep(&rest, " \n")) != NULL)
			if (*word)
				words[count++] = word;
		if (count < 3)
			continue;
		rwa_translation_stats(&before);
		double ms = strcmp(words[0], "draw") == 0
				? draw_job(device, words, count, input)
				: compute_job(device, words, count, input);

		rwa_translation_stats(&after);
		printf("job %s disk %llu made %llu ms %.2f\n", words[2],
		       (unsigned long long)(after.disk - before.disk),
		       (unsigned long long)(after.made - before.made), ms);
	}
	fclose(jobs);
	rwa_buffer_destroy(input);
	for (unsigned i = 0; i < num_drawn; i++)
		rwa_render_destroy(drawn[i]);
	rwa_device_close(device); /* (waits for what the cache still has to write) */

	struct rwa_translation_stats stats;

	rwa_translation_stats(&stats);
	printf("total disk %llu %.2f ms made %llu %.2f ms\n", (unsigned long long)stats.disk,
	       (double)stats.disk_ns / 1e6, (unsigned long long)stats.made,
	       (double)stats.made_ns / 1e6);
	return 0;
}
