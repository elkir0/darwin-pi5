/*
 * A fake firmware and EDID fixtures, for a test of the EDID core kexts/DtvGraphics/dtv_edid.c
 * on the host.  Built and run by tests/test_dtv_edid.py, which compiles this file with
 * dtv_edid.c under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what the real firmware call refuses, or
 * on a use that would be a bug -- a tag that is not one of the three the core uses, a value
 * buffer that is not the size the tag's layout says (DtvPlatform.h allows at most 1024 bytes,
 * a multiple of 4), a request whose room after the first word is not zero, a block the fake
 * does not hold, a display index it does not hold.
 *
 * The fixtures are built here as byte arrays, no binary files: (a) a 1920x1080@60 HDMI monitor
 * with a CTA-861 extension (VICs 16 native, 4, 3, 97; an LPCM 2-channel 32/44.1/48 kHz audio
 * descriptor; an HDMI VSDB), (b) a DVI-only 1280x1024 base block with no extension, (c) a
 * block with a bad checksum, (d) the fake answering GET_EDID_BLOCK with a nonzero status for
 * block 1.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_edid.c"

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

/* ---- Fixture builders ----------------------------------------------------------------------- */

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

/* Pack 10-bit CIE 1931 chromaticities (0..1023) into EDID bytes 25-34. */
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

/* Write a 13-byte raw payload into a monitor descriptor slot (0xFC name, 0xFF serial). */
static void put_desc_raw(uint8_t *d, uint8_t tag, const uint8_t payload[13])
{
	memset(d, 0, 18u);
	d[3] = tag;
	memcpy(d + 5, payload, 13u);
}

/* The three-letter manufacturer id, packed as EDID does (bytes 8-9, big-endian). */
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

/* One 18-byte detailed timing descriptor, encoded as EDID does. */
static void put_dtd(uint8_t *d, uint32_t pclk_10khz, uint16_t h_act, uint16_t h_blank,
		    uint16_t v_act, uint16_t v_blank, uint16_t h_fp, uint16_t h_sw, uint16_t v_fp,
		    uint16_t v_sw, uint8_t flags17)
{
	memset(d, 0, 18u);
	put16(d + 0, (uint16_t)pclk_10khz);
	d[2] = (uint8_t)(h_act & 0xffu);
	d[3] = (uint8_t)(h_blank & 0xffu);
	d[4] = (uint8_t)(((h_act >> 8) << 4) | ((h_blank >> 8) & 0x0fu));
	d[5] = (uint8_t)(v_act & 0xffu);
	d[6] = (uint8_t)(v_blank & 0xffu);
	d[7] = (uint8_t)(((v_act >> 8) << 4) | ((v_blank >> 8) & 0x0fu));
	d[8] = (uint8_t)(h_fp & 0xffu);
	d[9] = (uint8_t)(h_sw & 0xffu);
	d[10] = (uint8_t)(((v_fp & 0x0fu) << 4) | (v_sw & 0x0fu));
	{
		uint32_t hi = (((h_fp >> 8) & 3u) << 6) | (((h_sw >> 8) & 3u) << 4) |
			      (((v_fp >> 4) & 3u) << 2) | ((v_sw >> 4) & 3u);

		d[11] = (uint8_t)hi;
	}
	d[17] = flags17;
}

/* A monitor name descriptor (tag 0xFC) carrying `name`, 0x0a-ended. */
static void put_name(uint8_t *d, const char *name)
{
	size_t n = strlen(name);

	memset(d, 0, 18u);
	d[3] = 0xfcu;
	memcpy(d + 5, name, n < 12u ? n : 12u);
	d[5u + (n < 12u ? n : 12u)] = 0x0au;
}

/*
 * Fixture (a): a 1920x1080@60 HDMI monitor, base block + one CTA-861 extension.
 *   base: DTD 1920x1080@60 (preferred), DTD 1280x720@60, name "TEST MONITOR",
 *         established 640x480@60 + 1024x768@60, standard 1920x1080@60;
 *   ext:  VICs 16 native, 4, 3, 97; LPCM 2ch 32/44.1/48 kHz 16/20/24 bit; HDMI VSDB;
 *         basic audio bit; DTD 720x480@59.94 (-H -V).
 */
static void build_fixture_a(uint8_t out[256])
{
	uint8_t *b = out;
	uint8_t *x = out + 128;

	memset(out, 0, 256u);
	put_header(b);
	put_mfg(b, "ACR");
	put16(b + 10, 0x1234u);
	b[18] = 1u; /* EDID 1.4 */
	b[19] = 4u;
	b[35] = 0x20u; /* established: 640x480@60 */
	b[36] = 0x08u; /* established: 1024x768@60 */
	b[38] = 209u;  /* standard: (209+31)*8 = 1920, 16:9, 60 Hz -> 1920x1080@60 */
	b[39] = 0xc0u;
	{
		uint32_t i;

		for (i = 1u; i < 8u; ++i) {
			b[38u + i * 2u] = 0x01u;
			b[39u + i * 2u] = 0x01u;
		}
	}
	put_dtd(b + 54, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, 0x1eu);
	put_dtd(b + 72, 7425u, 1280u, 370u, 720u, 30u, 110u, 40u, 5u, 5u, 0x1eu);
	put_name(b + 90, "TEST MONITOR");
	b[126] = 1u;
	fix_checksum(b);

	x[0] = 0x02u;  /* CTA-861 extension */
	x[1] = 0x03u;  /* revision 3 */
	x[2] = 19u;    /* the DTDs start at byte 19 */
	x[3] = 0x40u;  /* basic audio */
	x[4] = 0x44u;  /* video data block, 4 bytes */
	x[5] = 0x90u;  /* VIC 16, native */
	x[6] = 0x04u;  /* VIC 4 */
	x[7] = 0x03u;  /* VIC 3 */
	x[8] = 0x61u;  /* VIC 97 */
	x[9] = 0x23u;  /* audio data block, 3 bytes */
	x[10] = 0x09u; /* LPCM (format 1), 2 channels */
	x[11] = 0x07u; /* 32, 44.1, 48 kHz */
	x[12] = 0x07u; /* 16, 20, 24 bit */
	x[13] = 0x65u; /* vendor-specific data block, 5 bytes */
	x[14] = 0x03u; /* IEEE OUI 0x000C03, little-endian: the HDMI VSDB */
	x[15] = 0x0cu;
	x[16] = 0x00u;
	x[17] = 0x10u;
	x[18] = 0x00u;
	put_dtd(x + 19, 2700u, 720u, 138u, 480u, 45u, 16u, 62u, 9u, 6u, 0x18u);
	fix_checksum(x);
}

/* Fixture (b): a DVI-only 1280x1024 monitor, base block only, no extension. */
static void build_fixture_b(uint8_t out[128])
{
	uint8_t *b = out;
	uint32_t i;

	memset(out, 0, 128u);
	put_header(b);
	put_mfg(b, "ABC");
	put16(b + 10, 0x0001u);
	b[18] = 1u; /* EDID 1.3 */
	b[19] = 3u;
	b[36] = 0x01u; /* established: 1280x1024@75 */
	b[38] = 129u;  /* standard: (129+31)*8 = 1280, 5:4, 75 Hz -> 1280x1024@75 */
	b[39] = 0x8fu;
	for (i = 1u; i < 8u; ++i) {
		b[38u + i * 2u] = 0x01u;
		b[39u + i * 2u] = 0x01u;
	}
	put_dtd(b + 54, 10800u, 1280u, 408u, 1024u, 42u, 48u, 112u, 1u, 3u, 0x1eu);
	put_name(b + 72, "DVI MONITOR");
	b[126] = 0u;
	fix_checksum(b);
}

/*
 * A minimal base block announcing one extension, for the audio variants of
 * test_takes_lpcm48: the caller fills out+128 (a CTA-861 extension) and fixes its checksum.
 */
static void build_audio_base(uint8_t out[256])
{
	uint8_t *b = out;

	memset(out, 0, 256u);
	put_header(b);
	put_mfg(b, "TST");
	b[18] = 1u;
	b[19] = 4u;
	put_dtd(b + 54, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, 0x1eu);
	b[126] = 1u;
	fix_checksum(b);
}

/* One short audio descriptor, 3 bytes (CTA-861): format, channels, rate mask, depths. */
static void put_sad(uint8_t *x, uint8_t format, uint8_t channels, uint8_t rates, uint8_t depths)
{
	x[0] = (uint8_t)((format << 3) | (channels - 1u));
	x[1] = rates;
	x[2] = depths;
}

/*
 * A fixture that overflows the mode list: four base DTDs, every established bit, eight
 * standard timings, and an extension whose video data blocks carry every VIC the table
 * covers (1..64, 93..107, 117, 118).
 */
static void build_cap_fixture(uint8_t out[256])
{
	uint8_t *b = out;
	uint8_t *x = out + 128;
	uint32_t i;
	uint32_t pos;
	uint8_t vic;

	memset(out, 0, 256u);
	put_header(b);
	put_mfg(b, "CAP");
	b[18] = 1u;
	b[19] = 4u;
	b[35] = 0xffu; /* every established bit of bytes 35-37 */
	b[36] = 0xffu;
	b[37] = 0x80u;
	/* Eight distinct standard timings. */
	b[38] = 149u;
	b[39] = 0x00u; /* 1440x900@60 (16:10) */
	b[40] = 97u;
	b[41] = 0x4fu; /* 1024x768@75 (4:3) */
	b[42] = 129u;
	b[43] = 0x80u; /* 1280x1024@60 (5:4) */
	b[44] = 169u;
	b[45] = 0x40u; /* 1600x1200@60 (4:3) */
	b[46] = 113u;
	b[47] = 0x4fu; /* 1152x864@75 (4:3) */
	b[48] = 129u;
	b[49] = 0xc0u; /* 1280x720@60 (16:9) */
	b[50] = 209u;
	b[51] = 0xc0u; /* 1920x1080@60 (16:9) */
	b[52] = 69u;
	b[53] = 0x4fu; /* 800x600@75 (4:3) */
	/* Four base DTDs on resolutions no VIC covers. */
	put_dtd(b + 54, 10000u, 1600u, 80u, 900u, 23u, 48u, 32u, 3u, 5u, 0x1eu);
	put_dtd(b + 72, 10000u, 1366u, 80u, 768u, 23u, 48u, 32u, 3u, 5u, 0x1eu);
	put_dtd(b + 90, 10000u, 1680u, 80u, 1050u, 23u, 48u, 32u, 3u, 5u, 0x1eu);
	put_dtd(b + 108, 10000u, 2560u, 80u, 1440u, 23u, 48u, 32u, 3u, 5u, 0x1eu);
	b[126] = 1u;
	fix_checksum(b);

	x[0] = 0x02u;
	x[1] = 0x03u;
	x[3] = 0u;
	/* Three video data blocks carrying every covered VIC, as plain SVDs. */
	pos = 4u;
	{
		static const uint8_t kVics[] = {
		    1u,	 2u,   3u,   4u,   5u,	 6u,   7u,   8u,   9u,	 10u,  11u,  12u, 13u, 14u,
		    15u, 16u,  17u,  18u,  19u,	 20u,  21u,  22u,  23u,	 24u,  25u,  26u, 27u, 28u,
		    29u, 30u,  31u,  32u,  33u,	 34u,  35u,  36u,  37u,	 38u,  39u,  40u, 41u, 42u,
		    43u, 44u,  45u,  46u,  47u,	 48u,  49u,  50u,  51u,	 52u,  53u,  54u, 55u, 56u,
		    57u, 58u,  59u,  60u,  61u,	 62u,  63u,  64u,  93u,	 94u,  95u,  96u, 97u, 98u,
		    99u, 100u, 101u, 102u, 103u, 104u, 105u, 106u, 107u, 117u, 118u,
		};
		uint32_t n = sizeof(kVics);

		i = 0u;
		while (i < n) {
			uint32_t len = n - i;

			if (len > 31u) {
				len = 31u;
			}
			x[pos++] = (uint8_t)((2u << 5) | len);
			for (vic = 0u; vic < len; ++vic) {
				x[pos++] = kVics[i + vic];
			}
			i += len;
		}
	}
	x[2] = (uint8_t)pos; /* the DTDs would start here; there are none */
	fix_checksum(x);
}

/* ---- The fake firmware ---------------------------------------------------------------------- */

struct fake {
	/* What the firmware answers. */
	const uint8_t *edid; /* the blocks, 128 bytes each */
	uint32_t edid_blocks;
	uint32_t status[8]; /* the GET_EDID_BLOCK status word, per block */
	int rc[8];	    /* the call's errno, per block (0: answer) */
	uint32_t displays;  /* the GET_NUM_DISPLAYS answer */
	int displays_rc;
	struct dtv_edid_display settings[4];
	int settings_rc[4];
	bool settings_echo_bad; /* answer the settings with a wrong index echo */

	/* What the core sent, captured before the answer is written. */
	uint32_t calls;
	uint32_t tags[16];
	uint32_t blocks_asked[16];
	uint32_t bytes_asked[16];
	bool request_tail_zero; /* the value after its first word was all zero */
	uint32_t settings_index_asked;

	char log[8192];
};

static int f_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = ctx;
	uint8_t *v = value;
	uint32_t i;

	if (f->calls < 16u) {
		f->tags[f->calls] = tag;
		f->bytes_asked[f->calls] = bytes;
	}
	f->calls++;
	f->request_tail_zero = true;
	for (i = 4u; i < bytes; ++i) {
		if (v[i] != 0u) {
			f->request_tail_zero = false;
		}
	}
	if (tag == DTV_EDID_TAG_GET_EDID_BLOCK) {
		uint32_t block;

		if (bytes != DTV_EDID_BLOCK_VALUE_BYTES) {
			printf("FAIL %s:%d: GET_EDID_BLOCK value of %u bytes, not %u\n", __func__,
			       __LINE__, bytes, DTV_EDID_BLOCK_VALUE_BYTES);
			failures++;
			return -5;
		}
		block = rd32(v);
		if (f->calls <= 16u) {
			f->blocks_asked[f->calls - 1u] = block;
		}
		if (block >= f->edid_blocks) {
			printf("FAIL %s:%d: asked for block %u, the fake holds %u\n", __func__,
			       __LINE__, block, f->edid_blocks);
			failures++;
			return -5;
		}
		if (f->rc[block] != 0) {
			return f->rc[block];
		}
		wr32(v, block); /* the answer echoes the block number */
		wr32(v + 4, f->status[block]);
		if (f->status[block] == 0u) {
			memcpy(v + 8, f->edid + block * DTV_EDID_BLOCK_BYTES, DTV_EDID_BLOCK_BYTES);
		} else {
			memset(v + 8, 0xaau,
			       DTV_EDID_BLOCK_BYTES); /* garbage a reader must not take */
		}
		return 0;
	}
	if (tag == DTV_EDID_TAG_GET_NUM_DISPLAYS) {
		if (bytes != 4u) {
			printf("FAIL %s:%d: GET_NUM_DISPLAYS value of %u bytes, not 4\n", __func__,
			       __LINE__, bytes);
			failures++;
			return -5;
		}
		if (f->displays_rc != 0) {
			return f->displays_rc;
		}
		wr32(v, f->displays);
		return 0;
	}
	if (tag == DTV_EDID_TAG_GET_DISPLAY_SETTINGS) {
		uint32_t index;

		if (bytes != DTV_EDID_DISPLAY_VALUE_BYTES) {
			printf("FAIL %s:%d: GET_DISPLAY_SETTINGS value of %u bytes, not %u\n",
			       __func__, __LINE__, bytes, DTV_EDID_DISPLAY_VALUE_BYTES);
			failures++;
			return -5;
		}
		index = rd32(v);
		f->settings_index_asked = index;
		if (index >= 4u) {
			printf("FAIL %s:%d: asked for display %u, the fake holds 4\n", __func__,
			       __LINE__, index);
			failures++;
			return -5;
		}
		if (f->settings_rc[index] != 0) {
			return f->settings_rc[index];
		}
		wr32(v, f->settings_echo_bad ? index + 1u : index);
		wr32(v + 4, f->settings[index].width);
		wr32(v + 8, f->settings[index].height);
		wr32(v + 12, f->settings[index].depth);
		wr32(v + 16, f->settings[index].pitch);
		wr32(v + 20, f->settings[index].virtual_width);
		wr32(v + 24, f->settings[index].virtual_height);
		return 0;
	}
	printf("FAIL %s:%d: unexpected tag 0x%08x\n", __func__, __LINE__, tag);
	failures++;
	return -5;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (at + 512u >= sizeof(f->log)) {
		printf("FAIL %s:%d: the log grew past %u bytes\n", __func__, __LINE__,
		       (unsigned)sizeof(f->log));
		failures++;
		return;
	}
	va_start(ap, fmt);
	vsnprintf(f->log + at, sizeof(f->log) - at, fmt, ap);
	va_end(ap);
}

static uint32_t count_log(const struct fake *f, const char *needle)
{
	uint32_t n = 0u;
	const char *p = f->log;
	size_t len = strlen(needle);

	while ((p = strstr(p, needle)) != NULL) {
		++n;
		p += len;
	}
	return n;
}

static const struct dtv_edid_ops kOps = {f_fw_property, f_log};

static void fake_init(struct fake *f, const uint8_t *edid, uint32_t blocks)
{
	memset(f, 0, sizeof(*f));
	f->edid = edid;
	f->edid_blocks = blocks;
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static int find_mode(const struct dtv_edid_info *info, uint16_t w, uint16_t h, uint32_t refresh,
		     uint8_t src)
{
	uint32_t i;

	for (i = 0u; i < info->mode_count; ++i) {
		const struct dtv_edid_mode *m = &info->modes[i];

		if (m->width == w && m->height == h && m->refresh_mhz == refresh && m->src == src) {
			return (int)i;
		}
	}
	return -1;
}

static void test_parse_hdmi_monitor(void)
{
	uint8_t edid[256];
	struct dtv_edid_info info;
	uint32_t i, j;
	uint32_t preferred = 0u;

	build_fixture_a(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.header_ok);
	CHECK(info.blocks == 2u);
	CHECK(info.checksum_ok[0] && info.checksum_ok[1]);
	CHECK(strcmp(info.manufacturer, "ACR") == 0);
	CHECK(info.product_code == 0x1234u);
	CHECK(info.version == 1u && info.revision == 4u);
	CHECK(info.extension_count == 1u);
	CHECK(info.name_present);
	CHECK(strcmp(info.name, "TEST MONITOR") == 0);

	/* The three DTDs, exactly. */
	CHECK(info.dtd_count == 3u);
	CHECK(info.dtds[0].pclk_khz == 148500u);
	CHECK(info.dtds[0].h_active == 1920u && info.dtds[0].h_blank == 280u);
	CHECK(info.dtds[0].h_front == 88u && info.dtds[0].h_sync == 44u);
	CHECK(info.dtds[0].v_active == 1080u && info.dtds[0].v_blank == 45u);
	CHECK(info.dtds[0].v_front == 4u && info.dtds[0].v_sync == 5u);
	CHECK(info.dtds[0].refresh_mhz == 60000u);
	CHECK(info.dtds[0].h_sync_positive && info.dtds[0].v_sync_positive);
	CHECK(!info.dtds[0].interlaced);
	CHECK(info.dtds[0].preferred);
	CHECK(info.dtds[1].pclk_khz == 74250u);
	CHECK(info.dtds[1].h_active == 1280u && info.dtds[1].h_blank == 370u);
	CHECK(info.dtds[1].h_front == 110u && info.dtds[1].h_sync == 40u);
	CHECK(info.dtds[1].v_active == 720u && info.dtds[1].v_blank == 30u);
	CHECK(info.dtds[1].v_front == 5u && info.dtds[1].v_sync == 5u);
	CHECK(info.dtds[1].refresh_mhz == 60000u);
	CHECK(!info.dtds[1].preferred);
	/* The extension's DTD: 720x480 at 59.94 Hz, negative polarities. */
	CHECK(info.dtds[2].pclk_khz == 27000u);
	CHECK(info.dtds[2].h_active == 720u && info.dtds[2].h_blank == 138u);
	CHECK(info.dtds[2].h_front == 16u && info.dtds[2].h_sync == 62u);
	CHECK(info.dtds[2].v_active == 480u && info.dtds[2].v_blank == 45u);
	CHECK(info.dtds[2].v_front == 9u && info.dtds[2].v_sync == 6u);
	CHECK(info.dtds[2].refresh_mhz == 59940u);
	CHECK(!info.dtds[2].h_sync_positive && !info.dtds[2].v_sync_positive);
	CHECK(!info.dtds[2].preferred);

	/* The mode list: six modes, no duplicates, the preferred one first. */
	CHECK(info.mode_count == 6u);
	CHECK(info.modes[0].width == 1920u && info.modes[0].height == 1080u);
	CHECK(info.modes[0].refresh_mhz == 60000u);
	CHECK(info.modes[0].src == DTV_EDID_SRC_DTD);
	CHECK(info.modes[0].preferred);
	CHECK(info.modes[0].native); /* VIC 16 native merged into the DTD's mode */
	CHECK(info.modes[1].width == 1280u && info.modes[1].height == 720u);
	CHECK(info.modes[1].refresh_mhz == 60000u && info.modes[1].src == DTV_EDID_SRC_DTD);
	CHECK(!info.modes[1].native);
	CHECK(info.modes[2].width == 720u && info.modes[2].height == 480u);
	CHECK(info.modes[2].refresh_mhz == 59940u);
	CHECK(info.modes[2].src == DTV_EDID_SRC_DTD); /* the CTA DTD replaced the VIC's src */
	CHECK(info.modes[3].width == 3840u && info.modes[3].height == 2160u);
	CHECK(info.modes[3].refresh_mhz == 60000u && info.modes[3].src == DTV_EDID_SRC_VIC);
	CHECK(info.modes[4].width == 640u && info.modes[4].height == 480u);
	CHECK(info.modes[4].refresh_mhz == 60000u && info.modes[4].src == DTV_EDID_SRC_ESTABLISHED);
	CHECK(info.modes[5].width == 1024u && info.modes[5].height == 768u);
	CHECK(info.modes[5].refresh_mhz == 60000u && info.modes[5].src == DTV_EDID_SRC_ESTABLISHED);
	for (i = 0u; i < info.mode_count; ++i) {
		if (info.modes[i].preferred) {
			preferred++;
		}
		for (j = i + 1u; j < info.mode_count; ++j) {
			uint32_t diff =
			    (info.modes[i].refresh_mhz > info.modes[j].refresh_mhz)
				? (info.modes[i].refresh_mhz - info.modes[j].refresh_mhz)
				: (info.modes[j].refresh_mhz - info.modes[i].refresh_mhz);
			bool dup = info.modes[i].width == info.modes[j].width &&
				   info.modes[i].height == info.modes[j].height && diff < 300u;

			CHECK(!dup);
		}
	}
	CHECK(preferred == 1u);
	CHECK(info.modes[0].preferred);
	/* The standard timing 1920x1080@60 merged into the DTD's mode, not a seventh mode. */
	CHECK(find_mode(&info, 1920u, 1080u, 60000u, DTV_EDID_SRC_STANDARD) < 0);

	/* The audio and the HDMI sink. */
	CHECK(info.hdmi_sink);
	CHECK(info.basic_audio);
	CHECK(info.audio_count == 1u);
	CHECK(info.audio[0].format_code == 1u);
	CHECK(info.audio[0].max_channels == 2u);
	CHECK(info.audio[0].sample_rates == (DTV_EDID_SR_32 | DTV_EDID_SR_44_1 | DTV_EDID_SR_48));
	CHECK(info.audio[0].bit_depths ==
	      (DTV_EDID_DEPTH_16 | DTV_EDID_DEPTH_20 | DTV_EDID_DEPTH_24));
}

static void test_parse_dvi_monitor(void)
{
	uint8_t edid[128];
	struct dtv_edid_info info;

	build_fixture_b(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.header_ok);
	CHECK(info.blocks == 1u);
	CHECK(info.checksum_ok[0]);
	CHECK(strcmp(info.manufacturer, "ABC") == 0);
	CHECK(info.product_code == 1u);
	CHECK(info.version == 1u && info.revision == 3u);
	CHECK(info.extension_count == 0u);
	CHECK(info.name_present);
	CHECK(strcmp(info.name, "DVI MONITOR") == 0);

	CHECK(info.dtd_count == 1u);
	CHECK(info.dtds[0].pclk_khz == 108000u);
	CHECK(info.dtds[0].h_active == 1280u && info.dtds[0].h_blank == 408u);
	CHECK(info.dtds[0].h_front == 48u && info.dtds[0].h_sync == 112u);
	CHECK(info.dtds[0].v_active == 1024u && info.dtds[0].v_blank == 42u);
	CHECK(info.dtds[0].v_front == 1u && info.dtds[0].v_sync == 3u);
	/* 108 MHz over 1688x1066 pixels is 60.019 Hz, to the millihertz. */
	CHECK(info.dtds[0].refresh_mhz == 60019u);
	CHECK(info.dtds[0].h_sync_positive && info.dtds[0].v_sync_positive);
	CHECK(info.dtds[0].preferred);

	/* The DTD's mode, then the established 1280x1024@75 the standard timing merged into. */
	CHECK(info.mode_count == 2u);
	CHECK(info.modes[0].width == 1280u && info.modes[0].height == 1024u);
	CHECK(info.modes[0].refresh_mhz == 60019u);
	CHECK(info.modes[0].src == DTV_EDID_SRC_DTD && info.modes[0].preferred);
	CHECK(info.modes[1].width == 1280u && info.modes[1].height == 1024u);
	CHECK(info.modes[1].refresh_mhz == 75000u);
	CHECK(info.modes[1].src == DTV_EDID_SRC_ESTABLISHED);
	CHECK(find_mode(&info, 1280u, 1024u, 75000u, DTV_EDID_SRC_STANDARD) < 0);

	/* A DVI sink: no HDMI VSDB, no extension, no audio. */
	CHECK(!info.hdmi_sink);
	CHECK(!info.basic_audio);
	CHECK(info.audio_count == 0u);

	/* A trailing partial block is ignored. */
	{
		struct dtv_edid_info info2;

		CHECK(dtv_edid_parse(edid, sizeof(edid) + 64u, &info2));
		CHECK(info2.blocks == 1u);
		CHECK(info2.mode_count == 2u);
	}
}

static void test_takes_lpcm48(void)
{
	uint8_t edid[256];
	struct dtv_edid_info info;

	/* The PiKVM-like HDMI monitor of fixture (a): basic audio and an LPCM 48 kHz
	 * descriptor. */
	build_fixture_a(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(dtv_edid_takes_lpcm48(&info));

	/* A DVI monitor without extension: no audio at all. */
	build_fixture_b(edid);
	CHECK(dtv_edid_parse(edid, 128u, &info));
	CHECK(!dtv_edid_takes_lpcm48(&info));

	/* An extension without audio: a video data block only, no basic audio bit. */
	build_audio_base(edid);
	edid[128] = 0x02u;
	edid[129] = 0x03u;
	edid[130] = 0u;	   /* no DTDs: the collection runs to byte 127 */
	edid[131] = 0u;	   /* no basic audio */
	edid[132] = 0x41u; /* video data block, 1 byte */
	edid[133] = 0x04u; /* VIC 4 */
	fix_checksum(edid + 128);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.blocks == 2u);
	CHECK(!info.basic_audio && info.audio_count == 0u);
	CHECK(!dtv_edid_takes_lpcm48(&info));

	/* Descriptors without 48 kHz: LPCM 2 channels at 32 and 44.1 kHz only. */
	build_audio_base(edid);
	edid[128] = 0x02u;
	edid[129] = 0x03u;
	edid[130] = 0u;
	edid[131] = 0u;
	edid[132] = 0x23u; /* audio data block, 3 bytes */
	put_sad(edid + 133, 1u, 2u, DTV_EDID_SR_32 | DTV_EDID_SR_44_1, 0x07u);
	fix_checksum(edid + 128);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.audio_count == 1u);
	CHECK(!dtv_edid_takes_lpcm48(&info));

	/* The basic audio bit alone, no descriptor: 2-channel LPCM at 48 kHz by definition. */
	build_audio_base(edid);
	edid[128] = 0x02u;
	edid[129] = 0x03u;
	edid[130] = 0u;
	edid[131] = 0x40u; /* basic audio */
	fix_checksum(edid + 128);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.basic_audio && info.audio_count == 0u);
	CHECK(dtv_edid_takes_lpcm48(&info));

	/* A non-LPCM descriptor carrying 48 kHz (format 2, AC-3) is not LPCM. */
	build_audio_base(edid);
	edid[128] = 0x02u;
	edid[129] = 0x03u;
	edid[130] = 0u;
	edid[131] = 0u;
	edid[132] = 0x23u;
	put_sad(edid + 133, 2u, 2u, DTV_EDID_SR_48, 0x00u);
	fix_checksum(edid + 128);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.audio_count == 1u && info.audio[0].format_code == 2u);
	CHECK(!dtv_edid_takes_lpcm48(&info));

	/* An LPCM descriptor with 48 kHz and no basic audio bit: true all the same. */
	build_audio_base(edid);
	edid[128] = 0x02u;
	edid[129] = 0x03u;
	edid[130] = 0u;
	edid[131] = 0u;
	edid[132] = 0x23u;
	put_sad(edid + 133, 1u, 2u, DTV_EDID_SR_48, 0x07u);
	fix_checksum(edid + 128);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(!info.basic_audio && info.audio_count == 1u);
	CHECK(dtv_edid_takes_lpcm48(&info));

	/* A refused EDID carries no audio, and NULL is refused. */
	build_fixture_b(edid);
	edid[20] ^= 0xffu;
	CHECK(!dtv_edid_parse(edid, 128u, &info));
	CHECK(!dtv_edid_takes_lpcm48(&info));
	CHECK(!dtv_edid_takes_lpcm48(NULL));
}

static void test_parse_refuses_a_bad_checksum(void)
{
	uint8_t edid[128];
	struct dtv_edid_info info;

	/* Fixture (c): the DVI block with one byte flipped after its checksum was fixed. */
	build_fixture_b(edid);
	edid[20] ^= 0xffu;
	CHECK(!dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.header_ok);
	CHECK(info.blocks == 1u);
	CHECK(!info.checksum_ok[0]);
	CHECK(info.mode_count == 0u);
	CHECK(info.dtd_count == 0u);
	CHECK(info.manufacturer[0] == '\0');

	/* Bad arguments and too-short buffers are refused too. */
	CHECK(!dtv_edid_parse(NULL, sizeof(edid), &info));
	CHECK(!dtv_edid_parse(edid, sizeof(edid), NULL));
	CHECK(!dtv_edid_parse(edid, 0u, &info));
	CHECK(!dtv_edid_parse(edid, 100u, &info));
}

static void test_parse_refuses_a_bad_header(void)
{
	uint8_t edid[128];
	struct dtv_edid_info info;

	build_fixture_b(edid);
	edid[0] = 0x01u; /* break the header, then make the checksum good again */
	fix_checksum(edid);
	CHECK(!dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(!info.header_ok);
	CHECK(info.checksum_ok[0]);
	CHECK(info.mode_count == 0u);
}

static void test_established_timings_bits(void)
{
	/* Every established timing bit of EDID 1.4, bytes 35-37, alone in its own block. */
	static const struct {
		uint8_t byte;
		uint8_t bit;
		uint16_t w, h;
		uint32_t refresh;
	} kBits[] = {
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
	size_t k;

	for (k = 0u; k < sizeof(kBits) / sizeof(kBits[0]); ++k) {
		uint8_t edid[128];
		struct dtv_edid_info info;

		memset(edid, 0, sizeof(edid));
		put_header(edid);
		put_mfg(edid, "TST");
		edid[18] = 1u;
		edid[19] = 4u;
		edid[kBits[k].byte] = kBits[k].bit;
		fix_checksum(edid);
		CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
		CHECK(info.mode_count == 1u);
		CHECK(info.modes[0].width == kBits[k].w);
		CHECK(info.modes[0].height == kBits[k].h);
		CHECK(info.modes[0].refresh_mhz == kBits[k].refresh);
		CHECK(info.modes[0].src == DTV_EDID_SRC_ESTABLISHED);
		CHECK(!info.modes[0].preferred);
	}
}

static void test_standard_timings_aspects(void)
{
	uint8_t edid[128];
	struct dtv_edid_info info;

	memset(edid, 0, sizeof(edid));
	put_header(edid);
	put_mfg(edid, "TST");
	edid[18] = 1u;
	edid[19] = 4u;
	edid[38] = 149u;
	edid[39] = 0x00u; /* 1440x900@60, 16:10 */
	edid[40] = 97u;
	edid[41] = 0x4fu; /* 1024x768@75, 4:3 */
	edid[42] = 129u;
	edid[43] = 0x80u; /* 1280x1024@60, 5:4 */
	edid[44] = 209u;
	edid[45] = 0xc0u; /* 1920x1080@60, 16:9 */
	edid[46] = 0x01u;
	edid[47] = 0x01u; /* unused */
	edid[48] = 0x00u;
	edid[49] = 0x00u; /* unused */
	edid[50] = 129u;
	edid[51] = 0xc0u; /* 1280x720@60, 16:9 */
	edid[52] = 69u;
	edid[53] = 0x4fu; /* 800x600@75, 4:3 */
	fix_checksum(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.mode_count == 6u);
	CHECK(find_mode(&info, 1440u, 900u, 60000u, DTV_EDID_SRC_STANDARD) >= 0);
	CHECK(find_mode(&info, 1024u, 768u, 75000u, DTV_EDID_SRC_STANDARD) >= 0);
	CHECK(find_mode(&info, 1280u, 1024u, 60000u, DTV_EDID_SRC_STANDARD) >= 0);
	CHECK(find_mode(&info, 1920u, 1080u, 60000u, DTV_EDID_SRC_STANDARD) >= 0);
	CHECK(find_mode(&info, 1280u, 720u, 60000u, DTV_EDID_SRC_STANDARD) >= 0);
	CHECK(find_mode(&info, 800u, 600u, 75000u, DTV_EDID_SRC_STANDARD) >= 0);
	/* The two unused entries made no mode: nothing of width 248 or 8. */
	CHECK(find_mode(&info, 248u, 155u, 60000u, DTV_EDID_SRC_STANDARD) < 0);
}

static void test_vic_table(void)
{
	uint16_t w = 0u, h = 0u;
	uint32_t r = 0u;
	uint32_t vic;

	/* The table covers at least the VICs 1-64, 93-107 and 117-118. */
	for (vic = 1u; vic <= 64u; ++vic) {
		CHECK(dtv_edid_vic((uint8_t)vic, &w, &h, &r));
	}
	for (vic = 93u; vic <= 107u; ++vic) {
		CHECK(dtv_edid_vic((uint8_t)vic, &w, &h, &r));
	}
	CHECK(dtv_edid_vic(117u, &w, &h, &r));
	CHECK(dtv_edid_vic(118u, &w, &h, &r));

	/* Spot values, each checked against the CTA-861 timing it names. */
	CHECK(dtv_edid_vic(1u, &w, &h, &r) && w == 640u && h == 480u && r == 59940u);
	CHECK(dtv_edid_vic(4u, &w, &h, &r) && w == 1280u && h == 720u && r == 60000u);
	CHECK(dtv_edid_vic(16u, &w, &h, &r) && w == 1920u && h == 1080u && r == 60000u);
	CHECK(dtv_edid_vic(17u, &w, &h, &r) && w == 720u && h == 576u && r == 50000u);
	CHECK(dtv_edid_vic(31u, &w, &h, &r) && w == 1920u && h == 1080u && r == 50000u);
	CHECK(dtv_edid_vic(32u, &w, &h, &r) && w == 1920u && h == 1080u && r == 24000u);
	CHECK(dtv_edid_vic(60u, &w, &h, &r) && w == 1280u && h == 720u && r == 24000u);
	CHECK(dtv_edid_vic(64u, &w, &h, &r) && w == 1920u && h == 1080u && r == 100000u);
	CHECK(dtv_edid_vic(93u, &w, &h, &r) && w == 3840u && h == 2160u && r == 24000u);
	CHECK(dtv_edid_vic(97u, &w, &h, &r) && w == 3840u && h == 2160u && r == 60000u);
	CHECK(dtv_edid_vic(102u, &w, &h, &r) && w == 4096u && h == 2160u && r == 60000u);
	CHECK(dtv_edid_vic(103u, &w, &h, &r) && w == 3840u && h == 2160u && r == 24000u);
	CHECK(dtv_edid_vic(107u, &w, &h, &r) && w == 3840u && h == 2160u && r == 60000u);
	CHECK(dtv_edid_vic(117u, &w, &h, &r) && w == 3840u && h == 2160u && r == 100000u);
	CHECK(dtv_edid_vic(118u, &w, &h, &r) && w == 3840u && h == 2160u && r == 120000u);

	/* VICs the table does not cover are refused; NULL outputs are allowed. */
	CHECK(!dtv_edid_vic(0u, &w, &h, &r));
	CHECK(!dtv_edid_vic(65u, &w, &h, &r));
	CHECK(!dtv_edid_vic(92u, &w, &h, &r));
	CHECK(!dtv_edid_vic(108u, &w, &h, &r));
	CHECK(!dtv_edid_vic(116u, &w, &h, &r));
	CHECK(!dtv_edid_vic(119u, &w, &h, &r));
	CHECK(!dtv_edid_vic(255u, &w, &h, &r));
	CHECK(dtv_edid_vic(16u, NULL, NULL, NULL));
}

static void test_mode_list_cap(void)
{
	uint8_t edid[256];
	struct dtv_edid_info info;

	build_cap_fixture(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	/* The list stops at its cap, and the first DTD's mode is still the preferred one. */
	CHECK(info.mode_count == DTV_EDID_MAX_MODES);
	CHECK(info.modes[0].preferred);
	CHECK(info.dtd_count == 4u);
}

static void test_read_blocks(void)
{
	uint8_t edid[256];
	uint8_t buf[1024];
	struct fake f;
	struct dtv_edid_info info;
	size_t len = 0u;
	int rc;

	build_fixture_a(edid);
	fake_init(&f, edid, 2u);
	rc = dtv_edid_read(&kOps, &f, buf, sizeof(buf), &len);
	CHECK(rc == DTV_EDID_OK);
	CHECK(len == 256u);
	CHECK(f.calls == 2u);
	CHECK(f.tags[0] == DTV_EDID_TAG_GET_EDID_BLOCK && f.tags[1] == DTV_EDID_TAG_GET_EDID_BLOCK);
	CHECK(f.bytes_asked[0] == DTV_EDID_BLOCK_VALUE_BYTES);
	CHECK(f.blocks_asked[0] == 0u && f.blocks_asked[1] == 1u);
	CHECK(f.request_tail_zero);
	CHECK(memcmp(buf, edid, 256u) == 0);
	/* What was read parses exactly like the fixture. */
	CHECK(dtv_edid_parse(buf, len, &info));
	CHECK(info.mode_count == 6u);
	CHECK(info.hdmi_sink);
}

static void test_read_caps_and_refuses(void)
{
	uint8_t edid[256];
	uint8_t many[6 * 128];
	uint8_t buf[1024];
	struct fake f;
	size_t len = 0u;
	uint32_t i;

	build_fixture_a(edid);

	/* A cap of one block reads only block 0, though the EDID announces an extension. */
	fake_init(&f, edid, 2u);
	len = 0u;
	CHECK(dtv_edid_read(&kOps, &f, buf, 128u, &len) == DTV_EDID_OK);
	CHECK(len == 128u);
	CHECK(f.calls == 1u);

	/* A cap of two blocks stops at two, though the EDID announces five. */
	memset(many, 0, sizeof(many));
	build_fixture_a(many); /* blocks 0 and 1 are fixture (a)'s */
	many[126] = 5u;	       /* ... but the base block now announces five extensions */
	fix_checksum(many);
	for (i = 2u; i < 6u; ++i) {
		many[i * 128u] = 0x02u; /* dummy extension blocks, content irrelevant here */
	}
	fake_init(&f, many, 6u);
	len = 0u;
	CHECK(dtv_edid_read(&kOps, &f, buf, 256u, &len) == DTV_EDID_OK);
	CHECK(len == 256u);
	CHECK(f.calls == 2u);
	CHECK(f.blocks_asked[0] == 0u && f.blocks_asked[1] == 1u);

	/* A large cap reads what the extension count announces, no more. */
	fake_init(&f, many, 6u);
	len = 0u;
	CHECK(dtv_edid_read(&kOps, &f, buf, sizeof(buf), &len) == DTV_EDID_OK);
	CHECK(len == 6u * 128u);
	CHECK(f.calls == 6u);

	/* No extension announced: one call. */
	{
		uint8_t b[128];

		build_fixture_b(b);
		fake_init(&f, b, 1u);
		len = 0u;
		CHECK(dtv_edid_read(&kOps, &f, buf, sizeof(buf), &len) == DTV_EDID_OK);
		CHECK(len == 128u);
		CHECK(f.calls == 1u);
	}

	/* Bad arguments are refused without a call. */
	fake_init(&f, edid, 2u);
	len = 99u;
	CHECK(dtv_edid_read(&kOps, &f, buf, 64u, &len) == DTV_EDID_EINVAL);
	CHECK(len == 0u);
	CHECK(dtv_edid_read(&kOps, &f, NULL, sizeof(buf), &len) == DTV_EDID_EINVAL);
	CHECK(dtv_edid_read(&kOps, &f, buf, sizeof(buf), NULL) == DTV_EDID_EINVAL);
	CHECK(dtv_edid_read(NULL, &f, buf, sizeof(buf), &len) == DTV_EDID_EINVAL);
	CHECK(f.calls == 0u);
}

static void test_read_stops_on_a_firmware_error(void)
{
	uint8_t edid[256];
	uint8_t buf[1024];
	struct fake f;
	size_t len = 0u;
	int rc;

	build_fixture_a(edid);

	/* Fixture (d): the firmware answers block 1 with a nonzero status. */
	fake_init(&f, edid, 2u);
	f.status[1] = 7u;
	len = 0u;
	rc = dtv_edid_read(&kOps, &f, buf, sizeof(buf), &len);
	CHECK(rc == DTV_EDID_EIO);
	CHECK(len == 128u); /* block 0 was kept */
	CHECK(f.calls == 2u);
	CHECK(memcmp(buf, edid, 128u) == 0);
	CHECK(count_log(&f, "DtvEdid: block 1: the firmware status is 7") == 1u);

	/* The call itself refused, on block 0: nothing read, one line said. */
	fake_init(&f, edid, 2u);
	f.rc[0] = -60;
	len = 0u;
	rc = dtv_edid_read(&kOps, &f, buf, sizeof(buf), &len);
	CHECK(rc == -60);
	CHECK(len == 0u);
	CHECK(f.calls == 1u);
	CHECK(count_log(&f, "DtvEdid: block 0: the firmware call failed: -60") == 1u);

	/* A nonzero status on block 0 refuses the whole read. */
	fake_init(&f, edid, 2u);
	f.status[0] = 3u;
	len = 0u;
	rc = dtv_edid_read(&kOps, &f, buf, sizeof(buf), &len);
	CHECK(rc == DTV_EDID_EIO);
	CHECK(len == 0u);
	CHECK(f.calls == 1u);
	CHECK(count_log(&f, "DtvEdid: block 0: the firmware status is 3") == 1u);
}

static void test_display_count_and_settings(void)
{
	uint8_t edid[128];
	struct fake f;
	struct dtv_edid_display d;
	uint32_t count = 0u;

	build_fixture_b(edid);
	fake_init(&f, edid, 1u);
	f.displays = 2u;
	f.settings[0].width = 1920u;
	f.settings[0].height = 1080u;
	f.settings[0].depth = 32u;
	f.settings[0].pitch = 7680u;
	f.settings[0].virtual_width = 1920u;
	f.settings[0].virtual_height = 1080u;
	f.settings[1].width = 1280u;
	f.settings[1].height = 1024u;
	f.settings[1].depth = 32u;
	f.settings[1].pitch = 5120u;
	f.settings[1].virtual_width = 1280u;
	f.settings[1].virtual_height = 1024u;

	CHECK(dtv_edid_display_count(&kOps, &f, &count) == DTV_EDID_OK);
	CHECK(count == 2u);
	CHECK(f.calls == 1u);
	CHECK(f.tags[0] == DTV_EDID_TAG_GET_NUM_DISPLAYS);
	CHECK(f.bytes_asked[0] == 4u);
	CHECK(f.request_tail_zero);

	memset(&d, 0, sizeof(d));
	CHECK(dtv_edid_display_settings(&kOps, &f, 0u, &d) == DTV_EDID_OK);
	CHECK(d.width == 1920u && d.height == 1080u && d.depth == 32u && d.pitch == 7680u);
	CHECK(d.virtual_width == 1920u && d.virtual_height == 1080u);
	CHECK(f.settings_index_asked == 0u);
	CHECK(f.bytes_asked[1] == DTV_EDID_DISPLAY_VALUE_BYTES);
	CHECK(f.request_tail_zero);

	memset(&d, 0, sizeof(d));
	CHECK(dtv_edid_display_settings(&kOps, &f, 1u, &d) == DTV_EDID_OK);
	CHECK(d.width == 1280u && d.height == 1024u && d.pitch == 5120u);
	CHECK(f.settings_index_asked == 1u);

	/* An answer that echoes the wrong index is refused. */
	f.settings_echo_bad = true;
	CHECK(dtv_edid_display_settings(&kOps, &f, 0u, &d) == DTV_EDID_EIO);
	f.settings_echo_bad = false;

	/* The call's own errors pass through. */
	f.displays_rc = -19;
	CHECK(dtv_edid_display_count(&kOps, &f, &count) == -19);
	f.displays_rc = 0;
	f.settings_rc[0] = -5;
	CHECK(dtv_edid_display_settings(&kOps, &f, 0u, &d) == -5);
	f.settings_rc[0] = 0;

	/* Bad arguments are refused without a call. */
	{
		uint32_t calls = f.calls;

		CHECK(dtv_edid_display_count(&kOps, &f, NULL) == DTV_EDID_EINVAL);
		CHECK(dtv_edid_display_count(NULL, &f, &count) == DTV_EDID_EINVAL);
		CHECK(dtv_edid_display_settings(&kOps, &f, 0u, NULL) == DTV_EDID_EINVAL);
		CHECK(dtv_edid_display_settings(NULL, &f, 0u, &d) == DTV_EDID_EINVAL);
		CHECK(f.calls == calls);
	}
}

static void test_identity_and_text_descriptors(void)
{
	uint8_t edid[128];
	struct dtv_edid_info info;
	/* Real-looking Dell Display P3 monitor: DEL (0x10AC), product 0xD0F5, serial 0x31323334,
	 * week 22 of 2024 (byte 17 = 34), 60 x 34 cm, sRGB default off, Display P3 primaries. */
	static const uint8_t kP3[10] = {0x0fu, 0x91u, 0xaeu, 0x52u, 0x43u,
					0xb0u, 0x26u, 0x0fu, 0x50u, 0x54u};
	static const uint8_t kFullName[13] = {'D', 'E', 'L', 'L', ' ', 'U', '2',
					      '7', '2', '3', 'Q', 'E', '1'};
	static const uint8_t kSerial[13] = {'S', 'N', ' ',   '0', '0', '4', '2',
					    ' ', ' ', 0x0au, 'X', 'Y', 'Z'};
	static const uint8_t kSecondSerial[13] = {'I', 'G', 'N', 'O', 'R', 'E', 0x0au,
						  ' ', ' ', ' ', ' ', ' ', ' '};

	memset(edid, 0, sizeof(edid));
	put_header(edid);
	put_mfg(edid, "DEL");
	put16(edid + 10, 0xd0f5u);
	put32(edid + 12, 0x31323334u);
	edid[16] = 22u;
	edid[17] = 34u; /* 1990 + 34 = 2024 */
	edid[18] = 1u;
	edid[19] = 4u;
	edid[21] = 60u;
	edid[22] = 34u;
	edid[24] = 0x02u; /* preferred timing, sRGB default bit (0x04) clear */
	memcpy(edid + 25, kP3, sizeof(kP3));
	put_dtd(edid + 54, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, 0x1eu);
	put_desc_raw(edid + 72, 0xfcu, kFullName); /* 13 chars, no 0x0A */
	put_desc_raw(edid + 90, 0xffu, kSerial);
	put_desc_raw(edid + 108, 0xffu, kSecondSerial); /* second 0xFF must be ignored */
	fix_checksum(edid);

	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.maker_id == 0x10acu);
	CHECK(strcmp(info.manufacturer, "DEL") == 0);
	CHECK(info.product_code == 0xd0f5u);
	CHECK(info.serial_number == 0x31323334u);
	CHECK(info.week_of_manufacture == 22u);
	CHECK(info.year_of_manufacture == 2024u);
	CHECK(info.width_cm == 60u && info.height_cm == 34u);
	CHECK(!info.srgb_default);
	CHECK(info.name_present && strcmp(info.name, "DELL U2723QE1") == 0);
	CHECK(info.serial_text_present && strcmp(info.serial_text, "SN 0042") == 0);
	CHECK(info.chromaticity_ok);
	/* Verify 10-bit low bits in bytes 25-26 were merged into 16.16 fixed point. */
	CHECK(info.red_x == (696u << 6) && info.red_y == (328u << 6));
	CHECK(info.green_x == (271u << 6) && info.green_y == (707u << 6));
	CHECK(info.blue_x == (154u << 6) && info.blue_y == (61u << 6));
	CHECK(info.white_x == (320u << 6) && info.white_y == (337u << 6));

	/* Byte 24 bit 2 sets srgb_default; zero serial, product and missing size parse cleanly. */
	edid[24] = 0x06u;
	put16(edid + 10, 0u);
	put32(edid + 12, 0u);
	edid[21] = 0u;
	edid[22] = 0u;
	fix_checksum(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.srgb_default);
	CHECK(info.product_code == 0u && info.serial_number == 0u);
	CHECK(info.width_cm == 0u && info.height_cm == 0u);

	/* Non-printable bytes are stripped; a descriptor with only non-printable/spaces is
	 * absent. */
	{
		static const uint8_t kDirtyName[13] = {'L',   'G', 0x01u, ' ', 'U', 0x7fu, 'L',
						       0x80u, 'T', 0xffu, ' ', ' ', 0x0au};
		static const uint8_t kJunkOnly[13] = {0x01u, 0x1fu, 0x7fu, 0x80u, 0xffu, ' ', ' ',
						      0x0au, 'A',   'B',   'C',	  'D',	 'E'};
		static const uint8_t kTrailingSpaces[13] = {'A', 'B', 'C', ' ', ' ', ' ', ' ',
							    ' ', ' ', ' ', ' ', ' ', ' '};

		put_desc_raw(edid + 72, 0xfcu, kDirtyName);
		put_desc_raw(edid + 90, 0xffu, kJunkOnly);
		put_desc_raw(edid + 108, 0xffu, kTrailingSpaces);
		fix_checksum(edid);
		CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
		CHECK(info.name_present && strcmp(info.name, "LG ULT") == 0);
		/* First 0xFF yielded nothing, so the second 0xFF (no 0x0A, trailing spaces)
		 * wins. */
		CHECK(info.serial_text_present && strcmp(info.serial_text, "ABC") == 0);

		/* Only non-printable bytes in 0xFC leaves name_present false. */
		put_desc_raw(edid + 72, 0xfcu, kJunkOnly);
		put_desc_raw(edid + 90, 0xffu, kJunkOnly);
		put_desc_raw(edid + 108, 0x10u, kJunkOnly);
		fix_checksum(edid);
		CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
		CHECK(!info.name_present && info.name[0] == '\0');
		CHECK(!info.serial_text_present && info.serial_text[0] == '\0');
	}
}

static void test_chromaticity_usability(void)
{
	uint8_t base[128];
	uint8_t edid[128];
	struct dtv_edid_info info;
	uint32_t i;

	memset(base, 0, sizeof(base));
	put_header(base);
	put_mfg(base, "GSM");
	base[18] = 1u;
	base[19] = 4u;
	/* Valid sRGB 10-bit coordinates: R(655,338) G(307,614) B(154,61) W(320,337). */
	put_chroma10(base, 655u, 338u, 307u, 614u, 154u, 61u, 320u, 337u);
	fix_checksum(base);
	CHECK(dtv_edid_parse(base, sizeof(base), &info));
	CHECK(info.chromaticity_ok);

	/* Each of the 8 coordinates zeroed in turn -> unusable. */
	for (i = 0u; i < 8u; ++i) {
		uint16_t c[8] = {655u, 338u, 307u, 614u, 154u, 61u, 320u, 337u};

		memcpy(edid, base, sizeof(edid));
		c[i] = 0u;
		put_chroma10(edid, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
		fix_checksum(edid);
		CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
		CHECK(!info.chromaticity_ok);
	}

	/* x + y > 1.0 (sum > 1024 in 10-bit) for each point -> unusable. */
	{
		uint16_t bad[4][8] = {
		    {700u, 325u, 307u, 614u, 154u, 61u, 320u, 337u},
		    {655u, 338u, 450u, 575u, 154u, 61u, 320u, 337u},
		    {655u, 338u, 307u, 614u, 520u, 505u, 320u, 337u},
		    {655u, 338u, 307u, 614u, 154u, 61u, 600u, 425u},
		};
		for (i = 0u; i < 4u; ++i) {
			memcpy(edid, base, sizeof(edid));
			put_chroma10(edid, bad[i][0], bad[i][1], bad[i][2], bad[i][3], bad[i][4],
				     bad[i][5], bad[i][6], bad[i][7]);
			fix_checksum(edid);
			CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
			CHECK(!info.chromaticity_ok);
		}
	}

	/* Primaries on one line (collinear: (0.1,0.1), (0.3,0.3), (0.5,0.5)) -> unusable. */
	memcpy(edid, base, sizeof(edid));
	put_chroma10(edid, 512u, 512u, 307u, 307u, 102u, 102u, 307u, 307u);
	fix_checksum(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(!info.chromaticity_ok);

	/* Nearly collinear (area below bound: height 1/1024 over span 410/1024) -> unusable. */
	memcpy(edid, base, sizeof(edid));
	put_chroma10(edid, 512u, 512u, 307u, 308u, 102u, 102u, 307u, 307u);
	fix_checksum(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(!info.chromaticity_ok);

	/* White point outside the triangle (past each of the 3 edges) -> unusable. */
	{
		uint16_t outside[4][2] = {
		    {600u, 400u}, /* past R-G edge */
		    {100u, 400u}, /* past G-B edge */
		    {400u, 100u}, /* past B-R edge */
		    {481u, 476u}, /* midpoint of R(655,338)-G(307,614), on edge */
		};
		for (i = 0u; i < 4u; ++i) {
			memcpy(edid, base, sizeof(edid));
			put_chroma10(edid, 655u, 338u, 307u, 614u, 154u, 61u, outside[i][0],
				     outside[i][1]);
			fix_checksum(edid);
			CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
			CHECK(!info.chromaticity_ok);
		}
	}

	/* Boundary x + y == 1.0 (e.g. red 680 + 344 = 1024) is still valid when W is inside. */
	memcpy(edid, base, sizeof(edid));
	put_chroma10(edid, 680u, 344u, 307u, 614u, 154u, 61u, 320u, 337u);
	fix_checksum(edid);
	CHECK(dtv_edid_parse(edid, sizeof(edid), &info));
	CHECK(info.chromaticity_ok);
}

int main(void)
{
	test_parse_hdmi_monitor();
	test_parse_dvi_monitor();
	test_takes_lpcm48();
	test_parse_refuses_a_bad_checksum();
	test_parse_refuses_a_bad_header();
	test_established_timings_bits();
	test_standard_timings_aspects();
	test_vic_table();
	test_mode_list_cap();
	test_read_blocks();
	test_read_caps_and_refuses();
	test_read_stops_on_a_firmware_error();
	test_display_count_and_settings();
	test_identity_and_text_descriptors();
	test_chromaticity_usability();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
