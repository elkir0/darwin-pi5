/*
 * The HVS of BCM2712, in darwin-pi5: the core (see dtv_hvs.h).
 *
 * The device logic is ported from Pectin 3c57ff2 (MIT), drivers/display/ of that commit (P/
 * below); the register map has that one source, the base and the size being also those of the
 * Raspberry Pi DTS (hvs@107c580000).  Pectin does not say what the firmware's lists hold: the
 * words it writes for a plane of its own (P/hdmi_kms_bcm2712.cpp:459-476) and the check it makes
 * of the firmware's (read_c0_linear_plane) are what is decoded here.
 *   P/display_bcm2712.cpp:166-168   the base, the size, the list memory at 0x4000;
 *   P/display_bcm2712.cpp:192-195   the register of each channel, in both layouts;
 *   P/display_bcm2712.cpp:1973-1987 kHvsListAddressMask, kHvsAxisMask, the channel snapshot;
 *   P/display_bcm2712.cpp:1989-2015 read_c0_linear_plane;
 *   P/display_bcm2712.cpp:2995-3012 the walk of a list to its END word;
 *   P/display_bcm2712.cpp:2579-2615 the frame counter and the two steps that mean "taken";
 *   P/hvs_plane.hpp:9-12            unity, end, context, pointer_word.
 *
 * The scaled plane (dtv_hvs_build_scaled) is Pectin's hvs_plane.hpp rewritten as plain C (MIT,
 * Copyright (c) 2026 pectin contributors, commit 3c57ff2): the word order of Plane::compose, the
 * scaler modes, the filter's coefficients, the step and phase of Axis::desktop, the centring of
 * Desktop and the 512 line-buffer units of each port; where the filter and the lists go in the list
 * memory is P/display_bcm2712.cpp:171-179, 331-332. Pectin's trapezoid filter, for a picture shrunk
 * by more than a third, is left out: a picture is never larger than the output here.  The
 * background bit is P/hdmi_kms_bcm2712.cpp:148, 482.
 *
 * The ring of screen buffers (dtv_hvs_ring_set) is that plane left unscaled, from the same eight
 * words: one list of ten words for each buffer, and a flip is one write of LPTRS.
 *
 * The list memory belongs to the firmware as much as the registers do.  A word of it that a
 * list of the firmware's reaches is never written here: the copy of the flip test goes after
 * the last of them, and only once every one of them has been walked to its END word.
 */

#include "dtv_hvs.h"

#include <string.h>

/* clang-format off */
/* ---- The registers, by layout (P/ display_bcm2712.cpp:192-195, 1985-1986) -------------------- */
#define DTV_HVS_VERSION 0x00u	  /* its low byte names the layout (P/: 238-239, 2122) */
#define DTV_HVS_VER_MASK 0xffu
#define DTV_HVS_C0_CTRL 0x30u	  /* C0: a channel every 0x20 bytes (P/: 192) */
#define DTV_HVS_C0_STRIDE 0x20u
#define DTV_HVS_C0_LPTRS 0x0cu	  /* from the channel's CTRL: LPTRS, STATUS, DL (P/: 193-195) */
#define DTV_HVS_C0_STATUS 0x14u
#define DTV_HVS_C0_DL 0x18u
#define DTV_HVS_D0_CTRL 0x100u	  /* D0: a channel every 0x40 bytes (P/: 192) */
#define DTV_HVS_D0_STRIDE 0x40u
#define DTV_HVS_D0_LPTRS 0x10u	  /* from the channel's CTRL (P/: 193-195) */
#define DTV_HVS_D0_STATUS 0x18u
#define DTV_HVS_D0_DL 0x1cu

#define DTV_HVS_CTRL_ENB (1u << 31)	  /* CTRL0: the channel is on (P/: 266) */
#define DTV_HVS_CTRL_WIDE (1u << 29)	  /* CTRL0: the output is 16 bpp (P/hdmi_kms:486) */
#define DTV_HVS_AXIS_MASK 0x1fffu	  /* a size is 13 bits (P/: 1974) */
#define DTV_HVS_CTRL_W_SHIFT 16	  /* the output's width, less one (P/: 2130-2131) */
#define DTV_HVS_CTRL_H_SHIFT 0
#define DTV_HVS_STATUS_MODE_SHIFT 13	  /* 0 disabled, 1 init, 2 run, 3 EOF (P/: 2596) */
#define DTV_HVS_STATUS_MODE_MASK 3u
#define DTV_HVS_STATUS_FRCNT_SHIFT 16 /* the frame counter (P/: 2580) */
#define DTV_HVS_STATUS_FRCNT_MASK 0x3fu
#define DTV_HVS_LIST_MASK 0xfffu	  /* a list address in LPTRS and in DL (P/: 1973) */

/* ---- The words of a list (P/ display_bcm2712.cpp:1992-1998, hvs_plane.hpp:9-12) ---------------- */
#define DTV_HVS_W_END (1u << 31)	   /* the END word ends a list (P/hvs_plane.hpp:10) */
#define DTV_HVS_W_VALID (1u << 30)	   /* a word 0 that is a plane carries it (P/: 1993) */
#define DTV_HVS_W_NEXT_SHIFT 24		   /* bits 29:24: the words of the plane (P/: 2003) */
#define DTV_HVS_W_NEXT_MASK 0x3fu
#define DTV_HVS_W_ADDRMODE_MASK (7u << 20)   /* 0: a linear buffer (P/: 1994) */
#define DTV_HVS_W_UNITY (1u << 15)	   /* 1: unscaled (P/: 1995; hvs_plane.hpp:9) */
#define DTV_HVS_W_FORMAT_MASK 0x1fu	   /* bits 4:0 (P/: 1996) */
#define DTV_HVS_W_RGBA8888 7u		   /* the one format decoded (P/: 1997) */

#define DTV_HVS_W_POS 1u	   /* the position, y << 16 | x (P/hdmi_kms:460) */
#define DTV_HVS_W_SIZE 3u	   /* (h - 1) << 16 | (w - 1) (P/: 462) */
#define DTV_HVS_W_PTR0 5u	   /* bits 7:0: the address's bits 39:32 (P/: 467) */
#define DTV_HVS_W_PTR1 6u	   /* bits 31:0 of the address (P/: 468) */
#define DTV_HVS_W_PITCH 7u	   /* bits 16:0: the pitch (P/display_bcm2712.cpp:2010) */
#define DTV_HVS_PITCH_MASK 0x1ffffu
#define DTV_HVS_SIZE_W_SHIFT 0
#define DTV_HVS_SIZE_H_SHIFT 16
#define DTV_HVS_PTR0_ADDR_MASK 0xffu

/*
 * A plane as it stands in a list: its words, and its own END word after them.  Word 0's NEXT
 * counts both (P/hvs_plane.hpp:102-105, finish(): the END word is appended, then NEXT is set to
 * the size), so a linear unscaled plane, 8 words (P/: 1998-2005), is NEXT = 9, and the word
 * after it is where the HVS looks for the next plane.
 */
#define DTV_HVS_PLANE_WORDS 8u				    /* the plane's own words */
#define DTV_HVS_PLANE_NEXT (DTV_HVS_PLANE_WORDS + 1u)    /* ... and its END word */
#define DTV_HVS_COPY_WORDS (DTV_HVS_PLANE_NEXT + 1u)	    /* ... and the list's END word */
/* The firmware's own plane (m27-hw-72): unscaled, eight words, NEXT = 32, no END word after it.  Its
 * list is not copied but built as Pectin builds its own from the same eight words (hvs_plane.hpp,
 * Desktop: word 4 the context word, then END; NEXT 9; the list's END after it), at Pectin's list
 * base, past the firmware's lists (display_bcm2712.cpp:171, kListBase). */
#define DTV_HVS_FW_NEXT 32u
#define DTV_HVS_UNITY (1u << 15)	 /* P/hvs_plane.hpp:9 */
#define DTV_HVS_CONTEXT 0xc0c0c0c0u	 /* P/hvs_plane.hpp:11 */
#define DTV_HVS_NEXT_MASK (63u << 24) /* P/hvs_plane.hpp:13-14, chain() */
#define DTV_HVS_COMPOSE_SLOT 0x600u

/* ---- The scaled plane (P/hvs_plane.hpp:18-139) --------------------------------------------------- */
#define DTV_HVS_CTRL1 0x04u		 /* from the channel's CTRL, both layouts (P/hdmi_kms:148) */
#define DTV_HVS_CTRL1_BGENB (1u << 8)	 /* fill what no plane covers (P/hdmi_kms:482) */
#define DTV_HVS_W_SCL_MASK (63u << 5)	 /* word 0: the scaler modes, 3 bits each, twice */
#define DTV_HVS_W_SCL0_SHIFT 5
#define DTV_HVS_W_SCL1_SHIFT 8
#define DTV_HVS_SCL_HPPF_VPPF 0u	 /* both axes polyphase (P/hvs_plane.hpp:58-61, mode()) */
#define DTV_HVS_SCL_HPPF 4u		 /* the horizontal one alone */
#define DTV_HVS_SCL_VPPF 5u		 /* the vertical one alone */
#define DTV_HVS_PPF_ON (1u << 30)	 /* the scaler's word: bit 30, step << 8, phase */
#define DTV_HVS_PORT_LINES 512u	 /* line-buffer units of a port (P/hvs_plane.hpp:66) */
#define DTV_HVS_PORTS 2u		 /* ... which Pectin shares between two ports only */
#define DTV_HVS_SCALED_END (DTV_HVS_SCALED_FILTER + DTV_HVS_FILTER_WORDS)

/*
 * A copied list of one plane is one word longer than the plane.  The HVS resumes at the word
 * NEXT names and reads it as the next plane's control: a list of one plane must end THERE, or
 * the HVS runs on into whatever follows, as Pectin's own lists do (P/hdmi_kms_bcm2712.cpp
 * :474-475: the plane's END word at 8, and the list's at 9).  A terminator is a word with END
 * set or without VALID: either ends a list for Pectin's walk (P/display_bcm2712.cpp:3008).
 */
#define DTV_HVS_W_TERMINATOR (DTV_HVS_W_END | DTV_HVS_W_VALID)

#define DTV_HVS_AXIS_MAX 4096u	   /* a plane larger than this is a doubt (the brief) */
#define DTV_HVS_ADDRESS_MAX 0xffull /* bits 39:32 of a bus address are all it has */
#define DTV_HVS_WALK_PLANES 16u	   /* a list is walked this many planes at most (P/: 3005) */
#define DTV_HVS_WAIT_MAX_MS 100u	   /* the wait for a list to be taken (the brief) */
#define DTV_HVS_WAIT_POLL_MS 1u	   /* the counter is read once a millisecond (P/: 2716) */
#define DTV_HVS_FRAMES_TAKEN 2u	   /* two steps of the counter mean taken (P/: 2613) */
#define DTV_HVS_FRCNT_MOD 64u	   /* the counter is six bits (P/: 2613) */
#define DTV_HVS_RING_ALIGN 0x1000u /* the buffers of the ring are aligned on a page (the brief) */
/* clang-format on */

/* ---- The registers, through the ops --------------------------------------------------------- */

static uint32_t ctrl_of(uint32_t layout, uint32_t channel)
{
	if (layout == DTV_HVS_ID_D0) {
		return DTV_HVS_D0_CTRL + channel * DTV_HVS_D0_STRIDE;
	}
	return DTV_HVS_C0_CTRL + channel * DTV_HVS_C0_STRIDE;
}

static uint32_t status_of(uint32_t layout, uint32_t channel)
{
	return ctrl_of(layout, channel) +
	       (layout == DTV_HVS_ID_D0 ? DTV_HVS_D0_STATUS : DTV_HVS_C0_STATUS);
}

static uint32_t dl_of(uint32_t layout, uint32_t channel)
{
	return ctrl_of(layout, channel) + (layout == DTV_HVS_ID_D0 ? DTV_HVS_D0_DL : DTV_HVS_C0_DL);
}

static uint32_t lptrs_of(uint32_t layout, uint32_t channel)
{
	return ctrl_of(layout, channel) +
	       (layout == DTV_HVS_ID_D0 ? DTV_HVS_D0_LPTRS : DTV_HVS_C0_LPTRS);
}

/* The byte offset of a word of the list memory. */
static uint32_t dlist_of(uint32_t word)
{
	return DTV_HVS_DLIST + word * 4u;
}

static uint32_t rd(const struct dtv_hvs_ops *ops, void *ctx, uint32_t off)
{
	return ops->rd32(ctx, off);
}

static void wr(const struct dtv_hvs_ops *ops, void *ctx, uint32_t off, uint32_t val)
{
	ops->wr32(ctx, off, val);
}

static uint32_t frcnt_of(uint32_t status)
{
	return (status >> DTV_HVS_STATUS_FRCNT_SHIFT) & DTV_HVS_STATUS_FRCNT_MASK;
}

/* The steps of the frame counter between two readings: a difference modulo 64. */
static uint32_t frcnt_steps(uint32_t later, uint32_t earlier)
{
	return (later - earlier) & (DTV_HVS_FRCNT_MOD - 1u);
}

/* ---- The words of a plane ------------------------------------------------------------------- */

/*
 * The number of words a word 0 says its plane has, the END word not counted: 0 when the word
 * is not the start of a plane at all (P/ display_bcm2712.cpp:2003, 3008).
 */
static uint32_t plane_words(uint32_t control)
{
	if ((control & (DTV_HVS_W_END | DTV_HVS_W_VALID)) != DTV_HVS_W_VALID) {
		return 0u; /* an END word, or a word that starts no plane */
	}
	return (control >> DTV_HVS_W_NEXT_SHIFT) & DTV_HVS_W_NEXT_MASK;
}

/*
 * Decode the first plane of the list at `list` as Pectin's read_c0_linear_plane does (P/
 * display_bcm2712.cpp:1989-2015): a linear, unscaled RGBA8888 plane of 8 words.  Only the five
 * fields Pectin tests are tested -- END, VALID, the address mode, UNITY and the format -- and
 * no other: the word 0 of a real plane carries more (ORDERRGBA, and on D0 the fixed-alpha
 * bits: 0x4900c007 and 0x490cc007, P/hdmi_kms_bcm2712.cpp:459).  Returns false when the words
 * are not such a plane; *p then holds word 0 alone, the word that was judged, for the log.
 */
static bool decode_plane(struct dtv_hvs_plane *p, const struct dtv_hvs_ops *ops, void *ctx,
			 uint32_t list)
{
	uint32_t control, position, size, ptr0, ptr1, pitch;

	control = rd(ops, ctx, dlist_of(list));
	p->control = control;
	if ((control & (DTV_HVS_W_END | DTV_HVS_W_VALID | DTV_HVS_W_ADDRMODE_MASK |
			DTV_HVS_W_UNITY | DTV_HVS_W_FORMAT_MASK)) !=
	    (DTV_HVS_W_VALID | DTV_HVS_W_UNITY | DTV_HVS_W_RGBA8888)) {
		return false;
	}
	if (((control >> DTV_HVS_W_NEXT_SHIFT) & DTV_HVS_W_NEXT_MASK) < DTV_HVS_PLANE_WORDS) {
		return false;
	}
	position = rd(ops, ctx, dlist_of(list + DTV_HVS_W_POS));
	size = rd(ops, ctx, dlist_of(list + DTV_HVS_W_SIZE));
	ptr0 = rd(ops, ctx, dlist_of(list + DTV_HVS_W_PTR0));
	ptr1 = rd(ops, ctx, dlist_of(list + DTV_HVS_W_PTR1));
	pitch = rd(ops, ctx, dlist_of(list + DTV_HVS_W_PITCH)) & DTV_HVS_PITCH_MASK;

	p->control = control;
	p->next = plane_words(control);
	p->x = position & DTV_HVS_AXIS_MASK;
	p->y = (position >> 16) & DTV_HVS_AXIS_MASK;
	p->width = ((size >> DTV_HVS_SIZE_W_SHIFT) & DTV_HVS_AXIS_MASK) + 1u;
	p->height = ((size >> DTV_HVS_SIZE_H_SHIFT) & DTV_HVS_AXIS_MASK) + 1u;
	p->pointer0 = ptr0;
	p->pointer1 = ptr1;
	p->address = ((uint64_t)(ptr0 & DTV_HVS_PTR0_ADDR_MASK) << 32) | ptr1;
	p->pitch = pitch;
	return true;
}

/* ---- The core -------------------------------------------------------------------------------- */

uint32_t dtv_hvs_identify(const struct dtv_hvs_ops *ops, void *ctx)
{
	uint32_t id = rd(ops, ctx, DTV_HVS_VERSION) & DTV_HVS_VER_MASK;

	if (id == DTV_HVS_ID_C0 || id == DTV_HVS_ID_D0) {
		return id;
	}
	return 0u;
}

bool dtv_hvs_snapshot(struct dtv_hvs_snapshot *out, const struct dtv_hvs_ops *ops, void *ctx,
		      uint32_t layout, uint32_t channel)
{
	struct dtv_hvs_snapshot s;
	uint32_t again;

	memset(out, 0, sizeof(*out));
	if ((layout != DTV_HVS_ID_C0 && layout != DTV_HVS_ID_D0) || channel >= DTV_HVS_CHANNELS) {
		return false;
	}
	memset(&s, 0, sizeof(s));
	s.channel = channel;
	s.ch.ctrl = rd(ops, ctx, ctrl_of(layout, channel));
	s.ch.status = rd(ops, ctx, status_of(layout, channel));
	s.ch.head = rd(ops, ctx, lptrs_of(layout, channel)) & DTV_HVS_LIST_MASK;
	s.ch.list = rd(ops, ctx, dl_of(layout, channel)) & DTV_HVS_LIST_MASK;
	s.ch.enabled = (s.ch.ctrl & DTV_HVS_CTRL_ENB) != 0u;
	s.ch.mode = (s.ch.status >> DTV_HVS_STATUS_MODE_SHIFT) & DTV_HVS_STATUS_MODE_MASK;
	s.ch.frcnt = frcnt_of(s.ch.status);
	s.ch.readable = true;
	if (s.ch.enabled) {
		s.ch.width = ((s.ch.ctrl >> DTV_HVS_CTRL_W_SHIFT) & DTV_HVS_AXIS_MASK) + 1u;
		s.ch.height = ((s.ch.ctrl >> DTV_HVS_CTRL_H_SHIFT) & DTV_HVS_AXIS_MASK) + 1u;
	}

	/*
	 * The first plane of the list the channel runs, when the channel has one.  Pectin's
	 * check (P/: 2011) closes the read: the list must still be the one running, and its
	 * first word must not have moved under the read; else the plane is not one to trust,
	 * and ok says so.
	 */
	if (s.ch.enabled && decode_plane(&s.plane, ops, ctx, s.ch.list)) {
		again = rd(ops, ctx, dl_of(layout, channel)) & DTV_HVS_LIST_MASK;
		s.plane.ok =
		    again == s.ch.list && rd(ops, ctx, dlist_of(s.ch.list)) == s.plane.control;
	}
	/* One exit for every channel: the caller sees what was read, disabled or not. */
	*out = s;
	return true;
}

void dtv_hvs_format(const struct dtv_hvs_ops *ops, void *ctx, const struct dtv_hvs_snapshot *s)
{
	const struct dtv_hvs_channel *c = &s->ch;
	const struct dtv_hvs_plane *p = &s->plane;

	if (!c->enabled) {
		ops->log(ctx, "dtvhvs: ch%u: disabled (ctrl 0x%08x, status 0x%08x, head 0x%03x)\n",
			 s->channel, c->ctrl, c->status, c->head);
		return;
	}
	if (!p->ok) {
		/* The channel is on, but its list's first words are not the plane this core
		 * decodes, or the list moved under the read: nothing of a plane is said. */
		ops->log(ctx,
			 "dtvhvs: ch%u: %ux%u mode %u frcnt %u head 0x%03x list 0x%03x; no "
			 "linear unscaled RGBA8888 plane decoded (word 0 0x%08x)\n",
			 s->channel, c->width, c->height, c->mode, c->frcnt, c->head, c->list,
			 p->control);
		return;
	}
	ops->log(ctx,
		 "dtvhvs: ch%u: %ux%u mode %u frcnt %u head 0x%03x list 0x%03x; plane %ux%u at "
		 "%u,%u pitch %u addr 0x%llx format %u (ctl 0x%08x)\n",
		 s->channel, c->width, c->height, c->mode, c->frcnt, c->head, c->list, p->width,
		 p->height, p->x, p->y, p->pitch, p->address, p->control & DTV_HVS_W_FORMAT_MASK,
		 p->control);
}

/*
 * Walk the list at `start` to the word that ends it, as Pectin walks one to know whether its
 * own slots are free (P/ display_bcm2712.cpp:2995-3012): from each plane's word 0 to the word
 * NEXT names, at most DTV_HVS_WALK_PLANES planes; the first word that is a terminator (END, or
 * no VALID) ends the list.  *end receives that word's index: it is the firmware's still, since
 * the HVS reads it.  Returns false when the list leaves the list memory, loops or never ends:
 * what lies after it is then not known to be free.
 */
static bool walk_list(uint32_t *end, const struct dtv_hvs_ops *ops, void *ctx, uint32_t start)
{
	uint32_t word = start;
	uint32_t planes = 0u;

	if (start >= DTV_HVS_DLIST_WORDS) {
		return false;
	}
	for (planes = 0u; planes <= DTV_HVS_WALK_PLANES; planes++) {
		uint32_t control = rd(ops, ctx, dlist_of(word));
		uint32_t words = plane_words(control);

		if ((control & DTV_HVS_W_END) != 0u || (control & DTV_HVS_W_VALID) == 0u) {
			*end = word;
			return true;
		}
		if (words == 0u || word + words > DTV_HVS_DLIST_WORDS || word + words <= word) {
			return false;
		}
		word += words;
	}
	return false; /* more planes than a list of this HVS holds */
}

bool dtv_hvs_free_word(uint32_t *first_free, const struct dtv_hvs_ops *ops, void *ctx,
		       uint32_t layout)
{
	uint32_t channel;
	uint32_t end_all = 0u;
	bool any = false;

	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		/* Both lists of a channel matter: the one it runs and the one armed for the
		 * next frame (P/ display_bcm2712.cpp:200, 2998-3000). */
		uint32_t heads[2];
		uint32_t h;

		heads[0] = rd(ops, ctx, dl_of(layout, channel)) & DTV_HVS_LIST_MASK;
		heads[1] = rd(ops, ctx, lptrs_of(layout, channel)) & DTV_HVS_LIST_MASK;
		for (h = 0u; h < 2u; h++) {
			uint32_t end;

			if (h == 1u && heads[1] == heads[0]) {
				continue;
			}
			if (!walk_list(&end, ops, ctx, heads[h])) {
				return false;
			}
			if (!any || end > end_all) {
				end_all = end;
				any = true;
			}
		}
	}
	/* With no list of the firmware's to walk, the whole list memory is free. */
	*first_free = any ? end_all + 1u : 0u;
	return *first_free <= DTV_HVS_DLIST_WORDS - DTV_HVS_COPY_WORDS;
}

/* Arm `list`: one write, of LPTRS, which the HVS takes at the start of its next frame. */
static void arm_list(const struct dtv_hvs_ops *ops, void *ctx, uint32_t layout, uint32_t channel,
		     uint32_t list)
{
	wr(ops, ctx, lptrs_of(layout, channel), list & DTV_HVS_LIST_MASK);
}

/*
 * Arm `list` in LPTRS and wait for the HVS to take it: the frame counter must step twice
 * since the arm, at most wait_ms (P/ display_bcm2712.cpp:227-230, 2583-2613).  The counter is
 * read after the write, never before it: a frame that starts between a reading and the write
 * would be counted as ours.  Returns what was seen in *a.
 */
static void arm_and_wait(struct dtv_hvs_arm *a, const struct dtv_hvs_ops *ops, void *ctx,
			 uint32_t layout, uint32_t channel, uint32_t list, uint32_t wait_ms)
{
	uint32_t waited = 0u;

	memset(a, 0, sizeof(*a));
	a->list = list;
	arm_list(ops, ctx, layout, channel, list);
	a->frcnt0 = frcnt_of(rd(ops, ctx, status_of(layout, channel)));
	for (;;) {
		a->frcnt1 = frcnt_of(rd(ops, ctx, status_of(layout, channel)));
		a->steps = frcnt_steps(a->frcnt1, a->frcnt0);
		if (a->steps >= DTV_HVS_FRAMES_TAKEN) {
			a->stepped = true;
			break;
		}
		if (waited >= wait_ms) {
			break;
		}
		ops->delay_ms(ctx, DTV_HVS_WAIT_POLL_MS);
		waited += DTV_HVS_WAIT_POLL_MS;
	}
	a->lact = rd(ops, ctx, dl_of(layout, channel)) & DTV_HVS_LIST_MASK;
	a->latched = a->lact == list;
	a->taken = a->stepped && a->latched;
}

enum dtv_hvs_flip_result dtv_hvs_flip_test(struct dtv_hvs_flip *out, const struct dtv_hvs_ops *ops,
					   void *ctx, uint32_t layout, uint32_t channel,
					   uint64_t address, void (*hold)(void *ctx),
					   uint32_t wait_ms)
{
	struct dtv_hvs_snapshot s;
	struct dtv_hvs_flip f;
	uint32_t first_free, slot, i, again;
	bool ok, compose;

	memset(&f, 0, sizeof(f));
	f.result = DTV_HVS_FLIP_REFUSED;
	f.why = "a register did not answer";
	f.address = address;

	/* --- Every doubt is settled before the first write --------------------------------------
	 */
	ok = dtv_hvs_snapshot(&s, ops, ctx, layout, channel);
	if (ok && !s.ch.enabled) {
		f.why = "the channel is disabled";
		ok = false;
	}
	if (ok && s.ch.mode == 0u) {
		f.why = "the channel is not running";
		ok = false;
	}
	if (ok && !s.plane.ok) {
		f.why = "the first plane is not a linear unscaled RGBA8888 one";
		ok = false;
	}
	compose = ok && s.plane.ok && s.plane.next == DTV_HVS_FW_NEXT &&
		  (s.plane.control & DTV_HVS_UNITY) != 0u;
	if (ok && !compose &&
	    (s.plane.next != DTV_HVS_PLANE_NEXT ||
	     s.ch.list + DTV_HVS_COPY_WORDS > DTV_HVS_DLIST_WORDS ||
	     (rd(ops, ctx, dlist_of(s.ch.list + DTV_HVS_PLANE_WORDS)) & DTV_HVS_W_END) == 0u ||
	     (rd(ops, ctx, dlist_of(s.ch.list + s.plane.next)) & DTV_HVS_W_TERMINATOR) !=
		 DTV_HVS_W_END)) {
		/*
		 * The copy is one plane of 8 words, its END word (word 8) and the list's
		 * (word 9, where NEXT names): all three, and nothing but.  Pectin writes both
		 * END words (P/hdmi_kms_bcm2712.cpp:474-475).  The plane's own must be there,
		 * for the HVS ends the plane on it; and the word NEXT names must be the list's
		 * END word: a second plane there would be cut off by the copy, and the HVS
		 * would run on into whatever follows.
		 */
		f.why = "the list is not one plane and its END word";
		ok = false;
	}
	if (ok && (s.plane.width > DTV_HVS_AXIS_MAX || s.plane.height > DTV_HVS_AXIS_MAX)) {
		f.why = "the plane is larger than 4096x4096";
		ok = false;
	}
	if (ok && address > ((DTV_HVS_ADDRESS_MAX << 32) | 0xffffffffull)) {
		f.why = "the address does not fit in 40 bits";
		ok = false;
	}
	if (ok && address == 0u) {
		/* No buffer: the HVS would scan the first bytes of memory as a frame. */
		f.why = "the address is zero";
		ok = false;
	}
	if (ok && !dtv_hvs_free_word(&first_free, ops, ctx, layout)) {
		f.why = "no free word after the firmware's lists";
		ok = false;
	}
	if (ok && compose && first_free > DTV_HVS_COMPOSE_SLOT) {
		f.why = "the firmware's lists reach past Pectin's list base";
		ok = false;
	}
	/*
	 * The copy may lie past the firmware's lists only if the list it is copied from is
	 * one of those that were walked.  dtv_hvs_free_word reads DL again: had the firmware
	 * latched another list since the snapshot, the list of the snapshot would not have
	 * been walked, and the copy could land on it.
	 */
	if (ok && (rd(ops, ctx, dl_of(layout, channel)) & DTV_HVS_LIST_MASK) != s.ch.list) {
		f.why = "the channel changed lists under the test";
		ok = false;
	}
	if (!ok) {
		*out = f;
		return f.result;
	}

	/* --- The copy: the list of the firmware's, its pointer words alone changed ---------------
	 */
	slot = compose ? DTV_HVS_COMPOSE_SLOT : first_free;
	f.slot = slot;
	f.words = DTV_HVS_COPY_WORDS;
	f.original = s.ch.list;
	for (i = 0u; i < DTV_HVS_COPY_WORDS; i++) {
		uint32_t word = rd(ops, ctx, dlist_of(s.ch.list + i));

		if (compose && i == 0u) {
			word = (word & ~DTV_HVS_NEXT_MASK) | (DTV_HVS_PLANE_NEXT << 24);
		} else if (compose && i == 4u) {
			word = DTV_HVS_CONTEXT;
		} else if (compose && i >= DTV_HVS_PLANE_WORDS) {
			word = DTV_HVS_W_END; /* the plane's END, then the list's */
		} else if (i == DTV_HVS_W_PTR0) {
			word = (word & ~DTV_HVS_PTR0_ADDR_MASK) | (uint32_t)(address >> 32);
		} else if (i == DTV_HVS_W_PTR1) {
			word = (uint32_t)address;
		}
		wr(ops, ctx, dlist_of(slot + i), word);
	}

	/* --- Ours, then the firmware's again ----------------------------------------------------
	 */
	if (wait_ms > DTV_HVS_WAIT_MAX_MS) {
		wait_ms = DTV_HVS_WAIT_MAX_MS;
	}
	arm_and_wait(&f.ours, ops, ctx, layout, channel, slot, wait_ms);
	if (hold != NULL) {
		hold(ctx);
	}
	/*
	 * The firmware's list is armed again whatever came of ours, so that the channel never
	 * keeps a list of this test's: a list of ours that was not taken is left behind as
	 * well.  It is the list the channel ran before, unless the firmware moved on to
	 * another meanwhile: then it is that one.
	 */
	again = rd(ops, ctx, dl_of(layout, channel)) & DTV_HVS_LIST_MASK;
	if (again != slot && again != f.original) {
		f.original = again;
	}
	arm_and_wait(&f.back, ops, ctx, layout, channel, f.original, wait_ms);
	if (!f.ours.taken || !f.back.taken) {
		f.result = !f.ours.taken ? DTV_HVS_FLIP_NOT_TAKEN : DTV_HVS_FLIP_NOT_RESTORED;
	} else {
		f.result = DTV_HVS_FLIP_OK;
	}
	f.why = "";
	*out = f;
	return f.result;
}

/* ---- The scaled picture ---------------------------------------------------------------------- */

bool dtv_hvs_place(struct dtv_hvs_place *out, uint32_t src_w, uint32_t src_h, uint32_t out_w,
		   uint32_t out_h)
{
	uint32_t across, down;

	memset(out, 0, sizeof(*out));
	if (src_w == 0u || src_h == 0u || src_w > out_w || src_h > out_h ||
	    out_w > DTV_HVS_AXIS_MAX || out_h > DTV_HVS_AXIS_MAX) {
		return false;
	}
	/* The largest rectangle of the picture's aspect ratio, rounded to the nearest pixel
	 * (P/hvs_plane.hpp:128-133, Desktop).  4096 x 4096 fits in 32 bits. */
	across = src_w * out_h;
	down = src_h * out_w;
	out->width = across < down ? (across + src_h / 2u) / src_h : out_w;
	out->height = down < across ? (down + src_w / 2u) / src_w : out_h;
	out->x = (out_w - out->width) / 2u;
	out->y = (out_h - out->height) / 2u;
	return true;
}

/*
 * Eight phases of a linear filter, sampled at the phases' centres: four taps of 9 bits a phase,
 * three taps a word, normalized to 256.  The second half mirrors the first about word 5 (P/
 * hvs_plane.hpp:18-32, coefficient_word).
 */
uint32_t dtv_hvs_filter_word(uint32_t i)
{
	uint32_t start, tap, j, value = 0u;

	if (i >= DTV_HVS_FILTER_WORDS) {
		return 0u;
	}
	if (i == 5u) {
		return 240u | (240u << 9);
	}
	start = 3u * (i < 5u ? i : 10u - i);
	for (j = 0u; j < 3u; j++) {
		tap = start + j;
		if (tap >= 8u) {
			value |= (16u + 32u * (tap - 8u)) << (9u * j);
		}
	}
	return value;
}

/* The scaler's word of one axis: the step in 16.16, even, and the phase that spreads what the
 * step's rounding lost (P/hvs_plane.hpp:45-52, 109-111).  in, out in 1..4096 and 2 * in <= 3 * out
 * (shrunk by at most a third, so the step fits in bits 24:8 without a trapezoid filter). */
static uint32_t ppf_word(uint32_t in, uint32_t out)
{
	uint32_t step = ((in << 16) / out) & ~1u;
	uint32_t lost = ((in << 16) - step * out) >> 11;

	return DTV_HVS_PPF_ON | (step << 8) | ((lost - 32u) & 127u);
}

uint32_t dtv_hvs_build_scaled_rect(uint32_t words[DTV_HVS_SCALED_MAX], const uint32_t base[8],
				   uint32_t src_w, uint32_t src_h, const struct dtv_hvs_place *dst,
				   uint32_t out_w, uint32_t out_h, uint32_t lines, uint32_t filter)
{
	uint32_t n = 0u;
	uint32_t i, mode;
	bool h, v;

	if (dst == NULL || src_w == 0u || src_h == 0u || out_w == 0u || out_h == 0u ||
	    out_w > DTV_HVS_AXIS_MAX || out_h > DTV_HVS_AXIS_MAX || src_w > out_w ||
	    src_h > out_h || dst->width == 0u || dst->height == 0u || dst->x > out_w ||
	    dst->width > out_w - dst->x || dst->y > out_h || dst->height > out_h - dst->y) {
		return 0u;
	}
	/* The polyphase filter handles upscaling and downscaling by at most a third (a steeper
	 * shrink needs Pectin's trapezoid filter, which is not built here). */
	if (src_w * 2u > dst->width * 3u || src_h * 2u > dst->height * 3u) {
		return 0u;
	}
	h = src_w != dst->width;
	v = src_h != dst->height;
	if ((h || v) && (filter > DTV_HVS_DLIST_WORDS - DTV_HVS_FILTER_WORDS)) {
		return 0u;
	}
	words[n++] = base[0] & ~(DTV_HVS_W_UNITY | DTV_HVS_W_SCL_MASK | DTV_HVS_NEXT_MASK);
	if (h || v) {
		mode = h && v ? DTV_HVS_SCL_HPPF_VPPF : (h ? DTV_HVS_SCL_HPPF : DTV_HVS_SCL_VPPF);
		words[0] |= (mode << DTV_HVS_W_SCL0_SHIFT) | (mode << DTV_HVS_W_SCL1_SHIFT);
	} else {
		words[0] |= DTV_HVS_W_UNITY;
	}
	words[n++] = (dst->y << 16) | dst->x;
	words[n++] = base[2]; /* the alpha, whose place differs between C0 and D0: kept */
	if (h || v) {
		words[n++] = ((dst->height - 1u) << 16) | (dst->width - 1u);
	}
	words[n++] = ((src_h - 1u) << 16) | (src_w - 1u);
	words[n++] = DTV_HVS_CONTEXT;
	words[n++] = base[DTV_HVS_W_PTR0];
	words[n++] = base[DTV_HVS_W_PTR1];
	words[n++] = base[DTV_HVS_W_PITCH];
	if (v) {
		words[n++] = lines;
	}
	if (h) {
		words[n++] = ppf_word(src_w, dst->width);
	}
	if (v) {
		words[n++] = ppf_word(src_h, dst->height);
		words[n++] = DTV_HVS_CONTEXT;
	}
	if (h || v) {
		for (i = 0u; i < 4u; i++) {
			words[n++] = filter;
		}
	}
	words[n++] = DTV_HVS_W_END; /* the plane's, which NEXT counts */
	words[0] |= n << DTV_HVS_W_NEXT_SHIFT;
	words[n++] = DTV_HVS_W_END; /* the list's, where NEXT names */
	return n;
}

uint32_t dtv_hvs_build_scaled(uint32_t words[DTV_HVS_SCALED_MAX], const uint32_t base[8],
			      uint32_t src_w, uint32_t src_h, uint32_t out_w, uint32_t out_h,
			      uint32_t lines, uint32_t filter)
{
	struct dtv_hvs_place at;

	if (!dtv_hvs_place(&at, src_w, src_h, out_w, out_h)) {
		return 0u;
	}
	return dtv_hvs_build_scaled_rect(words, base, src_w, src_h, &at, out_w, out_h, lines,
					 filter);
}

/* The list of the ring's buffer i. */
static uint32_t ring_list(uint32_t i)
{
	return DTV_HVS_RING_LIST0 + i * DTV_HVS_RING_STRIDE;
}

/*
 * The ring buffer whose list is `list`: one of the scaler's, below its count, or
 * DTV_HVS_RING_NONE.  It is ours on the scaler's channel only, which the callers know: they
 * read that channel's registers, or walk the others' lists.
 */
static uint32_t ring_index(uint32_t list, const struct dtv_hvs_scaler *sc)
{
	uint32_t i;

	if (list < DTV_HVS_RING_LIST0 ||
	    list >= DTV_HVS_RING_LIST0 + DTV_HVS_RING_MAX * DTV_HVS_RING_STRIDE) {
		return DTV_HVS_RING_NONE;
	}
	i = (list - DTV_HVS_RING_LIST0) / DTV_HVS_RING_STRIDE;
	if (ring_list(i) != list || i >= sc->ring) {
		return DTV_HVS_RING_NONE;
	}
	return i;
}

/* A list of ours: one of the two scaled ones, or one of the ring's. */
static bool ours_list(uint32_t list, const struct dtv_hvs_scaler *sc)
{
	return list == DTV_HVS_SCALED_LIST0 || list == DTV_HVS_SCALED_LIST1 ||
	       ring_index(list, sc) != DTV_HVS_RING_NONE;
}

/*
 * Whether the words [first, end) are nobody's: every list that is running or armed on any
 * channel is walked, ours apart (Pectin's secondary_cursor_slots_free, P/
 * display_bcm2712.cpp:2990-3019).
 */
static bool words_free(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx,
		       uint32_t first, uint32_t end)
{
	uint32_t channel, h, e;

	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		uint32_t heads[2];

		heads[0] = rd(ops, ctx, dl_of(sc->layout, channel)) & DTV_HVS_LIST_MASK;
		heads[1] = rd(ops, ctx, lptrs_of(sc->layout, channel)) & DTV_HVS_LIST_MASK;
		for (h = 0u; h < 2u; h++) {
			if (channel == sc->channel && ours_list(heads[h], sc)) {
				continue;
			}
			if (!walk_list(&e, ops, ctx, heads[h]) || (heads[h] < end && e >= first)) {
				return false;
			}
		}
	}
	return true;
}

/* Find the channel whose list scans the frame, whole and unscaled, as the firmware leaves it.
 * NULL and *sc ready, or why not. */
static const char *scaler_find(struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx,
			       uint64_t address, uint32_t pitch)
{
	struct dtv_hvs_snapshot s;
	uint32_t channel, i;
	bool bars = sc->bars;	  /* a background bit of ours stays ours to clear */
	uint32_t ring = sc->ring; /* and a ring of ours stays its callers' to drop */

	memset(sc, 0, sizeof(*sc));
	sc->bars = bars;
	sc->ring = ring;
	sc->layout = dtv_hvs_identify(ops, ctx);
	if (sc->layout == 0u) {
		return "the HVS is of neither layout";
	}
	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		if (dtv_hvs_snapshot(&s, ops, ctx, sc->layout, channel) && s.ch.enabled &&
		    s.ch.mode != 0u && s.plane.ok && s.plane.address == address) {
			break;
		}
	}
	if (channel == DTV_HVS_CHANNELS) {
		return "no running channel scans the console's frame, unscaled";
	}
	if (channel >= DTV_HVS_PORTS) {
		return "the channel is not one of the two whose line buffer is known";
	}
	if (s.plane.x != 0u || s.plane.y != 0u || s.plane.width != s.ch.width ||
	    s.plane.height != s.ch.height || s.plane.width > DTV_HVS_AXIS_MAX ||
	    s.plane.height > DTV_HVS_AXIS_MAX) {
		return "the firmware's plane is not the whole output";
	}
	if (s.plane.pitch != pitch) {
		return "the firmware's plane has not the console's pitch";
	}
	sc->channel = channel;
	sc->original = s.ch.list;
	sc->pitch = pitch;
	sc->out_w = s.ch.width;
	sc->out_h = s.ch.height;
	for (i = 0u; i < DTV_HVS_PLANE_WORDS; i++) {
		sc->base[i] = rd(ops, ctx, dlist_of(s.ch.list + i));
	}
	sc->ready = true;
	return NULL;
}

/* Words of ours in the list memory, those that are there already left alone: the filter is
 * read by the HVS while a scaled list runs. */
static void put_words(const struct dtv_hvs_ops *ops, void *ctx, uint32_t at, const uint32_t *words,
		      uint32_t count)
{
	uint32_t i;

	for (i = 0u; i < count; i++) {
		if (rd(ops, ctx, dlist_of(at + i)) != words[i]) {
			wr(ops, ctx, dlist_of(at + i), words[i]);
		}
	}
}

/* The background bit of the channel, set for a picture with bars around it.  Only a bit that
 * was clear is set, and only that one is cleared again: sc->bars says it is ours. */
static void set_bars(struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx, bool on)
{
	uint32_t off = ctrl_of(sc->layout, sc->channel) + DTV_HVS_CTRL1;
	uint32_t was = rd(ops, ctx, off);
	bool set = (was & DTV_HVS_CTRL1_BGENB) != 0u;

	if (on == set || (!on && !sc->bars)) {
		return;
	}
	wr(ops, ctx, off, was ^ DTV_HVS_CTRL1_BGENB);
	sc->bars = on;
}

enum dtv_hvs_scale_result dtv_hvs_scale_rect(struct dtv_hvs_scale *out, struct dtv_hvs_scaler *sc,
					     const struct dtv_hvs_ops *ops, void *ctx,
					     uint64_t address, uint32_t pitch, uint32_t src_w,
					     uint32_t src_h, const struct dtv_hvs_place *dst,
					     uint32_t wait_ms)
{
	uint32_t words[DTV_HVS_SCALED_MAX];
	uint32_t filter[DTV_HVS_FILTER_WORDS];
	uint32_t count = 0u;
	uint32_t ctrl1_off, armed, target, i;
	bool native, had_bars, need_bars = false;

	memset(out, 0, sizeof(*out));
	out->result = DTV_HVS_SCALE_REFUSED;

	/* --- Every doubt is settled before the first write -------------------------------------
	 */

	if (sc->ready) {
		out->from = rd(ops, ctx, dl_of(sc->layout, sc->channel)) & DTV_HVS_LIST_MASK;
	}
	if (!sc->ready || (out->from != sc->original && !ours_list(out->from, sc))) {
		/*
		 * The first call, or the firmware moved to another list meanwhile: the channel is
		 * looked for anew, and a ring of ours, built from the former list, is lost.
		 */
		out->why = scaler_find(sc, ops, ctx, address, pitch);
		if (out->why != NULL) {
			return out->result;
		}
		sc->ring = 0u;
		out->from = sc->original;
	}
	out->channel = sc->channel;
	if (dst == NULL) {
		native = (src_w == 0u && src_h == 0u) || (src_w == sc->out_w && src_h == sc->out_h);
		if (native) {
			src_w = sc->out_w;
			src_h = sc->out_h;
		}
		if (!dtv_hvs_place(&out->place, src_w, src_h, sc->out_w, sc->out_h)) {
			out->why = "the picture is empty, or larger than the output";
			return out->result;
		}
	} else {
		if (src_w == 0u || src_h == 0u || src_w > sc->out_w || src_h > sc->out_h) {
			out->why = "the picture is empty, or larger than the output";
			return out->result;
		}
		if (dst->width == 0u || dst->height == 0u || dst->x > sc->out_w ||
		    dst->width > sc->out_w - dst->x || dst->y > sc->out_h ||
		    dst->height > sc->out_h - dst->y) {
			out->why = "the destination rectangle is empty, or outside the output";
			return out->result;
		}
		if (src_w * 2u > dst->width * 3u || src_h * 2u > dst->height * 3u) {
			out->why = "the scale factor is past the polyphase filter's limit";
			return out->result;
		}
		out->place = *dst;
		native = src_w == sc->out_w && src_h == sc->out_h && dst->x == 0u && dst->y == 0u &&
			 dst->width == sc->out_w && dst->height == sc->out_h;
	}
	armed = rd(ops, ctx, lptrs_of(sc->layout, sc->channel)) & DTV_HVS_LIST_MASK;
	target = sc->original;
	if (!native) {
		if (!words_free(sc, ops, ctx, DTV_HVS_SCALED_LIST0, DTV_HVS_SCALED_END)) {
			out->why = "the list memory of the scaled lists is not known to be free";
			return out->result;
		}
		/* A list that neither runs nor is armed for the next frame. */
		target = DTV_HVS_SCALED_LIST0;
		if (out->from == target || armed == target) {
			target = DTV_HVS_SCALED_LIST1;
		}
		if (out->from == target || armed == target) {
			out->why = "both scaled lists are in use";
			return out->result;
		}
		count = dtv_hvs_build_scaled_rect(
		    words, sc->base, src_w, src_h, &out->place, sc->out_w, sc->out_h,
		    sc->channel * DTV_HVS_PORT_LINES, DTV_HVS_SCALED_FILTER);
		if (count == 0u) {
			out->why = "the scaled plane could not be built";
			return out->result;
		}
		need_bars = out->place.x != 0u || out->place.y != 0u ||
			    out->place.width != sc->out_w || out->place.height != sc->out_h;
	}

	/* --- The words, then the arm ------------------------------------------------------------
	 */

	if (wait_ms > DTV_HVS_WAIT_MAX_MS) {
		wait_ms = DTV_HVS_WAIT_MAX_MS;
	}
	ctrl1_off = ctrl_of(sc->layout, sc->channel) + DTV_HVS_CTRL1;
	out->ctrl1_was = rd(ops, ctx, ctrl1_off);
	had_bars = sc->bars;
	if (!native) {
		for (i = 0u; i < DTV_HVS_FILTER_WORDS; i++) {
			filter[i] = dtv_hvs_filter_word(i);
		}
		put_words(ops, ctx, DTV_HVS_SCALED_FILTER, filter, DTV_HVS_FILTER_WORDS);
		put_words(ops, ctx, target, words, count);
	}
	if (need_bars) {
		set_bars(sc, ops, ctx, true); /* before the list that leaves pixels uncovered */
	}
	out->frcnt = frcnt_of(rd(ops, ctx, status_of(sc->layout, sc->channel)));
	arm_and_wait(&out->arm, ops, ctx, sc->layout, sc->channel, target, wait_ms);
	out->result = out->arm.taken ? DTV_HVS_SCALE_OK : DTV_HVS_SCALE_NOT_TAKEN;
	if (!out->arm.taken && !native) {
		out->rolled_back = true;
		arm_and_wait(&out->back, ops, ctx, sc->layout, sc->channel, out->from, wait_ms);
		need_bars = had_bars;
	}
	/* The bit goes only once the list that needed it is no longer the one running. */
	if (!need_bars && (out->arm.taken || out->back.taken)) {
		set_bars(sc, ops, ctx, false);
	}
	out->ctrl1 = rd(ops, ctx, ctrl1_off);
	return out->result;
}

enum dtv_hvs_scale_result dtv_hvs_scale(struct dtv_hvs_scale *out, struct dtv_hvs_scaler *sc,
					const struct dtv_hvs_ops *ops, void *ctx, uint64_t address,
					uint32_t pitch, uint32_t src_w, uint32_t src_h,
					uint32_t wait_ms)
{
	return dtv_hvs_scale_rect(out, sc, ops, ctx, address, pitch, src_w, src_h, NULL, wait_ms);
}

/* ---- The ring of screen buffers -------------------------------------------------------------- */

/* Whether the scaler has a ring to act on. */
static bool has_ring(const struct dtv_hvs_scaler *sc)
{
	return sc->ready && sc->ring != 0u;
}

const char *dtv_hvs_ring_set(struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx,
			     uint64_t frame, uint32_t pitch, const uint64_t *address,
			     uint32_t count)
{
	uint32_t words[DTV_HVS_SCALED_MAX];
	const char *why;
	uint32_t from = DTV_HVS_RING_NONE;
	uint32_t i, j, n, w, h;

	/* --- Every doubt is settled before the first write --------------------------------------
	 */

	if (count < 2u || count > DTV_HVS_RING_MAX) {
		return "the ring takes 2 to 3 buffers";
	}
	if (address == NULL) {
		return "no address was given";
	}
	for (i = 0u; i < count; i++) {
		if (address[i] == 0u) {
			return "an address is zero";
		}
		if (address[i] > ((DTV_HVS_ADDRESS_MAX << 32) | 0xffffffffull)) {
			return "an address does not fit in 40 bits";
		}
		if ((address[i] & (DTV_HVS_RING_ALIGN - 1u)) != 0u) {
			return "an address is not aligned on 4096 bytes";
		}
		if (address[i] == frame) {
			return "a buffer is the console's frame itself";
		}
		for (j = 0u; j < i; j++) {
			if (address[j] == address[i]) {
				return "twice the same address";
			}
		}
	}
	if (sc->ready) {
		from = rd(ops, ctx, dl_of(sc->layout, sc->channel)) & DTV_HVS_LIST_MASK;
	}
	if (!sc->ready || (from != sc->original && !ours_list(from, sc))) {
		/* As dtv_hvs_scale() finds it: the first call, or the firmware moved on meanwhile,
		 * and a ring built from the former list is lost. */
		why = scaler_find(sc, ops, ctx, frame, pitch);
		if (why != NULL) {
			return why;
		}
		sc->ring = 0u;
	}
	if (sc->ring != 0u) {
		return "a ring is written already";
	}
	/* The plane unscaled: a source of the output's own size needs no scaler word. */
	w = sc->out_w;
	h = sc->out_h;
	n = dtv_hvs_build_scaled(words, sc->base, w, h, w, h, 0u, 0u);
	if (n != DTV_HVS_COPY_WORDS) {
		return "the ring's lists are not ten words";
	}
	if (!words_free(sc, ops, ctx, DTV_HVS_RING_LIST0,
			DTV_HVS_RING_LIST0 + count * DTV_HVS_RING_STRIDE)) {
		return "the list memory of the ring is not known to be free";
	}

	/* --- The lists, each read back as it is written ------------------------------------------
	 */

	for (i = 0u; i < count; i++) {
		words[DTV_HVS_W_PTR0] = (sc->base[DTV_HVS_W_PTR0] & ~DTV_HVS_PTR0_ADDR_MASK) |
					(uint32_t)(address[i] >> 32);
		words[DTV_HVS_W_PTR1] = (uint32_t)address[i];
		put_words(ops, ctx, ring_list(i), words, n);
		for (j = 0u; j < n; j++) {
			if (rd(ops, ctx, dlist_of(ring_list(i) + j)) != words[j]) {
				return "a word of the ring's lists did not read back";
			}
		}
	}
	sc->ring = count;
	return NULL;
}

uint32_t dtv_hvs_ring_free(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops,
			   void *ctx)
{
	uint32_t armed, running, i;

	if (!has_ring(sc)) {
		return DTV_HVS_RING_NONE;
	}
	/*
	 * LPTRS is read first and DL second.  LPTRS is written by us alone: its value cannot move
	 * under this call, and it is what the next frame start latches into DL.  So a frame that
	 * starts between the two readings makes DL name the armed list, and the buffer DL named
	 * before is then already really free, the HVS having left it; without such a frame it is
	 * believed free a call later at the earliest.  Either way, the two values read are every
	 * list the HVS can scan from now on, so no buffer it scans is ever returned.
	 */
	armed = rd(ops, ctx, lptrs_of(sc->layout, sc->channel));
	running = rd(ops, ctx, dl_of(sc->layout, sc->channel));
	if (armed == DTV_HVS_RING_NONE || running == DTV_HVS_RING_NONE) {
		return DTV_HVS_RING_NONE; /* a register that did not answer */
	}
	armed &= DTV_HVS_LIST_MASK;
	running &= DTV_HVS_LIST_MASK;
	if (running != sc->original && !ours_list(running, sc)) {
		return DTV_HVS_RING_NONE; /* the firmware moved on */
	}
	for (i = 0u; i < sc->ring && i < DTV_HVS_RING_MAX; i++) {
		if (ring_list(i) != armed && ring_list(i) != running) {
			return i;
		}
	}
	return DTV_HVS_RING_NONE;
}

bool dtv_hvs_ring_arm(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx,
		      uint32_t i)
{
	uint32_t running;

	if (!has_ring(sc) || i >= sc->ring || i >= DTV_HVS_RING_MAX) {
		return false;
	}
	running = rd(ops, ctx, dl_of(sc->layout, sc->channel)) & DTV_HVS_LIST_MASK;
	if (running != sc->original && !ours_list(running, sc)) {
		return false; /* the firmware moved on */
	}
	arm_list(ops, ctx, sc->layout, sc->channel, ring_list(i));
	return true;
}

uint32_t dtv_hvs_ring_running(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops,
			      void *ctx)
{
	uint32_t running;

	if (!has_ring(sc)) {
		return DTV_HVS_RING_NONE;
	}
	running = rd(ops, ctx, dl_of(sc->layout, sc->channel)) & DTV_HVS_LIST_MASK;
	return ring_index(running, sc);
}

void dtv_hvs_ring_home(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx)
{
	if (!has_ring(sc)) {
		return;
	}
	arm_list(ops, ctx, sc->layout, sc->channel, sc->original);
}
