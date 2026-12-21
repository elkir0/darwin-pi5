/*
 * heap_account.h — the accounting of an MTLHeap of this driver, pure C.
 *
 * A heap here is NOT one big allocation suballocated: every resource made from it is an
 * ordinary buffer or texture of the device (its own Mesa allocation), and the heap accounts
 * sizes against the descriptor's size so that Metal's contract holds -- an allocation that
 * does not fit what is left is refused, and the space comes back when the resource is
 * released. The offsets handed out are bookkeeping in that accounting space, not addresses
 * in a shared mapping, which is why nothing here ever aliases anything.
 *
 * Pure C on purpose, like ctrace.h, so that the arithmetic is checked on the host
 * (heap_account_host.c, under ASan and UBSan) rather than only on a guest. It lives under
 * tests/ because the change that brought it is scoped to that directory and
 * DtvMetalDevice.m, which includes it as "heap_account.h".
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTVMETAL_HEAP_ACCOUNT_H
#define DTVMETAL_HEAP_ACCOUNT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * The granularity of the accounting: every size a resource occupies is a multiple of it and
 * every offset is aligned to it. It is a bookkeeping choice and not a hardware fact -- no
 * mapping is shared, so no hardware alignment exists to honour -- and the device's
 * -heapBufferSizeAndAlignWithLength: and -heapTextureSizeAndAlignWithDescriptor: answer it,
 * so an application sizes its heap with the same numbers the heap accounts with.
 */
#define RW_HEAP_GRANULARITY 256ull

/* A heap's size is rounded up to this, as MTLHeapDescriptor's own contract allows ("The size
 * may be rounded up to GPU page granularity"). */
#define RW_HEAP_PAGE 4096ull

struct rw_heap_size_and_align {
	uint64_t size;
	uint64_t align;
};

struct rw_heap_range {
	uint64_t offset;
	uint64_t length;
};

struct rw_heap_account {
	uint64_t size;			/* the whole heap, page-rounded */
	uint64_t used;			/* what live resources hold */
	struct rw_heap_range *free;	/* sorted by offset, coalesced: no two touch */
	size_t free_count;
	size_t free_room;
};

/* Round up to `align`, saturating: a value too close to UINT64_MAX answers UINT64_MAX, which
 * no range reaches, so nothing fits there rather than something wrapping round. */
static inline uint64_t
rw_heap_round_up(uint64_t v, uint64_t align)
{
	if (align <= 1) {
		return v;
	}
	if (v > UINT64_MAX - (align - 1)) {
		return UINT64_MAX;
	}
	return ((v + align - 1) / align) * align;
}

/*
 * The bytes a buffer of `length` occupies in the accounting. {0,0} -- refused -- for a zero
 * length and for one too large to round without wrapping; the device's buffer entry point
 * refuses both anyway, and the heap refuses them by name before reaching it.
 */
static inline struct rw_heap_size_and_align
rw_heap_buffer_size_and_align(uint64_t length)
{
	struct rw_heap_size_and_align r = { 0, 0 };

	if (length == 0 || length > UINT64_MAX - (RW_HEAP_GRANULARITY - 1)) {
		return r;
	}
	r.size = rw_heap_round_up(length, RW_HEAP_GRANULARITY);
	r.align = RW_HEAP_GRANULARITY;
	return r;
}

/*
 * The bytes a texture occupies: every mip level's texels -- each level half the previous
 * one's width, height and depth, and never below one texel -- times the slices (a cube's six
 * faces are in `slices` already), the samples and the bytes a texel. {0,0} -- refused -- when
 * the format has no bytes a texel (the caller passes ctrace.h's answer, 0 for a format it does
 * not decode), when any dimension is zero, when there are more levels than a dimension has
 * bits, and when the total would wrap.
 */
static inline struct rw_heap_size_and_align
rw_heap_texture_size_and_align(uint64_t width, uint64_t height, uint64_t depth,
			       uint64_t slices, uint64_t samples, uint64_t levels,
			       uint64_t bytes_per_texel)
{
	struct rw_heap_size_and_align r = { 0, 0 };
	uint64_t total = 0;

	if (bytes_per_texel == 0 || width == 0 || height == 0 || depth == 0 || slices == 0 ||
	    samples == 0 || levels == 0 || levels > 64) {
		return r;
	}
	for (uint64_t level = 0; level < levels; level++) {
		uint64_t w = level < 64 ? width >> level : 0;
		uint64_t h = level < 64 ? height >> level : 0;
		uint64_t d = level < 64 ? depth >> level : 0;
		uint64_t texels;

		if (w == 0) {
			w = 1;
		}
		if (h == 0) {
			h = 1;
		}
		if (d == 0) {
			d = 1;
		}
		if (__builtin_mul_overflow(w, h, &texels) ||
		    __builtin_mul_overflow(texels, d, &texels) ||
		    __builtin_mul_overflow(texels, slices, &texels) ||
		    __builtin_mul_overflow(texels, samples, &texels) ||
		    __builtin_mul_overflow(texels, bytes_per_texel, &texels) ||
		    __builtin_add_overflow(total, texels, &total)) {
			return r;
		}
	}
	if (total == 0 || total > UINT64_MAX - (RW_HEAP_GRANULARITY - 1)) {
		return r;
	}
	r.size = rw_heap_round_up(total, RW_HEAP_GRANULARITY);
	r.align = RW_HEAP_GRANULARITY;
	return r;
}

static inline bool
rw_heap_account_grow(struct rw_heap_account *a)
{
	size_t room = a->free_room == 0 ? 4 : a->free_room * 2;
	void *p = realloc(a->free, room * sizeof(*a->free));

	if (p == NULL) {
		return false;
	}
	a->free = p;
	a->free_room = room;
	return true;
}

static inline void
rw_heap_account_init(struct rw_heap_account *a, uint64_t size)
{
	memset(a, 0, sizeof(*a));
	if (size > UINT64_MAX - (RW_HEAP_PAGE - 1)) {
		size = UINT64_MAX - (RW_HEAP_PAGE - 1);
	}
	a->size = rw_heap_round_up(size, RW_HEAP_PAGE);
	if (a->size != 0 && rw_heap_account_grow(a)) {
		a->free[0] = (struct rw_heap_range){ 0, a->size };
		a->free_count = 1;
	}
}

static inline void
rw_heap_account_destroy(struct rw_heap_account *a)
{
	free(a->free);
	a->free = NULL;
	a->free_count = 0;
	a->free_room = 0;
}

/*
 * Carve `length` bytes out of the first free range that holds them at `align` (0 means 1):
 * first fit, so the lowest offset wins and a released range is reused before fresh space at
 * the end. Answers false -- the caller refuses the allocation, as Metal does -- when nothing
 * left fits. The list stays sorted and coalesced because carving only shrinks or splits one
 * range, and the two parts never touch each other or a neighbour.
 */
static inline bool
rw_heap_account_take(struct rw_heap_account *a, uint64_t length, uint64_t align, uint64_t *offset)
{
	if (length == 0 || length > a->size) {
		return false;
	}
	if (align == 0) {
		align = 1;
	}
	for (size_t i = 0; i < a->free_count; i++) {
		uint64_t start = rw_heap_round_up(a->free[i].offset, align);
		uint64_t end = a->free[i].offset + a->free[i].length;
		uint64_t left, right;

		if (start >= end || length > end - start) {
			continue;
		}
		left = start - a->free[i].offset;
		right = end - (start + length);
		if (left != 0 && right != 0 && a->free_count == a->free_room &&
		    !rw_heap_account_grow(a)) {
			return false;   /* cannot split without a slot: refuse rather than corrupt */
		}
		if (left != 0 && right != 0) {
			memmove(a->free + i + 2, a->free + i + 1,
				(a->free_count - i - 1) * sizeof(*a->free));
			a->free[i].length = left;
			a->free[i + 1] = (struct rw_heap_range){ start + length, right };
			a->free_count++;
		} else if (left != 0) {
			a->free[i].length = left;
		} else if (right != 0) {
			a->free[i] = (struct rw_heap_range){ start + length, right };
		} else {
			memmove(a->free + i, a->free + i + 1,
				(a->free_count - i - 1) * sizeof(*a->free));
			a->free_count--;
		}
		a->used += length;
		*offset = start;
		return true;
	}
	return false;
}

/*
 * Give a taken range back: insert it and merge with whatever it touches or overlaps, so the
 * list stays sorted and coalesced. A range given back twice merges into the free space it
 * already is rather than corrupting the list, and `used` is clamped at zero -- a caller that
 * pairs every take with exactly one give-back (the resource's -dealloc does) never reaches
 * either path.
 */
static inline void
rw_heap_account_give_back(struct rw_heap_account *a, uint64_t offset, uint64_t length)
{
	size_t i = 0;

	if (length == 0) {
		return;
	}
	while (i < a->free_count && a->free[i].offset < offset) {
		i++;
	}
	if (a->free_count == a->free_room && !rw_heap_account_grow(a)) {
		return;   /* the space is leaked rather than the list corrupted */
	}
	memmove(a->free + i + 1, a->free + i, (a->free_count - i) * sizeof(*a->free));
	a->free[i] = (struct rw_heap_range){ offset, length };
	a->free_count++;
	while (i + 1 < a->free_count &&
	       a->free[i].offset + a->free[i].length >= a->free[i + 1].offset) {
		uint64_t end = a->free[i].offset + a->free[i].length;
		uint64_t next_end = a->free[i + 1].offset + a->free[i + 1].length;

		a->free[i].length = (next_end > end ? next_end : end) - a->free[i].offset;
		memmove(a->free + i + 1, a->free + i + 2,
			(a->free_count - i - 2) * sizeof(*a->free));
		a->free_count--;
	}
	if (i > 0 && a->free[i - 1].offset + a->free[i - 1].length >= a->free[i].offset) {
		uint64_t end = a->free[i].offset + a->free[i].length;
		uint64_t prev_end = a->free[i - 1].offset + a->free[i - 1].length;

		a->free[i - 1].length = (end > prev_end ? end : prev_end) - a->free[i - 1].offset;
		memmove(a->free + i, a->free + i + 1, (a->free_count - i - 1) * sizeof(*a->free));
		a->free_count--;
	}
	a->used = a->used >= length ? a->used - length : 0;
}

/*
 * The largest size that would be taken at `align` today: the best free range's room above its
 * first aligned offset, rounded DOWN to the granularity, because every size this driver
 * accounts is a multiple of it -- so the answer is a size that actually fits, not a byte count
 * that overruns by the rounding.
 */
static inline uint64_t
rw_heap_account_max_available(const struct rw_heap_account *a, uint64_t align)
{
	uint64_t best = 0;

	if (align == 0) {
		align = 1;
	}
	for (size_t i = 0; i < a->free_count; i++) {
		uint64_t start = rw_heap_round_up(a->free[i].offset, align);
		uint64_t end = a->free[i].offset + a->free[i].length;
		uint64_t avail;

		if (start >= end) {
			continue;
		}
		avail = end - start;
		avail -= avail % RW_HEAP_GRANULARITY;
		if (avail > best) {
			best = avail;
		}
	}
	return best;
}

#endif /* DTVMETAL_HEAP_ACCOUNT_H */
