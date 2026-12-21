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
 * SAFE BY DESIGN: this core never takes the display over.  The only two things it ever writes
 * are words of the list memory that no list of the firmware's reaches, and the channel's list
 * pointer register (LPTRS).  Every doubt -- a disabled channel, a format that is not a 32-bit
 * RGB one, a plane larger than 4096x4096, a list that does not end where it should, memory
 * that cannot be proved free -- is answered by writing nothing at all.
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

#if defined(__cplusplus)
}
#endif

#endif /* DTV_HVS_H */
