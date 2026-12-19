/*
 * Thin host-side test wrapper around osfmk/arm64/dtv_pac.c.
 * Compiled into a shared library by tests/test_dtv_pac_table.py with
 * -DDTV_PAC_HOST_TEST -Wall -Wextra -Werror so Python can call the exact
 * kernel classification, rewrite, and page-transform routines in bulk.
 */

#include <stddef.h>
#include <stdint.h>

#include "dtv_pac.h"

void
dtv_pac_host_batch(const uint32_t *words, uint32_t *out_words, uint8_t *out_cats, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		uint32_t              w = words[i];
		uint32_t              rw = 0;
		enum dtv_pac_category c1 = dtv_pac_classify(w);
		enum dtv_pac_category c2 = dtv_pac_rewrite(w, &rw);

		/* Flag any internal mismatch between classify and rewrite as 0xFF. */
		out_cats[i] = (c1 == c2) ? (uint8_t)c1 : 0xFFu;
		out_words[i] = rw;
	}
}

int
dtv_pac_host_transform_page(const uint8_t *src, uint8_t *dst, uint64_t offset,
    const uint64_t *range_starts, const uint64_t *range_ends, uint32_t nranges)
{
	struct dtv_pac_range ranges[64];
	struct dtv_pac_ops   ops;

	if (nranges > 64) {
		return -1;
	}
	for (uint32_t i = 0; i < nranges; i++) {
		ranges[i].start = range_starts[i];
		ranges[i].end = range_ends[i];
	}
	ops.refcnt = 1;
	ops.nranges = nranges;
	ops.ranges = (nranges > 0) ? ranges : NULL;
	return dtv_pac_page_transform(src, dst, (unsigned long long)offset,
	    (nranges > 0) ? (void *)&ops : NULL);
}
