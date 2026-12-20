/*
 * Host test harness for tools/gpu/metal/import.h: the plug-in's IOSurface-import
 * decisions (dtvgpu_import=1) -- the usage gate (a render target and nothing that
 * samples is imported; everything else keeps today's copy) and the order of the
 * pixels and the seed at the end of a run (the pixels complete first, and only
 * then may the surface's seed move).
 *
 * Prints one line per check and last "N checks, F failed".
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>

#include "import.h"

static int g_checks = 0;
static int g_failed = 0;

static void
check(bool cond, const char *fmt, ...)
{
	va_list ap;

	g_checks++;
	if (cond) {
		printf("PASS: ");
	} else {
		g_failed++;
		printf("FAIL: ");
	}
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

static void
test_usage_gate(void)
{
	/* A render target and nothing that samples: imported. */
	check(rw_import_usage_allows(4, 1), "usage: a render target alone is imported");
	check(rw_import_usage_allows(4 | 8, 1),
	      "usage: a render target with a pixel-format view is imported");
	check(rw_import_usage_allows(4 | 16 | 32, 1),
	      "usage: a render target with blit bits is imported");
	/* Sampled as well as drawn: copied, as today. */
	check(!rw_import_usage_allows(4 | 1, 1),
	      "usage: a render target that is also shader-read is copied");
	check(!rw_import_usage_allows(4 | 2, 1),
	      "usage: a render target that is also shader-written is copied");
	check(!rw_import_usage_allows(4 | 1 | 2, 1),
	      "usage: a render target read and written is copied");
	/* No render-target bit: copied. */
	check(!rw_import_usage_allows(0, 1), "usage: unknown is copied");
	check(!rw_import_usage_allows(1, 1), "usage: shader read alone is copied");
	check(!rw_import_usage_allows(2, 1), "usage: shader write alone is copied");
	check(!rw_import_usage_allows(1 | 2, 1), "usage: read and write is copied");
	check(!rw_import_usage_allows(8, 1), "usage: a pixel-format view alone is copied");
	check(!rw_import_usage_allows(~4ull, 1),
	      "usage: every bit but render target is copied");
	/* dtvgpu_import=2: the render targets that are sampled too, and nothing else more. */
	check(rw_import_usage_allows(4 | 1, 2), "mode 2: a render target that is sampled is imported");
	check(rw_import_usage_allows(4, 2), "mode 2: and one that is not");
	check(!rw_import_usage_allows(1, 2), "mode 2: a surface that is only read is copied");
	check(!rw_import_usage_allows(0, 2), "mode 2: unknown is copied");
	check(!rw_import_usage_allows(4, 0), "mode 0: nothing is imported");
}

static void
test_seed_order(void)
{
	struct rw_import_end e = { false, false };

	/* The seed may not move before the pixels are complete: the bug this
	 * machine exists to refuse (a seed moved early tells dtvPresent() the
	 * frame is ready while it is not). */
	check(!rw_import_end_may_move_seed(&e),
	      "order: no seed move before the pixels are complete");
	/* The run finished: the pixels are complete, and the seed may move once. */
	rw_import_end_pixels(&e);
	check(rw_import_end_may_move_seed(&e),
	      "order: the seed may move once the pixels are complete");
	/* The lock/unlock pair ran: the seed moved, and not twice for one draw. */
	rw_import_end_seed_moved(&e);
	check(!rw_import_end_may_move_seed(&e),
	      "order: the seed does not move twice for one draw");
	/* The next draw into the surface begins a new cycle. */
	rw_import_end_pixels(&e);
	check(rw_import_end_may_move_seed(&e),
	      "order: the next draw opens a new cycle");
	rw_import_end_seed_moved(&e);
	check(!rw_import_end_may_move_seed(&e),
	      "order: and closes it again");
}

int
main(void)
{
	test_usage_gate();
	test_seed_order();

	printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed == 0 ? 0 : 1;
}
