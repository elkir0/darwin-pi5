/*
 * The HVS (Hardware Video Scaler) of BCM2712, in darwin-pi5: a core that reads the firmware's
 * display list and proves one page flip, and reaches the registers only through struct
 * dtv_hvs_ops.
 *
 * See dtv_hvs.c for the register map and the sources.  The core is C11 with no kernel header:
 * the same file is built in the kext (by DtvHvs.cpp) and on the host over a fake register file
 * (tests/dtv_hvs_host.c).  It allocates nothing of its own, has no floating point, no recursion
 * and no VLA, and keeps its state in a struct the caller owns.
 *
 * SAFE BY DESIGN: this core never takes the display over.  The only things it ever writes are
 * words of the list memory that no list of the firmware's reaches, the channel's list pointer
 * register (LPTRS) and, for a scaled picture with bars around it, the one bit of the channel's
 * CTRL1 that fills the background (put back as it was when the bars go).  Every doubt -- a
 * disabled channel, a format that is not a 32-bit RGB one, a plane larger than 4096x4096, a
 * list that does not end where it should, memory that cannot be proved free -- is answered by
 * writing nothing at all.
 */

#ifndef DTV_HVS_H
#define DTV_HVS_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* The block of the SoC the HVS is, as the Raspberry Pi DTS describes it (hvs@107c580000,
 * 0x1a000 bytes).  The shell adds the base of the SoC, 0x10_00000000. */
#define DTV_HVS_BASE 0x7c580000u    /* the DTS's address */
#define DTV_HVS_LEN 0x1a000u	    /* the DTS's size */
#define DTV_HVS_CHANNELS 3u	    /* HDMI0, HDMI1 and the third output */
#define DTV_HVS_DLIST 0x4000u	    /* the list memory, from this offset: 32-bit words */
#define DTV_HVS_DLIST_WORDS 0x1000u /* a list address has 12 bits, so this many words */

/* The layouts of the HVS, by the identifier in the version register's low byte.  A value
 * that is neither is a doubt: no channel register is then where this core expects. */
#define DTV_HVS_ID_C0 0x53u /* BCM2712 C0 */
#define DTV_HVS_ID_D0 0x54u /* BCM2712 D0 */

/* The boot argument dtvhvs=0|1|2 (the shell reads it): 0 or absent, nothing at all; 1, the
 * snapshot of every channel is logged; 2, and one flip is proved. */
#define DTV_HVS_MODE_OFF 0u
#define DTV_HVS_MODE_READ 1u
#define DTV_HVS_MODE_FLIP 2u

/*
 * What the core needs of the board.  rd32 and wr32 take an offset in the HVS block, in bytes.
 * delay_ms blocks at least that long and advances now_ms with it.  now_ms is monotonic and
 * wraps: every duration is a difference.  None of them is called from a hard interrupt.
 */
struct dtv_hvs_ops {
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void (*wr32)(void *ctx, uint32_t off, uint32_t val);
	void (*delay_ms)(void *ctx, uint32_t ms);
	uint32_t (*now_ms)(void *ctx);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/* A channel's registers, decoded. */
struct dtv_hvs_channel {
	bool enabled;	 /* CTRL0 bit 31, ENB */
	bool readable;	 /* the registers answered: false and nothing else is to be believed */
	uint32_t ctrl;	 /* CTRL0 as read */
	uint32_t status; /* STATUS as read */
	uint32_t mode;	 /* STATUS bits 14:13: 0 disabled, 1 init, 2 run, 3 EOF */
	uint32_t frcnt;	 /* STATUS bits 21:16: the frame counter, six bits */
	uint32_t head;	 /* LPTRS bits 11:0: the list armed for the next frame */
	uint32_t list;	 /* DL bits 11:0: the list the HVS runs now, latched */
	uint32_t width;	 /* CTRL0 bits 28:16, plus one; 0 when the channel is disabled */
	uint32_t height; /* CTRL0 bits 12:0, plus one; 0 when the channel is disabled */
};

/* The first plane of a list, decoded as Pectin's read_c0_linear_plane does: one plane, linear,
 * unscaled, RGBA8888. */
struct dtv_hvs_plane {
	bool ok;	  /* the words are such a plane; false and nothing else is to be believed */
	uint32_t control; /* word 0 as read */
	uint32_t next;	  /* word 0 bits 29:24: words to the next plane, its END word included */
	uint32_t x, y;	  /* word 1: the position */
	uint32_t width;	  /* word 3 bits 12:0, plus one */
	uint32_t height;  /* word 3 bits 28:16, plus one */
	uint32_t pointer0; /* word 5: bits 7:0 are the address's bits 39:32 */
	uint32_t pointer1; /* word 6: the address's bits 31:0 */
	uint64_t address;  /* the pixels, a bus address of 40 bits */
	uint32_t pitch;	   /* word 7 bits 16:0, in bytes */
};

/* A channel and the first plane of the list it runs. */
struct dtv_hvs_snapshot {
	uint32_t channel; /* 0..2 */
	struct dtv_hvs_channel ch;
	struct dtv_hvs_plane plane; /* of the list DL names */
};

/* What the flip test saw, step by step. */
struct dtv_hvs_arm {
	uint32_t list;	 /* the list armed */
	uint32_t frcnt0; /* the frame counter, read right after the arm */
	uint32_t frcnt1; /* the frame counter when the wait ended */
	uint32_t steps;	 /* frcnt1 - frcnt0, modulo 64 */
	uint32_t lact;	 /* DL when the wait ended */
	bool stepped;	 /* the counter stepped twice or more since the arm */
	bool latched;	 /* DL names the list armed */
	bool taken;	 /* both: the HVS runs the list armed */
};

enum dtv_hvs_flip_result {
	DTV_HVS_FLIP_OK = 0,	       /* ours was taken, and the firmware's again */
	DTV_HVS_FLIP_REFUSED = 1,      /* a doubt before the first write: NOTHING was written */
	DTV_HVS_FLIP_NOT_TAKEN = 2,    /* ours was armed and not taken in time */
	DTV_HVS_FLIP_NOT_RESTORED = 3, /* taken, and the firmware's list not taken back in time */
};

struct dtv_hvs_flip {
	enum dtv_hvs_flip_result result;
	const char *why;	 /* when refused: the reason, for the log */
	uint32_t slot;		 /* the word index of the copy of ours */
	uint32_t words;		 /* the words copied into it: the plane's, both END words */
	uint32_t original;	 /* the firmware's list that was re-armed */
	uint64_t address;	 /* the address the copy points at */
	struct dtv_hvs_arm ours; /* the arm of the copy */
	struct dtv_hvs_arm back; /* the arm of the firmware's list again */
};

/*
 * The identifier of this HVS (DTV_HVS_ID_C0, DTV_HVS_ID_D0) or 0 when the version register
 * cannot be read or names neither layout.
 */
uint32_t dtv_hvs_identify(const struct dtv_hvs_ops *ops, void *ctx);

/*
 * Read a channel's registers and decode the first plane of the list it runs.  The registers
 * are read twice and must agree on the list: a list that moved under the read is not decoded
 * (Pectin's check, display_bcm2712.cpp:2011).  Returns false when the HVS is of neither layout
 * or a register did not answer; *out is then zeroed.
 */
bool dtv_hvs_snapshot(struct dtv_hvs_snapshot *out, const struct dtv_hvs_ops *ops, void *ctx,
		      uint32_t layout, uint32_t channel);

/* One log line for a snapshot. */
void dtv_hvs_format(const struct dtv_hvs_ops *ops, void *ctx, const struct dtv_hvs_snapshot *s);

/*
 * The first word index of the list memory that no list of the firmware's reaches: every list
 * that is latched (DL) or armed (LPTRS) on any channel is walked plane by plane to its END
 * word, as Pectin walks one to know whether its own slots are free (display_bcm2712.cpp
 * :2995-3012).  Returns false when any of them does not end within the list memory or loops:
 * the free region is then unknown, and nothing may be written to it.
 */
bool dtv_hvs_free_word(uint32_t *first_free, const struct dtv_hvs_ops *ops, void *ctx,
		       uint32_t layout);

/*
 * Prove one page flip on a channel.  The list the channel runs (DL) is copied into the list
 * memory after every list of the firmware's; in the copy alone, the pointer words are changed
 * to name `address`; the copy is armed in LPTRS, which the HVS takes at the start of its next
 * frame.  Then the firmware's list is armed again, the same way.  Each arm waits for the frame
 * counter to step twice, at most wait_ms (capped at 100 ms), then reads DL.
 *
 * Returns DTV_HVS_FLIP_OK when both were taken; DTV_HVS_FLIP_REFUSED, and writes NOTHING, when
 * anything is in doubt -- a channel that is not enabled and running, a first plane that is not
 * a linear unscaled RGBA8888 one of at most 4096x4096, a list of the firmware's that does not
 * end where its first word says, no free word for the copy, an address above 40 bits.
 *
 * `hold` is called between the two arms, and is where the caller keeps the copy on screen.
 */
enum dtv_hvs_flip_result dtv_hvs_flip_test(struct dtv_hvs_flip *out, const struct dtv_hvs_ops *ops,
					   void *ctx, uint32_t layout, uint32_t channel,
					   uint64_t address, void (*hold)(void *ctx),
					   uint32_t wait_ms);

/* ---- The scaled picture (dtvfbmodes=1) ------------------------------------------------------ */

/*
 * A picture of W x H at the top-left of the firmware's frame, at the frame's own address and
 * pitch, scaled by the HVS to the whole output with its aspect ratio kept: the signal and the
 * frame do not move, only the list of the channel does.  The words are those of Pectin's
 * hvs_plane.hpp (MIT, Copyright (c) 2026 pectin contributors), see dtv_hvs.c.
 */
#define DTV_HVS_FILTER_WORDS 11u /* the coefficients of the linear filter, in the list memory */
#define DTV_HVS_SCALED_MAX 19u	 /* the longest list built here, its two END words included */

/* The list memory this uses: two lists, so that the next one is never written over the one the
 * HVS runs, then the filter.  Pectin's own layout (display_bcm2712.cpp:171-179) from its second
 * list on: its first, 0x600, is dtv_hvs_flip_test()'s. */
#define DTV_HVS_SCALED_LIST0 0x630u
#define DTV_HVS_SCALED_LIST1 0x660u
#define DTV_HVS_SCALED_FILTER 0x690u

/* Where a picture goes on the output: centred, the largest of its aspect ratio. */
struct dtv_hvs_place {
	uint32_t x, y, width, height;
};

/* False when the picture is empty or larger than the output in either direction. */
bool dtv_hvs_place(struct dtv_hvs_place *out, uint32_t src_w, uint32_t src_h, uint32_t out_w,
		   uint32_t out_h);

/* The i-th word of the linear filter; i below DTV_HVS_FILTER_WORDS. */
uint32_t dtv_hvs_filter_word(uint32_t i);

/*
 * The list of one scaled plane, from the eight words `base` of an unscaled one (the firmware's):
 * its format, alpha and pointer are kept.  `lines` is the plane's place in the line buffer and
 * `filter` the word index of the filter.  Returns the number of words, both END words
 * included, or 0 when dtv_hvs_place() refuses the size.
 */
uint32_t dtv_hvs_build_scaled(uint32_t words[DTV_HVS_SCALED_MAX], const uint32_t base[8],
			      uint32_t src_w, uint32_t src_h, uint32_t out_w, uint32_t out_h,
			      uint32_t lines, uint32_t filter);

/*
 * The same scaled plane placed in a given destination rectangle `dst` of an out_w x out_h output
 * (for Underscan, where the whole surface is shrunk into a centred rectangle with black around
 * it).  The polyphase filter shrinks by at most a third in each direction (no trapezoid filter).
 * Returns the number of words, both END words included, or 0 on any invalid size, position,
 * scale factor or filter address.
 */
uint32_t dtv_hvs_build_scaled_rect(uint32_t words[DTV_HVS_SCALED_MAX], const uint32_t base[8],
				   uint32_t src_w, uint32_t src_h, const struct dtv_hvs_place *dst,
				   uint32_t out_w, uint32_t out_h, uint32_t lines, uint32_t filter);

/* What is kept between two calls: zeroed by the caller once, then the core's own. */
struct dtv_hvs_scaler {
	bool ready;	   /* the channel of the frame was found; the rest is to be believed */
	bool bars;	   /* CTRL1's background bit was set by us, and is ours to clear */
	uint32_t ring;	   /* the ring's lists that are written (2..DTV_HVS_RING_MAX); 0: no ring */
	uint32_t layout;   /* DTV_HVS_ID_C0 or DTV_HVS_ID_D0 */
	uint32_t channel;  /* the channel that scans the frame */
	uint32_t original; /* the firmware's list */
	uint32_t base[8];  /* its plane's words */
	uint32_t pitch;	   /* the frame's pitch, in bytes */
	uint32_t out_w, out_h;
};

enum dtv_hvs_scale_result {
	DTV_HVS_SCALE_OK = 0,	     /* the HVS runs the list asked */
	DTV_HVS_SCALE_REFUSED = 1,   /* a doubt: NOTHING was written */
	DTV_HVS_SCALE_NOT_TAKEN = 2, /* armed, and not taken in time: see dtv_hvs_scale() */
};

struct dtv_hvs_scale {
	enum dtv_hvs_scale_result result;
	const char *why;    /* when refused: the reason, for the log */
	uint32_t channel;   /* the channel armed */
	uint32_t from;	    /* the list it ran before */
	uint32_t frcnt;	    /* the frame counter before the arm */
	uint32_t ctrl1_was; /* CTRL1 before, and after */
	uint32_t ctrl1;
	bool rolled_back;	    /* `from` was armed again */
	struct dtv_hvs_place place; /* where the picture goes */
	struct dtv_hvs_arm arm;	    /* the arm of the list asked */
	struct dtv_hvs_arm back;    /* the arm of `from` again, when rolled_back */
};

/*
 * Show the src_w x src_h top-left of the frame at `address` (the console's, `pitch` bytes a row)
 * on the whole output, and keep it so.  src_w and src_h of the output's own size, or both 0, are
 * the firmware's own list again.
 *
 * The first call finds the channel whose list the firmware left scanning that frame; a list
 * that is neither the firmware's nor ours is looked at anew, and refused if it is not a plain
 * plane of that frame.  A list that is not taken within wait_ms (at most 100) is rolled back:
 * the list the channel ran before, the firmware's when no scaled one was armed, is armed again,
 * so that what is on screen stays the mode the caller is in.  The firmware's own list is the
 * exception: once asked it stays armed, taken in time or not, for it is the safe one.
 *
 * The caller serializes the calls.
 */
enum dtv_hvs_scale_result dtv_hvs_scale(struct dtv_hvs_scale *out, struct dtv_hvs_scaler *sc,
					const struct dtv_hvs_ops *ops, void *ctx, uint64_t address,
					uint32_t pitch, uint32_t src_w, uint32_t src_h,
					uint32_t wait_ms);

/*
 * The same, with an explicit destination rectangle `dst` on the output (the rest filled black via
 * CTRL1's background bit).  NULL `dst` behaves as dtv_hvs_scale().  A full-output `dst` with a
 * full-output source is the firmware's own list again.
 */
enum dtv_hvs_scale_result dtv_hvs_scale_rect(struct dtv_hvs_scale *out, struct dtv_hvs_scaler *sc,
					     const struct dtv_hvs_ops *ops, void *ctx,
					     uint64_t address, uint32_t pitch, uint32_t src_w,
					     uint32_t src_h, const struct dtv_hvs_place *dst,
					     uint32_t wait_ms);

/* ---- The ring of screen buffers ------------------------------------------------------------ */

/*
 * Buffers of our own, each with its display list written once: a flip is then one write, of
 * LPTRS, which the HVS takes at the start of its next frame.  DL names the list the HVS runs now,
 * so a buffer is free when neither DL nor LPTRS names its list.  The lists sit after the scaler's,
 * past its filter; DTV_HVS_RING_NONE names no buffer.
 */
#define DTV_HVS_RING_MAX 3u
#define DTV_HVS_RING_LIST0 0x6a0u /* after the scaler's filter, which ends at 0x69b */
#define DTV_HVS_RING_STRIDE 0x10u /* list i is at LIST0 + i * STRIDE; each is 10 words */
#define DTV_HVS_RING_NONE 0xffffffffu

/*
 * Write the lists of count buffers (2 at least, DTV_HVS_RING_MAX at most) of the frame's own
 * size and pitch.  NULL, or why not (then NOTHING was written and there is no ring).  The
 * channel must run the firmware's own list (or one of ours) of the console's frame `frame`, as
 * dtv_hvs_scale() finds it.
 */
const char *dtv_hvs_ring_set(struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx,
			     uint64_t frame, uint32_t pitch, const uint64_t *address,
			     uint32_t count);
/* A buffer the HVS neither runs nor has armed, or DTV_HVS_RING_NONE. */
uint32_t dtv_hvs_ring_free(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops,
			   void *ctx);
/*
 * Arm buffer i: one write, of LPTRS, no wait.  False and nothing written when there is no ring,
 * i is out of it, or the list the channel runs is neither the firmware's original nor one of
 * ours (the firmware moved).
 */
bool dtv_hvs_ring_arm(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx,
		      uint32_t i);
/* The buffer whose list the HVS runs now, or DTV_HVS_RING_NONE. */
uint32_t dtv_hvs_ring_running(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops,
			      void *ctx);
/*
 * The firmware's own list armed again: one write, no wait, no log.
 * Nothing without a ring.
 */
void dtv_hvs_ring_home(const struct dtv_hvs_scaler *sc, const struct dtv_hvs_ops *ops, void *ctx);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_HVS_H */
