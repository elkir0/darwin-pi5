/*
 * dtv_ident.c: choose the DisplayAttributes values from a parsed EDID (dtvfbident=1) or from
 * today's fixed defaults, in integer arithmetic with no kernel header.
 *
 * LegacyManufacturerID, AlphanumericSerialNumber and top-level DefaultWhitePoint follow what
 * QuartzCore reads (as in Project Malum commits 5faf0e9 / ab19b0a and Pectin commit 2414381,
 * MIT); the primary CIE Y computation and the choice structure are ours.
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_ident.h"

#include <string.h>

/* Today's fixed sRGB chromaticity points in 16.16 fixed point (DtvMobileFramebuffer.cpp). */
static const struct dtv_ident_point kSrgbRed = {41943u, 21626u, 13932u};
static const struct dtv_ident_point kSrgbGreen = {19660u, 39321u, 46871u};
static const struct dtv_ident_point kSrgbBlue = {9830u, 3932u, 4731u};
static const struct dtv_ident_point kSrgbWhite = {20493u, 21561u, 65536u};

/* 64-bit "A1" ProductID for dtvfbpid=1: 'A' in byte 0, '1' in byte 1, little-endian. */
#define DTV_IDENT_FBPID_A1 ((uint64_t)'A' | ((uint64_t)'1' << 8))

/* Minimum |2 * area| matching dtv_edid.c (area > 1/1024 in 16.16^2 units). */
#define DTV_IDENT_MIN_AREA2 ((uint64_t)1u << 23)

static bool maker_letters_ok(const char mfg[4])
{
	return mfg[0] >= 'A' && mfg[0] <= 'Z' && mfg[1] >= 'A' && mfg[1] <= 'Z' && mfg[2] >= 'A' &&
	       mfg[2] <= 'Z' && mfg[3] == '\0';
}

static int64_t ident_cross(uint32_t ax, uint32_t ay, uint32_t bx, uint32_t by, uint32_t cx,
			   uint32_t cy)
{
	int64_t dx1 = (int64_t)bx - (int64_t)ax;
	int64_t dy1 = (int64_t)by - (int64_t)ay;
	int64_t dx2 = (int64_t)cx - (int64_t)ax;
	int64_t dy2 = (int64_t)cy - (int64_t)ay;

	return dx1 * dy2 - dy1 * dx2;
}

/*
 * Rounded (num * 65536) / den for 0 <= num < den < 2^48, without 64-bit overflow: splitting the
 * 16-bit shift into << 15 and << 1 keeps num << 15 < 2^63 and 2*rem + den/2 < 2.5*den < 2^50.
 */
static uint32_t div_u16_16(uint64_t num, uint64_t den)
{
	uint64_t hi = (num << 15) / den;
	uint64_t rem = (num << 15) % den;
	uint64_t lo = ((rem << 1) + (den >> 1)) / den;

	return (uint32_t)((hi << 1) + lo);
}

/*
 * Compute each primary's CIE Y luminance (in 16.16 fixed point, summing to Y_W = 1.0 = 65536)
 * from the 16.16 chromaticities of R, G, B and W.
 *
 * Solving T_R*(x_R,y_R,z_R) + T_G*(x_G,y_G,z_G) + T_B*(x_B,y_B,z_B) = (x_W/y_W, 1, z_W/y_W)
 * with u_i = T_i * y_W yields u_R + u_G + u_B = 1 and u_R*R + u_G*G + u_B*B = W, so (u_R, u_G,
 * u_B) are the barycentric coordinates of W in triangle (R, G, B) and Y_i = T_i * y_i =
 * (u_i * y_i) / y_W = (|d_i| * y_i) / (|D| * y_W).
 */
static bool compute_primary_y(uint32_t rx, uint32_t ry, uint32_t gx, uint32_t gy, uint32_t bx,
			      uint32_t by, uint32_t wx, uint32_t wy, uint32_t *yr, uint32_t *yg,
			      uint32_t *yb)
{
	int64_t area2, dr, dg, db;
	uint64_t abs_area2, adr, adg, adb, den;

	if (rx == 0u || ry == 0u || gx == 0u || gy == 0u || bx == 0u || by == 0u || wx == 0u ||
	    wy == 0u) {
		return false;
	}
	if (rx > 65536u || ry > 65536u || gx > 65536u || gy > 65536u || bx > 65536u ||
	    by > 65536u || wx > 65536u || wy > 65536u) {
		return false;
	}
	if (rx + ry > 65536u || gx + gy > 65536u || bx + by > 65536u || wx + wy > 65536u) {
		return false;
	}
	area2 = ident_cross(rx, ry, gx, gy, bx, by);
	abs_area2 = (uint64_t)(area2 < 0 ? -area2 : area2);
	if (abs_area2 <= DTV_IDENT_MIN_AREA2) {
		return false;
	}
	dr = ident_cross(gx, gy, bx, by, wx, wy);
	dg = ident_cross(bx, by, rx, ry, wx, wy);
	db = ident_cross(rx, ry, gx, gy, wx, wy);
	if (area2 > 0) {
		if (dr <= 0 || dg <= 0 || db <= 0) {
			return false;
		}
		adr = (uint64_t)dr;
		adg = (uint64_t)dg;
		adb = (uint64_t)db;
	} else {
		if (dr >= 0 || dg >= 0 || db >= 0) {
			return false;
		}
		adr = (uint64_t)(-dr);
		adg = (uint64_t)(-dg);
		adb = (uint64_t)(-db);
	}
	den = abs_area2 * (uint64_t)wy;
	*yr = div_u16_16(adr * (uint64_t)ry, den);
	*yg = div_u16_16(adg * (uint64_t)gy, den);
	*yb = div_u16_16(adb * (uint64_t)by, den);
	return true;
}

void dtv_ident_choose(struct dtv_display_ident *out, const struct dtv_edid_info *edid,
		      bool use_edid, bool fbpid, uint32_t default_width_cm,
		      uint32_t default_height_cm)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	memcpy(out->manufacturer, "DTV", 4u);
	if (fbpid) {
		out->product_id = DTV_IDENT_FBPID_A1;
		out->product_id_bits = 64u;
	} else {
		out->product_id = 1u;
		out->product_id_bits = 32u;
	}
	out->serial_number = 1u;
	memcpy(out->product_name, "DarwinTV Display", 17u);
	out->week_of_manufacture = 1u;
	out->year_of_manufacture = 2026u;
	out->width_cm = default_width_cm;
	out->height_cm = default_height_cm;
	out->red = kSrgbRed;
	out->green = kSrgbGreen;
	out->blue = kSrgbBlue;
	out->white = kSrgbWhite;
	out->default_color_space_is_srgb = true;

	if (!use_edid || edid == NULL || !edid->header_ok || edid->blocks == 0u ||
	    !edid->checksum_ok[0]) {
		return;
	}

	out->from_edid = true;
	out->publish_top_white_point = true;
	if (maker_letters_ok(edid->manufacturer)) {
		memcpy(out->manufacturer, edid->manufacturer, 4u);
	}
	out->has_legacy_manufacturer_id = true;
	out->legacy_manufacturer_id = (uint32_t)edid->maker_id;
	if (!fbpid) {
		/* 0/0 made macOS call the display "Unknown Display": keep a non-zero ProductID. */
		out->product_id = (edid->product_code != 0u) ? (uint64_t)edid->product_code : 1u;
		out->product_id_bits = 32u;
	}
	out->serial_number = (edid->serial_number != 0u) ? edid->serial_number : 1u;
	if (edid->serial_text_present && edid->serial_text[0] != '\0') {
		size_t n = strlen(edid->serial_text);

		if (n > DTV_EDID_NAME_CHARS) {
			n = DTV_EDID_NAME_CHARS;
		}
		memcpy(out->alphanumeric_serial, edid->serial_text, n);
		out->alphanumeric_serial[n] = '\0';
		out->has_alphanumeric_serial = true;
	}
	if (edid->name_present && edid->name[0] != '\0') {
		size_t n = strlen(edid->name);

		if (n > DTV_EDID_NAME_CHARS) {
			n = DTV_EDID_NAME_CHARS;
		}
		memcpy(out->product_name, edid->name, n);
		out->product_name[n] = '\0';
	}
	out->week_of_manufacture = (uint32_t)edid->week_of_manufacture;
	out->year_of_manufacture = (uint32_t)edid->year_of_manufacture;
	/* EDID 1.4: a zero in either byte means aspect ratio or unknown, not centimetres. */
	if (edid->width_cm != 0u && edid->height_cm != 0u) {
		out->width_cm = (uint32_t)edid->width_cm;
		out->height_cm = (uint32_t)edid->height_cm;
	}
	if (edid->chromaticity_ok) {
		uint32_t yr = 0u, yg = 0u, yb = 0u;

		if (compute_primary_y(edid->red_x, edid->red_y, edid->green_x, edid->green_y,
				      edid->blue_x, edid->blue_y, edid->white_x, edid->white_y, &yr,
				      &yg, &yb)) {
			out->red.x = edid->red_x;
			out->red.y = edid->red_y;
			out->red.gamma = yr;
			out->green.x = edid->green_x;
			out->green.y = edid->green_y;
			out->green.gamma = yg;
			out->blue.x = edid->blue_x;
			out->blue.y = edid->blue_y;
			out->blue.gamma = yb;
			out->white.x = edid->white_x;
			out->white.y = edid->white_y;
			out->white.gamma = 65536u;
			out->chromaticity_from_edid = true;
			out->default_color_space_is_srgb = edid->srgb_default;
		}
	}
}
