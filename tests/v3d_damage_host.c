/*
 * v3d_damage_host.c: what Mesa's v3d driver tells the kernel that a job writes in an IOSurface, and
 * the part of a texture that libdtv-air copies out to one, over the fake kernel
 * (DTV_FAKE_DAMAGE, tools/gpu/dryrun/fake_kernel.c), which refuses a claim that is not right.
 * tests/test_v3d_damage.py builds and runs it, with DTV_FAKE_DAMAGE=1 and without.
 *
 * The GPU draws nothing here: what a job would write is known from what it is asked to draw.
 *
 * usage: v3d_damage_host PAINT.bc CORNER.bc FLAT.bc SAMPLE.bc [SEED STEPS]
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"
#include "fake_kernel.h"

/* The frame of the display, in a surface and in a texture of the driver's; and what a job may
 * write around what it draws: a supertile, of three tiles by three of 32 x 32 at this size. */
#define WIDTH 1920u
#define HEIGHT 1080u
#define ROW (WIDTH * 4u)
#define SURFACE 7u
#define TILES 128u /* a supertile of a frame, two tiles of 64 each way */
#define COPY_TILES 288u

static char why[512];
static unsigned checks, failed;
static struct rwa_device *device;
static struct rwa_compute *paint;
static struct rwa_render *flat, *sample;
static struct rwa_texture *surface, *frame, *small;
static struct rwa_sampler *sampler;
static bool damage; /* the kernel asks */

struct rect {
	unsigned x0, y0, x1, y1;
};

static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failed++;
		printf("FAIL: %s\n", what);
	}
}

static void __attribute__((noreturn)) die(const char *what)
{
	printf("%s: %s\n", what, why);
	exit(1);
}

static void *read_file(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	void *bytes = malloc(1 << 20);

	if (!f || !bytes)
		die(path);
	*size = fread(bytes, 1, 1 << 20, f);
	fclose(f);
	return bytes;
}

static struct rwa_render *pipeline(char **argv, const char *file, const char *name)
{
	const struct rwa_render_shape shape = {
	    .color_format = {80}, .color_count = 1, .sample_count = 1};
	struct rwa_render_info info = {0};
	size_t vsize, fsize;
	void *v = read_file(argv[2], &vsize), *f = read_file(file, &fsize);
	struct rwa_render *r = rwa_render_create(device, v, vsize, "corner", f, fsize, name, &shape,
						 &info, why, sizeof(why));

	if (!r)
		die(name);
	return r;
}

static struct rwa_texture *texture(unsigned width, unsigned height)
{
	const struct rwa_texture_shape shape = {.pixel_format = 80,
						.type = 2,
						.width = width,
						.height = height,
						.depth = 1,
						.array_length = 1,
						.mip_levels = 1,
						.sample_count = 1,
						.usage = 7};
	struct rwa_texture *t = rwa_texture_create(device, &shape, why, sizeof(why));

	if (!t)
		die("rwa_texture_create");
	return t;
}

static unsigned no_seed(unsigned id)
{
	(void)id;
	return 1;
}

static void setup(char **argv)
{
	const struct rwa_texture_shape shape = {.pixel_format = 80,
						.type = 2,
						.width = WIDTH,
						.height = HEIGHT,
						.depth = 1,
						.array_length = 1,
						.mip_levels = 1,
						.sample_count = 1,
						.usage = 7};
	const struct rwa_sampler_state state = {
	    .min_filter = 1, .mag_filter = 1, .normalized_coordinates = 1, .lod_max = 1000.0f};
	struct rwa_compute_info info = {0};
	void *memory = NULL, *code;
	size_t size;

	device = rwa_device_open(why, sizeof(why));
	if (!device)
		die("rwa_device_open");
	code = read_file(argv[1], &size);
	paint = rwa_compute_create(device, code, size, "paint", &info, why, sizeof(why));
	if (!paint)
		die("paint");
	flat = pipeline(argv, argv[3], "flat_");
	sample = pipeline(argv, argv[4], "sampled");
	if (posix_memalign(&memory, 16384, (size_t)ROW * HEIGHT + 16384) != 0)
		die("memory");
	rwa_dryrun_surface(SURFACE, memory, ((size_t)ROW * HEIGHT + 16383) / 16384 * 16384, no_seed,
			   0);
	surface = rwa_texture_from_surface(device, &shape, SURFACE, 0, ROW, why, sizeof(why));
	if (!surface)
		die("rwa_texture_from_surface");
	frame = texture(WIDTH, HEIGHT);
	small = texture(64, 64);
	sampler = rwa_sampler_create(device, &state, why, sizeof(why));
	if (!sampler)
		die("rwa_sampler_create");
	rwa_draw_wait(0);
}

static void finish(void)
{
	if (rwa_finish(device, why, sizeof(why)) != 0)
		die("rwa_finish");
}

/* A strip over the whole of `target`, seen through a scissor. */
static void draw(struct rwa_render *with, struct rwa_texture *target, struct rwa_texture *source,
		 struct rect at)
{
	const unsigned scissor[4] = {at.x0, at.y0, at.x1 - at.x0, at.y1 - at.y0};
	const struct rwa_draw call = {
	    .color = &target,
	    .color_count = 1,
	    .fragment = {.textures = &source,
			 .texture_count = source ? 1 : 0,
			 .samplers = &sampler,
			 .sampler_count = source ? 1 : 0},
	    .primitive = 4,
	    .vertex_count = 4,
	    .scissor = scissor,
	};

	if (rwa_render_draw(with, &call, why, sizeof(why)) != 0)
		die("draw");
}

/* What the kernel was told since the last call, in texels; `written` as the fake kernel has it. */
static int told(struct rect *r)
{
	unsigned bytes[4] = {0};
	int written;

	finish();
	written = rwa_dryrun_surface_written(SURFACE, bytes);
	*r = (struct rect){bytes[0] / 4, bytes[1], (bytes[2] + 3) / 4, bytes[3]};
	return written;
}

/* `r` has `drawn` in it, and no more than the tiles around. */
static bool around(struct rect r, struct rect drawn)
{
	return r.x0 <= drawn.x0 && r.y0 <= drawn.y0 && r.x1 >= drawn.x1 && r.y1 >= drawn.y1 &&
	       r.x0 + TILES > drawn.x0 && r.y0 + TILES > drawn.y0 && r.x1 < drawn.x1 + TILES &&
	       r.y1 < drawn.y1 + TILES;
}

/* A copy of a part goes by tiles of 64, or by two at the edge, so its supertiles go further. */
static bool around_copy(struct rect r, struct rect drawn)
{
	return r.x0 <= drawn.x0 && r.y0 <= drawn.y0 && r.x1 >= drawn.x1 && r.y1 >= drawn.y1 &&
	       r.x0 + COPY_TILES > drawn.x0 && r.y0 + COPY_TILES > drawn.y0 &&
	       r.x1 < drawn.x1 + COPY_TILES && r.y1 < drawn.y1 + COPY_TILES;
}

static const struct rect all = {0, 0, WIDTH, HEIGHT};

static bool is_all(int written, struct rect r)
{
	return written == 2 || (written == 1 && memcmp(&r, &all, sizeof(r)) == 0);
}

/* --- What is drawn straight into the surface (dtvgpu_import=2) --- */

static void test_drawn(void)
{
	const struct rect a = {700, 300, 720, 310}, b = {1000, 1000, 1500, 1080};
	const struct rect both = {700, 300, 1500, 1080};
	const float color[1][4] = {{0}};
	struct rect r;

	(void)told(&r);
	draw(flat, surface, NULL, a);
	if (!damage) {
		check(told(&r) == 2, "a kernel that does not ask is told nothing");
		return;
	}
	check(told(&r) == 1 && around(r, a), "a small draw is written where it is");
	draw(flat, surface, NULL, b);
	check(told(&r) == 1 && around(r, b), "a draw at the bottom goes to the last row");
	draw(flat, surface, NULL, a);
	draw(flat, surface, NULL, b);
	check(told(&r) == 1 && around(r, both), "two draws of a job, what holds both");
	draw(flat, surface, NULL, a);
	finish();
	draw(flat, surface, NULL, b);
	check(told(&r) == 1 && around(r, both), "two jobs, what holds both");
	draw(flat, surface, NULL, all);
	check(is_all(told(&r), r), "a draw all over it");
	check(told(&r) == 0, "nothing more once it is taken");

	/* The surface is read, and another texture is drawn. */
	draw(sample, small, surface, (struct rect){0, 0, 64, 64});
	check(told(&r) == 0, "a surface that is only sampled is not written");

	/* Cleared whole. */
	if (rwa_clear_pass(&surface, 1, 1, color, NULL, NULL, NULL, why, sizeof(why)) != 0)
		die("rwa_clear_pass");
	check(is_all(told(&r), r), "a clear is written everywhere");
}

/* What a kernel writes is not known: everywhere. (The library has no fragment that writes a texture
 * for this GPU.) */
static void test_kernel(void)
{
	const struct rwa_bindings b = {.textures = &surface, .texture_count = 1};
	const unsigned groups[3] = {1, 1, 1}, size[3] = {8, 8, 1};
	struct rect r;

	(void)told(&r);
	if (rwa_dispatch(paint, &b, groups, size, why, sizeof(why)) != 0)
		die("paint");
	check(told(&r) == 2, "a kernel that writes it: everywhere");
}

/* --- What is drawn in a texture and copied out (dtvmetal_gpuout) --- */

static void out(bool changed)
{
	if ((changed ? rwa_texture_copy_out_changed : rwa_texture_copy_out)(frame, surface, why,
									    sizeof(why)) != 0)
		die("rwa_texture_copy_out");
}

static void write_pixels(struct rect at)
{
	static uint32_t pixels[64 * 64];
	const unsigned origin[3] = {at.x0, at.y0, 0}, size[3] = {at.x1 - at.x0, at.y1 - at.y0, 1};

	if (rwa_texture_write(frame, 0, 0, origin, size, pixels, size[0] * 4, why, sizeof(why)) !=
	    0)
		die("rwa_texture_write");
}

static void test_copied(void)
{
	const struct rect a = {700, 300, 720, 310}, corner = {1900, 1070, 1920, 1080};
	const struct rwa_bindings b = {.textures = &frame, .texture_count = 1};
	const unsigned groups[3] = {1, 1, 1}, size[3] = {8, 8, 1};
	struct rect r;
	unsigned jobs;

	(void)told(&r);
	out(true);
	check(is_all(told(&r), r), "the first copy is of all of it");
	draw(flat, frame, NULL, a);
	out(false);
	check(is_all(told(&r), r), "a copy that must be whole is");
	draw(flat, frame, NULL, a);
	out(true);
	if (!damage) {
		check(told(&r) == 2, "and every copy, when the kernel does not ask");
		return;
	}
	check(told(&r) == 1 && around_copy(r, a), "then what was drawn since is copied");
	finish();
	jobs = rwa_dryrun_surface_jobs();
	out(true);
	check(told(&r) == 0 && rwa_dryrun_surface_jobs() == jobs, "nothing drawn, no job");
	draw(flat, frame, NULL, a);
	finish();
	draw(flat, frame, NULL, a);
	out(true);
	check(told(&r) == 1 && around_copy(r, a), "drawn by two jobs, one of them open");
	out(true);
	check(told(&r) == 0, "both were in that copy");

	draw(flat, frame, NULL, corner);
	out(true);
	check(told(&r) == 1 && around_copy(r, corner), "the last corner, smaller than a tile");
	draw(flat, frame, NULL, all);
	out(true);
	check(is_all(told(&r), r), "drawn all over: copied whole");
	out(true);
	check(told(&r) == 0, "and not once more");

	/* What is not a draw: all of it. */
	write_pixels((struct rect){10, 10, 20, 20});
	out(true);
	check(is_all(told(&r), r), "written by the processor: copied whole");
	if (rwa_dispatch(paint, &b, groups, size, why, sizeof(why)) != 0)
		die("paint");
	out(true);
	check(is_all(told(&r), r), "written by a kernel: copied whole");
	draw(sample, small, frame, (struct rect){0, 0, 8, 8});
	out(true);
	check(told(&r) == 0, "only sampled: nothing");
}

/* A copy that the GPU lost leaves the surface behind: the next one is whole. */
static void test_lost(void)
{
	const struct rect a = {700, 300, 720, 310};
	struct rect r;

	draw(flat, frame, NULL, a);
	out(true);
	(void)told(&r);
	draw(flat, frame, NULL, a);
	rwa_dryrun_fail(2);
	out(true);
	check(rwa_finish(device, why, sizeof(why)) != 0,
	      "the copy fails, and the driver hears of it");
	(void)told(&r);
	draw(flat, frame, NULL, a);
	out(true);
	check(is_all(told(&r), r), "the copy after one that failed is whole");
	draw(flat, frame, NULL, a);
	out(true);
	check(told(&r) == 1 && around_copy(r, a), "and only that one");
}

static void test_seed(void)
{
	rwa_surface_seed(device, SURFACE + 1, 40);
	rwa_surface_seed(device, SURFACE, 41);
	check(rwa_dryrun_surface_seed(SURFACE) == (damage ? 41 : 0),
	      "the kernel is told of the driver's own move of a seed, if it asks");
}

/* --- Any order of all that --- */

static uint32_t seed = 1;

static unsigned rnd(unsigned n)
{
	seed = seed * 1664525u + 1013904223u;
	return (unsigned)(((uint64_t)seed * n) >> 32);
}

static struct rect any_rect(void)
{
	const unsigned most = rnd(4) == 0 ? 1000 : 100;
	const unsigned w = 1 + rnd(most), h = 1 + rnd(most);
	const unsigned x = rnd(WIDTH - w + 1), y = rnd(HEIGHT - h + 1);

	return (struct rect){x, y, x + w, y + h};
}

static void add(struct rect *to, struct rect r)
{
	if (r.x1 == 0)
		return;
	if (to->x1 == 0) {
		*to = r;
		return;
	}
	to->x0 = r.x0 < to->x0 ? r.x0 : to->x0;
	to->y0 = r.y0 < to->y0 ? r.y0 : to->y0;
	to->x1 = r.x1 > to->x1 ? r.x1 : to->x1;
	to->y1 = r.y1 > to->y1 ? r.y1 : to->y1;
}

static bool holds(int written, struct rect r, struct rect what)
{
	return what.x1 == 0 || written == 2 ||
	       (written == 1 && r.x0 <= what.x0 && r.y0 <= what.y0 && r.x1 >= what.x1 &&
		r.y1 >= what.y1);
}

static void test_random(unsigned steps)
{
	const struct rwa_bindings b = {.textures = &frame, .texture_count = 1};
	const unsigned groups[3] = {1, 1, 1}, size[3] = {8, 8, 1};
	struct rect since = {0}, r; /* drawn in the texture since the last copy */
	struct rect here = {0};	    /* and written in the surface since the kernel was asked */
	unsigned parts = 0;

	(void)told(&r);
	out(false);
	add(&here, all);
	for (unsigned i = 0; i < steps; i++) {
		struct rect at = any_rect();

		switch (rnd(16)) {
		case 0:
			finish();
			break;
		case 1:
			at.x1 = at.x0 + 1 + (at.x1 - at.x0 - 1) % 64;
			at.y1 = at.y0 + 1 + (at.y1 - at.y0 - 1) % 64;
			write_pixels(at);
			add(&since, at);
			break;
		case 2:
			if (rwa_dispatch(paint, &b, groups, size, why, sizeof(why)) != 0)
				die("paint");
			add(&since, (struct rect){0, 0, 8, 8});
			break;
		case 3:
			draw(sample, small, rnd(2) ? frame : surface, (struct rect){0, 0, 64, 64});
			break;
		case 4:
			draw(flat, frame, NULL, all);
			add(&since, all);
			break;
		case 5:
		case 6:
		case 7:
		case 8:
		case 9:
			draw(flat, frame, NULL, at);
			add(&since, at);
			break;
		default:
			out(true);
			add(&here, since);
			since = (struct rect){0};
			if (rnd(3) == 0)
				break;
			int written = told(&r);
			checks++;
			if (!holds(written, r, here)) {
				failed++;
				printf("FAIL: step %u: %u,%u..%u,%u was written, told %d "
				       "%u,%u..%u,%u\n",
				       i, here.x0, here.y0, here.x1, here.y1, written, r.x0, r.y0,
				       r.x1, r.y1);
			}
			parts += written == 1 && !is_all(written, r);
			here = (struct rect){0};
			break;
		}
	}
	finish();
	check(!damage || parts > steps / 50, "many copies are of a part");
}

int main(int argc, char **argv)
{
	const char *asks = getenv("DTV_FAKE_DAMAGE"), *queue = getenv("DTV_FAKE_QUEUE");

	if (argc != 5 && argc != 7)
		return 2;
	damage = asks && atoi(asks) != 0;
	setup(argv);
	if (argc == 7) {
		seed = (uint32_t)atoi(argv[5]);
		test_random((unsigned)atoi(argv[6]));
	} else {
		test_drawn();
		test_kernel();
		test_copied();
		if (damage && queue && atoi(queue) != 0)
			test_lost();
		test_seed();
	}
	finish();
	check(rwa_dryrun_faults() == 0, "the kernel took every job");
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
