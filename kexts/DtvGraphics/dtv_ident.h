/*
 * dtv_ident.h: the display attributes DtvMobileFramebuffer announces to macOS, chosen from a
 * parsed EDID (dtvfbident=1) or from the fixed defaults.
 *
 * C11 with no kernel header, no floating point and no heap: built in the kext
 * (DtvMobileFramebuffer.cpp) and on the host (tests/dtv_ident_host.c).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_IDENT_H
#define DTV_IDENT_H

#include "dtv_edid.h"

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* One chromaticity point in 16.16 fixed point (Gamma holds the primary's CIE Y, 1.0 for white). */
struct dtv_ident_point {
	uint32_t x;
	uint32_t y;
	uint32_t gamma;
};

/* Everything dtvAnnounceDisplayMode() publishes in DisplayAttributes. */
struct dtv_display_ident {
	bool from_edid; /* true when dtvfbident=1 and a parsed EDID was used */
	char manufacturer[4];
	bool has_legacy_manufacturer_id;
	uint32_t legacy_manufacturer_id;
	uint64_t product_id;
	uint32_t product_id_bits; /* 32, or 64 when dtvfbpid=1 ("A1") */
	uint32_t serial_number;
	bool has_alphanumeric_serial;
	char alphanumeric_serial[DTV_EDID_NAME_CHARS + 1u];
	char product_name[32];
	uint32_t week_of_manufacture;
	uint32_t year_of_manufacture;
	uint32_t width_cm;
	uint32_t height_cm;
	struct dtv_ident_point red;
	struct dtv_ident_point green;
	struct dtv_ident_point blue;
	struct dtv_ident_point white;
	bool publish_top_white_point; /* DefaultWhitePoint also directly in DisplayAttributes */
	bool chromaticity_from_edid;
	bool default_color_space_is_srgb;
};

/*
 * Choose the DisplayAttributes values to publish.
 *
 * When `use_edid` is false, or `edid` is NULL or refused, `out` receives today's fixed values
 * bit for bit (no LegacyManufacturerID, no AlphanumericSerialNumber, no top-level
 * DefaultWhitePoint, sRGB primaries and gammas, default_width_cm x default_height_cm).
 *
 * When `use_edid` is true and `edid` parsed cleanly:
 * - ManufacturerID, LegacyManufacturerID, ProductID (0 -> 1 unless fbpid), SerialNumber (0 -> 1),
 *   AlphanumericSerialNumber (only if descriptor 0xFF was present), ProductName (descriptor 0xFC,
 *   else "DarwinTV Display"), WeekOfManufacture and YearOfManufacture come from the EDID;
 * - width_cm and height_cm come from the EDID when both are non-zero, else the defaults;
 * - Chromaticity comes from the EDID when usable (with each primary's CIE Y luminance computed
 *   from the primaries and white point in integer arithmetic), else sRGB with today's gammas;
 * - DefaultWhitePoint is also published directly in DisplayAttributes;
 * - DefaultColorSpaceIsSRGB is edid->srgb_default when the EDID's primaries were used, else true;
 * - fbpid=true keeps dtvfbpid=1's 64-bit "A1" ProductID.
 */
void dtv_ident_choose(struct dtv_display_ident *out, const struct dtv_edid_info *edid,
		      bool use_edid, bool fbpid, uint32_t default_width_cm,
		      uint32_t default_height_cm);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_IDENT_H */
