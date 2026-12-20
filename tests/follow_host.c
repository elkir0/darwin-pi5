/* Host test of tools/gpu/metal/follow.h: when a texture over a buffer looks at the buffer again.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>

#include "follow.h"

static int checks, failed;

static void
check(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failed++;
		printf("FAIL: %s\n", what);
	}
}

int
main(void)
{
	struct rw_follow f = { 0 };

	check(rw_follow_must_look(&f, 0, false, 1), "never looked: it looks");
	rw_follow_looked(&f, 4, 1);
	check(!rw_follow_must_look(&f, 4, false, 1), "the next draw of the same run does not");
	check(!rw_follow_must_look(&f, 4, false, 2), "nor the next run, when nothing changed");
	check(!rw_follow_must_look(&f, 4, false, 0), "nor outside of a run");
	check(rw_follow_must_look(&f, 5, false, 1), "the caller's pages were taken in again: it looks, in the same run too");
	check(rw_follow_must_look(&f, 3, false, 1), "a count that wrapped is a count that moved");

	/* a program that has -contents writes without telling */
	check(!rw_follow_must_look(&f, 4, true, 1), "given out: not twice in a run");
	check(rw_follow_must_look(&f, 4, true, 2), "given out: once in each run");
	check(rw_follow_must_look(&f, 4, true, 0), "given out: always outside of a run");
	rw_follow_looked(&f, 4, 0);
	check(rw_follow_must_look(&f, 4, true, 0), "given out: a look outside of a run does not count for the next");
	check(rw_follow_must_look(&f, 4, true, 1), "given out: nor for a run");

	rw_follow_looked(&f, 4, 1);
	rw_follow_forget(&f);
	check(rw_follow_must_look(&f, 4, false, 1), "told that the storage was written: it looks");

	/* a change that comes while the bytes are read: the count was read before them */
	unsigned count = 7, before = count;

	count++;
	rw_follow_looked(&f, before, 1);
	check(rw_follow_must_look(&f, count, false, 1), "a change during the look is seen by the next one");
	printf("follow: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}
