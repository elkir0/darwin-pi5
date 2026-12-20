/*
 * follow.h — when a texture that is a copy of a buffer has to look at the buffer again. Pure C, so that the host tests it
 * (tests/follow_host.c, tests/test_follow.py), as import.h and stats.h.
 *
 * Looking is a read of every word of the buffer, whose memory the processor reads uncached: 42 ms for a window of
 * 640x480 on the Pi 5, at each of the 30 draws of a frame (m27-hw-21, 1.3 s a frame). So the buffer counts what may have
 * changed it, and a texture looks when the count moved. What is not counted is a program that writes through
 * -contents: a buffer whose -contents was given out is looked at once a command buffer instead.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RW_FOLLOW_H
#define RW_FOLLOW_H

#include <stdbool.h>

/* What the texture knew of the buffer when it last looked. All zero: it never did. */
struct rw_follow {
	bool looked;
	unsigned changes;   /* the buffer's count then */
	unsigned run;       /* the command buffer being run then, 0 outside of a run */
};

/* `given`: the program was given the buffer's -contents. `run`: as above, now. */
static inline bool
rw_follow_must_look(const struct rw_follow *f, unsigned changes, bool given, unsigned run)
{
	if (!f->looked || f->changes != changes) {
		return true;
	}
	return given && (run == 0 || f->run != run);
}

/* `changes` is the count read BEFORE the bytes: a change during the look is then seen by the next one. */
static inline void
rw_follow_looked(struct rw_follow *f, unsigned changes, unsigned run)
{
	f->looked = true;
	f->changes = changes;
	f->run = run;
}

/* -didModifyData: the processor wrote the storage, whatever the count says. */
static inline void
rw_follow_forget(struct rw_follow *f)
{
	f->looked = false;
}

#endif /* RW_FOLLOW_H */
