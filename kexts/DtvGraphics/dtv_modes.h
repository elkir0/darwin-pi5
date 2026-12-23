/*
 * The modes our display offers with dtvfbmodes=1, in darwin-pi5: the core.
 *
 * The HDMI signal never changes: WindowServer composes at the size of the mode chosen, in the
 * top-left of the console's frame, and the HVS scales that picture to the output (dtv_hvs.c,
 * dtv_hvs_scale).  The table is the console's own mode, then a fixed list of smaller ones.
 * After Project Malum's mode table (malum-kext/display_modes.hpp, MIT, itself ported from Pectin
 * (MIT, Copyright (c) 2026 pectin contributors)), for the idea of a list bounded by the scanout;
 * the sizes and the identifiers are ours.
 *
 * C11 with no kernel header: built in the kext (DtvMobileFramebuffer.cpp) and on the host
 * (tests/dtv_modes_host.c).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_MODES_H
#define DTV_MODES_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define DTV_MODES_MAX 6u
#define DTV_MODES_NATIVE_ID 0u /* the console's mode, the timing ID it has always had */

struct dtv_mode {
	uint32_t id; /* the timing ID WindowServer hands back; the same size always has the same */
	uint32_t width, height;
	uint32_t score; /* the IOAVElement's: the console's mode has the highest */
};

struct dtv_modes {
	uint32_t count;
	struct dtv_mode mode[DTV_MODES_MAX]; /* the console's first */
};

/*
 * The table for a console of width x height: its own mode, then those of the list that are not
 * larger in either direction and are not that same size.  An empty console gives an empty table.
 */
void dtv_modes_build(struct dtv_modes *table, uint32_t width, uint32_t height);

/* The mode of that ID, or NULL. */
const struct dtv_mode *dtv_modes_find(const struct dtv_modes *table, uint32_t id);

/*
 * The mode set_digital_out_mode() asks for.  Its two arguments are a timing and a colour, and
 * Pectin accepts them in either order; our one colour is 0, so the one that is not 0 is the
 * timing.  NULL when neither is 0 or the ID is unknown.
 */
const struct dtv_mode *dtv_modes_asked(const struct dtv_modes *table, uint64_t a, uint64_t b);

struct dtv_rect {
	uint32_t x, y, width, height;
};

/*
 * What macOS does with the modes, both seen on the board (m27-hw-108, m27-hw-109).  For most sizes
 * it asks the display for nothing: it composes at the size chosen and hands a smaller surface over,
 * with the larger rectangle of the panel it is meant for.  For a size that is a timing of the table
 * it asks for the mode, then hands over a surface of the console's size of which only the top left
 * corner is drawn, with that corner as its rectangle.  Either way the picture is the smaller of the
 * surface and its rectangle, and the driver has to scale it.  The surface's size when the rectangle
 * is empty.
 */
void dtv_modes_picture(uint64_t surface_w, uint64_t surface_h, uint32_t rect_w, uint32_t rect_h,
		       uint64_t *width, uint64_t *height);

/*
 * Whether a swap is an Underscan slider rectangle (System Settings > Displays > Underscan; after
 * Project Malum, docs/OVERSCAN.md, MIT).  WindowServer goes on drawing at the console's or active
 * mode's size and hands over a smaller destination rectangle, centred on the panel and at least
 * 75 % of it in each direction; a full rectangle is the slider at "Off", and a top-left corner
 * rectangle (a timing of the table) is not centred and stays a mode's picture.  One pixel of
 * rounding is allowed on each side of the centre, and two pixels on the 75 % bound.  True and
 * *out filled when it is an underscan; false and *out zeroed otherwise.
 */
bool dtv_modes_underscan(uint64_t surface_w, uint64_t surface_h, uint32_t active_w,
			 uint32_t active_h, uint32_t panel_w, uint32_t panel_h, int32_t rect_x,
			 int32_t rect_y, uint32_t rect_w, uint32_t rect_h, struct dtv_rect *out);

/* True when width x height is a desktop's picture on a console of console_w x console_h: not
 * larger, and not smaller than 640x480, the least a desktop is offered at. */
bool dtv_modes_fits(uint64_t width, uint64_t height, uint64_t console_w, uint64_t console_h);

/* A coordinate of the panel, as macOS gives the cursor's, in the picture's own pixels: the
 * picture's `size` pixels are shown on `shown` of the panel's from `origin` on.  Rounded down; v as
 * it is when `shown` is 0. */
int32_t dtv_modes_to_picture(int32_t v, int32_t origin, uint32_t shown, uint32_t size);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_MODES_H */
