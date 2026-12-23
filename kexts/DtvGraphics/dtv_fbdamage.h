/*
 * dtv_fbdamage.h: which part of a frame has to be copied into a screen buffer of dtvfbring, in
 * DtvMobileFramebuffer (dtvfbdamage).  Pure C with no kernel header, built in the kext and on the
 * host (tests/dtv_fbdamage_host.c).
 *
 * Frames are numbered from 1 as they are given.  The GPU's driver says of each what was written in
 * its surface since that surface was last given: D(n), the damage of frame n.  A buffer holds a
 * frame h given earlier, and the cursor drawn on it since.  To make frame n of it:
 *
 *   copy D(h) + D(h+1) + ... + D(n), and what the cursor covers.
 *
 * Why this is enough.  Each D(k) is not what differs between frames k-1 and k: WindowServer draws
 * in two surfaces in turn, sometimes three, and D(k) is what differs between frame k and the frame
 * that SAME surface showed before, two frames ago or more.  Such a compositor brings a surface up
 * to date by its age: it draws again, at least, all that changed on the screen since the surface
 * was last given.  So where frames k-1 and k differ, D(k) has it.  Two things make a pixel miss
 * D(k) all the same, and both leave it in D(k-1):
 *   - a pixel that goes from v to w and back to v: the surface of frame k still has the v of frame
 *     k-2, and need not be drawn there; what drew the w is in D(k-1);
 *   - a job of frame k-1 that ended after its copy (the wait for it has an end), or that was in the
 *     surface already when its frame was given and copied.
 * So frames k-1 and k differ only within D(k-1) + D(k), and frames h and n only within the sum of
 * D(h) to D(n), with D(h) itself.  It costs little: D(h) mostly lies where D(h+1) does.
 *
 * What it rests on: a compositor that leaves two surfaces different for good, and shows them in
 * turn without drawing, would be shown wrong.  WindowServer does not; dtvfbdamage=2 compares each
 * buffer with its frame on the board to prove it.
 *
 * A frame that a newer one replaced, never copied, keeps its number and its damage: it counts in
 * the sum like any other.  Whatever is not known makes the whole frame: a surface seen for the
 * first time or changed, one the processor wrote (its lock seed moved, and not by the GPU's
 * driver), one still locked, a buffer whose frame is too old, or anything shown another way since
 * (dtv_fbdamage_break).
 *
 * A surface given again and again, for a cursor that moves alone, makes frames that have little
 * damage of their own or none.  All of them are one picture to the compositor: what "frame k-1
 * drew", above, is the damage of all of them until then, R(k-1), which each frame keeps beside its
 * own.  So a buffer that holds one of them and is to get a frame of another surface starts from
 * R(h) in the place of D(h); for a frame of the same surface, given again since, D(h) is enough.
 *
 * A frame may be given while the GPU still draws it: a job counts from when it is queued, so the
 * damage is complete by then.  The copy waits for the jobs.  If it gives up, the buffer holds
 * nothing known: the caller does not say dtv_fbdamage_filled.
 *
 * The caller holds one lock around every call.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_FBDAMAGE_H
#define DTV_FBDAMAGE_H

#include <stdbool.h>
#include <stdint.h>

#define DTV_FBDAMAGE_BUFFERS 3u
#define DTV_FBDAMAGE_FRAMES 8u	 /* the frames whose damage is kept */
#define DTV_FBDAMAGE_SURFACES 8u /* the surfaces remembered */
#define DTV_FBDAMAGE_RECTS 2u	 /* the most a copy is cut into */
#define DTV_FBDAMAGE_COLUMNS                                                                       \
	64u /* a copy starts and ends at a multiple of this, or at the edge                        \
	     */
/* Two copies cost more than one of as many pixels: what starting one is worth, in pixels
 * (about 0.1 ms of the 6.3 ms that 1920x1080 take). */
#define DTV_FBDAMAGE_START 32768u

/* Pixels, the ends not included; nothing when an end is not after its start. */
struct dtv_fbdamage_rect {
	uint32_t x0, y0, x1, y1;
};

/* A surface given: only compared. */
struct dtv_fbdamage_surface {
	uint64_t object; /* its address */
	uint32_t id, width, height, stride, format;
	uint64_t offset;
};

/* What was written in it since it was last given, as the GPU's driver knows it. */
struct dtv_fbdamage_written {
	bool known; /* false: anything may have been written */
	struct dtv_fbdamage_rect rect;
	/* The moves of the lock seed that were the driver's own, which wrote nothing by the
	 * processor: bit i is the move to seed - i. */
	uint32_t seed;
	uint64_t seeds;
};

/* Why a frame's damage is the whole of it, and why a copy is (for the log). */
enum dtv_fbdamage_why {
	DTV_FBDAMAGE_PART = 0,
	DTV_FBDAMAGE_DRIVER,  /* the GPU's driver does not know */
	DTV_FBDAMAGE_SURFACE, /* a surface not seen lately, or changed */
	DTV_FBDAMAGE_WRITTEN, /* the processor wrote it, or may be writing it */
	DTV_FBDAMAGE_BUFFER,  /* what the buffer holds is not known */
	DTV_FBDAMAGE_OLD,     /* it is older than the frames kept */
	DTV_FBDAMAGE_WHYS
};

struct dtv_fbdamage {
	uint32_t width, height; /* of every frame */
	uint64_t last;		/* the number of the last frame given */
	uint64_t floor;		/* a buffer that holds an earlier frame is not known */
	struct {
		uint64_t number;
		uint64_t first;			/* of the frames in a row of its surface */
		struct dtv_fbdamage_rect rect;	/* its damage */
		struct dtv_fbdamage_rect drawn; /* and that of those from `first` on */
	} frame[DTV_FBDAMAGE_FRAMES];
	struct {
		uint64_t given; /* the number of its last frame, 0: an empty place */
		bool quiet;	/* nobody held it locked to write when it was given */
		uint32_t seed;	/* its lock seed then */
		struct dtv_fbdamage_surface surface;
	} surface[DTV_FBDAMAGE_SURFACES];
	struct {
		uint64_t held; /* the number of the frame it holds, 0: not known */
		struct dtv_fbdamage_rect cursor;
	} buffer[DTV_FBDAMAGE_BUFFERS];
	uint32_t frames[DTV_FBDAMAGE_WHYS]; /* frames given, by why (the caller empties it) */
	uint32_t copies[DTV_FBDAMAGE_WHYS]; /* copies begun, by why */
};

static inline bool dtv_fbdamage_empty(const struct dtv_fbdamage_rect *r)
{
	return r->x1 <= r->x0 || r->y1 <= r->y0;
}

static inline uint64_t dtv_fbdamage_area(const struct dtv_fbdamage_rect *r)
{
	return dtv_fbdamage_empty(r) ? 0u : (uint64_t)(r->x1 - r->x0) * (r->y1 - r->y0);
}

/* The smallest rectangle around both. */
static inline void dtv_fbdamage_add(struct dtv_fbdamage_rect *r, const struct dtv_fbdamage_rect *a)
{
	if (dtv_fbdamage_empty(a)) {
		return;
	}
	if (dtv_fbdamage_empty(r)) {
		*r = *a;
		return;
	}
	r->x0 = a->x0 < r->x0 ? a->x0 : r->x0;
	r->y0 = a->y0 < r->y0 ? a->y0 : r->y0;
	r->x1 = a->x1 > r->x1 ? a->x1 : r->x1;
	r->y1 = a->y1 > r->y1 ? a->y1 : r->y1;
}

/* Cut to the frame; then its columns out to what the GPU copies. */
static inline void dtv_fbdamage_fit(const struct dtv_fbdamage *d, struct dtv_fbdamage_rect *r)
{
	const uint32_t less = DTV_FBDAMAGE_COLUMNS - 1u;

	r->x1 = r->x1 < d->width ? r->x1 : d->width;
	r->y1 = r->y1 < d->height ? r->y1 : d->height;
	if (dtv_fbdamage_empty(r)) {
		r->x0 = r->y0 = r->x1 = r->y1 = 0u;
		return;
	}
	r->x0 &= ~less;
	r->x1 = (r->x1 + less) & ~less;
	r->x1 = r->x1 < d->width ? r->x1 : d->width;
}

/* Frames of width x height, and nothing known. */
static inline void dtv_fbdamage_init(struct dtv_fbdamage *d, uint32_t width, uint32_t height)
{
	__builtin_memset(d, 0, sizeof(*d));
	d->width = width;
	d->height = height;
	d->floor = 1u;
}

/*
 * Something else was shown, or will be: the mode changed, or frames went to the console's frame.
 * Neither what the buffers hold nor a copy still going on says anything of the frames to come.
 */
static inline void dtv_fbdamage_break(struct dtv_fbdamage *d)
{
	d->floor = d->last + 1u;
}

/* Whether every move of a lock seed after `from`, up to `to`, was the GPU's driver's own. */
static inline bool dtv_fbdamage_seeds_own(uint32_t from, uint32_t to,
					  const struct dtv_fbdamage_written *w)
{
	uint32_t moves = to - from; /* (it goes round) */

	if (moves > 64u) {
		return false;
	}
	for (; moves != 0u; moves--, from++) {
		uint32_t back = w->seed - (from + 1u);

		if (back >= 64u || ((w->seeds >> back) & 1u) == 0u) {
			return false;
		}
	}
	return true;
}

/*
 * A frame is given: its number.  `lock` and `unlock` are the surface's seeds, read before the
 * driver was asked for `written`: a lock that came later is looked at with the next frame.
 */
static inline uint64_t dtv_fbdamage_give(struct dtv_fbdamage *d,
					 const struct dtv_fbdamage_surface *s, uint32_t lock,
					 uint32_t unlock, const struct dtv_fbdamage_written *w)
{
	enum dtv_fbdamage_why why = DTV_FBDAMAGE_PART;
	uint64_t number = ++d->last;
	uint32_t slot = number % DTV_FBDAMAGE_FRAMES;
	uint32_t before = (number - 1u) % DTV_FBDAMAGE_FRAMES;
	uint32_t place = 0, i;
	struct dtv_fbdamage_rect rect = w->rect;

	for (i = 0; i < DTV_FBDAMAGE_SURFACES; i++) {
		if (d->surface[i].given != 0u && d->surface[i].surface.object == s->object &&
		    d->surface[i].surface.id == s->id) {
			place = i;
			break;
		}
		if (d->surface[i].given < d->surface[place].given) {
			place = i;
		}
	}
	if (i == DTV_FBDAMAGE_SURFACES || d->surface[place].surface.width != s->width ||
	    d->surface[place].surface.height != s->height ||
	    d->surface[place].surface.stride != s->stride ||
	    d->surface[place].surface.format != s->format ||
	    d->surface[place].surface.offset != s->offset) {
		why = DTV_FBDAMAGE_SURFACE;
	} else if (!w->known) {
		why = DTV_FBDAMAGE_DRIVER;
	} else if (!d->surface[place].quiet || lock != unlock ||
		   !dtv_fbdamage_seeds_own(d->surface[place].seed, lock, w)) {
		why = DTV_FBDAMAGE_WRITTEN;
	}
	if (why != DTV_FBDAMAGE_PART) {
		rect.x0 = rect.y0 = 0u;
		rect.x1 = d->width;
		rect.y1 = d->height;
	}
	d->frames[why]++;
	d->frame[slot].number = d->frame[slot].first = number;
	d->frame[slot].rect = d->frame[slot].drawn = rect;
	if (i < DTV_FBDAMAGE_SURFACES && d->surface[place].given == number - 1u) {
		d->frame[slot].first = d->frame[before].first;
		dtv_fbdamage_add(&d->frame[slot].drawn, &d->frame[before].drawn);
	}
	d->surface[place].given = number;
	d->surface[place].seed = lock;
	/* Locked now, it may be written without a new move of its seed. */
	d->surface[place].quiet = lock == unlock;
	d->surface[place].surface = *s;
	return number;
}

/*
 * The copy of frame `number` into `buffer` begins: what to copy, in at most DTV_FBDAMAGE_RECTS
 * pieces, and how many they are.  0: the buffer holds the frame already.  Until
 * dtv_fbdamage_filled, what it holds is not known.
 */
static inline uint32_t dtv_fbdamage_begin(struct dtv_fbdamage *d, uint32_t buffer, uint64_t number,
					  struct dtv_fbdamage_rect rect[DTV_FBDAMAGE_RECTS])
{
	const struct dtv_fbdamage_rect nothing = {0u, 0u, 0u, 0u};
	enum dtv_fbdamage_why why = DTV_FBDAMAGE_PART;
	uint64_t held = d->buffer[buffer].held, k;
	struct dtv_fbdamage_rect both;

	d->buffer[buffer].held = 0u;
	rect[0] = nothing;
	rect[1] = d->buffer[buffer].cursor;
	if (held < d->floor || held > number) {
		why = DTV_FBDAMAGE_BUFFER;
	}
	for (k = held; why == DTV_FBDAMAGE_PART && k <= number; k++) {
		if (d->frame[k % DTV_FBDAMAGE_FRAMES].number != k) {
			why = DTV_FBDAMAGE_OLD;
		} else if (k == held && d->frame[number % DTV_FBDAMAGE_FRAMES].first > held) {
			dtv_fbdamage_add(&rect[0], &d->frame[k % DTV_FBDAMAGE_FRAMES].drawn);
		} else {
			dtv_fbdamage_add(&rect[0], &d->frame[k % DTV_FBDAMAGE_FRAMES].rect);
		}
	}
	d->copies[why]++;
	if (why != DTV_FBDAMAGE_PART) {
		rect[0].x0 = rect[0].y0 = 0u;
		rect[0].x1 = d->width;
		rect[0].y1 = d->height;
		rect[1] = nothing;
		return 1u;
	}
	dtv_fbdamage_fit(d, &rect[0]);
	dtv_fbdamage_fit(d, &rect[1]);
	/* The cursor is seldom where the damage is: around both there may be most of the frame. */
	both = rect[0];
	dtv_fbdamage_add(&both, &rect[1]);
	if (dtv_fbdamage_area(&both) <=
	    dtv_fbdamage_area(&rect[0]) + dtv_fbdamage_area(&rect[1]) + DTV_FBDAMAGE_START) {
		rect[0] = both;
		rect[1] = nothing;
	}
	return (dtv_fbdamage_empty(&rect[0]) ? 0u : 1u) + (dtv_fbdamage_empty(&rect[1]) ? 0u : 1u);
}

/* The copy is whole, and of a frame that was drawn to its end: the buffer holds it, without a
 * cursor. */
static inline void dtv_fbdamage_filled(struct dtv_fbdamage *d, uint32_t buffer, uint64_t number)
{
	const struct dtv_fbdamage_rect nothing = {0u, 0u, 0u, 0u};

	d->buffer[buffer].held = number;
	d->buffer[buffer].cursor = nothing;
}

/* A cursor was drawn on the buffer's frame; an empty rectangle when it was erased, its pixels put
 * back as they were. */
static inline void dtv_fbdamage_cursor(struct dtv_fbdamage *d, uint32_t buffer,
				       const struct dtv_fbdamage_rect *rect)
{
	d->buffer[buffer].cursor = *rect;
}

#endif /* DTV_FBDAMAGE_H */
