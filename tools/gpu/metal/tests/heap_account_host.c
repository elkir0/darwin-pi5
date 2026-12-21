/*
 * heap_account_host.c — host checks for tools/gpu/metal/heap_account.h, the accounting
 * behind this driver's MTLHeap (DtvMetalDevice.m, tools/gpu/metal/README.md).
 *
 * Compiled and run on the host under ASan and UBSan, so that what a heap refuses and what it
 * gives back is checked here rather than guessed at from a guest's log:
 *
 *   clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -fno-sanitize-recover=all -I.. heap_account_host.c -o heap_account_host && ./heap_account_host
 *
 * Prints one line per check and ends with "N checks, F failed", exit 1 on any failure.
 *
 * SPDX-License-Identifier: MIT
 */

#include "heap_account.h"

#include <stdio.h>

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

/* Every byte of the heap is either free or used, the free list is sorted, and no two free
 * ranges touch (coalesced). True after every paired take/give-back. */
static int
account_ok(const struct rw_heap_account *a)
{
	uint64_t sum = 0;

	for (size_t i = 0; i < a->free_count; i++) {
		if (a->free[i].length == 0) {
			return 0;
		}
		if (a->free[i].offset + a->free[i].length > a->size) {
			return 0;
		}
		if (i > 0 && a->free[i - 1].offset + a->free[i - 1].length >= a->free[i].offset) {
			return 0;
		}
		sum += a->free[i].length;
	}
	return sum + a->used == a->size;
}

static void
check_formulas(void)
{
	struct rw_heap_size_and_align r;

	r = rw_heap_buffer_size_and_align(0);
	check(r.size == 0 && r.align == 0, "buffer of 0 bytes is refused");
	r = rw_heap_buffer_size_and_align(1);
	check(r.size == 256 && r.align == 256, "buffer of 1 byte accounts 256 at align 256");
	r = rw_heap_buffer_size_and_align(256);
	check(r.size == 256, "buffer of 256 bytes accounts 256");
	r = rw_heap_buffer_size_and_align(257);
	check(r.size == 512, "buffer of 257 bytes accounts 512");
	r = rw_heap_buffer_size_and_align(UINT64_MAX);
	check(r.size == 0, "buffer too large to round is refused");

	r = rw_heap_texture_size_and_align(64, 64, 1, 1, 1, 1, 4);
	check(r.size == 16384 && r.align == 256, "64x64 RGBA8 texture accounts 16384");
	r = rw_heap_texture_size_and_align(64, 64, 1, 1, 1, 2, 4);
	check(r.size == 20480, "two mip levels account 16384 + 4096");
	r = rw_heap_texture_size_and_align(64, 64, 1, 1, 1, 7, 4);
	check(r.size == 22016, "seven mip levels account 21844 bytes rounded up to 22016");
	r = rw_heap_texture_size_and_align(64, 64, 1, 6, 1, 1, 4);
	check(r.size == 98304, "a cube accounts six faces");
	r = rw_heap_texture_size_and_align(64, 64, 1, 1, 4, 1, 4);
	check(r.size == 65536, "four samples account four times the texels");
	r = rw_heap_texture_size_and_align(64, 64, 1, 1, 1, 1, 0);
	check(r.size == 0, "a format with no bytes a texel is refused");
	r = rw_heap_texture_size_and_align(0, 64, 1, 1, 1, 1, 4);
	check(r.size == 0, "a zero width is refused");
	r = rw_heap_texture_size_and_align(64, 64, 1, 1, 1, 65, 4);
	check(r.size == 0, "more levels than a dimension has bits is refused");
	r = rw_heap_texture_size_and_align(UINT64_MAX, UINT64_MAX, 1, 1, 1, 1, 16);
	check(r.size == 0, "a texture too large to account is refused");
	r = rw_heap_texture_size_and_align(3, 1, 1, 1, 1, 1, 1);
	check(r.size == 256, "a small texture accounts one granularity");
}

static void
check_account(void)
{
	struct rw_heap_account a;
	uint64_t off = 0;

	rw_heap_account_init(&a, 4096);
	check(a.size == 4096 && a.used == 0, "a heap of 4096 starts empty");
	check(rw_heap_account_max_available(&a, 1) == 4096, "max available is the whole heap");
	check(rw_heap_account_max_available(&a, 256) == 4096, "max available at align 256");
	check(account_ok(&a), "a fresh heap satisfies the invariant");

	check(rw_heap_account_take(&a, 256, 256, &off) && off == 0, "first take lands at 0");
	check(rw_heap_account_take(&a, 256, 256, &off) && off == 256, "second take lands at 256");
	check(a.used == 512, "used accounts both takes");
	check(rw_heap_account_max_available(&a, 256) == 3584, "max available shrinks by what is used");
	check(account_ok(&a), "two takes satisfy the invariant");

	/* an alignment gap: the free range starts at 300, so a 256-aligned take lands at 512 */
	rw_heap_account_destroy(&a);
	rw_heap_account_init(&a, 4096);
	check(rw_heap_account_take(&a, 300, 256, &off) && off == 0, "unaligned size taken at 0");
	check(rw_heap_account_take(&a, 256, 256, &off) && off == 512, "take skips the alignment gap");
	check(a.used == 556, "used accounts the gap as taken space does not");
	check(rw_heap_account_max_available(&a, 256) == 3328, "max available skips the unusable gap");
	check(account_ok(&a), "the alignment gap satisfies the invariant");

	/* giving back coalesces both neighbours into one range */
	rw_heap_account_give_back(&a, 0, 300);
	rw_heap_account_give_back(&a, 512, 256);
	check(a.used == 0, "used returns to 0");
	check(a.free_count == 1 && a.free[0].offset == 0 && a.free[0].length == 4096,
	      "give-back coalesces the whole heap");
	check(rw_heap_account_max_available(&a, 256) == 4096, "max available is whole again");
	check(account_ok(&a), "coalescing satisfies the invariant");

	/* a freed range is reused before fresh space (first fit) */
	check(rw_heap_account_take(&a, 256, 256, &off) && off == 0, "take after coalesce lands at 0");
	rw_heap_account_give_back(&a, 0, 256);
	check(rw_heap_account_take(&a, 256, 256, &off) && off == 0, "the freed range is reused first");
	check(account_ok(&a), "reuse satisfies the invariant");

	/* refusals */
	check(!rw_heap_account_take(&a, 4097, 1, &off), "larger than the heap is refused");
	check(!rw_heap_account_take(&a, 0, 1, &off), "a zero length is refused");
	check(rw_heap_account_take(&a, 4096 - 256, 256, &off), "the rest of the heap fits");
	check(!rw_heap_account_take(&a, 256, 256, &off), "a full heap refuses");
	check(a.used == 4096, "used is the whole heap");
	check(rw_heap_account_max_available(&a, 256) == 0, "a full heap has nothing available");
	check(account_ok(&a), "a full heap satisfies the invariant");
	rw_heap_account_give_back(&a, off, 4096 - 256);
	rw_heap_account_give_back(&a, 0, 256);
	check(a.used == 0 && account_ok(&a), "giving everything back restores the heap");

	/* max available honours the alignment */
	check(rw_heap_account_take(&a, 256, 256, &off) && off == 0, "take at 0 for alignment checks");
	check(rw_heap_account_max_available(&a, 512) == 3584, "align 512 skips to 512");
	check(rw_heap_account_max_available(&a, 4096) == 0, "align 4096 finds no room above 256");
	check(rw_heap_account_max_available(&a, 0) == 3840, "align 0 means 1");
	rw_heap_account_give_back(&a, 0, 256);

	/* the size is rounded up to a page */
	rw_heap_account_destroy(&a);
	rw_heap_account_init(&a, 1000);
	check(a.size == 4096, "a heap of 1000 bytes is rounded up to a page");
	rw_heap_account_destroy(&a);
	rw_heap_account_init(&a, 4097);
	check(a.size == 8192, "a heap of 4097 bytes is rounded up to two pages");
	rw_heap_account_destroy(&a);
	rw_heap_account_init(&a, 0);
	check(a.size == 0 && !rw_heap_account_take(&a, 1, 1, &off), "a heap of 0 refuses everything");
	rw_heap_account_destroy(&a);
}

/*
 * A deterministic stress: pseudo-random takes and give-backs over a 64 KiB heap, checking the
 * invariant after every operation and that no two live allocations overlap. The seed is fixed,
 * so a failure repeats.
 */
static void
check_stress(void)
{
	struct rw_heap_account a;
	struct { uint64_t offset, length; int live; } live[64];
	uint64_t state = 0x123456789abcdef0ull;
	unsigned takes = 0, gives = 0, refusals = 0;

	rw_heap_account_init(&a, 65536);
	memset(live, 0, sizeof(live));
	int ok = 1;

	for (unsigned step = 0; step < 20000 && ok; step++) {
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		unsigned slot = (unsigned)(state >> 33) % 64;
		uint64_t length = ((state >> 16) & 0x3ff) + 1;

		length *= 256;   /* sizes are multiples of the granularity */
		if (live[slot].live) {
			rw_heap_account_give_back(&a, live[slot].offset, live[slot].length);
			live[slot].live = 0;
			gives++;
		} else {
			uint64_t off = 0;

			if (rw_heap_account_take(&a, length, 256, &off)) {
				live[slot].offset = off;
				live[slot].length = length;
				live[slot].live = 1;
				takes++;
			} else {
				refusals++;
			}
		}
		if (!account_ok(&a)) {
			ok = 0;
			break;
		}
		for (unsigned i = 0; i < 64 && ok; i++) {
			if (!live[i].live) {
				continue;
			}
			for (unsigned j = i + 1; j < 64; j++) {
				if (live[j].live &&
				    live[i].offset < live[j].offset + live[j].length &&
				    live[j].offset < live[i].offset + live[i].length) {
					ok = 0;
					break;
				}
			}
		}
	}
	check(ok, "stress: the invariant holds and no two live allocations overlap");
	check(takes > 100 && gives > 100 && refusals > 0,
	      "stress: takes, gives and refusals all happened");
	for (unsigned i = 0; i < 64; i++) {
		if (live[i].live) {
			rw_heap_account_give_back(&a, live[i].offset, live[i].length);
		}
	}
	check(a.used == 0 && account_ok(&a), "stress: giving everything back restores the heap");
	rw_heap_account_destroy(&a);
}

int
main(void)
{
	check_formulas();
	check_account();
	check_stress();
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
