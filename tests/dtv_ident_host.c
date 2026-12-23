/*
 * Host test for kexts/DtvGraphics/dtv_ident.c: choosing DisplayAttributes from a parsed EDID
 * (dtvfbident=1) or from today's fixed defaults.  Built and run by tests/test_dtv_ident.py under
 * ASan and UBSan.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_edid.c"
#include "dtv_ident.c"

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

/* ---- EDID fixture helpers ------------------------------------------------------------------- */

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_mfg(uint8_t *b, const char *three)
{
	uint16_t m = (uint16_t)(((uint16_t)(three[0] - '@') << 10) |
				((uint16_t)(three[1] - '@') << 5) | (uint16_t)(three[2] - '@'));

	b[8] = (uint8_t)(m >> 8);
	b[9] = (uint8_t)(m & 0xffu);
}

static void fix_checksum(uint8_t *b)
{
	uint8_t sum = 0u;
	uint32_t i;

	for (i = 0u; i < 127u; ++i) {
		sum = (uint8_t)(sum + b[i]);
	}
	b[127] = (uint8_t)(0u - sum);
}

static void put_header(uint8_t *b)
{
	static const uint8_t kHeader[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};

	memcpy(b, kHeader, 8u);
}

static void put_chroma10(uint8_t *b, uint16_t rx, uint16_t ry, uint16_t gx, uint16_t gy,
			 uint16_t bx, uint16_t by, uint16_t wx, uint16_t wy)
{
	b[25] = (uint8_t)(((rx & 3u) << 6) | ((ry & 3u) << 4) | ((gx & 3u) << 2) | (gy & 3u));
	b[26] = (uint8_t)(((bx & 3u) << 6) | ((by & 3u) << 4) | ((wx & 3u) << 2) | (wy & 3u));
	b[27] = (uint8_t)(rx >> 2);
	b[28] = (uint8_t)(ry >> 2);
	b[29] = (uint8_t)(gx >> 2);
	b[30] = (uint8_t)(gy >> 2);
	b[31] = (uint8_t)(bx >> 2);
	b[32] = (uint8_t)(by >> 2);
	b[33] = (uint8_t)(wx >> 2);
	b[34] = (uint8_t)(wy >> 2);
}

static void put_desc_raw(uint8_t *d, uint8_t tag, const uint8_t payload[13])
{
	memset(d, 0, 18u);
	d[3] = tag;
	memcpy(d + 5, payload, 13u);
}

/* Real-looking 27-inch Display P3 monitor (DEL, 0xD0F5, 60x34 cm, D65, non-sRGB default). */
static void build_p3_edid(uint8_t out[128])
{
	static const uint8_t kP3[10] = {0x0fu, 0x91u, 0xaeu, 0x52u, 0x43u,
					0xb0u, 0x26u, 0x0fu, 0x50u, 0x54u};
	static const uint8_t kName[13] = {'D', 'E', 'L', 'L', ' ', 'U',	 '2',
					  '7', '2', '3', 'Q', 'E', 0x0au};
	static const uint8_t kSer[13] = {'9', 'X',   '4', 'K', 'L', '2', '3',
					 ' ', 0x0au, ' ', ' ', ' ', ' '};

	memset(out, 0, 128u);
	put_header(out);
	put_mfg(out, "DEL");
	put16(out + 10, 0xd0f5u);
	put32(out + 12, 0x4c323339u);
	out[16] = 18u;
	out[17] = 35u; /* 2025 */
	out[18] = 1u;
	out[19] = 4u;
	out[21] = 60u;
	out[22] = 34u;
	out[24] = 0x02u; /* sRGB default clear */
	memcpy(out + 25, kP3, sizeof(kP3));
	put_desc_raw(out + 54, 0xfcu, kName);
	put_desc_raw(out + 72, 0xffu, kSer);
	fix_checksum(out);
}

static void check_is_default_srgb(const struct dtv_display_ident *id)
{
	CHECK(id->red.x == 41943u && id->red.y == 21626u && id->red.gamma == 13932u);
	CHECK(id->green.x == 19660u && id->green.y == 39321u && id->green.gamma == 46871u);
	CHECK(id->blue.x == 9830u && id->blue.y == 3932u && id->blue.gamma == 4731u);
	CHECK(id->white.x == 20493u && id->white.y == 21561u && id->white.gamma == 65536u);
	CHECK(!id->chromaticity_from_edid);
	CHECK(id->default_color_space_is_srgb);
}

static void check_is_fixed_defaults(const struct dtv_display_ident *id, bool fbpid, uint32_t w_cm,
				    uint32_t h_cm)
{
	CHECK(!id->from_edid);
	CHECK(strcmp(id->manufacturer, "DTV") == 0);
	CHECK(!id->has_legacy_manufacturer_id && id->legacy_manufacturer_id == 0u);
	if (fbpid) {
		CHECK(id->product_id == 0x3141u && id->product_id_bits == 64u);
	} else {
		CHECK(id->product_id == 1u && id->product_id_bits == 32u);
	}
	CHECK(id->serial_number == 1u);
	CHECK(!id->has_alphanumeric_serial && id->alphanumeric_serial[0] == '\0');
	CHECK(strcmp(id->product_name, "DarwinTV Display") == 0);
	CHECK(id->week_of_manufacture == 1u && id->year_of_manufacture == 2026u);
	CHECK(id->width_cm == w_cm && id->height_cm == h_cm);
	CHECK(!id->publish_top_white_point);
	check_is_default_srgb(id);
}

static uint32_t abs_diff(uint32_t a, uint32_t b)
{
	return a > b ? a - b : b - a;
}

/* ---- Scenarios ------------------------------------------------------------------------------ */

static void test_defaults_without_dtvfbident(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;

	build_p3_edid(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));

	/* With use_edid=false, even a valid EDID produces exact fixed defaults bit for bit. */
	dtv_ident_choose(&id, &edid, false, false, 29u, 18u);
	check_is_fixed_defaults(&id, false, 29u, 18u);

	dtv_ident_choose(&id, &edid, false, true, 60u, 34u);
	check_is_fixed_defaults(&id, true, 60u, 34u);

	dtv_ident_choose(&id, NULL, false, false, 29u, 18u);
	check_is_fixed_defaults(&id, false, 29u, 18u);
}

static void test_p3_edid_full_identity_and_y(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;
	uint32_t y_sum;

	build_p3_edid(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));

	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.from_edid);
	CHECK(strcmp(id.manufacturer, "DEL") == 0);
	CHECK(id.has_legacy_manufacturer_id && id.legacy_manufacturer_id == 0x10acu);
	CHECK(id.product_id == 0xd0f5u && id.product_id_bits == 32u);
	CHECK(id.serial_number == 0x4c323339u);
	CHECK(id.has_alphanumeric_serial && strcmp(id.alphanumeric_serial, "9X4KL23") == 0);
	CHECK(strcmp(id.product_name, "DELL U2723QE") == 0);
	CHECK(id.week_of_manufacture == 18u && id.year_of_manufacture == 2025u);
	CHECK(id.width_cm == 60u && id.height_cm == 34u);
	CHECK(id.publish_top_white_point);
	CHECK(id.chromaticity_from_edid);
	CHECK(!id.default_color_space_is_srgb);

	/* Chromaticity coordinates come straight from the EDID, white gamma is 1.0. */
	CHECK(id.red.x == (696u << 6) && id.red.y == (328u << 6));
	CHECK(id.green.x == (271u << 6) && id.green.y == (707u << 6));
	CHECK(id.blue.x == (154u << 6) && id.blue.y == (61u << 6));
	CHECK(id.white.x == (320u << 6) && id.white.y == (337u << 6));
	CHECK(id.white.gamma == 65536u);

	/* Display P3 (10-bit quantized) primary CIE Y luminances (exact rounded 16.16) sum to
	 * 1.0. */
	CHECK(id.red.gamma == 14990u);
	CHECK(id.green.gamma == 45387u);
	CHECK(id.blue.gamma == 5159u);
	y_sum = id.red.gamma + id.green.gamma + id.blue.gamma;
	CHECK(abs_diff(y_sum, 65536u) <= 1u);

	/* srgb_default bit set -> DefaultColorSpaceIsSRGB becomes true. */
	raw[24] = 0x06u;
	fix_checksum(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.chromaticity_from_edid);
	CHECK(id.default_color_space_is_srgb);
}

static void test_fbpid_keeps_meaning_with_edid(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;

	build_p3_edid(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));

	dtv_ident_choose(&id, &edid, true, true, 29u, 18u);
	CHECK(id.from_edid);
	CHECK(id.product_id == 0x3141u && id.product_id_bits == 64u);
	/* Every other identity field still comes from the EDID. */
	CHECK(strcmp(id.manufacturer, "DEL") == 0);
	CHECK(id.has_legacy_manufacturer_id && id.legacy_manufacturer_id == 0x10acu);
	CHECK(id.serial_number == 0x4c323339u);
	CHECK(id.has_alphanumeric_serial && strcmp(id.alphanumeric_serial, "9X4KL23") == 0);
	CHECK(strcmp(id.product_name, "DELL U2723QE") == 0);
	CHECK(id.chromaticity_from_edid);
}

static void test_zero_product_serial_missing_name_and_size(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;
	static const uint8_t kBlank[13] = {0x01u, 0x7fu, ' ', ' ', 0x0au, 0, 0, 0, 0, 0, 0, 0, 0};

	build_p3_edid(raw);
	put16(raw + 10, 0u); /* product 0 -> must become 1 */
	put32(raw + 12, 0u); /* serial 0 -> must become 1 */
	raw[21] = 0u;	     /* missing width_cm */
	raw[22] = 0u;	     /* missing height_cm */
	put_desc_raw(raw + 54, 0xfcu, kBlank);
	put_desc_raw(raw + 72, 0x10u, kBlank); /* no 0xFF descriptor */
	fix_checksum(raw);

	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 60u, 34u);
	CHECK(id.from_edid);
	CHECK(id.product_id == 1u && id.product_id_bits == 32u);
	CHECK(id.serial_number == 1u);
	CHECK(!id.has_alphanumeric_serial && id.alphanumeric_serial[0] == '\0');
	CHECK(strcmp(id.product_name, "DarwinTV Display") == 0);
	CHECK(id.width_cm == 60u && id.height_cm == 34u);

	/* One zero cm byte (EDID 1.4 aspect ratio encoding) also keeps default cm. */
	raw[21] = 52u;
	raw[22] = 0u;
	fix_checksum(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.width_cm == 29u && id.height_cm == 18u);
}

static void test_unusable_chromaticity_falls_back_to_srgb(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;

	/* Zero coordinate. */
	build_p3_edid(raw);
	put_chroma10(raw, 0u, 328u, 271u, 707u, 154u, 61u, 320u, 337u);
	fix_checksum(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	CHECK(!edid.chromaticity_ok);
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.from_edid);
	CHECK(strcmp(id.manufacturer, "DEL") == 0);
	CHECK(id.publish_top_white_point);
	check_is_default_srgb(&id);

	/* Collinear primaries. */
	build_p3_edid(raw);
	put_chroma10(raw, 600u, 300u, 400u, 200u, 200u, 100u, 400u, 200u);
	fix_checksum(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.from_edid);
	CHECK(id.publish_top_white_point);
	check_is_default_srgb(&id);

	/* White outside triangle (550+470 <= 1024, above R-G edge y=458): DefaultColorSpaceIsSRGB
	 * must be true even though byte 24 bit 2 = 0. */
	build_p3_edid(raw);
	put_chroma10(raw, 696u, 328u, 271u, 707u, 154u, 61u, 550u, 470u);
	fix_checksum(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.from_edid);
	CHECK(id.publish_top_white_point);
	check_is_default_srgb(&id);
}

static void test_missing_or_refused_edid_keeps_defaults(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;

	/* NULL EDID (read failed). */
	dtv_ident_choose(&id, NULL, true, false, 29u, 18u);
	check_is_fixed_defaults(&id, false, 29u, 18u);

	/* Bad checksum. */
	build_p3_edid(raw);
	raw[20] ^= 0xffu;
	CHECK(!dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 60u, 34u);
	check_is_fixed_defaults(&id, false, 60u, 34u);

	/* Bad header. */
	build_p3_edid(raw);
	raw[0] = 0x55u;
	fix_checksum(raw);
	CHECK(!dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, true, 60u, 34u);
	check_is_fixed_defaults(&id, true, 60u, 34u);
}

static void test_srgb_edid_and_extreme_triangle_y_arithmetic(void)
{
	uint8_t raw[128];
	struct dtv_edid_info edid;
	struct dtv_display_ident id;
	uint32_t y_sum;

	/* Standard 10-bit sRGB monitor with sRGB default flag set. */
	build_p3_edid(raw);
	raw[24] = 0x06u;
	put_chroma10(raw, 655u, 338u, 307u, 614u, 154u, 61u, 320u, 337u);
	fix_checksum(raw);
	CHECK(dtv_edid_parse(raw, sizeof(raw), &edid));
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.chromaticity_from_edid && id.default_color_space_is_srgb);
	/* 10-bit quantized sRGB luminances (exact rounded 16.16): ~0.2119, ~0.7166, ~0.0716. */
	CHECK(id.red.gamma == 13884u);
	CHECK(id.green.gamma == 46960u);
	CHECK(id.blue.gamma == 4691u);
	y_sum = id.red.gamma + id.green.gamma + id.blue.gamma;
	CHECK(abs_diff(y_sum, 65536u) <= 1u);

	/* Stress near-maximum simplex triangle and high wy (exercises overflow-free div_u16_16). */
	memset(&edid, 0, sizeof(edid));
	edid.header_ok = true;
	edid.blocks = 1u;
	edid.checksum_ok[0] = true;
	memcpy(edid.manufacturer, "TST", 4u);
	edid.maker_id = 0x5274u;
	edid.product_code = 7u;
	edid.serial_number = 9u;
	edid.year_of_manufacture = 2026u;
	edid.red_x = 65535u;
	edid.red_y = 1u;
	edid.green_x = 1u;
	edid.green_y = 65535u;
	edid.blue_x = 1u;
	edid.blue_y = 1u;
	edid.white_x = 100u;
	edid.white_y = 65000u;
	edid.chromaticity_ok = true;
	dtv_ident_choose(&id, &edid, true, false, 29u, 18u);
	CHECK(id.chromaticity_from_edid);
	y_sum = id.red.gamma + id.green.gamma + id.blue.gamma;
	CHECK(abs_diff(y_sum, 65536u) <= 1u);
}

int main(void)
{
	test_defaults_without_dtvfbident();
	test_p3_edid_full_identity_and_y();
	test_fbpid_keeps_meaning_with_edid();
	test_zero_product_serial_missing_name_and_size();
	test_unusable_chromaticity_falls_back_to_srgb();
	test_missing_or_refused_edid_keeps_defaults();
	test_srgb_edid_and_extreme_triangle_y_arithmetic();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
