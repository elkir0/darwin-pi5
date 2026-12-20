/*
 * stats.h — the counters behind boot-arg dtvmetal_stats=N: what a frame costs, in
 * one line per interval, and a second line beside it naming where the run's
 * processor time went (tools/gpu/metal/README.md).
 *
 * Pure C -- no Objective-C, nothing Darwin -- so that the host can test it
 * (tests/stats_host.c, tests/test_stats.py) rather than infer it from a guest's
 * log, the way ctrace.h is tested.
 *
 * `static inline` rather than plain `static`: a caller that uses some of these and
 * not others must not be warned about the rest by -Wall -Wextra -Werror, and both
 * of this tree's callers build with that.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RW_STATS_H
#define RW_STATS_H

#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "air_metal.h" /* struct rwa_gpu_stats, the GPU's totals */

/* The most a line ever holds, in characters without the terminating NUL. */
#define RW_STATS_LINE_MAX 400

/*
 * One interval's counters, and what accumulates them between two lines.
 *
 * Every counter is atomic and added with relaxed ordering: -dtvRunWork holds the
 * context lock, but several threads may hash or copy at once, and no lock is added
 * to a path that has none today. `gpu_last` is the GPU's totals as last read, kept
 * to be subtracted at the next line (rw_gpu_stats_sub); it is touched only where a
 * line is printed, which the caller serializes.
 */
struct rw_stats {
	_Atomic uint64_t buffers;     /* command buffers run */
	_Atomic uint64_t draws;
	_Atomic uint64_t dispatches;
	_Atomic uint64_t blits;
	_Atomic uint64_t run_ns;      /* the runs' time, summed */
	_Atomic uint64_t run_max_ns;  /* the longest single run */
	_Atomic uint64_t in_copies;   /* -copyFromSurface: copies that really happened */
	_Atomic uint64_t in_bytes;
	_Atomic uint64_t in_ns;
	_Atomic uint64_t out_copies;  /* -writeBackToSurface copies that really happened */
	_Atomic uint64_t out_bytes;
	_Atomic uint64_t out_ns;
	_Atomic uint64_t hash_calls;  /* rw_surface_hash() calls */
	_Atomic uint64_t hash_ns;
	_Atomic uint64_t compiles;    /* pipelines made */
	_Atomic uint64_t compile_ns;
	/* the second line's own counters (rw_stats_format2) */
	_Atomic uint64_t draw_ns;     /* inside MESA(render_draw, ...), summed */
	_Atomic uint64_t setup_ns;    /* a draw's item in the run, up to that call */
	_Atomic uint64_t finish_ns;   /* inside the rwa_finish at the end of a run */
	_Atomic uint64_t textures;    /* Mesa textures made (-newTextureWithDescriptor:) */
	_Atomic uint64_t textures_ns;
	_Atomic uint64_t away_ns;     /* one run's end to the next one's start, summed */
	_Atomic uint64_t away_max_ns; /* and the longest of those gaps */
	/* the second line's tail (dtvgpu_import=1) */
	_Atomic uint64_t imports;      /* surfaces imported (textures made over one) */
	_Atomic uint64_t import_draws; /* buffers that drew into an imported surface */
	struct rwa_gpu_stats gpu_last;
	/* the disk cache's totals as last read, kept to be subtracted at the next
	 * line like gpu_last (dtvmetal_cache=1) */
	uint64_t cache_hits_last, cache_misses_last;
};

/* One command buffer's run: its draws, dispatches and blits, and its time. */
static inline void
rw_stats_run(struct rw_stats *s, uint64_t draws, uint64_t dispatches, uint64_t blits,
	     uint64_t run_ns)
{
	uint64_t old_max = atomic_load_explicit(&s->run_max_ns, memory_order_relaxed);

	atomic_fetch_add_explicit(&s->buffers, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->draws, draws, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->dispatches, dispatches, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->blits, blits, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->run_ns, run_ns, memory_order_relaxed);
	/* the longest run: C11 has no fetch-max, so compare and swap */
	while (run_ns > old_max &&
	       !atomic_compare_exchange_weak_explicit(&s->run_max_ns, &old_max, run_ns,
						     memory_order_relaxed,
						     memory_order_relaxed)) {
	}
}

/* One copy into a texture from a surface (-copyFromSurface:). */
static inline void
rw_stats_copy_in(struct rw_stats *s, uint64_t bytes, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->in_copies, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->in_bytes, bytes, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->in_ns, ns, memory_order_relaxed);
}

/* One copy out of a texture to a surface or buffer (-writeBackToSurface). */
static inline void
rw_stats_copy_out(struct rw_stats *s, uint64_t bytes, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->out_copies, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->out_bytes, bytes, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->out_ns, ns, memory_order_relaxed);
}

/* One rw_surface_hash() call and its time. */
static inline void
rw_stats_hash(struct rw_stats *s, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->hash_calls, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->hash_ns, ns, memory_order_relaxed);
}

/* One pipeline made and its time. */
static inline void
rw_stats_compile(struct rw_stats *s, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->compiles, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->compile_ns, ns, memory_order_relaxed);
}

/* One draw's time inside MESA(render_draw, ...). */
static inline void
rw_stats_draw(struct rw_stats *s, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->draw_ns, ns, memory_order_relaxed);
}

/* The rest of one draw's work in the plug-in: from the start of its item in the
 * run to the render_draw call (it makes and refreshes textures, finds buffers). */
static inline void
rw_stats_setup(struct rw_stats *s, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->setup_ns, ns, memory_order_relaxed);
}

/* The time inside the rwa_finish at the end of a run. */
static inline void
rw_stats_finish(struct rw_stats *s, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->finish_ns, ns, memory_order_relaxed);
}

/* One Mesa texture made and its time. */
static inline void
rw_stats_texture(struct rw_stats *s, uint64_t ns)
{
	atomic_fetch_add_explicit(&s->textures, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->textures_ns, ns, memory_order_relaxed);
}

/* The time from one run's end to the next one's start, summed, and the longest. */
static inline void
rw_stats_away(struct rw_stats *s, uint64_t ns)
{
	uint64_t old_max = atomic_load_explicit(&s->away_max_ns, memory_order_relaxed);

	atomic_fetch_add_explicit(&s->away_ns, ns, memory_order_relaxed);
	/* the longest gap: C11 has no fetch-max, so compare and swap, as run_max_ns */
	while (ns > old_max &&
	       !atomic_compare_exchange_weak_explicit(&s->away_max_ns, &old_max, ns,
						     memory_order_relaxed,
						     memory_order_relaxed)) {
	}
}

/* One surface imported (a texture made over it, dtvgpu_import=1). */
static inline void
rw_stats_import(struct rw_stats *s)
{
	atomic_fetch_add_explicit(&s->imports, 1, memory_order_relaxed);
}

/* One buffer that drew into an imported surface. */
static inline void
rw_stats_import_draw(struct rw_stats *s)
{
	atomic_fetch_add_explicit(&s->import_draws, 1, memory_order_relaxed);
}

/*
 * out = now - before, field by field, each clamped at zero: a library reloaded
 * starts its totals again from zero, and no negative figure is ever printed.
 */
static inline void
rw_gpu_stats_sub(struct rwa_gpu_stats *out, const struct rwa_gpu_stats *now,
		 const struct rwa_gpu_stats *before)
{
	out->cl_calls = now->cl_calls >= before->cl_calls ? now->cl_calls - before->cl_calls : 0;
	out->cl_failed = now->cl_failed >= before->cl_failed ?
				 now->cl_failed - before->cl_failed :
				 0;
	out->cl_ns = now->cl_ns >= before->cl_ns ? now->cl_ns - before->cl_ns : 0;
	out->csd_calls = now->csd_calls >= before->csd_calls ?
				 now->csd_calls - before->csd_calls :
				 0;
	out->csd_failed = now->csd_failed >= before->csd_failed ?
				  now->csd_failed - before->csd_failed :
				  0;
	out->csd_ns = now->csd_ns >= before->csd_ns ? now->csd_ns - before->csd_ns : 0;
	out->bo_new_calls = now->bo_new_calls >= before->bo_new_calls ?
			    now->bo_new_calls - before->bo_new_calls :
			    0;
	out->bo_new_bytes = now->bo_new_bytes >= before->bo_new_bytes ?
			    now->bo_new_bytes - before->bo_new_bytes :
			    0;
	out->bo_new_ns = now->bo_new_ns >= before->bo_new_ns ? now->bo_new_ns - before->bo_new_ns : 0;
	out->bo_mapped_calls = now->bo_mapped_calls >= before->bo_mapped_calls ?
			       now->bo_mapped_calls - before->bo_mapped_calls :
			       0;
	out->bo_mapped_ns = now->bo_mapped_ns >= before->bo_mapped_ns ?
			    now->bo_mapped_ns - before->bo_mapped_ns :
			    0;
	out->bo_closed_calls = now->bo_closed_calls >= before->bo_closed_calls ?
			       now->bo_closed_calls - before->bo_closed_calls :
			       0;
	out->bo_closed_ns = now->bo_closed_ns >= before->bo_closed_ns ?
			    now->bo_closed_ns - before->bo_closed_ns :
			    0;
	out->other_calls = now->other_calls >= before->other_calls ?
			   now->other_calls - before->other_calls :
			   0;
	out->other_ns = now->other_ns >= before->other_ns ? now->other_ns - before->other_ns : 0;
	out->variants = now->variants >= before->variants ? now->variants - before->variants : 0;
	out->variants_ns = now->variants_ns >= before->variants_ns ?
			   now->variants_ns - before->variants_ns :
			   0;
}

/* One interval's figures, plain: what a line is formatted from. */
struct rw_stats_line {
	uint64_t elapsed_ns;   /* the real time since the last line */
	uint64_t buffers, draws, dispatches, blits;
	uint64_t run_ns, run_max_ns;
	uint64_t in_copies, in_bytes, in_ns;
	uint64_t out_copies, out_bytes, out_ns;
	uint64_t hash_calls, hash_ns;
	uint64_t compiles, compile_ns;
	uint64_t draw_ns, setup_ns, finish_ns;   /* the second line's own counters */
	uint64_t textures, textures_ns;
	uint64_t away_ns, away_max_ns;
	uint64_t imports, import_draws;          /* the second line's tail */
	struct rwa_gpu_stats gpu;   /* the interval's GPU delta */
	bool gpu_valid;             /* false: no GPU figures, the line says "gpu -" */
	uint64_t cache_hits, cache_misses;   /* the interval's disk-cache delta */
	bool cache_valid;           /* false: no rwa_shader_cache_stats, "cache -" */
};

/* The disk cache's totals as just read through rwa_shader_cache_stats (air_metal.h),
 * or NULL when the library is too old to have the function: the second line then
 * says "cache -", as it says "gpu -" without rwa_gpu_stats. */
struct rw_cache_stats {
	uint64_t hits, misses;
};

/*
 * Load every counter and reset it to zero, each in one atomic exchange, and take
 * the GPU's delta against the totals kept in `s`. `now` is the GPU's totals as
 * just read, or NULL when there are none (a library too old to have rwa_gpu_stats,
 * or a screen with no V3D): the line then says "gpu -". The first reading is
 * subtracted from zero, so the first line's GPU figures are the totals since the
 * process started. `cache` is the disk cache's totals as just read, or NULL when
 * there are none (a library too old to have rwa_shader_cache_stats): the second
 * line then says "cache -". Deltas clamp at zero, so a reloaded library whose
 * counters start again never prints a negative figure.
 */
static inline void
rw_stats_snapshot(struct rw_stats *s, struct rw_stats_line *out,
		  const struct rwa_gpu_stats *now, const struct rw_cache_stats *cache)
{
	out->buffers = atomic_exchange_explicit(&s->buffers, 0, memory_order_relaxed);
	out->draws = atomic_exchange_explicit(&s->draws, 0, memory_order_relaxed);
	out->dispatches = atomic_exchange_explicit(&s->dispatches, 0, memory_order_relaxed);
	out->blits = atomic_exchange_explicit(&s->blits, 0, memory_order_relaxed);
	out->run_ns = atomic_exchange_explicit(&s->run_ns, 0, memory_order_relaxed);
	out->run_max_ns = atomic_exchange_explicit(&s->run_max_ns, 0, memory_order_relaxed);
	out->in_copies = atomic_exchange_explicit(&s->in_copies, 0, memory_order_relaxed);
	out->in_bytes = atomic_exchange_explicit(&s->in_bytes, 0, memory_order_relaxed);
	out->in_ns = atomic_exchange_explicit(&s->in_ns, 0, memory_order_relaxed);
	out->out_copies = atomic_exchange_explicit(&s->out_copies, 0, memory_order_relaxed);
	out->out_bytes = atomic_exchange_explicit(&s->out_bytes, 0, memory_order_relaxed);
	out->out_ns = atomic_exchange_explicit(&s->out_ns, 0, memory_order_relaxed);
	out->hash_calls = atomic_exchange_explicit(&s->hash_calls, 0, memory_order_relaxed);
	out->hash_ns = atomic_exchange_explicit(&s->hash_ns, 0, memory_order_relaxed);
	out->compiles = atomic_exchange_explicit(&s->compiles, 0, memory_order_relaxed);
	out->compile_ns = atomic_exchange_explicit(&s->compile_ns, 0, memory_order_relaxed);
	out->draw_ns = atomic_exchange_explicit(&s->draw_ns, 0, memory_order_relaxed);
	out->setup_ns = atomic_exchange_explicit(&s->setup_ns, 0, memory_order_relaxed);
	out->finish_ns = atomic_exchange_explicit(&s->finish_ns, 0, memory_order_relaxed);
	out->textures = atomic_exchange_explicit(&s->textures, 0, memory_order_relaxed);
	out->textures_ns = atomic_exchange_explicit(&s->textures_ns, 0, memory_order_relaxed);
	out->away_ns = atomic_exchange_explicit(&s->away_ns, 0, memory_order_relaxed);
	out->away_max_ns = atomic_exchange_explicit(&s->away_max_ns, 0, memory_order_relaxed);
	out->imports = atomic_exchange_explicit(&s->imports, 0, memory_order_relaxed);
	out->import_draws = atomic_exchange_explicit(&s->import_draws, 0, memory_order_relaxed);
	if (now != NULL) {
		rw_gpu_stats_sub(&out->gpu, now, &s->gpu_last);
		s->gpu_last = *now;
		out->gpu_valid = true;
	} else {
		memset(&out->gpu, 0, sizeof(out->gpu));
		out->gpu_valid = false;
	}
	if (cache != NULL) {
		out->cache_hits = cache->hits >= s->cache_hits_last ?
				  cache->hits - s->cache_hits_last : 0;
		out->cache_misses = cache->misses >= s->cache_misses_last ?
				    cache->misses - s->cache_misses_last : 0;
		s->cache_hits_last = cache->hits;
		s->cache_misses_last = cache->misses;
		out->cache_valid = true;
	} else {
		out->cache_hits = 0;
		out->cache_misses = 0;
		out->cache_valid = false;
	}
}

/* --- The line ---------------------------------------------------------------- */

/*
 * A bounded writer: appends stop at the buffer's end (capped at RW_STATS_LINE_MAX
 * characters), what is written stays NUL-terminated, and nothing past it is
 * touched -- a line that does not fit is truncated, never overrun.
 */
struct rw_stats_buf {
	char *p;
	size_t cap;   /* bytes available, at most RW_STATS_LINE_MAX + 1 */
	size_t len;   /* characters written so far */
};

static inline void
rw_stats_putn(struct rw_stats_buf *b, const char *s, size_t n)
{
	size_t room;

	if (b->len >= b->cap - 1) {
		return;
	}
	room = b->cap - 1 - b->len;
	if (n > room) {
		n = room;
	}
	memcpy(b->p + b->len, s, n);
	b->len += n;
	b->p[b->len] = '\0';
}

static inline void
rw_stats_puts(struct rw_stats_buf *b, const char *s)
{
	rw_stats_putn(b, s, strlen(s));
}

static inline void
rw_stats_put_u64(struct rw_stats_buf *b, uint64_t v)
{
	char tmp[24];

	snprintf(tmp, sizeof(tmp), "%" PRIu64, v);
	rw_stats_puts(b, tmp);
}

/*
 * A count in millions -- milliseconds of nanoseconds, MB (1,000,000 bytes) of
 * bytes -- truncated to one decimal, the decimal dropped when it is .0: 613 ms
 * prints "613", 0.6 ms prints "0.6", 41.2 MB prints "41.2".
 */
static inline void
rw_stats_put_millions(struct rw_stats_buf *b, uint64_t value)
{
	uint64_t whole = value / 1000000ull;
	unsigned tenth = (unsigned)((value / 100000ull) % 10ull);

	rw_stats_put_u64(b, whole);
	if (tenth != 0) {
		char tmp[8];

		snprintf(tmp, sizeof(tmp), ".%u", tenth);
		rw_stats_puts(b, tmp);
	}
}

/*
 * Format ONE line into `buf`, at most RW_STATS_LINE_MAX characters and always
 * NUL-terminated when `size` > 0; a smaller buffer truncates safely. Returns the
 * number of characters written, without the NUL. The shape, all on one line:
 *
 *   stats 1.00 s: 14 buffers 212 draws 3 dispatches 1 blits | run 613 ms max 71 |
 *   gpu 96 jobs 402 ms, 1 csd 0.6 ms, 0 failed | in 12 copies 41.2 MB 88 ms |
 *   out 14 copies 110.9 MB 190 ms | hash 41 in 22 ms | compile 2 in 310 ms |
 *   draws a buffer 15.1
 *
 * "gpu -" when there are no GPU figures; "draws a buffer -" when no buffer ran.
 */
static inline size_t
rw_stats_format(char *buf, size_t size, const struct rw_stats_line *line)
{
	struct rw_stats_buf b;
	uint64_t sec_whole, sec_hundredths, failed;

	if (buf == NULL || size == 0 || line == NULL) {
		return 0;
	}
	b.p = buf;
	b.cap = size > RW_STATS_LINE_MAX + 1 ? RW_STATS_LINE_MAX + 1 : size;
	b.len = 0;
	buf[0] = '\0';

	sec_whole = line->elapsed_ns / 1000000000ull;
	sec_hundredths = (line->elapsed_ns / 10000000ull) % 100ull;
	rw_stats_puts(&b, "stats ");
	rw_stats_put_u64(&b, sec_whole);
	{
		char tmp[8];

		snprintf(tmp, sizeof(tmp), ".%02" PRIu64, sec_hundredths);
		rw_stats_puts(&b, tmp);
	}
	rw_stats_puts(&b, " s: ");
	rw_stats_put_u64(&b, line->buffers);
	rw_stats_puts(&b, " buffers ");
	rw_stats_put_u64(&b, line->draws);
	rw_stats_puts(&b, " draws ");
	rw_stats_put_u64(&b, line->dispatches);
	rw_stats_puts(&b, " dispatches ");
	rw_stats_put_u64(&b, line->blits);
	rw_stats_puts(&b, " blits | run ");
	rw_stats_put_millions(&b, line->run_ns);
	rw_stats_puts(&b, " ms max ");
	rw_stats_put_millions(&b, line->run_max_ns);
	rw_stats_puts(&b, " | gpu ");
	if (line->gpu_valid) {
		failed = line->gpu.cl_failed + line->gpu.csd_failed;
		rw_stats_put_u64(&b, line->gpu.cl_calls);
		rw_stats_puts(&b, " jobs ");
		rw_stats_put_millions(&b, line->gpu.cl_ns);
		rw_stats_puts(&b, " ms, ");
		rw_stats_put_u64(&b, line->gpu.csd_calls);
		rw_stats_puts(&b, " csd ");
		rw_stats_put_millions(&b, line->gpu.csd_ns);
		rw_stats_puts(&b, " ms, ");
		rw_stats_put_u64(&b, failed);
		rw_stats_puts(&b, " failed");
	} else {
		rw_stats_puts(&b, "-");
	}
	rw_stats_puts(&b, " | in ");
	rw_stats_put_u64(&b, line->in_copies);
	rw_stats_puts(&b, " copies ");
	rw_stats_put_millions(&b, line->in_bytes);
	rw_stats_puts(&b, " MB ");
	rw_stats_put_millions(&b, line->in_ns);
	rw_stats_puts(&b, " ms | out ");
	rw_stats_put_u64(&b, line->out_copies);
	rw_stats_puts(&b, " copies ");
	rw_stats_put_millions(&b, line->out_bytes);
	rw_stats_puts(&b, " MB ");
	rw_stats_put_millions(&b, line->out_ns);
	rw_stats_puts(&b, " ms | hash ");
	rw_stats_put_u64(&b, line->hash_calls);
	rw_stats_puts(&b, " in ");
	rw_stats_put_millions(&b, line->hash_ns);
	rw_stats_puts(&b, " ms | compile ");
	rw_stats_put_u64(&b, line->compiles);
	rw_stats_puts(&b, " in ");
	rw_stats_put_millions(&b, line->compile_ns);
	rw_stats_puts(&b, " ms | draws a buffer ");
	if (line->buffers == 0) {
		rw_stats_puts(&b, "-");
	} else {
		/* one decimal, truncated; guarded because converting a double out
		 * of uint64_t's range is undefined, and a huge count must still
		 * print as a count */
		double ratio = (double)line->draws / (double)line->buffers;

		if (!(ratio < 18446744073709551616.0)) {   /* 2^64, or NaN */
			rw_stats_put_u64(&b, UINT64_MAX);
		} else {
			uint64_t whole = (uint64_t)ratio;
			double frac = ratio - (double)whole;
			unsigned tenth;

			if (frac < 0.0) {
				frac = 0.0;
			}
			tenth = (unsigned)(frac * 10.0);
			if (tenth > 9) {
				tenth = 9;
			}
			rw_stats_put_u64(&b, whole);
			if (tenth != 0) {
				char tmp[8];

				snprintf(tmp, sizeof(tmp), ".%u", tenth);
				rw_stats_puts(&b, tmp);
			}
		}
	}
	buf[b.len] = '\0';
	return b.len;
}

/*
 * Format the SECOND line into `buf`, printed right after the first; the first
 * line does not change. Same bounds as rw_stats_format: at most
 * RW_STATS_LINE_MAX characters, always NUL-terminated when `size` > 0, a smaller
 * buffer truncates safely. Returns the number of characters written, without the
 * NUL. The shape, all on one line:
 *
 *   stats+ draw 45 ms setup 20.1 ms finish 3 ms | textures 4 in 18.2 ms |
 *   away 900 ms max 120 | bo 12 new 33.1 MB 41 ms, 12 mapped 3 ms, 9 closed
 *   1.2 ms, other 120 in 0.8 ms | variants 2 in 70.1 ms | import 3 draws 2 |
 *   cache 5 hits 2 misses
 *
 * `draw` is the time inside MESA(render_draw, ...), `setup` the rest of a draw's
 * work in the plug-in (from the start of its item in the run to that call), and
 * `finish` the time inside the rwa_finish at the end of a run; the GPU's time is
 * inside one of those two, whichever submitted the job. `textures` are the Mesa
 * textures made and their time -- part of `setup` when made there, outside a run
 * otherwise. `away` is the time from one run's end to the next one's start,
 * summed, and the longest. `bo` are dtvdrm's kernel-call totals (created, with
 * their bytes; mapped; closed; every other call together) and `variants` the
 * config variants the library compiled inside a draw -- both "-" when there are
 * no GPU figures, as the first line's "gpu -". The tail `import N draws M` counts
 * the surfaces imported (dtvgpu_import=1: textures made over one) and the buffers
 * that drew into one. The last tail, `cache N hits M misses`, is the disk cache's
 * delta for the interval (dtvmetal_cache=1: shaders the disk gave and shaders
 * compiled because it had none), and "cache -" when the library has no
 * rwa_shader_cache_stats to ask.
 */
static inline size_t
rw_stats_format2(char *buf, size_t size, const struct rw_stats_line *line)
{
	struct rw_stats_buf b;

	if (buf == NULL || size == 0 || line == NULL) {
		return 0;
	}
	b.p = buf;
	b.cap = size > RW_STATS_LINE_MAX + 1 ? RW_STATS_LINE_MAX + 1 : size;
	b.len = 0;
	buf[0] = '\0';

	rw_stats_puts(&b, "stats+ draw ");
	rw_stats_put_millions(&b, line->draw_ns);
	rw_stats_puts(&b, " ms setup ");
	rw_stats_put_millions(&b, line->setup_ns);
	rw_stats_puts(&b, " ms finish ");
	rw_stats_put_millions(&b, line->finish_ns);
	rw_stats_puts(&b, " ms | textures ");
	rw_stats_put_u64(&b, line->textures);
	rw_stats_puts(&b, " in ");
	rw_stats_put_millions(&b, line->textures_ns);
	rw_stats_puts(&b, " ms | away ");
	rw_stats_put_millions(&b, line->away_ns);
	rw_stats_puts(&b, " ms max ");
	rw_stats_put_millions(&b, line->away_max_ns);
	if (line->gpu_valid) {
		rw_stats_puts(&b, " | bo ");
		rw_stats_put_u64(&b, line->gpu.bo_new_calls);
		rw_stats_puts(&b, " new ");
		rw_stats_put_millions(&b, line->gpu.bo_new_bytes);
		rw_stats_puts(&b, " MB ");
		rw_stats_put_millions(&b, line->gpu.bo_new_ns);
		rw_stats_puts(&b, " ms, ");
		rw_stats_put_u64(&b, line->gpu.bo_mapped_calls);
		rw_stats_puts(&b, " mapped ");
		rw_stats_put_millions(&b, line->gpu.bo_mapped_ns);
		rw_stats_puts(&b, " ms, ");
		rw_stats_put_u64(&b, line->gpu.bo_closed_calls);
		rw_stats_puts(&b, " closed ");
		rw_stats_put_millions(&b, line->gpu.bo_closed_ns);
		rw_stats_puts(&b, " ms, other ");
		rw_stats_put_u64(&b, line->gpu.other_calls);
		rw_stats_puts(&b, " in ");
		rw_stats_put_millions(&b, line->gpu.other_ns);
		rw_stats_puts(&b, " ms | variants ");
		rw_stats_put_u64(&b, line->gpu.variants);
		rw_stats_puts(&b, " in ");
		rw_stats_put_millions(&b, line->gpu.variants_ns);
		rw_stats_puts(&b, " ms");
	} else {
		rw_stats_puts(&b, " | bo - | variants -");
	}
	rw_stats_puts(&b, " | import ");
	rw_stats_put_u64(&b, line->imports);
	rw_stats_puts(&b, " draws ");
	rw_stats_put_u64(&b, line->import_draws);
	if (line->cache_valid) {
		rw_stats_puts(&b, " | cache ");
		rw_stats_put_u64(&b, line->cache_hits);
		rw_stats_puts(&b, " hits ");
		rw_stats_put_u64(&b, line->cache_misses);
		rw_stats_puts(&b, " misses");
	} else {
		rw_stats_puts(&b, " | cache -");
	}
	buf[b.len] = '\0';
	return b.len;
}

#endif /* RW_STATS_H */
