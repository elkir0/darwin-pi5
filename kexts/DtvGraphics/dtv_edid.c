/*
 * dtv_edid.c: the core of DtvEdid (see dtv_edid.h) -- the monitor's EDID read from the
 * firmware and parsed, and the firmware's view of the display.
 *
 * EDID parsing after Project Malum malum-kext/display_edid.cpp (MIT, commit 287c30b).
 * Ported: the block checksum and header checks, the detailed timing descriptor decode with
 * its refresh computation, the monitor name descriptor, the CTA-861 extension walk (the
 * video data block's VICs with the native bit, the audio data block's short audio
 * descriptors, the HDMI vendor-specific data block, the basic audio bit, the extension's own
 * DTDs), the established and standard timings, and the de-duplicated mode list.  NOT ported:
 * Malum's CVT-RB synthesis of extra high-refresh modes, its range-limits and chromaticity
 * decoding, its mode range filters, its HDMI Forum VSDB and HDMI 4K VICs, and its per-display
 * EDID tag fallback (0x00030023): here the blocks come from GET_EDID_BLOCK (0x00030020)
 * only, through dtv_platform_fw_property, which builds the property message around the value
 * (DtvPlatform.h).
 *
 * The VIC table carries width, height and the refresh in mHz directly, where Malum's table
 * carries the pixel clock and the porches and computes the refresh: the values are CTA-861's
 * video format timings, and they agree with what Malum's table computes for every VIC it
 * lists.  The refresh is the exact vertical rate of the timing (pixel clock over total
 * pixels), which is the rate CTA-861 names: the 525-line timings run at 59.94 (119.88,
 * 239.76) Hz exactly, the 625/750/1125/2250-line ones at exact integer rates; interlaced
 * VICs carry their field rate, as CTA-861 names them.  VICs 103-107 are the 64:27 variants
 * of 93-97, and 117-118 the 100/120 Hz 4K timings.
 *
 * The firmware calls follow M/ vc_mailbox.cpp (get_edid_block, query_display_count,
 * get_display_settings), MIT.  One difference to note: Malum's own mailbox writes the tag's
 * request-length word itself (4 for an EDID block, 0 for the display tags); our kernel sets
 * it to the whole value buffer on every call (patch 0178, dtv_fw_mbox_property) and hands
 * the whole value back, without passing the answer's length word to the caller -- the
 * firmware parses the value by tag, which is why DtvSysInfo's gencmd calls work the same
 * way.  Malum also falls back to the per-display tag 0x00030023 when 0x00030020 refuses; that
 * fallback is not ported.
 */

#include "dtv_edid.h"

#include <string.h>

/* ---- Little-endian words in a byte buffer ------------------------------------------------ */

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* ---- The block checks (M/ display_edid.cpp: edid_block_checksum_ok, edid_block0_header_ok) */

static bool block_checksum_ok(const uint8_t *b)
{
	uint8_t sum = 0u;
	uint32_t i;

	for (i = 0u; i < DTV_EDID_BLOCK_BYTES; ++i) {
		sum = (uint8_t)(sum + b[i]);
	}
	return sum == 0u;
}

static bool block0_header_ok(const uint8_t *b)
{
	static const uint8_t kHeader[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};

	return memcmp(b, kHeader, sizeof(kHeader)) == 0;
}

/* ---- The detailed timing descriptor (M/ display_edid.cpp: parse_edid_dtd) ----------------- */

/*
 * One 18-byte descriptor.  False when it is not a DTD -- a zero pixel clock means a monitor
 * descriptor -- or when it has no active pixels.
 */
static bool parse_dtd(const uint8_t *d, struct dtv_edid_dtd *out)
{
	uint32_t pclk_10khz = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
	uint32_t h_active, h_blank, v_active, v_blank;
	uint32_t h_front, h_sync, v_front, v_sync;
	uint64_t total_px;

	if (pclk_10khz == 0u) {
		return false;
	}
	h_active = (uint32_t)d[2] | (((uint32_t)d[4] & 0xf0u) << 4);
	h_blank = (uint32_t)d[3] | (((uint32_t)d[4] & 0x0fu) << 8);
	v_active = (uint32_t)d[5] | (((uint32_t)d[7] & 0xf0u) << 4);
	v_blank = (uint32_t)d[6] | (((uint32_t)d[7] & 0x0fu) << 8);
	if (h_active == 0u || v_active == 0u) {
		return false;
	}
	h_front = (uint32_t)d[8] | (((uint32_t)d[11] & 0xc0u) << 2);
	h_sync = (uint32_t)d[9] | (((uint32_t)d[11] & 0x30u) << 4);
	v_front = ((uint32_t)d[10] >> 4) | (((uint32_t)d[11] & 0x0cu) << 2);
	v_sync = ((uint32_t)d[10] & 0x0fu) | (((uint32_t)d[11] & 0x03u) << 4);

	memset(out, 0, sizeof(*out));
	out->pclk_khz = pclk_10khz * 10u;
	out->h_active = (uint16_t)h_active;
	out->h_blank = (uint16_t)h_blank;
	out->h_front = (uint16_t)h_front;
	out->h_sync = (uint16_t)h_sync;
	out->v_active = (uint16_t)v_active;
	out->v_blank = (uint16_t)v_blank;
	out->v_front = (uint16_t)v_front;
	out->v_sync = (uint16_t)v_sync;
	total_px = (uint64_t)(h_active + h_blank) * (uint64_t)(v_active + v_blank);
	out->refresh_mhz = (uint32_t)(((uint64_t)out->pclk_khz * 1000000u) / total_px);
	out->interlaced = (d[17] & 0x80u) != 0u;
	/* Byte 17, bits 4:3 = 11: digital separate sync, bit 2 the vertical and bit 1 the
	 * horizontal polarity (EDID 1.4); any other sync type reads as +H, as Malum does. */
	if ((d[17] & 0x18u) == 0x18u) {
		out->h_sync_positive = (d[17] & 0x02u) != 0u;
		out->v_sync_positive = (d[17] & 0x04u) != 0u;
	} else {
		out->h_sync_positive = true;
	}
	return true;
}

/* ---- The mode list (after M/ display_edid.cpp: edid_add_timing_full) ----------------------- */

/*
 * Add a mode, de-duplicated: the same width and height within 300 mHz of refresh is one
 * mode.  The first entry keeps its place; a DTD source replaces a non-DTD entry's source and
 * refresh (the DTD is the precise timing), and the preferred and native flags accumulate.
 * False when the list is full; the caller's cap is DTV_EDID_MAX_MODES.
 */
static bool add_mode(struct dtv_edid_info *info, uint16_t w, uint16_t h, uint32_t refresh_mhz,
		     uint8_t src, bool preferred, bool native)
{
	uint32_t i;

	for (i = 0u; i < info->mode_count; ++i) {
		struct dtv_edid_mode *e = &info->modes[i];
		uint32_t diff = (e->refresh_mhz > refresh_mhz) ? (e->refresh_mhz - refresh_mhz)
							       : (refresh_mhz - e->refresh_mhz);

		if (e->width == w && e->height == h && diff < 300u) {
			if (src == DTV_EDID_SRC_DTD && e->src != DTV_EDID_SRC_DTD) {
				e->refresh_mhz = refresh_mhz;
				e->src = src;
			}
			if (preferred) {
				e->preferred = true;
			}
			if (native) {
				e->native = true;
			}
			return true;
		}
	}
	if (info->mode_count >= DTV_EDID_MAX_MODES) {
		return false;
	}
	{
		struct dtv_edid_mode *e = &info->modes[info->mode_count++];

		e->width = w;
		e->height = h;
		e->refresh_mhz = refresh_mhz;
		e->src = src;
		e->preferred = preferred;
		e->native = native;
	}
	return true;
}

/* Record a DTD and add its mode; an interlaced DTD is recorded but makes no mode (M/). */
static void record_dtd(struct dtv_edid_info *info, const struct dtv_edid_dtd *dt, bool preferred)
{
	if (info->dtd_count < DTV_EDID_MAX_DTDS) {
		info->dtds[info->dtd_count] = *dt;
		info->dtds[info->dtd_count].preferred = preferred;
		info->dtd_count++;
	}
	if (!dt->interlaced) {
		(void)add_mode(info, dt->h_active, dt->v_active, dt->refresh_mhz, DTV_EDID_SRC_DTD,
			       preferred, false);
	}
}

/* ---- The CTA-861 VIC table ------------------------------------------------------------------ */

/*
 * The CTA-861 video format timings (the standard's tables 1 and 2) as width, height and
 * refresh in mHz; see the file header for the refresh convention.  VICs the table does not
 * cover are ignored by the parser.
 */
static const struct {
	uint8_t vic;
	uint16_t w;
	uint16_t h;
	uint32_t refresh_mhz;
} kVics[] = {
    {1u, 640u, 480u, 59940u},	  {2u, 720u, 480u, 59940u},	 {3u, 720u, 480u, 59940u},
    {4u, 1280u, 720u, 60000u},	  {5u, 1920u, 1080u, 60000u},	 {6u, 720u, 480u, 59940u},
    {7u, 720u, 480u, 59940u},	  {8u, 720u, 240u, 59940u},	 {9u, 720u, 240u, 59940u},
    {10u, 2880u, 480u, 59940u},	  {11u, 2880u, 480u, 59940u},	 {12u, 2880u, 240u, 59940u},
    {13u, 2880u, 240u, 59940u},	  {14u, 1440u, 480u, 59940u},	 {15u, 1440u, 480u, 59940u},
    {16u, 1920u, 1080u, 60000u},  {17u, 720u, 576u, 50000u},	 {18u, 720u, 576u, 50000u},
    {19u, 1280u, 720u, 50000u},	  {20u, 1920u, 1080u, 50000u},	 {21u, 720u, 576u, 50000u},
    {22u, 720u, 576u, 50000u},	  {23u, 720u, 288u, 50000u},	 {24u, 720u, 288u, 50000u},
    {25u, 2880u, 576u, 50000u},	  {26u, 2880u, 576u, 50000u},	 {27u, 2880u, 288u, 50000u},
    {28u, 2880u, 288u, 50000u},	  {29u, 1440u, 576u, 50000u},	 {30u, 1440u, 576u, 50000u},
    {31u, 1920u, 1080u, 50000u},  {32u, 1920u, 1080u, 24000u},	 {33u, 1920u, 1080u, 25000u},
    {34u, 1920u, 1080u, 30000u},  {35u, 2880u, 480u, 59940u},	 {36u, 2880u, 480u, 59940u},
    {37u, 2880u, 576u, 50000u},	  {38u, 2880u, 576u, 50000u},	 {39u, 1920u, 1080u, 50000u},
    {40u, 1920u, 1080u, 100000u}, {41u, 1280u, 720u, 100000u},	 {42u, 720u, 576u, 100000u},
    {43u, 720u, 576u, 100000u},	  {44u, 720u, 576u, 100000u},	 {45u, 720u, 576u, 100000u},
    {46u, 1920u, 1080u, 120000u}, {47u, 1280u, 720u, 120000u},	 {48u, 720u, 480u, 119880u},
    {49u, 720u, 480u, 119880u},	  {50u, 720u, 480u, 119880u},	 {51u, 720u, 480u, 119880u},
    {52u, 720u, 576u, 200000u},	  {53u, 720u, 576u, 200000u},	 {54u, 720u, 576u, 200000u},
    {55u, 720u, 576u, 200000u},	  {56u, 720u, 480u, 239760u},	 {57u, 720u, 480u, 239760u},
    {58u, 720u, 480u, 239760u},	  {59u, 720u, 480u, 239760u},	 {60u, 1280u, 720u, 24000u},
    {61u, 1280u, 720u, 25000u},	  {62u, 1280u, 720u, 30000u},	 {63u, 1920u, 1080u, 120000u},
    {64u, 1920u, 1080u, 100000u}, {93u, 3840u, 2160u, 24000u},	 {94u, 3840u, 2160u, 25000u},
    {95u, 3840u, 2160u, 30000u},  {96u, 3840u, 2160u, 50000u},	 {97u, 3840u, 2160u, 60000u},
    {98u, 4096u, 2160u, 24000u},  {99u, 4096u, 2160u, 25000u},	 {100u, 4096u, 2160u, 30000u},
    {101u, 4096u, 2160u, 50000u}, {102u, 4096u, 2160u, 60000u},	 {103u, 3840u, 2160u, 24000u},
    {104u, 3840u, 2160u, 25000u}, {105u, 3840u, 2160u, 30000u},	 {106u, 3840u, 2160u, 50000u},
    {107u, 3840u, 2160u, 60000u}, {117u, 3840u, 2160u, 100000u}, {118u, 3840u, 2160u, 120000u},
};

bool dtv_edid_vic(uint8_t vic, uint16_t *width, uint16_t *height, uint32_t *refresh_mhz)
{
	size_t i;

	for (i = 0u; i < sizeof(kVics) / sizeof(kVics[0]); ++i) {
		if (kVics[i].vic == vic) {
			if (width != NULL) {
				*width = kVics[i].w;
			}
			if (height != NULL) {
				*height = kVics[i].h;
			}
			if (refresh_mhz != NULL) {
				*refresh_mhz = kVics[i].refresh_mhz;
			}
			return true;
		}
	}
	return false;
}

/* ---- The established timings of EDID 1.4, bytes 35-37 (M/ ports a subset of these) -------- */

static const struct {
	uint8_t byte;
	uint8_t bit;
	uint16_t w;
	uint16_t h;
	uint32_t refresh_mhz;
} kEstablished[] = {
    {35u, 0x80u, 720u, 400u, 70000u},  {35u, 0x40u, 720u, 400u, 88000u},
    {35u, 0x20u, 640u, 480u, 60000u},  {35u, 0x10u, 640u, 480u, 67000u},
    {35u, 0x08u, 640u, 480u, 72000u},  {35u, 0x04u, 640u, 480u, 75000u},
    {35u, 0x02u, 800u, 600u, 56000u},  {35u, 0x01u, 800u, 600u, 60000u},
    {36u, 0x80u, 800u, 600u, 72000u},  {36u, 0x40u, 800u, 600u, 75000u},
    {36u, 0x20u, 832u, 624u, 75000u},  {36u, 0x10u, 1024u, 768u, 87000u},
    {36u, 0x08u, 1024u, 768u, 60000u}, {36u, 0x04u, 1024u, 768u, 70000u},
    {36u, 0x02u, 1024u, 768u, 75000u}, {36u, 0x01u, 1280u, 1024u, 75000u},
    {37u, 0x80u, 1152u, 870u, 75000u},
};

/* ---- The CTA-861 extension block (M/ display_edid.cpp: edid_parse_cea_block) ---------------- */

static void parse_cta_block(const uint8_t *blk, struct dtv_edid_info *info)
{
	uint32_t dtd_off = blk[2];
	uint32_t end, pos;

	/* Byte 3, bit 6: basic audio (CTA-861). */
	if ((blk[3] & 0x40u) != 0u) {
		info->basic_audio = true;
	}
	/* The data block collection: bytes 4 to dtd_off - 1; a dtd_off of 0 means no DTDs and
	 * the collection runs to byte 127 (CTA-861). */
	if (dtd_off == 0u) {
		end = 127u;
	} else if (dtd_off >= 4u && dtd_off <= 127u) {
		end = dtd_off;
	} else {
		return; /* an impossible DTD offset: no data block to trust */
	}
	pos = 4u;
	while (pos < end) {
		uint8_t hdr = blk[pos++];
		uint32_t tag = (hdr >> 5) & 7u;
		uint32_t len = hdr & 0x1fu;
		uint32_t i;

		if (pos + len > end) {
			break;
		}
		if (tag == 1u) {
			/* Audio data block: short audio descriptors, 3 bytes each (CTA-861). */
			for (i = 0u; i + 3u <= len && info->audio_count < DTV_EDID_MAX_AUDIO;
			     i += 3u) {
				const uint8_t *sad = blk + pos + i;
				struct dtv_edid_audio *a = &info->audio[info->audio_count++];

				a->format_code = (sad[0] >> 3) & 0x0fu;
				a->max_channels = (uint8_t)((sad[0] & 0x07u) + 1u);
				a->sample_rates = sad[1] & 0x7fu;
				a->bit_depths = sad[2] & 0x07u;
			}
		} else if (tag == 2u) {
			/* Video data block: one short video descriptor per byte. */
			for (i = 0u; i < len; ++i) {
				uint8_t svd = blk[pos + i];
				uint8_t vic;
				bool native = false;
				uint16_t w, h;
				uint32_t refresh;

				/* CTA-861-F: the native bit rides on the SVDs 129..192 (the VICs
				 * 1..64); the other values are VICs as they stand (M/). */
				if (svd >= 129u && svd <= 192u) {
					vic = (uint8_t)(svd & 0x7fu);
					native = true;
				} else {
					vic = svd;
				}
				if (vic == 0u) {
					continue;
				}
				if (!dtv_edid_vic(vic, &w, &h, &refresh)) {
					continue;
				}
				(void)add_mode(info, w, h, refresh, DTV_EDID_SRC_VIC, false,
					       native);
			}
		} else if (tag == 3u && len >= 3u && blk[pos] == 0x03u && blk[pos + 1u] == 0x0cu &&
			   blk[pos + 2u] == 0x00u) {
			/* The HDMI vendor-specific data block, IEEE OUI 0x000C03: an HDMI sink
			 * (a DVI sink cannot take audio). */
			info->hdmi_sink = true;
		}
		pos += len;
	}
	/* The extension's own DTDs, from dtd_off (M/). */
	if (dtd_off >= 4u) {
		uint32_t off;

		for (off = dtd_off; off + 18u <= 127u; off += 18u) {
			struct dtv_edid_dtd dt;

			if (parse_dtd(blk + off, &dt)) {
				record_dtd(info, &dt, false);
			}
		}
	}
}

/* ---- Chromaticity and text descriptor helpers ----------------------------------------------- */

/*
 * 2D cross product (b - a) x (c - a) for 16.16 chromaticity coordinates.  Each coordinate is at
 * most 65536, so every difference fits in int32_t and the product fits in int64_t without
 * overflow.
 */
static int64_t chroma_cross(uint32_t ax, uint32_t ay, uint32_t bx, uint32_t by, uint32_t cx,
			    uint32_t cy)
{
	int64_t dx1 = (int64_t)bx - (int64_t)ax;
	int64_t dy1 = (int64_t)by - (int64_t)ay;
	int64_t dx2 = (int64_t)cx - (int64_t)ax;
	int64_t dy2 = (int64_t)cy - (int64_t)ay;

	return dx1 * dy2 - dy1 * dx2;
}

/*
 * Minimum |2 * area| of the primaries triangle in 16.16^2 units (1.0^2 = 2^32): 2^23 / 2^32 =
 * 1/512, so area > 1/1024 (~0.001, roughly 1% of sRGB's 0.112).  Rejects collinear and
 * nearly-collinear primaries while accepting any real display gamut.
 */
#define DTV_EDID_CHROMA_MIN_AREA2 ((int64_t)1 << 23)

static bool chroma_usable(uint32_t rx, uint32_t ry, uint32_t gx, uint32_t gy, uint32_t bx,
			  uint32_t by, uint32_t wx, uint32_t wy)
{
	int64_t area2, abs_area2, dr, dg, db;

	if (rx == 0u || ry == 0u || gx == 0u || gy == 0u || bx == 0u || by == 0u || wx == 0u ||
	    wy == 0u) {
		return false;
	}
	if (rx + ry > 65536u || gx + gy > 65536u || bx + by > 65536u || wx + wy > 65536u) {
		return false;
	}
	area2 = chroma_cross(rx, ry, gx, gy, bx, by);
	abs_area2 = (area2 < 0) ? -area2 : area2;
	if (abs_area2 <= DTV_EDID_CHROMA_MIN_AREA2) {
		return false;
	}
	/* White point strictly inside triangle (R, G, B): all three sub-areas share area2's
	 * sign. */
	dr = chroma_cross(gx, gy, bx, by, wx, wy);
	dg = chroma_cross(bx, by, rx, ry, wx, wy);
	db = chroma_cross(rx, ry, gx, gy, wx, wy);
	if (area2 > 0) {
		return dr > 0 && dg > 0 && db > 0;
	}
	return dr < 0 && dg < 0 && db < 0;
}

/*
 * Monitor name (tag 0xFC) or alphanumeric serial (tag 0xFF): at most 13 bytes starting at d[5],
 * ended by 0x0A (or NUL), printable ASCII only, trailing spaces cut.  False when nothing remains.
 */
static bool parse_desc_text(const uint8_t *d, char out[DTV_EDID_NAME_CHARS + 1u])
{
	uint32_t i, n = 0u;

	for (i = 0u; i < DTV_EDID_NAME_CHARS; ++i) {
		uint8_t ch = d[5u + i];

		if (ch == 0x0au || ch == 0x00u) {
			break;
		}
		if (ch >= 0x20u && ch <= 0x7eu) {
			out[n++] = (char)ch;
		}
	}
	while (n > 0u && out[n - 1u] == ' ') {
		--n;
	}
	out[n] = '\0';
	return n > 0u;
}

/* ---- The parser ------------------------------------------------------------------------------ */

bool dtv_edid_parse(const uint8_t *buf, size_t len, struct dtv_edid_info *out)
{
	uint32_t blocks, i;
	bool have_pref = false;

	if (buf == NULL || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	blocks = (uint32_t)(len / DTV_EDID_BLOCK_BYTES);
	if (blocks == 0u) {
		return false;
	}
	if (blocks > DTV_EDID_MAX_BLOCKS) {
		blocks = DTV_EDID_MAX_BLOCKS;
	}
	out->blocks = (uint8_t)blocks;
	out->header_ok = block0_header_ok(buf);
	for (i = 0u; i < blocks; ++i) {
		out->checksum_ok[i] = block_checksum_ok(buf + i * DTV_EDID_BLOCK_BYTES);
	}
	if (!out->header_ok || !out->checksum_ok[0]) {
		return false; /* refused: only the header and checksum results stand */
	}

	/* The base block's identity (M/ parse_edid_full). */
	{
		uint16_t mfg = (uint16_t)(((uint16_t)buf[8] << 8) | buf[9]);
		uint32_t rg_lo = buf[25];
		uint32_t bw_lo = buf[26];

		out->maker_id = mfg;
		out->manufacturer[0] = (char)(((mfg >> 10) & 0x1fu) + '@');
		out->manufacturer[1] = (char)(((mfg >> 5) & 0x1fu) + '@');
		out->manufacturer[2] = (char)((mfg & 0x1fu) + '@');
		out->manufacturer[3] = '\0';
		out->product_code = rd16(buf + 10);
		out->serial_number = rd32(buf + 12);
		out->week_of_manufacture = buf[16];
		out->year_of_manufacture = (uint16_t)(1990u + (uint16_t)buf[17]);
		out->version = buf[18];
		out->revision = buf[19];
		out->width_cm = buf[21];
		out->height_cm = buf[22];
		out->srgb_default = (buf[24] & 0x04u) != 0u;
		/* 10-bit CIE 1931 coordinates (high 8 bits in bytes 27-34, low 2 in 25-26) to
		 * 16.16 fixed point (<< 6). */
		out->red_x = (((uint32_t)buf[27] << 2) | ((rg_lo >> 6) & 3u)) << 6;
		out->red_y = (((uint32_t)buf[28] << 2) | ((rg_lo >> 4) & 3u)) << 6;
		out->green_x = (((uint32_t)buf[29] << 2) | ((rg_lo >> 2) & 3u)) << 6;
		out->green_y = (((uint32_t)buf[30] << 2) | (rg_lo & 3u)) << 6;
		out->blue_x = (((uint32_t)buf[31] << 2) | ((bw_lo >> 6) & 3u)) << 6;
		out->blue_y = (((uint32_t)buf[32] << 2) | ((bw_lo >> 4) & 3u)) << 6;
		out->white_x = (((uint32_t)buf[33] << 2) | ((bw_lo >> 2) & 3u)) << 6;
		out->white_y = (((uint32_t)buf[34] << 2) | (bw_lo & 3u)) << 6;
		out->chromaticity_ok =
		    chroma_usable(out->red_x, out->red_y, out->green_x, out->green_y, out->blue_x,
				  out->blue_y, out->white_x, out->white_y);
		out->extension_count = buf[126];
	}

	/* The four descriptor slots of the base block: DTDs, name (0xFC) and serial (0xFF). */
	for (i = 0u; i < 4u; ++i) {
		const uint8_t *d = buf + 54u + i * 18u;
		struct dtv_edid_dtd dt;
		bool preferred = false;

		if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xfcu) {
			if (!out->name_present) {
				out->name_present = parse_desc_text(d, out->name);
			}
			continue;
		}
		if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xffu) {
			if (!out->serial_text_present) {
				out->serial_text_present = parse_desc_text(d, out->serial_text);
			}
			continue;
		}
		if (!parse_dtd(d, &dt)) {
			continue;
		}
		/* The first non-interlaced DTD of the base block is the preferred mode (M/). */
		if (!dt.interlaced && !have_pref) {
			preferred = true;
			have_pref = true;
		}
		record_dtd(out, &dt, preferred);
	}

	/* The CTA-861 extensions (tag 0x02, revision 3); a bad block is not parsed (M/). */
	for (i = 1u; i < blocks; ++i) {
		const uint8_t *blk = buf + i * DTV_EDID_BLOCK_BYTES;

		if (!out->checksum_ok[i]) {
			continue;
		}
		if (blk[0] != 0x02u || blk[1] != 3u) {
			continue;
		}
		parse_cta_block(blk, out);
	}

	/* The established timings, bytes 35-37. */
	for (i = 0u; i < sizeof(kEstablished) / sizeof(kEstablished[0]); ++i) {
		if ((buf[kEstablished[i].byte] & kEstablished[i].bit) != 0u) {
			(void)add_mode(out, kEstablished[i].w, kEstablished[i].h,
				       kEstablished[i].refresh_mhz, DTV_EDID_SRC_ESTABLISHED, false,
				       false);
		}
	}

	/* The standard timings, bytes 38-53, eight pairs (M/). */
	for (i = 0u; i < 8u; ++i) {
		uint8_t b0 = buf[38u + i * 2u];
		uint8_t b1 = buf[39u + i * 2u];
		uint32_t w, h, refresh;

		if ((b0 == 0x01u && b1 == 0x01u) || (b0 == 0x00u && b1 == 0x00u)) {
			continue; /* unused */
		}
		w = ((uint32_t)b0 + 31u) * 8u;
		switch ((b1 >> 6) & 3u) {
		case 0u:
			h = (w * 10u) / 16u; /* 16:10 */
			break;
		case 1u:
			h = (w * 3u) / 4u; /* 4:3 */
			break;
		case 2u:
			h = (w * 4u) / 5u; /* 5:4 */
			break;
		default:
			h = (w * 9u) / 16u; /* 16:9 */
			break;
		}
		refresh = ((uint32_t)(b1 & 0x3fu) + 60u) * 1000u;
		(void)add_mode(out, (uint16_t)w, (uint16_t)h, refresh, DTV_EDID_SRC_STANDARD, false,
			       false);
	}
	return true;
}

/* ---- The sound the sink takes ---------------------------------------------------------------- */

/*
 * True when the sink takes 2-channel LPCM at 48 kHz, what the HDMI audio block plays: the
 * CTA-861 basic audio bit (which is exactly 2-channel LPCM at 32/44.1/48 kHz), or a short
 * audio descriptor of format 1 (LPCM) whose rate mask carries 48 kHz.  A DVI monitor (no
 * extension) and an extension without audio answer false.  Pure: no call, no log.
 */
bool dtv_edid_takes_lpcm48(const struct dtv_edid_info *info)
{
	uint32_t i;

	if (info == NULL) {
		return false;
	}
	if (info->basic_audio) {
		return true;
	}
	for (i = 0u; i < info->audio_count; ++i) {
		if (info->audio[i].format_code == 1u &&
		    (info->audio[i].sample_rates & DTV_EDID_SR_48) != 0u) {
			return true;
		}
	}
	return false;
}

/* ---- The reader (M/ vc_mailbox.cpp: get_edid_block) ------------------------------------------ */

/*
 * One GET_EDID_BLOCK call: the value is the u32 block number and 132 bytes of room; the
 * answer is the u32 block number, the u32 status (0 is ok) and the 128 bytes of the block.
 * Every failure logs one line and is returned.
 */
static int read_block(const struct dtv_edid_ops *ops, void *ctx, uint32_t block, uint8_t *out)
{
	uint8_t value[DTV_EDID_BLOCK_VALUE_BYTES];
	uint32_t status;
	int rc;

	memset(value, 0, sizeof(value));
	wr32(value, block);
	rc = ops->fw_property(ctx, DTV_EDID_TAG_GET_EDID_BLOCK, value, sizeof(value));
	if (rc != 0) {
		ops->log(ctx, "DtvEdid: block %u: the firmware call failed: %d\n", block, rc);
		return rc;
	}
	status = rd32(value + 4);
	if (status != 0u) {
		ops->log(ctx, "DtvEdid: block %u: the firmware status is %u\n", block, status);
		return DTV_EDID_EIO;
	}
	memcpy(out, value + 8, DTV_EDID_BLOCK_BYTES);
	return DTV_EDID_OK;
}

int dtv_edid_read(const struct dtv_edid_ops *ops, void *ctx, uint8_t *buf, size_t cap, size_t *len)
{
	uint32_t blocks, last, i;
	int rc;

	if (len != NULL) {
		*len = 0u;
	}
	if (ops == NULL || ops->fw_property == NULL || ops->log == NULL || buf == NULL ||
	    len == NULL || cap < DTV_EDID_BLOCK_BYTES) {
		return DTV_EDID_EINVAL;
	}
	blocks = (uint32_t)(cap / DTV_EDID_BLOCK_BYTES);
	if (blocks > DTV_EDID_MAX_BLOCKS) {
		blocks = DTV_EDID_MAX_BLOCKS;
	}

	rc = read_block(ops, ctx, 0u, buf);
	if (rc != 0) {
		return rc;
	}
	*len = DTV_EDID_BLOCK_BYTES;

	/* The extensions byte 126 announces, capped by the buffer. */
	last = buf[126];
	if (last > blocks - 1u) {
		last = blocks - 1u;
	}
	for (i = 1u; i <= last; ++i) {
		rc = read_block(ops, ctx, i, buf + i * DTV_EDID_BLOCK_BYTES);
		if (rc != 0) {
			return rc; /* *len holds the blocks read so far */
		}
		*len += DTV_EDID_BLOCK_BYTES;
	}
	return DTV_EDID_OK;
}

/* ---- The firmware's view of the display (M/ vc_mailbox.cpp) ---------------------------------- */

int dtv_edid_display_count(const struct dtv_edid_ops *ops, void *ctx, uint32_t *count)
{
	uint8_t value[4];
	int rc;

	if (ops == NULL || ops->fw_property == NULL || count == NULL) {
		return DTV_EDID_EINVAL;
	}
	memset(value, 0, sizeof(value));
	/* M/ query_display_count: a 4-byte value, the count in its word. */
	rc = ops->fw_property(ctx, DTV_EDID_TAG_GET_NUM_DISPLAYS, value, sizeof(value));
	if (rc != 0) {
		return rc;
	}
	*count = rd32(value);
	return DTV_EDID_OK;
}

int dtv_edid_display_settings(const struct dtv_edid_ops *ops, void *ctx, uint32_t index,
			      struct dtv_edid_display *out)
{
	uint8_t value[DTV_EDID_DISPLAY_VALUE_BYTES];
	int rc;

	if (ops == NULL || ops->fw_property == NULL || out == NULL) {
		return DTV_EDID_EINVAL;
	}
	memset(value, 0, sizeof(value));
	wr32(value, index);
	/* M/ get_display_settings: a 64-byte value whose first word selects the display; the
	 * answer echoes it, then width, height, depth, pitch and the virtual size.  Malum also
	 * checks the answer's length word; our kernel hands the whole value back and does not
	 * pass that word to the caller (patch 0178), so the echo is the check here. */
	rc = ops->fw_property(ctx, DTV_EDID_TAG_GET_DISPLAY_SETTINGS, value, sizeof(value));
	if (rc != 0) {
		return rc;
	}
	if (rd32(value) != index) {
		return DTV_EDID_EIO;
	}
	out->width = rd32(value + 4);
	out->height = rd32(value + 8);
	out->depth = rd32(value + 12);
	out->pitch = rd32(value + 16);
	out->virtual_width = rd32(value + 20);
	out->virtual_height = rd32(value + 24);
	return DTV_EDID_OK;
}
