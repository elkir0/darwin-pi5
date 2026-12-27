/*
 * dtv_screen.h: the second screen (dtvscreen2=1|2) as decisions alone: what its thread does next,
 * from what the hot-plug line, macOS and the last step said.  The shell (DtvScreen.cpp) does the
 * steps, over dtv_kms.h; nothing here touches a register, macOS or a clock.
 *
 * C11 with no kernel header, no allocation, no floating point: built in the kext and on the host
 * (tests/dtv_screen_host.c).  The caller holds one lock around every call; a step runs without it,
 * so what macOS asks meanwhile is taken into account at the step's end.
 *
 * The order of things, and what is told when, after Pectin (MIT, Copyright (c) 2026 pectin
 * contributors), read at 8faf196: drivers/display/display_hotplug.hpp and poll_dual_connector()
 * of display_bcm2712.cpp.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_SCREEN_H
#define DTV_SCREEN_H

#include "dtv_timings.h"

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define DTV_SCREEN_AGREE 2u  /* readings of the hot-plug line in a row that make a change */
#define DTV_SCREEN_READS 3u  /* tries for an EDID, one a reading, before the list without one */
#define DTV_SCREEN_MISSES 4u /* signals that fail in a row before the port is given up */
#define DTV_SCREEN_LOSSES 3u /* signals that die once lit, for one monitor, before the same */

/* What stands behind the port. */
enum dtv_screen_source {
	DTV_SCREEN_NOTHING,
	DTV_SCREEN_MONITOR,
	DTV_SCREEN_BENCH, /* dtvscreen2=2: nothing, and the signal is lit all the same */
};

enum dtv_screen_step {
	DTV_SCREEN_WAIT,  /* nothing to do until something is said */
	DTV_SCREEN_END,	  /* the machine stops: dark, for good */
	DTV_SCREEN_GONE,  /* macOS is told that there is no display, then the port goes dark */
	DTV_SCREEN_DARK,  /* the display sleeps: dark, and macOS keeps it */
	DTV_SCREEN_READ,  /* the EDID, and the list of signals */
	DTV_SCREEN_LIGHT, /* the signal `target` on */
	DTV_SCREEN_TELL,  /* macOS is told of the display, with its list and its signal */
};

struct dtv_screen {
	bool bench;
	/* The hot-plug line. */
	bool reading, plugged, settled;
	uint32_t agree;
	/* Said from outside. */
	bool awake, ending;
	/* Where the port and macOS are. */
	enum dtv_screen_source source;
	bool failed; /* no signal goes: nothing more until a replug or a wake */
	bool dead;   /* given up until the machine starts again */
	bool told;   /* macOS has a display */
	bool ended;
	bool hold; /* no EDID, or no monitor any more: not before the next reading */
	uint32_t reads, misses, losses;
	uint32_t count;
	struct {
		uint32_t id, clock;
	} offer[DTV_TIMINGS_MAX];
	uint32_t target; /* the signal to have */
	uint32_t lit;	 /* the one that runs, 0: dark */
	uint32_t good;	 /* the last that ran for this monitor, 0: none */
	uint32_t known;	 /* the one macOS believes in */
	/* A mode macOS asked for, and waits for. */
	bool asking, answered, granted;
	uint32_t asked;
};

/* bench: dtvscreen2=2.  The display is awake at first. */
void dtv_screen_init(struct dtv_screen *s, bool bench);

/* One reading of the hot-plug line. */
void dtv_screen_reading(struct dtv_screen *s, bool connected);

/* What is behind the port as the last readings say: what a DTV_SCREEN_READ is for. */
enum dtv_screen_source dtv_screen_wanted(const struct dtv_screen *s);

/* The next step.  DTV_SCREEN_LIGHT is for the signal `target`, to be read under the same hold of
 * the lock; DTV_SCREEN_TELL for `lit`, or for `target` when the port is dark. */
enum dtv_screen_step dtv_screen_next(const struct dtv_screen *s);

/* The end of a step but _READ, _LIGHT and _TELL. */
void dtv_screen_done(struct dtv_screen *s, enum dtv_screen_step step);

/*
 * The end of DTV_SCREEN_READ: ok, the EDID came.  offer: the signals that can be given, best first;
 * first: the one to start with.  Without an EDID it is tried again at the next readings, then the
 * list is taken as it is (true: it was taken).
 */
bool dtv_screen_read_done(struct dtv_screen *s, bool ok, const struct dtv_timings *offer,
			  uint32_t first);

/* How a DTV_SCREEN_LIGHT ended, as dtv_kms_start says it. */
enum dtv_screen_lit {
	DTV_SCREEN_LIT,
	DTV_SCREEN_REFUSED, /* EINVAL: not this signal, and nothing was tried */
	DTV_SCREEN_FAILED,  /* EIO: it was tried */
	DTV_SCREEN_AWAY,    /* ENXIO: the monitor just went; the next readings will say it */
	DTV_SCREEN_NEVER,   /* the rest: this port is not for us in this boot */
};
enum dtv_screen_lit dtv_screen_lit_of(int kms_code);

/* The end of DTV_SCREEN_LIGHT for the signal id.  One that is refused or fails gives way to the
 * signal before it, else to the next of the list with a smaller clock. */
void dtv_screen_light_done(struct dtv_screen *s, uint32_t id, enum dtv_screen_lit how);

/*
 * The port is left alone until the machine starts again: the first screen leaves no room for it, or
 * it did not go dark.  In the second case its pictures may still be read: the shell must not write
 * their memory again, nor free it, and no step of this machine asks it to.
 */
void dtv_screen_give_up(struct dtv_screen *s);

/* Whether a frame that comes while the port is dark is for a signal on its way: to be kept until
 * then, for macOS may send no other. */
bool dtv_screen_keeps(const struct dtv_screen *s);

/* The end of DTV_SCREEN_TELL: macOS was told of the signal id. */
void dtv_screen_told(struct dtv_screen *s, uint32_t id);

/* The signal runs no more, though nothing stopped it. */
void dtv_screen_lost(struct dtv_screen *s);

/* macOS puts the display to sleep, or wakes it. */
void dtv_screen_power(struct dtv_screen *s, bool on);

/* The machine stops. */
void dtv_screen_end(struct dtv_screen *s);

enum dtv_screen_ask {
	DTV_SCREEN_ASK_DONE,	/* it is so already, or will be at the wake */
	DTV_SCREEN_ASK_WAIT,	/* the thread has to light it: dtv_screen_answer() */
	DTV_SCREEN_ASK_REFUSED, /* no such signal, or no display */
	DTV_SCREEN_ASK_BUSY,	/* another asking is on its way */
};

/* macOS asks for a signal of the list. */
enum dtv_screen_ask dtv_screen_ask(struct dtv_screen *s, uint32_t id);
/* Whether the asking is over, and how. */
bool dtv_screen_answer(struct dtv_screen *s, bool *granted);
/* Nobody waits for the answer any more. */
void dtv_screen_ask_over(struct dtv_screen *s);

/* Those of `all` whose picture fits in a buffer of width x height, in the same order; the sink. */
void dtv_screen_offer(struct dtv_timings *out, const struct dtv_timings *all, uint32_t width,
		      uint32_t height);

/* A frame of macOS's on the signal. */
struct dtv_screen_picture {
	uint32_t scan_w, scan_h; /* what the HVS scans of a buffer, and shows on the whole signal */
	uint32_t copy_w, copy_h; /* what the frame fills of that, from the top left: black around */
};

/*
 * The picture macOS drew is the smaller of its surface and of the rectangle it is meant for
 * (dtv_modes_picture).  One that is smaller than the signal is scaled when its rectangle spans the
 * signal in one direction at least: a size that macOS scales.  Else it is a frame for another
 * signal, late, or the corner of a surface: it is shown as it is, from the top left.  To scale is to
 * light the signal again (dtv_kms_start), so it is not done for a late frame.  One that is larger is
 * cut.  False for an empty one.
 */
bool dtv_screen_fit(struct dtv_screen_picture *out, uint64_t surface_w, uint64_t surface_h,
		    uint32_t rect_w, uint32_t rect_h, uint32_t signal_w, uint32_t signal_h);

/* A frame's time in microseconds, 1/60 s for a rate that is none. */
uint32_t dtv_screen_period_us(uint32_t millihertz);

/* Dots per inch, 96 when the panel's width is not known or makes no sense (Pectin). */
uint32_t dtv_screen_dpi(uint32_t width, uint32_t width_mm);

/*
 * IOAVFamily's IOAVVideoTimingData, 0x50 bytes: word 0 interlaced; then two axes of 8 words, the
 * line's from 1 and the frame's from 9: total, active, sync, back porch, front porch, the rate in
 * 16.16 (kHz for the lines, Hz for the frames), the sync's polarity, pixel repetition; word 17 the
 * pixel clock.  The axes are what IOAVVideoTimingAxisCopy names in 27.2.1; the rest is Pectin's.
 */
#define DTV_SCREEN_AV_WORDS 20u
void dtv_screen_av_words(const struct dtv_timing *t, uint32_t words[DTV_SCREEN_AV_WORDS]);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_SCREEN_H */
