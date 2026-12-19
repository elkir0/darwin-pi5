/*
 * stats_host.c: host checks for tools/gpu/metal/stats.h, the counters and the line
 * behind `dtvmetal_stats=N` (tools/gpu/metal/README.md).
 *
 * Compiled and run by tests/test_stats.py under ASan and UBSan with the host
 * compiler, so that what the line says is checked here rather than guessed at from
 * a guest's log. Prints one line per check, the example line itself, and ends with
 * "N checks, F failed", exit 1 on any failure.
 *
 * SPDX-License-Identifier: MIT
 */

#include "stats.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
static unsigned failed;

static void
check(int cond, const char *name)
{
	checks++;
	if (!cond) {
		failed++;
		printf("FAIL: %s\n", name);
	}
}

/* The example line of the README, field by field, and the exact text it must give. */
static const char *EXAMPLE =
	"stats 1.00 s: 14 buffers 212 draws 3 dispatches 1 blits | run 613 ms max 71 | "
	"gpu 96 jobs 402 ms, 1 csd 0.6 ms, 0 failed | in 12 copies 41.2 MB 88 ms | "
	"out 14 copies 110.9 MB 190 ms | hash 41 in 22 ms | compile 2 in 310 ms | "
	"draws a buffer 15.1";

static void
example_line(struct rw_stats_line *line)
{
	memset(line, 0, sizeof(*line));
	line->elapsed_ns = 1000000000ull;   /* 1.00 s */
	line->buffers = 14;
	line->draws = 212;
	line->dispatches = 3;
	line->blits = 1;
	line->run_ns = 613000000ull;       /* 613 ms */
	line->run_max_ns = 71000000ull;    /* 71 ms */
	line->gpu_valid = true;
	line->gpu.cl_calls = 96;
	line->gpu.cl_ns = 402000000ull;    /* 402 ms */
	line->gpu.csd_calls = 1;
	line->gpu.csd_ns = 600000ull;      /* 0.6 ms */
	line->in_copies = 12;
	line->in_bytes = 41200000ull;      /* 41.2 MB */
	line->in_ns = 88000000ull;         /* 88 ms */
	line->out_copies = 14;
	line->out_bytes = 110900000ull;    /* 110.9 MB */
	line->out_ns = 190000000ull;       /* 190 ms */
	line->hash_calls = 41;
	line->hash_ns = 22000000ull;       /* 22 ms */
	line->compiles = 2;
	line->compile_ns = 310000000ull;   /* 310 ms */
}

/* The line's exact text for a known interval, and the length the call returns. */
static void
case_example(void)
{
	struct rw_stats_line line;
	char buf[512];
	size_t n;

	example_line(&line);
	memset(buf, 'x', sizeof(buf));
	n = rw_stats_format(buf, sizeof(buf), &line);
	check(strcmp(buf, EXAMPLE) == 0, "line: the exact text for a known interval");
	check(n == strlen(EXAMPLE) && n == strlen(buf),
	      "line: the returned length is the line's length");
	printf("LINE: %s\n", buf);
}

/* No GPU figures -- a library too old to have rwa_gpu_stats, or a screen with no
 * V3D -- says "gpu -", and the rest of the line is unchanged in shape. */
static void
case_no_gpu(void)
{
	struct rw_stats_line line;
	char buf[512];

	example_line(&line);
	line.gpu_valid = false;
	memset(&line.gpu, 0, sizeof(line.gpu));
	rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, " | gpu - | in 12 copies 41.2 MB 88 ms | ") != NULL,
	      "no gpu: the line says \"gpu -\" between the run and the copies");
	check(strstr(buf, "jobs") == NULL, "no gpu: no GPU figure is printed");
}

/* Zero draws divides nothing: the ratio is 0, and with no buffer at all it is a
 * dash rather than a division by zero. */
static void
case_zero_draws(void)
{
	struct rw_stats_line line;
	char buf[512];

	example_line(&line);
	line.draws = 0;
	rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, "0 draws") != NULL &&
	      strstr(buf, "| draws a buffer 0") != NULL,
	      "zero draws: the ratio prints 0, no division by zero");

	line.buffers = 0;
	line.draws = 0;
	rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, "0 buffers") != NULL &&
	      strstr(buf, "| draws a buffer -") != NULL,
	      "zero buffers: the ratio prints a dash, no division by zero");
}

/* The ratio: one decimal, truncated, the decimal dropped when it is .0. */
static void
case_ratio(void)
{
	struct rw_stats_line line;
	char buf[512];

	memset(&line, 0, sizeof(line));
	line.buffers = 2;
	line.draws = 3;
	rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, "| draws a buffer 1.5") != NULL,
	      "ratio: 3 draws over 2 buffers is 1.5");

	line.buffers = 3;
	line.draws = 6;
	rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, "| draws a buffer 2") != NULL &&
	      strstr(buf, "| draws a buffer 2.") == NULL,
	      "ratio: 6 draws over 3 buffers is 2, with no decimal");
}

/* Huge counters: the line is capped at RW_STATS_LINE_MAX characters, NUL-
 * terminated, and no figure comes out negative. */
static void
case_huge(void)
{
	struct rw_stats_line line;
	char buf[512];
	size_t n;

	example_line(&line);
	line.elapsed_ns = UINT64_MAX;
	line.buffers = UINT64_MAX;
	line.draws = UINT64_MAX;
	line.dispatches = UINT64_MAX;
	line.blits = UINT64_MAX;
	line.run_ns = UINT64_MAX;
	line.run_max_ns = UINT64_MAX;
	line.gpu.cl_calls = UINT64_MAX;
	line.gpu.cl_failed = UINT64_MAX;
	line.gpu.cl_ns = UINT64_MAX;
	line.gpu.csd_calls = UINT64_MAX;
	line.gpu.csd_failed = UINT64_MAX;
	line.gpu.csd_ns = UINT64_MAX;
	line.in_copies = UINT64_MAX;
	line.in_bytes = UINT64_MAX;
	line.in_ns = UINT64_MAX;
	line.out_copies = UINT64_MAX;
	line.out_bytes = UINT64_MAX;
	line.out_ns = UINT64_MAX;
	line.hash_calls = UINT64_MAX;
	line.hash_ns = UINT64_MAX;
	line.compiles = UINT64_MAX;
	line.compile_ns = UINT64_MAX;

	memset(buf, 'x', sizeof(buf));
	n = rw_stats_format(buf, sizeof(buf), &line);
	check(n <= RW_STATS_LINE_MAX, "huge: the line stays within 400 characters");
	check(n == strlen(buf) && buf[n] == '\0', "huge: the line is NUL-terminated");
	check(strchr(buf, '-') == NULL, "huge: no negative figure is printed");

	/* the ratio of two huge counts is still a count, not an undefined conversion */
	memset(&line, 0, sizeof(line));
	line.buffers = 1;
	line.draws = UINT64_MAX;
	n = rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, "| draws a buffer 18446744073709551615") != NULL,
	      "huge: a huge ratio prints as a count, not an undefined conversion");
}

/* A small buffer truncates safely: NUL-terminated inside it, and what fits is the
 * start of the full line. A zero-sized buffer is not written at all. */
static void
case_small_buffer(void)
{
	struct rw_stats_line line;
	char full[512];
	char small[32];
	char one[1];
	size_t n;

	example_line(&line);
	rw_stats_format(full, sizeof(full), &line);

	memset(small, 'x', sizeof(small));
	n = rw_stats_format(small, sizeof(small), &line);
	check(n < sizeof(small) && small[n] == '\0' && strlen(small) == n,
	      "small buffer: truncated and NUL-terminated inside it");
	check(strncmp(small, full, n) == 0,
	      "small buffer: what fits is the start of the full line");
	check(n == sizeof(small) - 1, "small buffer: it fills the buffer but not past it");

	one[0] = 'x';
	n = rw_stats_format(one, sizeof(one), &line);
	check(n == 0 && one[0] == '\0', "size 1: an empty line, NUL-terminated");

	memset(small, 'x', sizeof(small));
	n = rw_stats_format(small, 0, &line);
	check(n == 0 && small[0] == 'x', "size 0: the buffer is left alone");
}

/* Totals that went backwards -- a library reloaded, whose counters start again
 * from zero -- subtract to zero, never to a negative figure. */
static void
case_backwards(void)
{
	struct rwa_gpu_stats now, before, out;
	struct rw_stats_line line;
	char buf[512];

	memset(&now, 0, sizeof(now));
	memset(&before, 0, sizeof(before));
	memset(&out, 0xff, sizeof(out));
	before.cl_calls = 100;
	before.cl_failed = 3;
	before.cl_ns = 5000000000ull;
	before.csd_calls = 7;
	before.csd_failed = 1;
	before.csd_ns = 900000000ull;
	now.cl_calls = 4;       /* all of them smaller than before */
	now.cl_failed = 1;
	now.cl_ns = 1000ull;
	now.csd_calls = 2;
	now.csd_failed = 0;
	now.csd_ns = 5ull;

	rw_gpu_stats_sub(&out, &now, &before);
	check(out.cl_calls == 0 && out.cl_failed == 0 && out.cl_ns == 0 &&
	      out.csd_calls == 0 && out.csd_failed == 0 && out.csd_ns == 0,
	      "backwards: every field clamps at zero");

	/* and a line built from that delta prints no negative figure */
	example_line(&line);
	line.gpu = out;
	line.gpu_valid = true;
	rw_stats_format(buf, sizeof(buf), &line);
	check(strstr(buf, "| gpu 0 jobs 0 ms, 0 csd 0 ms, 0 failed |") != NULL,
	      "backwards: the line prints zeros, no negative figure");

	/* fields that did move forward still subtract exactly */
	now.cl_calls = 130;
	now.cl_ns = 5000000000ull + 42ull;
	now.csd_calls = 7;
	rw_gpu_stats_sub(&out, &now, &before);
	check(out.cl_calls == 30 && out.cl_ns == 42 && out.cl_failed == 0 &&
	      out.csd_calls == 0 && out.csd_ns == 0,
	      "backwards: the fields that moved forward subtract exactly");
}

/* The subtraction itself, on figures that all moved forward. */
static void
case_sub(void)
{
	struct rwa_gpu_stats now = { 10, 1, 100, 5, 2, 50 };
	struct rwa_gpu_stats before = { 4, 1, 40, 2, 0, 20 };
	struct rwa_gpu_stats out;

	rw_gpu_stats_sub(&out, &now, &before);
	check(out.cl_calls == 6 && out.cl_failed == 0 && out.cl_ns == 60 &&
	      out.csd_calls == 3 && out.csd_failed == 2 && out.csd_ns == 30,
	      "sub: each field is now minus before");
}

/* Accumulate, snapshot, and see the counters reset: the interval's figures are
 * what was added since the last snapshot, and the GPU's delta is against the
 * totals kept, not against zero. */
static void
case_accumulate(void)
{
	struct rw_stats s = { 0 };
	struct rw_stats_line line;
	struct rwa_gpu_stats now = { 96, 0, 402000000ull, 1, 0, 600000ull };
	struct rwa_gpu_stats now2 = { 100, 1, 402000000ull + 7000000ull, 1, 0, 600000ull };

	rw_stats_run(&s, 10, 1, 0, 50000000ull);
	rw_stats_run(&s, 5, 2, 1, 70000000ull);
	/* a shorter run does not lower the longest */
	rw_stats_run(&s, 0, 0, 0, 10000000ull);
	rw_stats_copy_in(&s, 1000, 2000);
	rw_stats_copy_out(&s, 3000, 4000);
	rw_stats_hash(&s, 5000);
	rw_stats_compile(&s, 6000);

	memset(&line, 0, sizeof(line));
	rw_stats_snapshot(&s, &line, &now);
	check(line.buffers == 3 && line.draws == 15 && line.dispatches == 3 &&
	      line.blits == 1,
	      "accumulate: the runs' buffers, draws, dispatches and blits");
	check(line.run_ns == 130000000ull && line.run_max_ns == 70000000ull,
	      "accumulate: the run time summed and the longest kept");
	check(line.in_copies == 1 && line.in_bytes == 1000 && line.in_ns == 2000 &&
	      line.out_copies == 1 && line.out_bytes == 3000 && line.out_ns == 4000,
	      "accumulate: the copies in and out, with their bytes and time");
	check(line.hash_calls == 1 && line.hash_ns == 5000 &&
	      line.compiles == 1 && line.compile_ns == 6000,
	      "accumulate: the hashes and the compiles");
	check(line.gpu_valid && line.gpu.cl_calls == 96 &&
	      line.gpu.cl_ns == 402000000ull && line.gpu.csd_calls == 1 &&
	      line.gpu.csd_ns == 600000ull,
	      "accumulate: the first GPU reading subtracts from zero");

	/* the snapshot reset every counter, and the next delta is against `now` */
	memset(&line, 0, sizeof(line));
	rw_stats_snapshot(&s, &line, &now2);
	check(line.buffers == 0 && line.draws == 0 && line.run_ns == 0 &&
	      line.run_max_ns == 0 && line.in_copies == 0 && line.hash_calls == 0 &&
	      line.compiles == 0,
	      "accumulate: the snapshot resets the counters");
	check(line.gpu_valid && line.gpu.cl_calls == 4 && line.gpu.cl_failed == 1 &&
	      line.gpu.cl_ns == 7000000ull && line.gpu.csd_calls == 0 &&
	      line.gpu.csd_ns == 0,
	      "accumulate: the next GPU delta is against the last reading");

	/* no GPU reading at all: the line will say "gpu -" */
	memset(&line, 0, sizeof(line));
	rw_stats_snapshot(&s, &line, NULL);
	check(!line.gpu_valid, "accumulate: no reading means no GPU figures");
}

/* Several threads hash and copy at once, as the plug-in's do: the counters are
 * atomic, so nothing is lost and no lock was needed. */
#define HAMMER_THREADS 4
#define HAMMER_ROUNDS 50000

static struct rw_stats hammer_stats;

static void *
hammer(void *arg)
{
	uintptr_t me = (uintptr_t)arg;

	for (unsigned i = 0; i < HAMMER_ROUNDS; i++) {
		rw_stats_copy_in(&hammer_stats, 1, 1);
		rw_stats_copy_out(&hammer_stats, 2, 2);
		rw_stats_hash(&hammer_stats, 3);
		rw_stats_run(&hammer_stats, me, 0, 0, me + 1);
	}
	return NULL;
}

static void
case_threads(void)
{
	pthread_t threads[HAMMER_THREADS];
	struct rw_stats_line line;
	uint64_t runs = (uint64_t)HAMMER_THREADS * HAMMER_ROUNDS;

	memset(&hammer_stats, 0, sizeof(hammer_stats));
	for (uintptr_t i = 0; i < (uintptr_t)HAMMER_THREADS; i++) {
		check(pthread_create(&threads[i], NULL, hammer, (void *)i) == 0,
		      "threads: a hammer thread starts");
	}
	for (int i = 0; i < HAMMER_THREADS; i++) {
		pthread_join(threads[i], NULL);
	}
	memset(&line, 0, sizeof(line));
	rw_stats_snapshot(&hammer_stats, &line, NULL);
	check(line.in_copies == runs && line.in_bytes == runs && line.in_ns == runs,
	      "threads: no copy-in is lost");
	check(line.out_copies == runs && line.out_bytes == 2 * runs &&
	      line.out_ns == 2 * runs,
	      "threads: no copy-out is lost");
	check(line.hash_calls == runs && line.hash_ns == 3 * runs,
	      "threads: no hash is lost");
	/* thread me draws me vertices a run and takes me+1 ns, so the totals are
	 * (0+1+2+3) and (1+2+3+4) times the rounds, and the longest is 4 */
	check(line.buffers == runs && line.draws == 6ull * HAMMER_ROUNDS &&
	      line.run_ns == 10ull * HAMMER_ROUNDS &&
	      line.run_max_ns == HAMMER_THREADS,
	      "threads: no run is lost and the longest survives the race");
}

int
main(void)
{
	case_example();
	case_no_gpu();
	case_zero_draws();
	case_ratio();
	case_huge();
	case_small_buffer();
	case_backwards();
	case_sub();
	case_accumulate();
	case_threads();

	printf("%u checks, %u failed\n", checks, failed);
	return failed == 0 ? 0 : 1;
}
