/*
 * dtv-page: the memory a process is given, page by page (Q37).  Maps with
 * mmap(2) more memory than the first bank of the Pi 5 holds, with nothing
 * behind it, then writes the number of each page of 16 KiB in its first and
 * its last word and reads every one of them back.  So the upper bank has to
 * answer; a page that is not where the kernel says, or two that are one,
 * shows in the second pass.
 */

#include "dtv.h"

#define PAGE_16K 0x4000
#define MIB 0x100000
/* 2560 MiB: 163,840 pages, 2.7 times the 964 MiB of the window below the hole. */
#define SIZE (2560L * MIB)
#define WORDS (PAGE_16K / sizeof(unsigned long))
#define FIRST(page) (memory[(page) * WORDS])
#define LAST(page) (memory[(page) * WORDS + WORDS - 1])

/* What page N holds: two functions of N, so that a page read at the wrong
 * number, or two pages that are one, is caught. */
static unsigned long
low_value(usize page)
{
	return (page << 1) ^ 0x5a5a5a5a5a5a5a5aul;
}

static unsigned long
high_value(usize page)
{
	return ~(page * 3ul) ^ 0xa5a5a5a5a5a5a5a5ul;
}

int
main(void)
{
	volatile unsigned long *memory;
	usize pages;
	usize i;
	long wrong = 0;

	memory = (volatile unsigned long *)scall(SYS_MMAP, 0, SIZE, PROT_READ | PROT_WRITE,
						  MAP_PRIVATE | MAP_ANON, -1, 0);
	if ((long)memory < 0) {
		dtv_printf("dtv-page: mmap failed, errno %ld\n", dtv_err);
		return 1;
	}
	pages = SIZE / PAGE_16K;
	for (i = 0; i < pages; i++) {
		FIRST(i) = low_value(i);
		LAST(i) = high_value(i);
	}
	dtv_printf("dtv-page: wrote %lu pages of 16 KiB at %lx, %lu MiB\n", pages,
	    (unsigned long)memory, SIZE / MIB);
	dtv_printf("dtv-page: first page holds %lx, last holds %lx\n", FIRST(0), LAST(pages - 1));
	for (i = 0; i < pages; i++) {
		if (FIRST(i) != low_value(i) || LAST(i) != high_value(i)) {
			wrong++;
		}
	}
	dtv_printf("dtv-page: read them back, %ld wrong\n", wrong);
	dtv_printf("dtv-page: %s\n", wrong == 0 ? "ok" : "failed");
	return wrong == 0 ? 0 : 1;
}
