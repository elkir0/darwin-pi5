/*
 * dtv_fbring.h: the frames on their way to the screen buffers of dtvfbring, in
 * DtvMobileFramebuffer.  Pure C with no kernel header, built in the kext and on the host
 * (tests/dtv_fbring_host.c).
 *
 * WindowServer hands a frame, which is copied by another thread and then flipped to.  Its swap
 * completes before the copy is done, so that WindowServer draws the next frame meanwhile.  What
 * makes that safe is what a display that scans the surface itself would ask: a surface is not
 * written while its swap is the last one completed, only once the NEXT one completes.  So a swap
 * may complete while its own frame is copied, never while the frame BEFORE it still is: with two
 * frames in here, the second one's swap waits.
 *
 * The caller holds one lock around every call.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_FBRING_H
#define DTV_FBRING_H

#include <stdbool.h>
#include <stdint.h>

#define DTV_FBRING_FRAMES 2u /* the one being copied and the one after it */

struct dtv_fbring {
	uint32_t count;			   /* the frames in here */
	uint32_t first;			   /* the place of the oldest, which is the one copied */
	uint32_t epoch;			   /* what is shown now: a mode, the ring, the console */
	uint32_t given[DTV_FBRING_FRAMES]; /* the epoch each came in */
	bool running;			   /* the copying thread is started, and will look again */
};

/*
 * A place for a new frame.  *replaced: a frame that waited there, never copied, gives its place
 * up (the caller lets go of its surface); a frame being copied never does.  *wake: the copying
 * thread is to be started.
 */
static inline uint32_t dtv_fbring_put(struct dtv_fbring *r, bool *replaced, bool *wake)
{
	uint32_t place;

	*replaced = r->count == DTV_FBRING_FRAMES;
	if (*replaced) {
		place = (r->first + 1u) % DTV_FBRING_FRAMES;
	} else {
		place = (r->first + r->count) % DTV_FBRING_FRAMES;
		r->count++;
	}
	r->given[place] = r->epoch;
	*wake = !r->running;
	r->running = true;
	return place;
}

/* The frame to copy, or false: there is none, and the thread ends. */
static inline bool dtv_fbring_take(struct dtv_fbring *r, uint32_t *place)
{
	if (r->count == 0u) {
		r->running = false;
		return false;
	}
	*place = r->first;
	return true;
}

/* The copy of the frame taken is over and its place is free.  True when it may be shown: what is
 * on screen is still what it was given for. */
static inline bool dtv_fbring_done(struct dtv_fbring *r)
{
	bool show = r->given[r->first] == r->epoch;

	r->first = (r->first + 1u) % DTV_FBRING_FRAMES;
	r->count--;
	return show;
}

/* The mode changed, or the screen goes back to the console's frame: no frame in here is shown. */
static inline void dtv_fbring_forget(struct dtv_fbring *r)
{
	r->epoch++;
}

/* Whether the swap of the last frame given may complete. */
static inline bool dtv_fbring_may_complete(const struct dtv_fbring *r)
{
	return r->count < DTV_FBRING_FRAMES;
}

#endif /* DTV_FBRING_H */
