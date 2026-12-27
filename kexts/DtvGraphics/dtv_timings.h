/*
 * dtv_timings.h: the signals that a monitor takes and that our second HDMI port can give, from the
 * monitor's EDID: whole timings, where dtv_edid.h has sizes and rates.  In the order they are
 * offered to macOS, the best one first.
 *
 * C11 with no kernel header, no allocation, no floating point, no state: built in the kext
 * (DtvScreen.cpp) and on the host (tests/timings_host.c).  The EDID is the monitor's: nothing in it
 * is trusted.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_TIMINGS_H
#define DTV_TIMINGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* What the port can do (Pectin 8faf196, drivers/display/hdmi_kms_bcm2712.cpp and video_plan.hpp). */
#define DTV_TIMING_WIDTH_MIN 640u
#define DTV_TIMING_HEIGHT_MIN 480u
#define DTV_TIMING_WIDTH_MAX 4096u
#define DTV_TIMING_HEIGHT_MAX 2160u
#define DTV_TIMING_CLOCK_MIN 25000000u
#define DTV_TIMING_CLOCK_MAX 600000000u
#define DTV_TIMING_TMDS_PLAIN 340000000u /* above it the sink must take scrambling (HDMI 2.0) */

#define DTV_TIMINGS_MAX 32u

/* One progressive signal.  A line is width, front porch, sync, back porch; so is a frame. */
struct dtv_timing {
	uint32_t id;	  /* 1 and up; the same signal has the same id whatever the monitor */
	uint32_t clock;	  /* the pixel clock, Hz */
	uint16_t width, h_front, h_sync, h_back;
	uint16_t height, v_front, v_sync, v_back;
	bool h_positive, v_positive; /* the polarity of the syncs */
	uint8_t vic;	  /* the CTA-861 number of it, 0: none */
	bool preferred;	  /* the monitor's own first choice */
	bool scrambled;	  /* above DTV_TIMING_TMDS_PLAIN: SCDC and scrambling are needed */
	uint32_t millihertz; /* the frame rate, rounded to the nearest */
};

/* What the monitor says of itself that the port must know. */
struct dtv_timings_sink {
	bool hdmi;	       /* an HDMI sink, not a DVI one: InfoFrames may be sent */
	bool scdc;	       /* it has the SCDC registers, and takes 340 MHz and more */
	uint32_t tmds_max;     /* Hz: the largest pixel clock it says to take; 0: it does not say */
	uint16_t width_mm, height_mm; /* of the panel, 0: not known */
};

struct dtv_timings {
	uint32_t count;
	struct dtv_timing timing[DTV_TIMINGS_MAX];
	struct dtv_timings_sink sink;
};

/*
 * Reads a whole EDID (128 bytes a block, 8 blocks at most) and lists the signals.  Sources: the
 * detailed descriptors of the base block, of the CTA-861 extensions and of the DisplayID extensions
 * (types I and VII); the VICs of the video data blocks, with the timings of CTA-861; the
 * established and the standard timings, with those of VESA DMT.  Refused: interlaced, stereo or
 * pixel-repeated ones, YCbCr 4:2:0-only VICs, what is out of the port's bounds or of the sink's
 * (tmds_max, and nothing above DTV_TIMING_TMDS_PLAIN without scdc), a line or a frame whose parts
 * are impossible.  Two signals of the same size whose rates are within 0.3 Hz are one: the detailed
 * one stays, or the first.
 *
 * Order: the preferred one; then by area, the largest first; then by rate, the fastest first.
 * When more than DTV_TIMINGS_MAX pass, the last ones go.  640x480 at 60 Hz, which every sink takes,
 * is always there.  An EDID that does not check (header, checksum of the base block, length) gives
 * 640x480, 1280x720 and 1920x1080 at 60 Hz on a DVI sink, and false.  A bad extension is skipped.
 */
bool dtv_timings_read(const uint8_t *edid, size_t bytes, struct dtv_timings *out);

/* The signal of that id in the list, or NULL. */
const struct dtv_timing *dtv_timings_find(const struct dtv_timings *list, uint32_t id);

/* The first of the list that takes at most max_clock Hz and max_bytes of picture (4 bytes a pixel),
 * or NULL: what to start with. */
const struct dtv_timing *dtv_timings_best(const struct dtv_timings *list, uint32_t max_clock,
					  uint32_t max_bytes);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_TIMINGS_H */
