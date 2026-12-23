/* tests/air_bounds_host.c — small draws narrowed to where they land (tools/gpu/air/air_bounds.c),
 * against air_metal.h and libdtv-air.dylib. The shaders are tests/air_bounds.metal's.
 *
 * usage: air_bounds_host positions DIR          the program's positions beside the GPU's own
 *        air_bounds_host pictures DIR SEED N    N random draws, with the switch and without
 *        air_bounds_host answers DIR            what becomes of a list of draws, one line each
 *        air_bounds_host time DIR               the time a draw costs
 *        air_bounds_host tiles DIR on|off       one pass of small quads, for the V3D's driver
 *
 * DIR holds each function's module as NAME.bc. A failure is one line on stderr and exit 1.
 *
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

/* Metal's own numbers */
enum {
	FORMAT_FLOAT2 = 29,
	FORMAT_FLOAT4 = 31,
	FORMAT_USHORT4 = 15,
	PIXEL_RGBA8 = 70,
	PIXEL_RGBA32_FLOAT = 125,
	TEXTURE_2D = 2,
	TEXTURE_2D_MULTISAMPLE = 4,
	USAGE_READ_AND_TARGET = 5,
	PRIMITIVE_POINT = 0,
	PRIMITIVE_LINE = 1,
	PRIMITIVE_TRIANGLE = 3,
	PRIMITIVE_STRIP = 4,
	STEP_VERTEX = 1,
	STEP_INSTANCE = 2,
};

enum { VERTICES = 64, INSTANCES = 16, BONES = 8, INDICES = 128, VERTEX_STREAM = 8, INSTANCE_STREAM = 9 };

/* tests/air_bounds.metal's */
struct uniforms {
	float matrix[16];
	float colour[4];
	uint32_t turns, flag;
	float scale, goal;
	uint32_t pad[4];
};

struct pulled {
	float at[3];
	uint32_t colour;
};

struct vertex {
	float position[4];
	float offset[2];
	uint8_t extra[16];
	uint16_t whole[4];
};

/* Everything the draws read, as the processor writes it. */
struct scene {
	struct uniforms uniforms;
	struct pulled pulled[VERTICES];
	float bones[BONES][16];
	struct vertex vertex[VERTICES];
	float each[INSTANCES][4];
	uint32_t index[INDICES]; /* (or twice as many of 16 bits) */
};

enum { UNIFORMS, PULLED, BONE, MEMBERS, LOG, VERTEX, EACH, INDEX, BUFFERS };

struct gpu {
	struct rwa_device *device;
	struct rwa_buffer *buffer[BUFFERS];
	size_t offset[BUFFERS];
};

struct draw {
	unsigned primitive, first, count, instances, base_instance;
	unsigned index_bits; /* 0: not indexed */
	int base_vertex;
	bool has_viewport, has_scissor;
	float viewport[4];
	unsigned scissor[4];
	unsigned fill;
	const float *clear;
};

static const char *directory;

static void die(const char *format, ...)
{
	va_list args;

	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	exit(1);
}

static char why[512];

#define MUST(call)                                                                                 \
	do {                                                                                       \
		if ((call) != 0)                                                                   \
			die("%s: %s", #call, why);                                                 \
	} while (0)

static uint32_t state = 1;

static uint32_t any(uint32_t below)
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state % below;
}

static float between(float low, float high)
{
	return low + (high - low) * ((float)any(1u << 24) / (float)(1u << 24));
}

static void *module_of(const char *name, size_t *size)
{
	char path[1024];
	FILE *f;
	void *bytes;

	snprintf(path, sizeof(path), "%s/%s.bc", directory, name);
	f = fopen(path, "rb");
	if (!f)
		die("%s: not there", path);
	fseek(f, 0, SEEK_END);
	*size = (size_t)ftell(f);
	rewind(f);
	bytes = malloc(*size);
	if (!bytes || fread(bytes, 1, *size, f) != *size)
		die("%s: not read", path);
	fclose(f);
	return bytes;
}

/* A device with the switch on or off, and its buffers, each bound at an offset of its own. */
static void open_gpu(struct gpu *gpu, bool on)
{
	static const size_t size[BUFFERS] = {
	    sizeof(struct uniforms),
	    sizeof(((struct scene *)0)->pulled),
	    sizeof(((struct scene *)0)->bones),
	    64,
	    64,
	    sizeof(((struct scene *)0)->vertex),
	    sizeof(((struct scene *)0)->each),
	    sizeof(((struct scene *)0)->index),
	};

	setenv("RWA_BOUNDS", on ? "1" : "0", 1);
	gpu->device = rwa_device_open(why, sizeof(why));
	if (!gpu->device)
		die("rwa_device_open: %s", why);
	for (unsigned i = 0; i < BUFFERS; i++) {
		gpu->buffer[i] = rwa_buffer_create(gpu->device, size[i] + 256, why, sizeof(why));
		if (!gpu->buffer[i])
			die("rwa_buffer_create: %s", why);
		memset(rwa_buffer_map(gpu->buffer[i]), 0, size[i] + 256);
	}
}

static void *place(struct gpu *gpu, unsigned which)
{
	return (char *)rwa_buffer_map(gpu->buffer[which]) + gpu->offset[which];
}

static void fill(struct gpu *gpu, const struct scene *scene, const size_t offset[BUFFERS])
{
	memcpy(gpu->offset, offset, sizeof(gpu->offset));
	memcpy(place(gpu, UNIFORMS), &scene->uniforms, sizeof(scene->uniforms));
	memcpy(place(gpu, PULLED), scene->pulled, sizeof(scene->pulled));
	memcpy(place(gpu, BONE), scene->bones, sizeof(scene->bones));
	memcpy(place(gpu, VERTEX), scene->vertex, sizeof(scene->vertex));
	memcpy(place(gpu, EACH), scene->each, sizeof(scene->each));
	memcpy(place(gpu, INDEX), scene->index, sizeof(scene->index));
	MUST(rwa_argbuf_encode_buffer(gpu->buffer[MEMBERS], offset[MEMBERS], 0, gpu->buffer[UNIFORMS],
				      offset[UNIFORMS], why, sizeof(why)));
	MUST(rwa_argbuf_encode_buffer(gpu->buffer[MEMBERS], offset[MEMBERS], 1, gpu->buffer[PULLED],
				      offset[PULLED], why, sizeof(why)));
}

/* No pipeline is destroyed here: softpipe knows the vertex stage it has bound by its address, and
 * takes the next one made at the same place for it. */
static struct rwa_render *pipeline(struct gpu *gpu, const char *vertex, const char *fragment,
				   unsigned pixel, unsigned samples, unsigned extra)
{
	size_t vs_size, fs_size;
	void *vs = module_of(vertex, &vs_size), *fs = module_of(fragment, &fs_size);
	struct rwa_render_shape shape = {
	    .color_format = {pixel}, .color_count = 1, .sample_count = samples,
	    .vertex_attribute = {
		{FORMAT_FLOAT4, offsetof(struct vertex, position), VERTEX_STREAM},
		{FORMAT_FLOAT2, offsetof(struct vertex, offset), VERTEX_STREAM},
		{extra ? extra : FORMAT_FLOAT4, offsetof(struct vertex, extra), VERTEX_STREAM},
		{FORMAT_USHORT4, offsetof(struct vertex, whole), VERTEX_STREAM},
		{FORMAT_FLOAT4, 0, INSTANCE_STREAM},
	    },
	};
	struct rwa_render_info info;
	struct rwa_render *render;

	shape.vertex_layout[VERTEX_STREAM] =
	    (struct rwa_vertex_layout){sizeof(struct vertex), STEP_VERTEX, 1};
	shape.vertex_layout[INSTANCE_STREAM] = (struct rwa_vertex_layout){16, STEP_INSTANCE, 2};
	render = rwa_render_create(gpu->device, vs, vs_size, vertex, fs, fs_size, fragment, &shape, &info,
				   why, sizeof(why));
	if (!render)
		die("rwa_render_create %s: %s", vertex, why);
	free(vs);
	free(fs);
	return render;
}

static struct rwa_texture *target_of(struct gpu *gpu, unsigned pixel, unsigned width, unsigned height,
				     unsigned samples)
{
	const struct rwa_texture_shape shape = {
	    .pixel_format = pixel,
	    .type = samples > 1 ? TEXTURE_2D_MULTISAMPLE : TEXTURE_2D,
	    .width = width, .height = height, .depth = 1, .array_length = 1, .mip_levels = 1,
	    .sample_count = samples, .usage = USAGE_READ_AND_TARGET,
	};
	struct rwa_texture *t = rwa_texture_create(gpu->device, &shape, why, sizeof(why));

	if (!t)
		die("rwa_texture_create: %s", why);
	return t;
}

/* Filled with grey, by a job of its own: a draw after it is not in a pass that clears. */
static void wipe(struct gpu *gpu, struct rwa_texture *target)
{
	static const float grey[1][4] = {{0.5f, 0.5f, 0.5f, 0.5f}};

	MUST(rwa_clear_pass(&target, 1, 1, grey, NULL, NULL, NULL, why, sizeof(why)));
	MUST(rwa_finish(gpu->device, why, sizeof(why)));
}

static void make(struct gpu *gpu, struct rwa_render *render, struct rwa_texture *target,
		 struct rwa_texture *texture, const struct draw *d)
{
	struct rwa_buffer *buffers[LOG + 1];
	struct rwa_buffer_bind table[LOG + 1];
	struct rwa_vertex_stream stream[INSTANCE_STREAM + 1] = {{0}};
	struct rwa_texture *textures[1] = {texture};
	const unsigned size = d->index_bits / 8;
	struct rwa_draw draw = {
	    .color = &target, .color_count = 1, .clear_color = d->clear, .primitive = d->primitive,
	    .vertex_start = d->index_bits ? 0 : d->first, .vertex_count = d->count,
	    .instance_count = d->instances, .base_instance = d->base_instance,
	    .vertex = {buffers, LOG + 1, textures, texture ? 1 : 0, NULL, 0},
	    .vertex_buffer_table = table, .vertex_buffer_table_count = LOG + 1,
	    .vertex_streams = stream, .vertex_stream_count = INSTANCE_STREAM + 1,
	    .viewport = d->has_viewport ? d->viewport : NULL,
	    .scissor = d->has_scissor ? d->scissor : NULL,
	    .fill_mode = d->fill,
	};

	for (unsigned i = 0; i <= LOG; i++) {
		buffers[i] = gpu->buffer[i];
		table[i] = (struct rwa_buffer_bind){gpu->buffer[i], gpu->offset[i]};
	}
	stream[VERTEX_STREAM] = (struct rwa_vertex_stream){gpu->buffer[VERTEX], gpu->offset[VERTEX]};
	stream[INSTANCE_STREAM] = (struct rwa_vertex_stream){gpu->buffer[EACH], gpu->offset[EACH]};
	if (d->index_bits) {
		draw.index_buffer = gpu->buffer[INDEX];
		draw.index_type = d->index_bits == 32;
		draw.index_buffer_offset = gpu->offset[INDEX] / size * size + (size_t)d->first * size;
		draw.base_vertex = d->base_vertex;
	}
	MUST(rwa_render_draw(render, &draw, why, sizeof(why)));
}

static void matrix(float m[16], float spread, bool perspective)
{
	for (unsigned i = 0; i < 16; i++)
		m[i] = between(-spread, spread) * (i % 5 == 0 ? 0.5f : 0.25f) + (i % 5 == 0 ? 1.0f : 0.0f);
	for (unsigned column = 0; column < 4 && !perspective; column++)
		m[column * 4 + 3] = column == 3;
}

static void random_scene(struct scene *s)
{
	memset(s, 0, sizeof(*s));
	matrix(s->uniforms.matrix, 0.8f, any(2));
	s->uniforms.colour[0] = between(-0.5f, 0.5f);
	s->uniforms.colour[1] = between(-0.5f, 0.5f);
	s->uniforms.turns = any(8);
	s->uniforms.flag = any(8);
	s->uniforms.scale = between(0.05f, 0.4f);
	s->uniforms.goal = between(-0.5f, 0.9f);
	for (unsigned i = 0; i < BONES; i++)
		matrix(s->bones[i], 1.0f, true);
	for (unsigned i = 0; i < VERTICES; i++) {
		struct vertex *v = &s->vertex[i];

		for (unsigned c = 0; c < 3; c++)
			s->pulled[i].at[c] = between(-0.8f, 0.8f);
		s->pulled[i].colour = any(~0u);
		for (unsigned c = 0; c < 3; c++)
			v->position[c] = between(-0.9f, 0.9f);
		v->position[3] = between(0.7f, 1.6f);
		v->offset[0] = between(-1.0f, 1.0f);
		v->offset[1] = between(-1.0f, 1.0f);
		for (unsigned c = 0; c < 4; c++) {
			v->whole[c] = (uint16_t)any(12);
		}
	}
	for (unsigned i = 0; i < INSTANCES; i++) {
		s->each[i][0] = between(-0.5f, 0.5f);
		s->each[i][1] = between(-0.5f, 0.5f);
		s->each[i][3] = between(0.8f, 1.5f);
	}
}

/* Offsets a Metal application may bind at: any multiple of 4 (of 16 for an argument buffer, whose
 * bytes nothing reads). */
static void random_offsets(size_t offset[BUFFERS])
{
	for (unsigned i = 0; i < BUFFERS; i++)
		offset[i] = i == MEMBERS ? 0 : any(2) ? any(8) * 16 : any(32) * 4;
}

/* -- positions -------------------------------------------------------------------------------- */

static const char *const stages[] = {"raw", "by_matrix", "offsets", "extra", "whole", "pull", "table",
				     "instances", "each", "branch", "chosen", "turns", "curves", "steps",
				     "bits", "halves", "wide", "divided"};
#define STAGES (sizeof(stages) / sizeof(stages[0]))

/* An attribute of each kind of format the fetch converts: MTLVertexFormat, and its bytes. */
static const struct {
	unsigned format, size, components;
	char kind; /* n: a fraction of 8 or 16 bits; h: a half; f: a float */
} extras[] = {{31, 4, 4, 'f'}, {28, 4, 1, 'f'}, {30, 4, 3, 'f'}, {25, 2, 2, 'h'}, {27, 2, 4, 'h'},
	      {9, 1, 4, 'n'},  {7, 1, 2, 'n'},  {12, 1, 4, 'n'}, {21, 2, 4, 'n'}, {24, 2, 4, 'n'}};
#define EXTRAS (sizeof(extras) / sizeof(extras[0]))

static void random_extra(struct scene *s, unsigned kind)
{
	for (unsigned i = 0; i < VERTICES; i++) {
		for (unsigned c = 0; c < extras[kind].components; c++) {
			const float value = between(-0.9f, 0.9f);
			const __fp16 half = (__fp16)value;
			uint8_t *to = s->vertex[i].extra + c * extras[kind].size;

			if (extras[kind].kind == 'f')
				memcpy(to, &value, 4);
			else if (extras[kind].kind == 'h')
				memcpy(to, &half, 2);
			else
				for (unsigned b = 0; b < extras[kind].size; b++)
					to[b] = (uint8_t)any(256);
		}
	}
}

/* Each vertex of a draw: what the processor worked out beside what the GPU hands to its fragment
 * stage, which may be no further from it than the program says. */
static void positions(void)
{
	struct gpu gpu;
	struct rwa_texture *target, *one;
	unsigned kinds = STAGES + EXTRAS - 1;

	open_gpu(&gpu, true);
	target = target_of(&gpu, PIXEL_RGBA8, 256, 256, 1);
	one = target_of(&gpu, PIXEL_RGBA32_FLOAT, 1, 1, 1);
	for (unsigned k = 0; k < kinds; k++) {
		const char *name = k < STAGES ? stages[k] : "extra";
		const unsigned extra = k < STAGES ? 0 : k - STAGES + 1;
		char probe_name[64];
		unsigned compared = 0, close = 0, same = 0;
		float furthest = 0, widest = 0;

		snprintf(probe_name, sizeof(probe_name), "%s_probe", name);
		struct rwa_render *render =
		    pipeline(&gpu, name, "paint", PIXEL_RGBA8, 1, extras[extra].format);
		struct rwa_render *probe = pipeline(&gpu, probe_name, "value", PIXEL_RGBA32_FLOAT, 1,
						    extras[extra].format);

		for (unsigned round = 0; round < 24; round++) {
			static struct scene scene;
			size_t offset[BUFFERS];
			struct rwa_bounds_last last;
			struct draw d = {.primitive = PRIMITIVE_TRIANGLE, .first = any(8), .count = 6,
					 .instances = 1 + any(3), .base_instance = any(4)};

			random_scene(&scene);
			random_extra(&scene, extra);
			random_offsets(offset);
			fill(&gpu, &scene, offset);
			wipe(&gpu, target);
			make(&gpu, render, target, NULL, &d);
			rwa_bounds_last(gpu.device, &last);
			if (last.how == RWA_BOUNDS_CLOSE) {
				close++;
				continue;
			}
			if (last.count != d.count * d.instances)
				die("%s: %u vertices worked out of %u: %s%s%s", name, last.count,
				    d.count * d.instances, rwa_bounds_name(last.how),
				    last.stage ? ", " : "", last.stage ? last.stage : "");
			for (unsigned i = 0; i < last.count; i++) {
				const unsigned origin[3] = {0, 0, 0}, texel[3] = {1, 1, 1};
				const struct rwa_bounds_vertex *v = &last.vertex[i];
				struct draw p = {.primitive = PRIMITIVE_POINT,
						 .first = d.first + i % d.count, .count = 1,
						 .instances = 1 + i / d.count,
						 .base_instance = d.base_instance};
				float got[4];

				make(&gpu, probe, one, NULL, &p);
				MUST(rwa_finish(gpu.device, why, sizeof(why)));
				MUST(rwa_texture_read(one, 0, 0, origin, texel, got, 16, why, sizeof(why)));

				const float mine[3] = {v->x, v->y, v->w};
				const float off[3] = {v->x_off, v->y_off, v->w_off};
				const float its[3] = {got[0], got[1], got[3]};

				for (unsigned c = 0; c < 3; c++) {
					const float gap = fabsf(mine[c] - its[c]);

					if (!(gap <= off[c]))
						die("%s, round %u, vertex %u, %c: %.9g worked out, within %.3g, "
						    "and the GPU has %.9g", name, round, i, "xyw"[c],
						    (double)mine[c], (double)off[c], (double)its[c]);
					same += gap == 0;
					furthest = fmaxf(furthest, gap);
					widest = fmaxf(widest, off[c]);
				}
				compared++;
			}
		}
		printf("positions %s format %u: %u compared, %u of %u the same, furthest %.3g, within %.3g, "
		       "%u too close\n", name, extras[extra].format, compared, same, compared * 3,
		       (double)furthest, (double)widest, close);
	}
}

/* -- pictures --------------------------------------------------------------------------------- */

/* A quad of the target's texels, its corners in the order of a strip, as positions of `raw` and
 * of `pull`. */
static void random_quad(struct scene *s, unsigned first, float width, float height, unsigned *kind)
{
	const unsigned what = any(20);
	const float turn = any(3) ? 0.0f : between(0.0f, 6.3f);
	const float w = what < 11 ? between(2.0f, 60.0f) : between(20.0f, 1.5f * width);
	const float h = what < 11 ? between(2.0f, 60.0f) : between(20.0f, 1.5f * height);
	float x = between(0.0f, width), y = between(0.0f, height);

	if (what == 11)
		x += any(2) ? 2 * width : -2 * width; /* nowhere near the target */
	*kind = what;
	for (unsigned i = 0; i < 4; i++) {
		const float a = (i & 1 ? 0.5f : -0.5f) * w, b = (i & 2 ? 0.5f : -0.5f) * h;
		const float px = x + a * cosf(turn) - b * sinf(turn), py = y + a * sinf(turn) + b * cosf(turn);
		const float ndc[2] = {px / width * 2 - 1, 1 - py / height * 2};
		float *p = s->vertex[first + i].position;
		float over = what == 12 || what == 13 ? between(0.5f, 4.0f) : 1.0f;

		if (what == 14 && i == any(4))
			over = -between(0.0f, 1.0f); /* behind the eye */
		if (what == 15 && i == 0)
			over = 0.0f;
		p[0] = ndc[0] * over;
		p[1] = ndc[1] * over;
		p[2] = 0.25f * over;
		p[3] = over;
		if (what == 16 && i == 2)
			p[any(2) ? 3 : any(2)] = NAN;
		s->pulled[first + i].at[0] = ndc[0];
		s->pulled[first + i].at[1] = ndc[1];
	}
}

/* Whether two pictures differ, and only by texels standing alone, far from anything else the draw
 * without the switch changed. softpipe leaves one now and then, 16 texels away from the nearest
 * edge in the one that was looked at: a triangle cut by the viewport leaves slivers thinner than a
 * thousandth of a texel, whose edges it follows with floats. A narrower scissor cuts such a texel
 * off, and no part of a triangle looks like one. */
static bool only_strays(const uint8_t *narrow, const uint8_t *wide, const uint8_t *before, unsigned width,
			unsigned height)
{
	unsigned found = 0;

	for (unsigned at = 0; at < width * height; at++) {
		const int x = (int)(at % width), y = (int)(at / width);

		if (memcmp(narrow + at * 4, wide + at * 4, 4) == 0)
			continue;
		found++;
		if (memcmp(narrow + at * 4, before + at * 4, 4) != 0)
			return false;
		for (int j = y - 2; j <= y + 2; j++) {
			for (int i = x - 2; i <= x + 2; i++) {
				const size_t near = ((size_t)j * width + (size_t)i) * 4;

				if ((i != x || j != y) && i >= 0 && j >= 0 && i < (int)width && j < (int)height &&
				    memcmp(wide + near, before + near, 4) != 0)
					return false;
			}
		}
	}
	return found > 0;
}

static void pictures(unsigned seed, unsigned count)
{
	enum { WIDTH = 301, HEIGHT = 223 };
	static const char *const drawn[] = {"raw", "by_matrix", "pull", "each", "branch", "curves", "turns",
					    "halves", "members"};
	enum { DRAWN = sizeof(drawn) / sizeof(drawn[0]) };
	static const bool reads_vertex_id[DRAWN] = {false, false, true, false, true, false, true, false, true};
	static uint8_t picture[2][WIDTH * HEIGHT * 4], before[2][WIDTH * HEIGHT * 4];
	static struct rwa_render *render[2][DRAWN][2];
	struct rwa_texture *target[2][2], *resolved[2];
	struct gpu gpu[2];
	unsigned by[RWA_BOUNDS_COUNT] = {0}, drew = 0, strays = 0;

	state = seed;
	for (unsigned g = 0; g < 2; g++) {
		open_gpu(&gpu[g], g == 0);
		for (unsigned m = 0; m < 2; m++) {
			target[g][m] = target_of(&gpu[g], PIXEL_RGBA8, WIDTH, HEIGHT, m ? 4 : 1);
			for (unsigned i = 0; i < DRAWN; i++)
				render[g][i][m] = pipeline(&gpu[g], drawn[i], "paint", PIXEL_RGBA8,
							   m ? 4 : 1, 0);
		}
		resolved[g] = target_of(&gpu[g], PIXEL_RGBA8, WIDTH, HEIGHT, 1);
	}
	for (unsigned n = 0; n < count; n++) {
		static struct scene scene;
		size_t offset[BUFFERS];
		const unsigned samples = any(4) == 0, way = any(3) ? any(3) : any(DRAWN);
		unsigned kind;
		struct draw d = {.primitive = PRIMITIVE_TRIANGLE, .count = 6, .instances = 1,
				 .index_bits = any(3) * 16};

		random_scene(&scene);
		random_offsets(offset);
		offset[INDEX] &= ~(size_t)3;
		random_quad(&scene, 8, WIDTH, HEIGHT, &kind);
		random_quad(&scene, 12, WIDTH, HEIGHT, &kind);
		if (any(3)) { /* a matrix that moves little, so that a small quad stays one */
			matrix(scene.uniforms.matrix, 0.1f, false);
		}
		if (any(4) == 0)
			d.instances = 1 + any(4), d.base_instance = any(3);
		if (any(3) == 0)
			d.primitive = PRIMITIVE_STRIP;
		if (any(40) == 0)
			d.primitive = PRIMITIVE_LINE;
		if (any(40) == 0)
			d.instances = 20;

		if (d.index_bits) {
			static const uint8_t list[12] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7};
			static const uint8_t strip[9] = {0, 1, 2, 3, 255, 5, 4, 7, 6};
			const bool is_strip = d.primitive == PRIMITIVE_STRIP;
			/* softpipe counts an indexed draw's [[vertex_id]] from its lowest index, so it is
			 * right for the stages that read it only when that is 0 */
			const unsigned bias = reads_vertex_id[way] ? 0 : any(8);

			d.first = any(5);
			d.count = is_strip ? (any(2) ? 9 : 4) : any(2) ? 12 : 6;
			d.base_vertex = 8 - (int)bias;
			for (unsigned i = 0; i < d.count; i++) {
				const unsigned v = is_strip ? strip[i] : list[i];
				const uint32_t index = v == 255 ? ~0u : v + bias;

				if (d.index_bits == 32)
					scene.index[d.first + i] = index;
				else
					((uint16_t *)scene.index)[d.first + i] = (uint16_t)index;
			}
		} else {
			d.first = 8;
			d.count = d.primitive == PRIMITIVE_STRIP ? 4 : any(2) ? 3 : 6;
		}
		if (any(4) == 0) {
			d.has_viewport = true;
			d.viewport[0] = between(-80.0f, 120.0f);
			d.viewport[1] = between(-80.0f, 120.0f);
			d.viewport[2] = between(20.0f, 2.0f * WIDTH);
			d.viewport[3] = between(20.0f, 2.0f * HEIGHT);
		}
		if (any(3) == 0) {
			d.has_scissor = true;
			d.scissor[0] = any(WIDTH);
			d.scissor[1] = any(HEIGHT);
			d.scissor[2] = any(WIDTH - d.scissor[0] + 1);
			d.scissor[3] = any(HEIGHT - d.scissor[1] + 1);
		}

		if (n % 40 == 0)
			for (unsigned g = 0; g < 2; g++)
				for (unsigned m = 0; m < 2; m++)
					wipe(&gpu[g], target[g][m]);
		if (n % 40 == 0)
			memset(before, 0x80, sizeof(before));
		for (unsigned g = 0; g < 2; g++) {
			const unsigned origin[3] = {0, 0, 0}, size[3] = {WIDTH, HEIGHT, 1};
			struct rwa_texture *read = target[g][samples];

			fill(&gpu[g], &scene, offset);
			make(&gpu[g], render[g][way][samples], read, NULL, &d);
			MUST(rwa_finish(gpu[g].device, why, sizeof(why)));
			if (samples) {
				MUST(rwa_texture_copy(read, 0, 0, origin, size, resolved[g], 0, 0, origin, why,
						      sizeof(why)));
				MUST(rwa_finish(gpu[g].device, why, sizeof(why)));
				read = resolved[g];
			}
			MUST(rwa_texture_read(read, 0, 0, origin, size, picture[g], WIDTH * 4, why,
					      sizeof(why)));
		}

		struct rwa_bounds_last last;

		rwa_bounds_last(gpu[0].device, &last);
		by[last.how]++;
		drew += memcmp(picture[1], before[samples], sizeof(before[0])) != 0;
		if (only_strays(picture[0], picture[1], before[samples], WIDTH, HEIGHT)) {
			strays++;
			for (unsigned g = 0; g < 2; g++)
				wipe(&gpu[g], target[g][samples]);
			memset(picture, 0x80, sizeof(picture));
		}
		memcpy(before[samples], picture[1], sizeof(before[0]));
		if (memcmp(picture[0], picture[1], sizeof(picture[0])) != 0) {
			unsigned at = 0;

			while (memcmp(picture[0] + at * 4, picture[1] + at * 4, 4) == 0)
				at++;
			die("draw %u of seed %u (%s, quad %u, %u samples): %s to %u,%u %ux%u of %u,%u %ux%u, "
			    "and texel %u,%u is another", n, seed, drawn[way], kind, samples ? 4 : 1,
			    rwa_bounds_name(last.how), last.rectangle[0], last.rectangle[1], last.rectangle[2],
			    last.rectangle[3], last.caller[0], last.caller[1], last.caller[2], last.caller[3],
			    at % WIDTH, at / WIDTH);
		}
	}
	printf("pictures: %u the same, %u of them drew, %u but for a stray texel\n", count, drew, strays);
	for (unsigned i = 0; i < RWA_BOUNDS_COUNT; i++)
		printf("%u %s\n", by[i], rwa_bounds_name((enum rwa_bounds)i));
}

/* -- answers ---------------------------------------------------------------------------------- */

static void say(struct gpu *gpu, const char *what)
{
	struct rwa_bounds_last last;

	rwa_bounds_last(gpu->device, &last);
	printf("%s: %s", what, rwa_bounds_name(last.how));
	if (last.how == RWA_BOUNDS_NARROWED)
		printf(" %u %u %u %u", last.rectangle[0], last.rectangle[1], last.rectangle[2],
		       last.rectangle[3]);
	if (last.how == RWA_BOUNDS_STAGE)
		printf(": %s", last.stage);
	printf("\n");
}

/* The quad x0, y0 to x1, y1 in texels of a 512x512 target, exact in floats, as vertices 0 to 3. */
static void quad(struct scene *s, float x0, float y0, float x1, float y1)
{
	for (unsigned i = 0; i < 4; i++) {
		const float x = (i & 1 ? x1 : x0) / 256 - 1, y = 1 - (i & 2 ? y1 : y0) / 256;

		s->vertex[i].position[0] = s->pulled[i].at[0] = x;
		s->vertex[i].position[1] = s->pulled[i].at[1] = y;
		s->vertex[i].position[3] = 1;
	}
}

static void answers(void)
{
	static struct scene scene;
	static const size_t offset[BUFFERS];
	static const float black[4];
	static const struct draw strip = {.primitive = PRIMITIVE_STRIP, .count = 4, .instances = 1};
	struct gpu gpu;
	struct rwa_texture *target, *other, *small;
	struct rwa_render *raw, *render;
	struct draw d;

	open_gpu(&gpu, true);
	rwa_draw_wait(0); /* (as the driver has it: one submission for a pass) */
	target = target_of(&gpu, PIXEL_RGBA8, 512, 512, 1);
	other = target_of(&gpu, PIXEL_RGBA8, 512, 512, 1);
	small = target_of(&gpu, PIXEL_RGBA8, 128, 128, 1);
	raw = pipeline(&gpu, "raw", "paint", PIXEL_RGBA8, 1, 0);

#define DRAW(what, to, ...)                                                                        \
	do {                                                                                       \
		d = strip;                                                                         \
		__VA_ARGS__;                                                                       \
		make(&gpu, raw, to, NULL, &d);                                                     \
		say(&gpu, what);                                                                   \
	} while (0)
#define FINISH() MUST(rwa_finish(gpu.device, why, sizeof(why)))
#define QUAD(...) (quad(&scene, __VA_ARGS__), fill(&gpu, &scene, offset))

	/* the rectangle itself: one texel around the vertices' own, and no more */
	QUAD(10.25f, 20.5f, 30.5f, 40.75f);
	DRAW("small", target, (void)0);
	QUAD(-50, -60, 30.5f, 40.75f);
	DRAW("over the corner", target, (void)0);
	QUAD(600, 600, 700, 700);
	DRAW("off the target", target, (void)0);
	QUAD(10.25f, 20.5f, 30.5f, 40.75f);
	DRAW("scissor", target, d.has_scissor = true, memcpy(d.scissor, (unsigned[]){15, 5, 400, 400}, 16));
	DRAW("scissor elsewhere", target, d.has_scissor = true,
	     memcpy(d.scissor, (unsigned[]){100, 101, 300, 300}, 16));
	DRAW("viewport", target, d.has_viewport = true, memcpy(d.viewport, (float[]){100, 50, 1024, 256}, 16));
	DRAW("viewport cuts", target, d.has_viewport = true,
	     memcpy(d.viewport, (float[]){-20, -20, 512, 512}, 16));

	/* the processor's own writes between two draws are read */
	quad(&scene, 100.5f, 100.5f, 120.5f, 130.5f);
	memcpy(place(&gpu, VERTEX), scene.vertex, sizeof(scene.vertex));
	DRAW("written again", target, (void)0);

	/* the pass */
	QUAD(-10, -10, 600, 600);
	DRAW("everything", target, (void)0);
	QUAD(10.25f, 20.5f, 30.5f, 40.75f);
	DRAW("after everything", target, (void)0);
	DRAW("another target", other, (void)0);
	DRAW("back again", target, (void)0);
	QUAD(-10, -10, 600, 600);
	DRAW("everything again", target, (void)0);
	FINISH();
	QUAD(10.25f, 20.5f, 30.5f, 40.75f);
	DRAW("after a flush", target, (void)0);
	DRAW("clears", target, d.clear = black);
	DRAW("after a clear", target, (void)0);
	FINISH();
	DRAW("small target", small, (void)0);
	DRAW("small scissor", target, d.has_scissor = true, memcpy(d.scissor, (unsigned[]){0, 0, 128, 128}, 16));
	DRAW("no scissor at all", target, d.has_scissor = true, memcpy(d.scissor, (unsigned[]){9, 9, 0, 0}, 16));

	/* the shapes of draw */
	DRAW("lines", target, d.primitive = PRIMITIVE_LINE);
	FINISH();
	DRAW("filled with lines", target, d.fill = 1);
	FINISH();
	DRAW("sixty-four", target, d.instances = 16);
	DRAW("too many", target, d.instances = 17);
	FINISH();

	/* where the vertices are */
	scene.vertex[2].position[3] = 0;
	fill(&gpu, &scene, offset);
	DRAW("w of 0", target, (void)0);
	FINISH();
	scene.vertex[2].position[3] = -1;
	fill(&gpu, &scene, offset);
	DRAW("w below 0", target, (void)0);
	FINISH();
	scene.vertex[2].position[3] = NAN;
	fill(&gpu, &scene, offset);
	DRAW("w not a number", target, (void)0);
	FINISH();
	scene.vertex[2].position[3] = 1;
	scene.vertex[2].position[0] = INFINITY;
	fill(&gpu, &scene, offset);
	DRAW("x infinite", target, (void)0);
	FINISH();

	/* the stages: each in a pass of its own */
	quad(&scene, 10.25f, 20.5f, 30.5f, 40.75f);
	scene.uniforms = (struct uniforms){.matrix = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
					   .scale = 0.5f, .turns = 7};
	fill(&gpu, &scene, offset);
	for (unsigned i = 0; i < 6; i++) {
		static const char *const names[] = {"members", "from_texture", "writes", "closely", "outside",
						    "endless"};

		if (i == 3)
			((struct uniforms *)place(&gpu, UNIFORMS))->goal = scene.vertex[0].position[0] * 0.5f;
		render = pipeline(&gpu, names[i], "paint", PIXEL_RGBA8, 1, 0);
		make(&gpu, render, target, small, &strip);
		say(&gpu, names[i]);
		FINISH();
	}

	/* a buffer the GPU was given to write, until the processor has waited for it */
	{
		size_t size;
		void *bitcode = module_of("move", &size);
		struct rwa_compute_info info;
		struct rwa_compute *kernel =
		    rwa_compute_create(gpu.device, bitcode, size, "move", &info, why, sizeof(why));
		const struct rwa_bindings bindings = {.buffers = &gpu.buffer[PULLED], .buffer_count = 1};
		const unsigned groups[3] = {4, 1, 1}, group[3] = {1, 1, 1};

		if (!kernel)
			die("rwa_compute_create: %s", why);
		render = pipeline(&gpu, "pull", "paint", PIXEL_RGBA8, 1, 0);
		make(&gpu, render, target, NULL, &strip);
		say(&gpu, "before a kernel");
		MUST(rwa_dispatch(kernel, &bindings, groups, group, why, sizeof(why)));
		make(&gpu, render, target, NULL, &strip);
		say(&gpu, "after a kernel");
		FINISH();
		rwa_buffer_wait(gpu.buffer[PULLED], 0);
		make(&gpu, render, target, NULL, &strip);
		say(&gpu, "after a wait");
	}

	struct rwa_bounds_stats stats;
	uint64_t all = 0;

	rwa_bounds_stats(&stats);
	for (unsigned i = 0; i < RWA_BOUNDS_COUNT; i++)
		all += stats.by[i];
	printf("counted: %s\n", all == stats.draws && stats.ns > 0 ? "each once" : "otherwise");

	/* and the switch */
	open_gpu(&gpu, false);
	raw = pipeline(&gpu, "raw", "paint", PIXEL_RGBA8, 1, 0);
	target = target_of(&gpu, PIXEL_RGBA8, 512, 512, 1);
	fill(&gpu, &scene, offset);
	make(&gpu, raw, target, NULL, &strip);
	all = stats.draws;
	rwa_bounds_stats(&stats);
	printf("switched off: %s\n", all == stats.draws ? "nothing" : "something");
}

/* -- time ------------------------------------------------------------------------------------- */

/* The time spent on a draw of `count` vertices of a stage, from the counters: what a draw pays on
 * this processor when its vertices are worked out. */
static void time_draws(void)
{
	static struct scene scene;
	static const size_t offset[BUFFERS];
	static const char *const names[] = {"raw", "by_matrix", "pull", "turns", "curves"};
	struct gpu gpu;
	struct rwa_texture *target;

	open_gpu(&gpu, true);
	target = target_of(&gpu, PIXEL_RGBA8, 512, 512, 1);
	random_scene(&scene);
	scene.uniforms.turns = 4;
	scene.uniforms.goal = 100;
	fill(&gpu, &scene, offset);
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		struct rwa_render *render = pipeline(&gpu, names[i], "paint", PIXEL_RGBA8, 1, 0);
		struct rwa_bounds_stats before, after;
		struct rwa_bounds_last last;
		const struct draw d = {.primitive = PRIMITIVE_TRIANGLE, .count = 6, .instances = 1,
				       .index_bits = 16};
		enum { ROUNDS = 2000 };

		for (unsigned v = 0; v < 6; v++)
			((uint16_t *)place(&gpu, INDEX))[v] = (uint16_t)v;
		rwa_bounds_stats(&before);
		for (unsigned n = 0; n < ROUNDS; n++) {
			make(&gpu, render, target, NULL, &d);
			FINISH();
		}
		rwa_bounds_stats(&after);
		rwa_bounds_last(gpu.device, &last);
		printf("time %s: %.0f ns a draw, %u vertices\n", names[i],
		       (double)(after.ns - before.ns) / ROUNDS, last.count);
	}
}

/* One pass of the window server's: twelve small quads into a target of the screen's size, with no
 * scissor and no clear, in one job. What the GPU is told is Mesa's to print (V3D_DEBUG=cl). */
static void tiles(const char *on)
{
	static struct scene scene;
	static const size_t offset[BUFFERS];
	struct gpu gpu;
	struct rwa_texture *target;
	struct rwa_render *render;
	struct rwa_bounds_stats stats;

	open_gpu(&gpu, strcmp(on, "on") == 0);
	rwa_draw_wait(0);
	target = target_of(&gpu, PIXEL_RGBA8, 1920, 1080, 1);
	for (unsigned i = 0; i < 48; i++) {
		const float x = 200 + (float)(i / 4 % 4) * 30, y = 300 + (float)(i / 16) * 30;

		scene.vertex[i].position[0] = (x + (i & 1 ? 20 : 0)) / 960 - 1;
		scene.vertex[i].position[1] = 1 - (y + (i & 2 ? 20 : 0)) / 540;
		scene.vertex[i].position[3] = 1;
	}
	for (unsigned i = 0; i < 4; i++)
		scene.uniforms.matrix[i * 5] = 1;
	fill(&gpu, &scene, offset);
	render = pipeline(&gpu, "by_matrix", "paint", PIXEL_RGBA8, 1, 0);
	for (unsigned i = 0; i < 12; i++) {
		const struct draw d = {.primitive = PRIMITIVE_STRIP, .first = i * 4, .count = 4, .instances = 1};

		make(&gpu, render, target, NULL, &d);
	}
	MUST(rwa_finish(gpu.device, why, sizeof(why)));
	rwa_bounds_stats(&stats);
	printf("narrowed %llu of %llu\n", (unsigned long long)stats.by[RWA_BOUNDS_NARROWED],
	       (unsigned long long)stats.draws);
}

int main(int argc, char **argv)
{
	if (argc >= 3)
		directory = argv[2];
	if (argc == 3 && strcmp(argv[1], "positions") == 0)
		positions();
	else if (argc == 5 && strcmp(argv[1], "pictures") == 0)
		pictures((unsigned)strtoul(argv[3], NULL, 0), (unsigned)strtoul(argv[4], NULL, 0));
	else if (argc == 3 && strcmp(argv[1], "answers") == 0)
		answers();
	else if (argc == 3 && strcmp(argv[1], "time") == 0)
		time_draws();
	else if (argc == 4 && strcmp(argv[1], "tiles") == 0)
		tiles(argv[3]);
	else
		die("usage: %s positions|pictures|answers|time|tiles DIR [SEED N|on|off]", argv[0]);
	return 0;
}
