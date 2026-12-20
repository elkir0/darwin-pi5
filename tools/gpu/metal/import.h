/*
 * import.h — the plug-in's IOSurface-import decisions (dtvgpu_import=1), pure C
 * so the host tests them (tests/import_host.c, tests/test_import.py) rather than
 * inferring them from a guest's log, the way stats.h and ctrace.h are tested.
 *
 * `static inline` rather than plain `static`, as stats.h: a caller that uses some
 * of these and not others must not be warned about the rest by -Wall -Wextra
 * -Werror.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RW_IMPORT_H
#define RW_IMPORT_H

#include <stdbool.h>
#include <stdint.h>

/* MTLTextureUsage bits, Metal's own values (MTLTextureUsage). */
#define RW_IMPORT_USAGE_SHADER_READ   1ull
#define RW_IMPORT_USAGE_SHADER_WRITE  2ull
#define RW_IMPORT_USAGE_RENDER_TARGET 4ull

/*
 * Whether a texture descriptor's usage lets its surface be IMPORTED rather than
 * copied: a render target, and nothing that samples. Mesa converts an imported,
 * linear texture again at every draw that samples it (its shadow texture), which
 * would eat the gain of the import, so a surface that is BOTH sampled and drawn
 * keeps today's copy. A usage with no render-target bit (unknown, shader-read
 * alone) is copied too.
 *
 * `mode` is dtvgpu_import's value. 2 imports every render target, the sampled ones included: WindowServer asks for
 * its own framebuffers with both bits (usage 5) and samples them only where a window blurs what is under it.
 */
static inline bool
rw_import_usage_allows(uint64_t usage, unsigned mode)
{
	if ((usage & RW_IMPORT_USAGE_RENDER_TARGET) == 0 || mode == 0) {
		return false;
	}
	return mode >= 2 || (usage & (RW_IMPORT_USAGE_SHADER_READ | RW_IMPORT_USAGE_SHADER_WRITE)) == 0;
}

/*
 * The end of a buffer that drew into an imported surface, as an order the host
 * can test. The pixels are complete FIRST -- the run has finished and the GPU
 * has left the surface -- and only then may the surface's seed move: the kext's
 * dtvPresent() skips a frame whose seeds and sampled pixels are unchanged, and
 * a seed moved before the pixels would tell it the frame is ready while it is
 * not. This is the same order today's copy keeps in -writeBackToSurface: the
 * pixels out, THEN the seed (its unlock).
 */
struct rw_import_end {
	bool pixels_done; /* a draw into the surface finished since the last seed move */
	bool seed_moved;  /* the seed moved for that draw */
};

/* A draw into the surface finished: the pixels are complete. This begins a new
 * cycle, in which the seed may move once. */
static inline void
rw_import_end_pixels(struct rw_import_end *e)
{
	e->pixels_done = true;
	e->seed_moved = false;
}

/* Whether the seed may move now: only once the pixels are complete, and once
 * per draw. */
static inline bool
rw_import_end_may_move_seed(const struct rw_import_end *e)
{
	return e->pixels_done && !e->seed_moved;
}

/* The seed moved (the lock/unlock pair ran). */
static inline void
rw_import_end_seed_moved(struct rw_import_end *e)
{
	e->seed_moved = true;
}

#endif /* RW_IMPORT_H */
