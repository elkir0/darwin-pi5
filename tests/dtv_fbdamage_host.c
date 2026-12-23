/*
 * Host tests for kexts/DtvGraphics/dtv_fbdamage.h.
 *
 * The cases of each rule, then a model of all that stands around it: a compositor that draws in
 * two or three surfaces in turn, by jobs that are queued and end later, and gives a surface before
 * they have ended or twice in a row, a GPU driver that adds up what they write, a processor that
 * writes now and then, frames that wait, are replaced or thrown away (the real dtv_fbring.h), three
 * buffers with a cursor drawn on them, and changes of mode.  After every copy the buffer has to be
 * the surface, pixel for pixel.
 *
 * Usage: dtv_fbdamage_host [late|hasty].  "late": the damage of a frame is asked for when its copy
 * begins and not when it is given; "hasty": a buffer counts as holding a frame that was not drawn
 * to its end when it was copied.  The model has to see that both are wrong
 * (tests/test_dtv_fbdamage.py).
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_fbdamage.h"
#include "dtv_fbring.h"

static unsigned int checks, failures;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                     \
		}                                                                                  \
	} while (0)

typedef struct dtv_fbdamage_rect rect;

static bool same(const rect *r, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	return r->x0 == x0 && r->y0 == y0 && r->x1 == x1 && r->y1 == y1;
}

/* --- The rules, one at a time --- */

static const struct dtv_fbdamage_surface kOne = {0x1000, 4, 1920, 1080, 7680, 1, 0};
static const struct dtv_fbdamage_surface kTwo = {0x2000, 5, 1920, 1080, 7680, 1, 0};

static struct dtv_fbdamage_written part(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	struct dtv_fbdamage_written w = {true, {x0, y0, x1, y1}, 0, 0};

	return w;
}

/* Both surfaces seen, buffer 0 holding frame 1, buffer 1 frame 2. */
static void begun(struct dtv_fbdamage *d)
{
	struct dtv_fbdamage_written w = part(0, 0, 8, 8);
	rect r[2];

	dtv_fbdamage_init(d, 1920, 1080);
	CHECK(dtv_fbdamage_give(d, &kOne, 3, 3, &w) == 1);
	CHECK(dtv_fbdamage_begin(d, 0, 1, r) == 1 && same(&r[0], 0, 0, 1920, 1080));
	dtv_fbdamage_filled(d, 0, 1);
	CHECK(dtv_fbdamage_give(d, &kTwo, 3, 3, &w) == 2);
	CHECK(dtv_fbdamage_begin(d, 1, 2, r) == 1 && same(&r[0], 0, 0, 1920, 1080));
	dtv_fbdamage_filled(d, 1, 2);
	CHECK(d->frames[DTV_FBDAMAGE_SURFACE] == 2 && d->copies[DTV_FBDAMAGE_BUFFER] == 2);
}

static void test_part(void)
{
	struct dtv_fbdamage d;
	struct dtv_fbdamage_written w = part(100, 10, 140, 20);
	rect r[2], cursor = {1000, 900, 1032, 932};

	begun(&d);
	/* Frame 3 over frame 2: the damage of 2, which was the whole frame, counts. */
	(void)dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 3, r) == 1 && same(&r[0], 0, 0, 1920, 1080));
	dtv_fbdamage_filled(&d, 1, 3);
	/* Frame 4 over 3: both parts, their columns out to 64. */
	w = part(300, 30, 301, 31);
	(void)dtv_fbdamage_give(&d, &kTwo, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 4, r) == 1 && same(&r[0], 64, 10, 320, 31));
	dtv_fbdamage_filled(&d, 1, 4);
	/* The cursor far away is a copy of its own, once. */
	dtv_fbdamage_cursor(&d, 1, &cursor);
	w = part(0, 0, 0, 0);
	(void)dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 5, r) == 2 && same(&r[0], 256, 30, 320, 31) &&
	      same(&r[1], 960, 900, 1088, 932));
	dtv_fbdamage_filled(&d, 1, 5);
	(void)dtv_fbdamage_give(&d, &kTwo, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 6, r) == 0);
	dtv_fbdamage_filled(&d, 1, 6);
	/* Nothing but the cursor. */
	dtv_fbdamage_cursor(&d, 1, &cursor);
	(void)dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 7, r) == 1 && same(&r[0], 960, 900, 1088, 932));
	/* A copy that did not end: nothing is known of the buffer. */
	(void)dtv_fbdamage_give(&d, &kTwo, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 8, r) == 1 && same(&r[0], 0, 0, 1920, 1080));
	dtv_fbdamage_filled(&d, 1, 8);
	/* The right edge, a width that is no multiple of 64, and damage past the frame. */
	w = part(1919, 1079, 5000, 5000);
	(void)dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 1, 9, r) == 1 && same(&r[0], 1856, 1079, 1920, 1080));
	d.width = 1366;
	w = part(1364, 0, 1366, 1);
	d.frame[1].rect = w.rect;
	dtv_fbdamage_fit(&d, &w.rect);
	CHECK(same(&w.rect, 1344, 0, 1366, 1));
	w = part(1300, 0, 1343, 1);
	dtv_fbdamage_fit(&d, &w.rect);
	CHECK(same(&w.rect, 1280, 0, 1344, 1));
}

/* Each doubt makes the whole frame; `next`: and what the frame of the same surface after it is. */
static enum dtv_fbdamage_why why_of(struct dtv_fbdamage *d, const struct dtv_fbdamage_surface *s,
				    uint32_t lock, uint32_t unlock,
				    const struct dtv_fbdamage_written *w)
{
	uint32_t i;

	memset(d->frames, 0, sizeof(d->frames));
	(void)dtv_fbdamage_give(d, s, lock, unlock, w);
	for (i = 0; d->frames[i] == 0u; i++) {
	}
	CHECK((i == DTV_FBDAMAGE_PART) ==
	      !same(&d->frame[d->last % DTV_FBDAMAGE_FRAMES].rect, 0, 0, 1920, 1080));
	return (enum dtv_fbdamage_why)i;
}

static void test_doubts(void)
{
	struct dtv_fbdamage d;
	struct dtv_fbdamage_written w = part(0, 0, 8, 8);
	struct dtv_fbdamage_surface s = kOne;
	rect r[2];
	uint32_t i;

	begun(&d);
	CHECK(why_of(&d, &kOne, 3, 3, &w) == DTV_FBDAMAGE_PART);
	w.known = false;
	CHECK(why_of(&d, &kOne, 3, 3, &w) == DTV_FBDAMAGE_DRIVER);
	w.known = true;
	CHECK(why_of(&d, &kOne, 3, 3, &w) == DTV_FBDAMAGE_PART);
	CHECK(why_of(&d, &kOne, 4, 4, &w) == DTV_FBDAMAGE_WRITTEN);
	CHECK(why_of(&d, &kOne, 4, 4, &w) == DTV_FBDAMAGE_PART);
	/* Locked while it is given: this one and the next one. */
	CHECK(why_of(&d, &kOne, 5, 4, &w) == DTV_FBDAMAGE_WRITTEN);
	CHECK(why_of(&d, &kOne, 5, 5, &w) == DTV_FBDAMAGE_WRITTEN);
	CHECK(why_of(&d, &kOne, 5, 5, &w) == DTV_FBDAMAGE_PART);
	s.stride += 64;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	s.offset = 4096;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	s.format++;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	s.width++;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	s.height++;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_PART);
	s.id++;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	s.object++;
	CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	/* More surfaces than are remembered. */
	for (i = 0; i < DTV_FBDAMAGE_SURFACES; i++) {
		s.id = 100 + i;
		CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);
	}
	for (i = 0; i < DTV_FBDAMAGE_SURFACES; i++) {
		s.id = 100 + i;
		CHECK(why_of(&d, &s, 5, 5, &w) == DTV_FBDAMAGE_PART);
	}
	CHECK(why_of(&d, &kOne, 5, 5, &w) == DTV_FBDAMAGE_SURFACE);

	/* A buffer older than the frames kept: held to `number` are nine frames. */
	begun(&d);
	for (i = 0; i < DTV_FBDAMAGE_FRAMES - 1u; i++) {
		(void)dtv_fbdamage_give(&d, i % 2 ? &kTwo : &kOne, 3, 3, &w);
	}
	CHECK(d.last == 9);
	CHECK(dtv_fbdamage_begin(&d, 1, 9, r) == 1 && d.copies[DTV_FBDAMAGE_OLD] == 0);
	CHECK(dtv_fbdamage_begin(&d, 0, 9, r) == 1 && d.copies[DTV_FBDAMAGE_OLD] == 1 &&
	      same(&r[0], 0, 0, 1920, 1080));

	/* A break: the buffers are forgotten, and a copy on its way. */
	begun(&d);
	(void)dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	(void)dtv_fbdamage_begin(&d, 2, 3, r);
	dtv_fbdamage_break(&d);
	dtv_fbdamage_filled(&d, 2, 3);
	CHECK(why_of(&d, &kOne, 3, 3, &w) == DTV_FBDAMAGE_PART);
	CHECK(why_of(&d, &kTwo, 3, 3, &w) == DTV_FBDAMAGE_PART);
	for (i = 0; i < DTV_FBDAMAGE_BUFFERS; i++) {
		CHECK(dtv_fbdamage_begin(&d, i, 5, r) == 1 && same(&r[0], 0, 0, 1920, 1080));
	}
	CHECK(d.copies[DTV_FBDAMAGE_BUFFER] == 6);
}

/* A surface given several times in a row, and then the other. */
static void test_again(void)
{
	struct dtv_fbdamage d;
	struct dtv_fbdamage_written w = part(0, 0, 0, 0);
	uint64_t n = 2;
	rect r[2];
	uint32_t i;

	begun(&d);
	for (i = 0; i < 2; i++) { /* buffers 0 and 1 hold frames of the two surfaces, all of it */
		n = dtv_fbdamage_give(&d, i == 0 ? &kOne : &kTwo, 3, 3, &w);
		(void)dtv_fbdamage_begin(&d, i, n, r);
		dtv_fbdamage_filled(&d, i, n);
	}
	w = part(64, 10, 128, 20);
	n = dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	w = part(0, 0, 0, 0);
	for (i = 0; i < 2 * DTV_FBDAMAGE_FRAMES; i++) {
		n = dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
		CHECK(d.frame[n % DTV_FBDAMAGE_FRAMES].first == 5);
		if (i > 1) { /* both hold the picture: there is nothing to copy */
			CHECK(dtv_fbdamage_begin(&d, i % 2, n, r) == 0);
		} else {
			CHECK(dtv_fbdamage_begin(&d, i % 2, n, r) == 1 &&
			      same(&r[0], 64, 10, 128, 20));
		}
		dtv_fbdamage_filled(&d, i % 2, n);
	}
	/* The other surface, that had what was there before and did not have to draw it: not drawn
	 * by the frame held, but by the first of its kind. */
	n = dtv_fbdamage_give(&d, &kTwo, 3, 3, &w);
	CHECK(d.frame[n % DTV_FBDAMAGE_FRAMES].first == n);
	CHECK(dtv_fbdamage_begin(&d, 0, n, r) == 1 && same(&r[0], 64, 10, 128, 20));
	dtv_fbdamage_filled(&d, 0, n);
	n = dtv_fbdamage_give(&d, &kOne, 3, 3, &w);
	CHECK(dtv_fbdamage_begin(&d, 0, n, r) == 0);
}

/* The seed's moves: all of them the driver's own, or not. */
static void test_seeds(void)
{
	struct dtv_fbdamage_written w = {true, {0, 0, 0, 0}, 10, 0x5}; /* 10 and 8, not 9 */
	uint32_t i;

	CHECK(dtv_fbdamage_seeds_own(10, 10, &w) && dtv_fbdamage_seeds_own(3, 3, &w));
	CHECK(dtv_fbdamage_seeds_own(9, 10, &w) && dtv_fbdamage_seeds_own(7, 8, &w));
	CHECK(!dtv_fbdamage_seeds_own(8, 10, &w) && !dtv_fbdamage_seeds_own(8, 9, &w));
	CHECK(!dtv_fbdamage_seeds_own(9, 11, &w) && !dtv_fbdamage_seeds_own(10, 11, &w));
	CHECK(!dtv_fbdamage_seeds_own(10, 9, &w)); /* back: no such thing */
	w.seeds = ~0ull;
	for (i = 0; i <= 64; i++) {
		CHECK(dtv_fbdamage_seeds_own(10u - i, 10, &w));
	}
	CHECK(!dtv_fbdamage_seeds_own(10u - 65u, 10, &w));
	CHECK(!dtv_fbdamage_seeds_own(10u - 65u, 10u - 60u, &w));
	w.seed = 1; /* round the end of 32 bits */
	CHECK(dtv_fbdamage_seeds_own(0xfffffffeu, 1, &w));
}

/* --- The model --- */

enum { W = 640, H = 160, SURFACES = 3, NOBODY = -1 };
/* Nowhere, anywhere, in one place, or by lamps far apart that go on and off. */
enum { STILL, ANYWHERE, SPOT, LAMPS, MOODS };

static uint32_t rng_state;

static uint32_t rnd(uint32_t n)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state % n;
}

struct surface {
	uint32_t pixels[W * H]; /* its memory */
	uint32_t drawn[W * H];	/* once the queued jobs have ended */
	rect queued;		/* what they write */
	uint32_t given[W * H];	/* once the jobs of the frame it was given for have */
	rect drawing;		/* what those still write */
	bool slow;		/* and nobody waits for them to the end */
	rect since;		/* drawn since it was last given, as the compositor knows it */
	rect written;		/* and as the GPU's driver does: since it was last asked */
	bool known;
	uint32_t lock, unlock; /* the seeds */
	uint32_t own;	       /* the last move told to the driver, and those before it */
	uint64_t owns;
	uint32_t late; /* a move of ours not told yet: its number */
	rect writing;  /* the processor holds the lock and still writes here */
};

struct model {
	struct surface s[SURFACES];
	uint32_t wanted[W * H]; /* what the compositor is to show */
	uint32_t shown[W * H];	/* the last frame given */
	rect before;		/* and what was drawn in its surface for it, given twice or once */
	uint32_t buffer[DTV_FBDAMAGE_BUFFERS][W * H];
	uint32_t under[W * H]; /* the front buffer without its cursor */
	rect cursor;
	struct dtv_fbdamage d;
	struct dtv_fbring ring;
	struct {
		int surface;
		uint64_t number;
	} frame[DTV_FBRING_FRAMES];
	int last;  /* the surface given last */
	int front; /* the buffer shown, or NOBODY */
	int into;  /* the buffer being copied into, or NOBODY */
	uint32_t place;
	int surfaces;
	uint32_t mood, spot_x, spot_y; /* where the picture changes: MOODS */
	bool calm; /* no trouble: every frame's damage is known, and seldom large */
	bool late, hasty, console;
	bool drawn;	  /* the frame was, when its copy began */
	uint32_t resting; /* only the cursor moves, for so many steps */
	uint64_t copies, partial, none, cut, replaced, pixels, early, again;
};

static bool inside(const rect *r, uint32_t x, uint32_t y)
{
	return x >= r->x0 && x < r->x1 && y >= r->y0 && y < r->y1;
}

static rect any_rect(uint32_t w, uint32_t h)
{
	rect r;

	r.x0 = rnd(W);
	r.y0 = rnd(H);
	r.x1 = r.x0 + 1 + rnd(w);
	r.y1 = r.y0 + 1 + rnd(h);
	r.x1 = r.x1 < W ? r.x1 : W;
	r.y1 = r.y1 < H ? r.y1 : H;
	return r;
}

static void copy_rect(uint32_t *to, const uint32_t *from, const rect *r)
{
	uint32_t y;

	for (y = r->y0; y < r->y1; y++) {
		memcpy(to + y * W + r->x0, from + y * W + r->x0, (r->x1 - r->x0) * 4u);
	}
}

/* The driver of the compositor moves the seed, and says so, at once or later. */
static void own_move(const struct model *m, struct surface *s)
{
	s->lock++;
	s->unlock++;
	if (!m->calm && rnd(20) == 0) {
		s->late = s->lock;
	} else if (m->calm || rnd(60) != 0) {
		uint32_t moved = s->lock - s->own;

		s->owns = (moved < 64u ? s->owns << moved : 0u) | 1u;
		s->own = s->lock;
	}
}

/* The jobs of the frame that the surface was given for end, and the seed says so. */
static void frame_ends(const struct model *m, struct surface *s)
{
	if (!dtv_fbdamage_empty(&s->drawing)) {
		copy_rect(s->pixels, s->given, &s->drawing);
		s->drawing = (rect){0, 0, 0, 0};
		s->slow = false;
		own_move(m, s);
	}
}

/* All the queued jobs of a surface end. */
static void jobs_end(const struct model *m, struct surface *s)
{
	frame_ends(m, s);
	copy_rect(s->pixels, s->drawn, &s->queued);
	s->queued = (rect){0, 0, 0, 0};
}

static bool on_its_way(const struct model *m, int surface)
{
	uint32_t i;

	for (i = 0; i < m->ring.count; i++) {
		if (m->frame[(m->ring.first + i) % DTV_FBRING_FRAMES].surface == surface) {
			return true;
		}
	}
	return false;
}

/* The compositor's next picture: a few colours, so that a pixel often comes back to what it was
 * two pictures before. */
static void picture_changes(struct model *m)
{
	uint32_t n = m->mood == STILL ? 0 : rnd(3), i, x, y;

	if (rnd(20) == 0) {
		m->mood = m->calm ? (uint32_t)LAMPS : rnd(MOODS);
		m->spot_x = rnd(W - 40);
		m->spot_y = rnd(H - 20);
	}
	for (i = 0; i < n; i++) {
		rect r = !m->calm && rnd(200) == 0 ? (rect){0, 0, W, H} : any_rect(90, 40);
		uint32_t colour = rnd(3);
		bool turn = rnd(2) != 0;

		if (m->mood == SPOT) {
			r = (rect){m->spot_x, m->spot_y, m->spot_x + 1 + rnd(40),
				   m->spot_y + 1 + rnd(20)};
		} else if (m->mood == LAMPS) {
			x = 10 + 200 * rnd(4);
			r = (rect){x, 40, x + 10, 50};
			turn = false;
		}
		for (y = r.y0; y < r.y1; y++) {
			for (x = r.x0; x < r.x1; x++) {
				uint32_t *p = &m->wanted[y * W + x];

				*p = turn ? (*p + 1u) % 3u : colour;
			}
		}
	}
}

/* A surface brought to the picture wanted, by one job or two; each is told to the driver when it is
 * queued.  A lazy compositor leaves the pixels that are right already, if the frame before had them
 * among its own (the header says why the others are always drawn). */
static void draw(struct model *m, int surface)
{
	struct surface *s = &m->s[surface];
	rect need = {0, 0, 0, 0};
	uint32_t x, y;

	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			uint32_t p = m->wanted[y * W + x];
			rect one = {x, y, x + 1, y + 1};

			if (p != s->drawn[y * W + x] ||
			    (p != m->shown[y * W + x] && !inside(&m->before, x, y) &&
			     !inside(&s->since, x, y))) {
				dtv_fbdamage_add(&need, &one);
			}
		}
	}
	if (rnd(16) == 0) {
		rect more = any_rect(30, 30);

		dtv_fbdamage_add(&need, &more);
	}
	copy_rect(s->drawn, m->wanted, &need);
	dtv_fbdamage_add(&s->since, &need);
	dtv_fbdamage_add(&s->queued, &need);
	dtv_fbdamage_add(&s->written, &need);
	if (!m->calm && rnd(200) == 0) {
		s->known = false; /* a job that does not say what it writes */
	}
	if (rnd(3) != 0) {
		own_move(m, s);
	}
}

/* The processor writes in a surface: part of the picture, and nobody tells the driver. */
static void processor_writes(struct model *m, int surface)
{
	struct surface *s = &m->s[surface];
	rect r = any_rect(60, 30);
	uint32_t x, y;

	jobs_end(m, s);
	s->lock++;
	dtv_fbdamage_add(&s->since, &r); /* the compositor knows of it */
	for (y = r.y0; y < r.y1; y++) {
		for (x = r.x0; x < r.x1; x++) {
			m->wanted[y * W + x] = 3u + rnd(3);
		}
	}
	if (rnd(3) == 0) {
		s->writing = r; /* not done when the frame is given */
		return;
	}
	copy_rect(s->pixels, m->wanted, &r);
	copy_rect(s->drawn, m->wanted, &r);
	s->unlock++;
}

static void processor_ends(struct model *m, struct surface *s)
{
	if (!dtv_fbdamage_empty(&s->writing)) {
		copy_rect(s->pixels, m->wanted, &s->writing);
		copy_rect(s->drawn, m->wanted, &s->writing);
		s->writing = (rect){0, 0, 0, 0};
		s->unlock++;
	}
}

static struct dtv_fbdamage_written ask_driver(struct model *m, struct surface *s)
{
	struct dtv_fbdamage_written w = {s->known, s->written, s->own, s->owns};

	(void)m;
	s->known = true;
	s->written = (rect){0, 0, 0, 0};
	return w;
}

/* dtvRingGive: the swap of a surface, whose jobs are queued and may not have ended. */
static void give(struct model *m, int surface)
{
	struct surface *s = &m->s[surface];
	struct dtv_fbdamage_surface id = {(uint64_t)surface + 1, 7, W, H, W * 4, 1, 0};
	struct dtv_fbdamage_written w = {true, {0, 0, 0, 0}, s->own, s->owns};
	bool replaced = false, wake = false;
	uint32_t place;

	if (m->console || rnd(2) == 0) {
		jobs_end(m, s);
	} else if (!dtv_fbdamage_empty(&s->queued)) {
		dtv_fbdamage_add(&s->drawing, &s->queued);
		memcpy(s->given, s->drawn, sizeof(s->given));
		s->queued = (rect){0, 0, 0, 0};
		s->slow = !m->calm && rnd(12) == 0;
		own_move(m, s);
		m->early++;
	}
	/* What it was drawn from is what the compositor may count on, however often it is given. */
	if (m->last != surface) {
		m->before = (rect){0, 0, 0, 0};
	}
	dtv_fbdamage_add(&m->before, &s->since);
	m->again += m->last == surface;
	m->last = surface;
	s->since = (rect){0, 0, 0, 0};
	memcpy(m->shown, s->drawn, sizeof(m->shown));
	if (m->console) {
		return; /* the console's frame: the driver is not asked */
	}
	w.seed = s->own;
	w.seeds = s->owns;
	if (!m->late) {
		w = ask_driver(m, s);
	}
	place = dtv_fbring_put(&m->ring, &replaced, &wake);
	m->replaced += replaced;
	m->frame[place].surface = surface;
	m->frame[place].number = dtv_fbdamage_give(&m->d, &id, s->lock, s->unlock, &w);
}

/* The cursor on the front buffer: the pixels under it are put back, and it is drawn elsewhere. */
static void cursor(struct model *m, bool erase)
{
	const rect nothing = {0, 0, 0, 0};
	uint32_t *b, x, y;

	if (m->front == NOBODY) {
		return;
	}
	b = m->buffer[m->front];
	if (erase) {
		copy_rect(b, m->under, &m->cursor);
	}
	dtv_fbdamage_cursor(&m->d, (uint32_t)m->front, &nothing);
	m->cursor = nothing;
	if (rnd(6) == 0) {
		return; /* hidden */
	}
	memcpy(m->under, b, sizeof(m->under));
	m->cursor = any_rect(24, 24);
	for (y = m->cursor.y0; y < m->cursor.y1; y++) {
		for (x = m->cursor.x0; x < m->cursor.x1; x++) {
			b[y * W + x] = 0xc0000000u + rnd(1000);
		}
	}
	dtv_fbdamage_cursor(&m->d, (uint32_t)m->front, &m->cursor);
}

/* dtvRingTakeGated and the copy. */
static void copy_begins(struct model *m)
{
	uint32_t n, i;
	uint64_t number;
	struct surface *s;
	rect r[DTV_FBDAMAGE_RECTS];

	if (m->into != NOBODY || !dtv_fbring_take(&m->ring, &m->place)) {
		return;
	}
	do {
		m->into = (int)rnd(DTV_FBDAMAGE_BUFFERS);
	} while (m->into == m->front);
	s = &m->s[m->frame[m->place].surface];
	number = m->frame[m->place].number;
	/* The thread waits for the frame's jobs, and gives up on the slow ones. */
	if (!s->slow) {
		frame_ends(m, s);
	}
	m->drawn = dtv_fbdamage_empty(&s->drawing);
	if (m->late && m->d.frame[number % DTV_FBDAMAGE_FRAMES].number == number) {
		struct dtv_fbdamage_written w = ask_driver(m, s);

		dtv_fbdamage_add(&m->d.frame[number % DTV_FBDAMAGE_FRAMES].rect, &w.rect);
	}
	n = dtv_fbdamage_begin(&m->d, (uint32_t)m->into, number, r);
	CHECK(n <= DTV_FBDAMAGE_RECTS);
	for (i = 0; i < n; i++) {
		CHECK(!dtv_fbdamage_empty(&r[i]) && r[i].x1 <= W && r[i].y1 <= H);
		CHECK(r[i].x0 % 64u == 0 && (r[i].x1 % 64u == 0 || r[i].x1 == W));
		copy_rect(m->buffer[m->into], s->pixels, &r[i]);
		m->pixels += dtv_fbdamage_area(&r[i]);
	}
	m->copies++;
	m->none += n == 0;
	m->cut += n == 2;
	m->partial += n != 0 && dtv_fbdamage_area(&r[0]) < (uint64_t)W * H;
}

/* dtvRingShowGated. */
static void copy_ends(struct model *m)
{
	struct surface *s;
	uint64_t number;
	int into = m->into;

	if (into == NOBODY) {
		return;
	}
	s = &m->s[m->frame[m->place].surface];
	number = m->frame[m->place].number;
	m->into = NOBODY;
	if (!m->calm && rnd(80) == 0) {
		/* The GPU failed half way: the processor copies it all, or nobody does. */
		memset(m->buffer[into], 0x5a, sizeof(m->buffer[into]));
		if (rnd(2) == 0) {
			(void)dtv_fbring_done(&m->ring);
			return;
		}
		memcpy(m->buffer[into], s->pixels, sizeof(m->buffer[into]));
	}
	if (m->drawn || m->hasty) {
		dtv_fbdamage_filled(&m->d, (uint32_t)into, number);
	}
	if (dtv_fbring_done(&m->ring) && !m->console) {
		CHECK(!m->drawn ||
		      memcmp(m->buffer[into], s->pixels, sizeof(m->buffer[into])) == 0);
		m->front = into;
		cursor(m, false);
	}
}

/* Another mode, or the console's frame for a while: what the buffers held is worth nothing. */
static void other_picture(struct model *m)
{
	dtv_fbring_forget(&m->ring);
	dtv_fbdamage_break(&m->d);
	m->front = NOBODY;
	m->cursor = (rect){0, 0, 0, 0};
	memset(m->buffer, 0xa5, sizeof(m->buffer));
	m->console = rnd(2) == 0;
}

static void step(struct model *m)
{
	uint32_t what = rnd(100);
	int i = (int)rnd((uint32_t)m->surfaces);
	struct surface *s = &m->s[i];
	/* A surface is drawn once the swap after its own has completed; jobs may be queued before,
	 * and run then.  With a third surface a frame may be given while two are in the ring. */
	bool idle = i != m->last && !on_its_way(m, i);
	bool ready = dtv_fbdamage_empty(&s->writing);
	bool may = dtv_fbring_may_complete(&m->ring) || (m->surfaces > 2 && rnd(4) == 0);

	if (m->resting != 0) {
		m->resting--;
	} else if (rnd(300) == 0) {
		m->resting = 60;
	}
	if (what < 45 && m->resting != 0) {
		/* The same surface again, for the cursor alone. */
		if (what < 15 && may && m->last != NOBODY && !m->console) {
			give(m, m->last);
		}
		return;
	}
	if (what < 30 && idle && may) {
		/* A frame. */
		if (ready) {
			picture_changes(m);
			if (!m->calm && rnd(50) == 0) {
				draw(m, i);
				processor_writes(m, i);
			}
			draw(m, i);
			if (rnd(15) != 0) { /* (or never shown) */
				give(m, i);
			}
		}
	} else if (what < 45 && i != m->last && ready) {
		/* Ahead, the next picture or part of it: the jobs stay in the queue. */
		picture_changes(m);
		draw(m, i);
	} else if (what < 48 && idle) {
		jobs_end(m, s);
		processor_ends(m, s);
	} else if (what < 50 && m->into == NOBODY) {
		/* At any moment, a frame being shown or waiting too. */
		processor_ends(m, s);
		frame_ends(m, s);
	} else if (what < 52 && i == m->last && !m->console && ready && rnd(3) == 0) {
		/* Again at any moment, before the first is copied too; or drawn again where it is
		 * shown, once it is copied. */
		if (rnd(4) == 0 && !on_its_way(m, i)) {
			picture_changes(m);
			draw(m, i);
		}
		give(m, i);
	} else if (what < 70) {
		copy_begins(m);
	} else if (what < 88) {
		copy_ends(m);
	} else if (what < 97) {
		cursor(m, true);
	} else if (what < 98 && s->late != 0) {
		uint32_t back = s->own - s->late;

		if (back < 64u) {
			s->owns |= 1ull << back;
		} else if (s->late - s->own < 64u) {
			s->owns = s->owns << (s->late - s->own) | 1u;
			s->own = s->late;
		}
		s->late = 0;
	} else if (what == 99 && !m->calm && rnd(m->console ? 4 : 30) == 0) {
		if (m->console) {
			m->console = false;
		} else {
			other_picture(m);
		}
	}
}

static void test_model(uint32_t seed, int surfaces, uint32_t steps, bool calm, const char *wrong)
{
	struct model *m = calloc(1, sizeof(*m));
	uint32_t i;

	if (m == NULL) {
		abort();
	}
	rng_state = seed;
	m->surfaces = surfaces;
	m->calm = calm;
	m->late = strcmp(wrong, "late") == 0;
	m->hasty = strcmp(wrong, "hasty") == 0;
	m->last = m->front = m->into = NOBODY;
	memset(m->buffer, 0xa5, sizeof(m->buffer));
	dtv_fbdamage_init(&m->d, W, H);
	for (i = 0; i < steps && failures < 5; i++) {
		step(m);
	}
	printf("%d surfaces: %llu copies, %llu in part, %llu of two pieces, %llu of nothing, "
	       "%llu%% of the pixels, %llu frames replaced, %llu given early, %llu again\n",
	       surfaces, (unsigned long long)m->copies, (unsigned long long)m->partial,
	       (unsigned long long)m->cut, (unsigned long long)m->none,
	       (unsigned long long)(m->pixels * 100u / (m->copies * W * H + 1u)),
	       (unsigned long long)m->replaced, (unsigned long long)m->early,
	       (unsigned long long)m->again);
	/* The model is worth something only if it copies parts, and all the cases came. */
	if (*wrong == '\0' && failures == 0) {
		CHECK(m->partial * 3u > m->copies && m->cut > 20 && (calm || m->none > 5));
		CHECK(surfaces == 2 || m->replaced > 20);
		CHECK(m->early * 10u > m->copies && m->again > 100);
		/* No move of the driver's own, before a frame is given or after, costs a whole one.
		 */
		CHECK(!calm || m->d.frames[DTV_FBDAMAGE_WRITTEN] == 0);
		for (i = 0; !calm && i < DTV_FBDAMAGE_WHYS; i++) {
			CHECK(m->d.frames[i] + m->d.copies[i] > 0);
		}
	}
	free(m);
}

int main(int argc, char **argv)
{
	const char *wrong = argc > 1 ? argv[1] : "";

	test_part();
	test_doubts();
	test_again();
	test_seeds();
	test_model(1, 2, 40000, false, wrong);
	test_model(2, 3, 80000, false, wrong);
	test_model(3, 2, 40000, true, wrong);
	test_model(4, 3, 120000, true, wrong);
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
