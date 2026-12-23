/*
 * v3d_queue_host.c: libdtv-air and Mesa's v3d driver over the fake kernel and its queue of jobs
 * (DTV_FAKE_QUEUE, tools/gpu/dryrun/fake_kernel.c), as the Metal plug-in drives them once
 * rwa_draw_wait(0) is said. tests/test_v3d_queue.py builds and runs it, with the queue and without.
 *
 * The GPU computes nothing here, so a buffer holds what the processor last put there: each byte is
 * checked. The fake kernel stops the program when the processor touches what a job still uses.
 *
 * usage: v3d_queue_host ADD.bc PAINT.bc CORNER.bc SHADE.bc PULL.bc order|variants
 *        v3d_queue_host ADD.bc PAINT.bc CORNER.bc SHADE.bc PULL.bc random SEED STEPS
 *
 * SPDX-License-Identifier: MIT
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"
#include "fake_kernel.h"

/* (no size of Mesa's upload buffers: fake_kernel.c, is_upload) */
#define BYTES 24576u
#define WIDTH 200u
#define HEIGHT 150u
#define BUFFERS 6
#define TEXTURES 4
#define WAITERS 3

static char why[512];
static struct rwa_device *device;
static struct rwa_compute *add, *paint;
static struct rwa_render *shade, *pull;
static struct rwa_buffer *buffers[BUFFERS];
static uint8_t *maps[BUFFERS];
static uint8_t shadow[BUFFERS][BYTES]; /* what each buffer holds */
static struct rwa_texture *textures[TEXTURES];
static struct rwa_sampler *sampler;
static uint8_t image[WIDTH * HEIGHT * 4];

static uint32_t seed = 1;

static uint32_t rnd(uint32_t n)
{
	seed = seed * 1664525u + 1013904223u;
	return (uint32_t)(((uint64_t)seed * n) >> 32);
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

static struct rwa_compute *kernel(const char *path, const char *name)
{
	struct rwa_compute_info info = {0};
	size_t size;
	void *code = read_file(path, &size);
	struct rwa_compute *k =
	    rwa_compute_create(device, code, size, name, &info, why, sizeof(why));

	if (!k)
		die(name);
	return k;
}

static struct rwa_render *pipeline(const char *vertex, const char *fragment, const char *name)
{
	const struct rwa_render_shape shape = {
	    .color_format = {80}, .color_count = 1, .sample_count = 1};
	struct rwa_render_info info = {0};
	size_t vsize, fsize;
	void *v = read_file(vertex, &vsize), *f = read_file(fragment, &fsize);
	struct rwa_render *r = rwa_render_create(device, v, vsize, "corner", f, fsize, name, &shape,
						 &info, why, sizeof(why));

	if (!r)
		die(name);
	return r;
}

static void setup(char **argv)
{
	device = rwa_device_open(why, sizeof(why));
	if (!device)
		die("rwa_device_open");
	add = kernel(argv[1], "add");
	paint = kernel(argv[2], "paint");
	shade = pipeline(argv[3], argv[4], "shade");
	pull = pipeline(argv[3], argv[5], "pull");
	for (int i = 0; i < BUFFERS; i++) {
		buffers[i] = rwa_buffer_create(device, BYTES, why, sizeof(why));
		if (!buffers[i])
			die("rwa_buffer_create");
		maps[i] = rwa_buffer_map(buffers[i]);
		/* (small indices, wherever they are read from) */
		memset(maps[i], 0, BYTES);
		rwa_dryrun_only_read(maps[i], 1);
	}
	for (int i = 0; i < TEXTURES; i++) {
		/* BGRA8Unorm, or its sRGB; sampled, written by shaders, drawn into */
		const struct rwa_texture_shape shape = {.pixel_format = i == 3 ? 81 : 80,
							.type = 2,
							.width = WIDTH,
							.height = HEIGHT,
							.depth = 1,
							.array_length = 1,
							.mip_levels = 1,
							.sample_count = 1,
							.usage = i == 3 ? 5 : 7};
		textures[i] = rwa_texture_create(device, &shape, why, sizeof(why));
		if (!textures[i])
			die("rwa_texture_create");
	}
	const struct rwa_sampler_state state = {
	    .min_filter = 1, .mag_filter = 1, .normalized_coordinates = 1, .lod_max = 1000.0f};
	sampler = rwa_sampler_create(device, &state, why, sizeof(why));
	if (!sampler)
		die("rwa_sampler_create");
	rwa_draw_wait(0);
}

/* --- What the tests do, each as the plug-in would --- */

static void dispatch_add(int out, size_t out_at, int in, size_t in_at, int k, size_t k_at,
			 unsigned group)
{
	struct rwa_buffer *bound[3] = {buffers[out], buffers[in], buffers[k]};
	const struct rwa_buffer_bind table[3] = {
	    {buffers[out], out_at}, {buffers[in], in_at}, {buffers[k], k_at}};
	const struct rwa_bindings b = {.buffers = bound, .buffer_count = 3};
	const unsigned groups[3] = {4, 1, 1}, size[3] = {group, 1, 1};

	/* Of the jobs queued in this call only the last, the dispatch, writes `out`. A draw queued
	 * by it, that reads `out` as the call itself then may, goes first: the fake kernel is told
	 * by the call and not by the job. */
	if (in == out || k == out)
		rwa_fence_destroy(rwa_flush_fence(device, why, sizeof(why)));
	rwa_dryrun_only_read(maps[out], 0);
	if (rwa_dispatch_buffers(add, &b, table, 3, groups, size, why, sizeof(why)) != 0)
		die("add");
	rwa_dryrun_only_read(maps[out], 1);
}

static void dispatch_paint(int texture)
{
	const struct rwa_bindings b = {.textures = &textures[texture], .texture_count = 1};
	const unsigned groups[3] = {4, 4, 1}, size[3] = {8, 8, 1};

	if (rwa_dispatch(paint, &b, groups, size, why, sizeof(why)) != 0)
		die("paint");
}

/* A strip into `target`, sampling `source`; its colour from a constant buffer (shade), or from
 * a device buffer it only reads (pull). Indexed when `indices` is a buffer. */
static void draw(struct rwa_render *with, int target, int source, int color, size_t color_at,
		 int indices)
{
	const struct rwa_buffer_bind table = {buffers[color], color_at};
	const struct rwa_draw call = {
	    .color = &textures[target],
	    .color_count = 1,
	    .fragment = {.buffers = &buffers[color],
			 .buffer_count = 1,
			 .textures = &textures[source],
			 .texture_count = 1,
			 .samplers = &sampler,
			 .sampler_count = 1},
	    .fragment_buffer_table = &table,
	    .fragment_buffer_table_count = 1,
	    .primitive = 4,
	    .vertex_count = 4,
	    .index_buffer = indices >= 0 ? buffers[indices] : NULL,
	};

	if (rwa_render_draw(with, &call, why, sizeof(why)) != 0)
		die("draw");
}

static void check_buffer(int i, const char *after)
{
	rwa_buffer_wait(buffers[i], 0);
	if (rwa_buffer_map(buffers[i]) != maps[i] || memcmp(maps[i], shadow[i], BYTES) != 0) {
		printf("buffer %d is not what the processor wrote, after %s\n", i, after);
		exit(1);
	}
}

static void read_texture(int i)
{
	const unsigned at[3] = {0, 0, 0}, size[3] = {WIDTH, HEIGHT, 1};

	if (rwa_texture_read(textures[i], 0, 0, at, size, image, WIDTH * 4, why, sizeof(why)) != 0)
		die("rwa_texture_read");
}

static void write_texture(int i, bool whole)
{
	const unsigned at[3] = {whole ? 0 : 8, whole ? 0 : 5, 0};
	const unsigned size[3] = {WIDTH - 2 * at[0], HEIGHT - 2 * at[1], 1};

	if (rwa_texture_write(textures[i], 0, 0, at, size, image, WIDTH * 4, why, sizeof(why)) != 0)
		die("rwa_texture_write");
}

static void copy_texture(int from, int to, unsigned x, unsigned y, unsigned w, unsigned h)
{
	const unsigned origin[3] = {x, y, 0}, size[3] = {w, h, 1};

	if (rwa_texture_copy(textures[from], 0, 0, origin, size, textures[to], 0, 0, origin, why,
			     sizeof(why)) != 0)
		die("rwa_texture_copy");
}

/* --- Fences, waited for on other threads while this one goes on --- */

static pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fence_ready = PTHREAD_COND_INITIALIZER;
static struct rwa_fence *fences[4096];
static unsigned fences_in, fences_out;
static bool fences_over;
static unsigned failures; /* told by a wait, whichever */

static void *wait_for_fences(void *arg)
{
	char said[512];

	(void)arg;
	pthread_mutex_lock(&fence_lock);
	for (;;) {
		while (fences_out == fences_in && !fences_over)
			pthread_cond_wait(&fence_ready, &fence_lock);
		if (fences_out == fences_in)
			break;
		struct rwa_fence *fence = fences[fences_out++ % 4096];
		pthread_mutex_unlock(&fence_lock);
		int rc = rwa_fence_wait(fence, said, sizeof(said));
		rwa_fence_destroy(fence);
		pthread_mutex_lock(&fence_lock);
		if (rc != 0) {
			failures++;
			printf("a fence says: %s\n", said);
		}
	}
	pthread_mutex_unlock(&fence_lock);
	return NULL;
}

static void flush_to_a_waiter(void)
{
	struct rwa_fence *fence = rwa_flush_fence(device, why, sizeof(why));

	if (!fence)
		die("rwa_flush_fence");
	pthread_mutex_lock(&fence_lock);
	if (fences_in - fences_out == 4096)
		die("too many fences");
	fences[fences_in++ % 4096] = fence;
	pthread_cond_signal(&fence_ready);
	pthread_mutex_unlock(&fence_lock);
}

static void finish(void)
{
	if (rwa_finish(device, why, sizeof(why)) != 0) {
		printf("rwa_finish says: %s\n", why);
		pthread_mutex_lock(&fence_lock);
		failures++;
		pthread_mutex_unlock(&fence_lock);
	}
}

/* --- random: any order of all of it, and one job that fails --- */

static void step(void)
{
	/* an offset the GPU can fetch from, or not */
	static const size_t offsets[] = {0, 256, 4, 1028};
	int a = (int)rnd(BUFFERS), b = (int)rnd(BUFFERS), c = (int)rnd(BUFFERS);
	int t = (int)rnd(TEXTURES), u = (t + 1 + (int)rnd(TEXTURES - 1)) % TEXTURES;
	size_t at = rnd(BYTES / 2), n = 1 + rnd(BYTES / 2);

	switch (rnd(14)) {
	case 0:
	case 1:
		dispatch_add(a, offsets[rnd(4)], b, offsets[rnd(4)], c, offsets[rnd(4)],
			     rnd(2) ? 32 : 64);
		break;
	case 2:
		dispatch_paint(t % 3);
		break;
	case 3:
	case 4:
	case 5:
		draw(rnd(2) ? shade : pull, t == 3 ? 0 : t, t == 3 ? 1 : u, a, offsets[rnd(4)],
		     rnd(2) ? b : -1);
		break;
	case 6:
		check_buffer(a, "a random step");
		break;
	case 7:
		rwa_buffer_wait(buffers[a], 1);
		memset(maps[a] + at, 0, n);
		memset(shadow[a] + at, 0, n);
		break;
	case 8: {
		uint8_t value = (uint8_t)rnd(2);
		if (rnd(2))
			at = 0, n = BYTES;
		if (rwa_buffer_fill(buffers[a], at, n, value, why, sizeof(why)) != 0)
			die("rwa_buffer_fill");
		memset(shadow[a] + at, value, n);
		break;
	}
	case 9: {
		size_t from = rnd(BYTES / 2);
		if (rnd(2))
			at = from = 0, n = BYTES;
		if (a == b)
			break;
		if (rwa_buffer_copy(buffers[a], from, buffers[b], at, n, why, sizeof(why)) != 0)
			die("rwa_buffer_copy");
		memcpy(shadow[b] + at, shadow[a] + from, n);
		break;
	}
	case 10:
		read_texture(t);
		break;
	case 11:
		write_texture(t, rnd(2));
		break;
	case 12: {
		const unsigned origin[3] = {3, 2, 0}, size[3] = {60, 40, 1};
		if (rnd(2)) {
			copy_texture(t, u, 0, 0, WIDTH, HEIGHT);
			copy_texture(t, u, 5, 7, 90, 80);
		} else if (rwa_buffer_texture_copy(buffers[a], 0, 60 * 4, 60 * 4 * 40, textures[t],
						   0, 0, origin, size, 1, 0, why, sizeof(why)) != 0) {
			die("rwa_buffer_texture_copy");
		}
		break;
	}
	default:
		if (rnd(3))
			flush_to_a_waiter();
		else
			finish();
	}
}

static int random_steps(unsigned steps)
{
	pthread_t waiters[WAITERS];

	for (int i = 0; i < WAITERS; i++)
		pthread_create(&waiters[i], NULL, wait_for_fences, NULL);
	unsigned before = rwa_dryrun_jobs(), nth = 1 + rnd(20);
	rwa_dryrun_fail(nth);
	for (unsigned i = 0; i < steps; i++)
		step();
	for (int i = 0; i < BUFFERS; i++)
		check_buffer(i, "all of them");
	flush_to_a_waiter();
	finish();
	pthread_mutex_lock(&fence_lock);
	fences_over = true;
	pthread_cond_broadcast(&fence_ready);
	pthread_mutex_unlock(&fence_lock);
	for (int i = 0; i < WAITERS; i++)
		pthread_join(waiters[i], NULL);

	unsigned queued = rwa_dryrun_jobs() - before, expected = queued >= nth;
	printf("%u steps, %u jobs, %u failures told of %u\n", steps, queued, failures, expected);
	return failures == expected && rwa_dryrun_faults() == 0 ? 0 : 1;
}

/* --- order: one behaviour at a time --- */

static int checks, wrong;

static void check(bool ok, const char *what)
{
	checks++;
	wrong += !ok;
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

static bool all(const uint8_t *bytes, uint8_t value)
{
	for (size_t i = 0; i < BYTES; i++)
		if (bytes[i] != value)
			return false;
	return true;
}

static void check_maps(void)
{
	uint8_t *map = maps[0], *copied = maps[1];

	memset(map, 1, BYTES);
	memset(copied, 2, BYTES);
	rwa_buffer_fill(buffers[0], 0, BYTES, 0x5a, why, sizeof(why));
	check(all(map, 0x5a), "a buffer filled whole is filled where its map is");
	rwa_buffer_copy(buffers[0], 0, buffers[1], 0, BYTES, why, sizeof(why));
	check(all(copied, 0x5a), "a buffer copied over whole, too");
	struct rwa_buffer *other = rwa_buffer_create(device, BYTES, why, sizeof(why));
	memset(rwa_buffer_map(other), 9, BYTES);
	check(all(map, 0x5a) && all(copied, 0x5a), "and a new buffer has memory of its own");
	rwa_buffer_destroy(other);
	memset(map, 0, BYTES);
	memset(copied, 0, BYTES);
}

/* With the queue that ends a job only when it is waited for (`held`), the waits can be counted. */
static void check_order(int queue)
{
	const bool held = queue == 2;
	unsigned waits, jobs;
	struct rwa_fence *first, *second;

	check_maps();
	finish();

	waits = rwa_dryrun_waits();
	jobs = rwa_dryrun_jobs();
	for (int i = 0; i < 10; i++)
		dispatch_add(0, 0, 1, 0, 2, 0, 32);
	check(rwa_dryrun_jobs() - jobs == (queue ? 10u : 0u), "ten dispatches are ten jobs");
	check(queue == 1 || rwa_dryrun_waits() == waits, "and nobody waits for any of them");
	rwa_buffer_wait(buffers[1], 0);
	check(queue == 1 || rwa_dryrun_waits() == waits, "nor for a buffer they only read");
	check_buffer(0, "ten dispatches");
	check(rwa_dryrun_waits() == waits + held || queue == 1, "one wait for the one they write");
	check_buffer(0, "that wait");
	check(rwa_dryrun_waits() == waits + held || queue == 1, "and no second one");

	/* unaligned bindings: read through the processor, written back after the shader */
	dispatch_add(0, 0, 1, 0, 2, 0, 32);
	dispatch_add(3, 4, 0, 4, 0, 4, 32);
	check_buffer(3, "a write at an offset the GPU cannot fetch from");
	dispatch_add(4, 0, 4, 4, 4, 4, 32);
	check_buffer(4, "a dispatch that reads and writes one buffer");

	/* what the processor writes waits for what reads it */
	dispatch_add(0, 0, 1, 0, 2, 0, 32);
	rwa_buffer_fill(buffers[1], 0, 64, 0, why, sizeof(why));
	draw(shade, 0, 1, 2, 0, -1);
	rwa_buffer_copy(buffers[1], 0, buffers[2], 0, 64, why, sizeof(why));
	dispatch_paint(1);
	read_texture(1);
	draw(shade, 0, 1, 2, 0, -1);
	read_texture(0);
	check(true, "fills, copies and texture reads wait for what they need");

	/* a texture copied by the GPU: a job, and no wait for the source */
	draw(shade, 0, 1, 2, 0, -1);
	jobs = rwa_dryrun_jobs();
	waits = rwa_dryrun_waits();
	copy_texture(0, 2, 0, 0, WIDTH, HEIGHT);
	copy_texture(0, 3, 10, 10, 100, 100);
	check(!queue || rwa_dryrun_jobs() - jobs >= 2, "a texture is copied by the GPU");
	read_texture(2);
	read_texture(3);
	check(true, "and read after the copy");

	/* a fence is for the work before it, not after */
	finish();
	dispatch_add(0, 0, 1, 0, 2, 0, 32);
	first = rwa_flush_fence(device, why, sizeof(why));
	dispatch_add(3, 0, 1, 0, 2, 0, 32);
	second = rwa_flush_fence(device, why, sizeof(why));
	waits = rwa_dryrun_waits();
	check(first && second && rwa_fence_wait(first, why, sizeof(why)) == 0 &&
		  (queue == 1 || rwa_dryrun_waits() == waits + held),
	      "a fence waits for its job");
	/* (the memory itself says so: the fake kernel guards it until its job ends) */
	check(memcmp(maps[0], shadow[0], BYTES) == 0, "what was before it is done");
	check(rwa_fence_wait(second, why, sizeof(why)) == 0 &&
		  memcmp(maps[3], shadow[3], BYTES) == 0,
	      "the second fence waits for the second job");
	rwa_fence_destroy(first);
	rwa_fence_destroy(second);
	rwa_fence_destroy(NULL);

	if (!queue)
		return;
	/* one failure, told once, whoever looks first */
	rwa_dryrun_fail(1);
	dispatch_add(0, 0, 1, 0, 2, 0, 32);
	first = rwa_flush_fence(device, why, sizeof(why));
	check_buffer(0, "a job that failed");
	check(rwa_fence_wait(first, why, sizeof(why)) == -1 && strstr(why, "failed a job"),
	      "a job that fails is told by its fence, though a buffer was waited for before");
	check(rwa_finish(device, why, sizeof(why)) == 0 &&
		  rwa_fence_wait(first, why, sizeof(why)) == 0,
	      "and by it alone");
	rwa_fence_destroy(first);
	rwa_dryrun_fail(1);
	dispatch_add(0, 0, 1, 0, 2, 0, 32);
	check(rwa_finish(device, why, sizeof(why)) == -1, "rwa_finish tells it too");
	check(rwa_finish(device, why, sizeof(why)) == 0, "once");
}

int main(int argc, char **argv)
{
	const char *queue = getenv("DTV_FAKE_QUEUE");

	/* (the fake kernel may stop the program: what it has said must be out) */
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc < 7)
		return 2;
	setup(argv);
	if (!strcmp(argv[6], "variants")) {
		/* two threadgroup sizes in turn */
		for (int i = 0; i < 40; i++)
			dispatch_add(0, 0, 1, 0, 2, 0, i & 1 ? 32 : 64);
		finish();
		return failures != 0;
	}
	if (!strcmp(argv[6], "random") && argc == 9) {
		seed = (uint32_t)strtoul(argv[7], NULL, 0);
		return random_steps((unsigned)strtoul(argv[8], NULL, 0));
	}
	check_order(queue ? atoi(queue) : 0);
	check(rwa_dryrun_faults() == 0, "the kernel refused no job");
	rwa_device_close(device);
	printf("%d checks, %d failed\n", checks, wrong);
	return wrong != 0;
}
