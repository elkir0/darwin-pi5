/*
 * dtv_edid.h: the monitor's EDID, in darwin-pi5: the core of DtvEdid (see dtv_edid.c for the
 * sources and what is ported, and kexts/README.md for how a driver is made here).
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvEdid.cpp)
 * and on the host over a fake firmware (tests/dtv_edid_host.c).  It allocates nothing of its
 * own, has no floating point, no recursion and no VLA, and keeps its state in structs the
 * caller owns.  What is done with the parsed modes is the shell's work, not this core's.
 */

#ifndef DTV_EDID_H
#define DTV_EDID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* One EDID block, and the most blocks the reader and the parser keep. */
#define DTV_EDID_BLOCK_BYTES 128u
#define DTV_EDID_MAX_BLOCKS 8u

/* The lists are capped: the caller's struct carries them, there is no heap. */
#define DTV_EDID_MAX_MODES 48u
#define DTV_EDID_MAX_DTDS 48u
#define DTV_EDID_MAX_AUDIO 12u
#define DTV_EDID_NAME_CHARS 13u

/*
 * The firmware property tags (M/ vc_mailbox.cpp: get_edid_block, query_display_count,
 * get_display_settings; the values are the Raspberry Pi firmware's, as Linux's
 * include/soc/bcm2835/raspberrypi-firmware.h names them).
 */
#define DTV_EDID_TAG_GET_EDID_BLOCK 0x00030020u
#define DTV_EDID_TAG_GET_NUM_DISPLAYS 0x00040013u
#define DTV_EDID_TAG_GET_DISPLAY_SETTINGS 0x00040014u

/* The GET_EDID_BLOCK value: u32 block number, u32 status, 128 bytes of EDID (M/). */
#define DTV_EDID_BLOCK_VALUE_BYTES 136u

/* The GET_DISPLAY_SETTINGS value buffer (M/: 64 bytes, as Linux uses too). */
#define DTV_EDID_DISPLAY_VALUE_BYTES 64u

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_EDID_OK 0
#define DTV_EDID_EINVAL (-22)
#define DTV_EDID_EIO (-5)

/* Where a mode of the list comes from. */
enum dtv_edid_src {
	DTV_EDID_SRC_DTD = 0,	      /* a detailed timing descriptor */
	DTV_EDID_SRC_ESTABLISHED = 1, /* the established timings, bytes 35-37 */
	DTV_EDID_SRC_STANDARD = 2,    /* the standard timings, bytes 38-53 */
	DTV_EDID_SRC_VIC = 3,	      /* a CTA-861 video data block VIC */
};

/* The sample-rate bits of a short audio descriptor's second byte (CTA-861). */
#define DTV_EDID_SR_32 (1u << 0)    /* 32 kHz */
#define DTV_EDID_SR_44_1 (1u << 1)  /* 44.1 kHz */
#define DTV_EDID_SR_48 (1u << 2)    /* 48 kHz */
#define DTV_EDID_SR_88_2 (1u << 3)  /* 88.2 kHz */
#define DTV_EDID_SR_96 (1u << 4)    /* 96 kHz */
#define DTV_EDID_SR_176_4 (1u << 5) /* 176.4 kHz */
#define DTV_EDID_SR_192 (1u << 6)   /* 192 kHz */

/* The bit-depth bits of an LPCM short audio descriptor's third byte (CTA-861). */
#define DTV_EDID_DEPTH_16 (1u << 0)
#define DTV_EDID_DEPTH_20 (1u << 1)
#define DTV_EDID_DEPTH_24 (1u << 2)

/* One detailed timing descriptor, as the EDID encodes it. */
struct dtv_edid_dtd {
	uint32_t pclk_khz; /* the pixel clock, in kHz */
	uint16_t h_active;
	uint16_t h_blank;
	uint16_t h_front; /* the horizontal front porch */
	uint16_t h_sync;  /* the horizontal sync width */
	uint16_t v_active;
	uint16_t v_blank;
	uint16_t v_front;     /* the vertical front porch */
	uint16_t v_sync;      /* the vertical sync width */
	uint32_t refresh_mhz; /* pclk / ((h_active + h_blank) * (v_active + v_blank)), in mHz */
	bool h_sync_positive;
	bool v_sync_positive;
	bool interlaced;
	bool preferred; /* the first DTD of the base block */
};

/* One mode of the de-duplicated list. */
struct dtv_edid_mode {
	uint16_t width;
	uint16_t height;
	uint32_t refresh_mhz;
	uint8_t src; /* enum dtv_edid_src */
	bool preferred;
	bool native; /* the CTA-861 native bit, on a VIC mode */
};

/* One short audio descriptor of a CTA-861 audio data block. */
struct dtv_edid_audio {
	uint8_t format_code; /* the CTA-861 audio format code (1 is LPCM) */
	uint8_t max_channels;
	uint8_t sample_rates; /* DTV_EDID_SR_* bits */
	uint8_t bit_depths;   /* DTV_EDID_DEPTH_* bits, meaningful for LPCM */
};

/* The firmware's view of one display (M/ display_edid.hpp: DisplaySettings). */
struct dtv_edid_display {
	uint32_t width;
	uint32_t height;
	uint32_t depth;
	uint32_t pitch;
	uint32_t virtual_width;
	uint32_t virtual_height;
};

/* Everything the parser gives, in a struct the caller owns. */
struct dtv_edid_info {
	bool header_ok; /* the base block's 8-byte header */
	uint8_t blocks; /* the blocks present in the buffer, at most DTV_EDID_MAX_BLOCKS */
	bool checksum_ok[DTV_EDID_MAX_BLOCKS];
	uint16_t maker_id;    /* bytes 8-9, big-endian (macOS LegacyManufacturerID) */
	char manufacturer[4]; /* the three letters, NUL-terminated */
	uint16_t product_code;
	uint32_t serial_number; /* bytes 12-15, little-endian */
	uint8_t week_of_manufacture;
	uint16_t year_of_manufacture; /* byte 17 + 1990 */
	uint8_t version;
	uint8_t revision;
	uint8_t width_cm;  /* byte 21; 0 = unknown */
	uint8_t height_cm; /* byte 22; 0 = unknown */
	bool srgb_default; /* byte 24, bit 2: sRGB is the default colour space */
	uint32_t red_x;	   /* CIE 1931 chromaticity (bytes 25-34), 16.16 fixed point */
	uint32_t red_y;
	uint32_t green_x;
	uint32_t green_y;
	uint32_t blue_x;
	uint32_t blue_y;
	uint32_t white_x;
	uint32_t white_y;
	bool chromaticity_ok;	 /* primaries and white point are usable */
	uint8_t extension_count; /* byte 126 of the base block, as it says */
	char name[DTV_EDID_NAME_CHARS + 1u];
	bool name_present;
	char serial_text[DTV_EDID_NAME_CHARS + 1u];
	bool serial_text_present;
	struct dtv_edid_dtd dtds[DTV_EDID_MAX_DTDS];
	uint32_t dtd_count;
	struct dtv_edid_mode modes[DTV_EDID_MAX_MODES];
	uint32_t mode_count;
	bool hdmi_sink;	  /* an HDMI vendor-specific data block (OUI 0x000C03) was seen */
	bool basic_audio; /* the CTA-861 basic audio bit (byte 3, bit 6) of an extension */
	struct dtv_edid_audio audio[DTV_EDID_MAX_AUDIO];
	uint32_t audio_count;
};

/*
 * What the core needs of the board.  None of them is called from a hard interrupt.
 */
struct dtv_edid_ops {
	/*
	 * One property call of the firmware (DtvPlatform.h): `value` holds the request's `bytes`
	 * and receives the answer; the message around the value is the kernel's.  Serialized and
	 * bounded by the kernel (half a second at most).  Answers 0 or an errno value.
	 */
	int (*fw_property)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/*
 * Read the EDID through the firmware into `buf` (at most `cap` bytes): block 0, then the
 * extension blocks byte 126 of block 0 announces, capped by `cap`.  Each block is one
 * GET_EDID_BLOCK call whose value is the u32 block number and 132 bytes of room; the answer
 * is the u32 block number, the u32 status (0 is ok) and the 128 bytes of the block (M/
 * vc_mailbox.cpp: get_edid_block).  On success, DTV_EDID_OK and `*len` the bytes read.  On a
 * failure the read stops, one line is logged, `*len` holds the bytes read so far and the
 * error is returned: the call's errno, or DTV_EDID_EIO when the firmware's status word is
 * not 0.  DTV_EDID_EINVAL for bad arguments, without a call.
 */
int dtv_edid_read(const struct dtv_edid_ops *ops, void *ctx, uint8_t *buf, size_t cap, size_t *len);

/* The firmware's display count (M/ vc_mailbox.cpp: query_display_count). */
int dtv_edid_display_count(const struct dtv_edid_ops *ops, void *ctx, uint32_t *count);

/*
 * The firmware's settings of display `index` (M/ vc_mailbox.cpp: get_display_settings): the
 * value's first word selects the display, the answer echoes it and carries width, height,
 * depth, pitch and the virtual size.  DTV_EDID_EIO when the echo does not match.
 */
int dtv_edid_display_settings(const struct dtv_edid_ops *ops, void *ctx, uint32_t index,
			      struct dtv_edid_display *out);

/*
 * Parse `len` bytes of EDID (whole 128-byte blocks; a trailing partial block is ignored)
 * into `out`.  True when the base block is there with a good header and a good checksum;
 * false when it is refused, `out` then carrying only the header and checksum results.  A
 * extension block with a bad checksum is recorded in checksum_ok[] and not parsed.  The
 * first non-interlaced DTD of the base block is the preferred mode; interlaced DTDs are
 * recorded in dtds[] but make no mode, as Malum's list does not take them.
 */
bool dtv_edid_parse(const uint8_t *buf, size_t len, struct dtv_edid_info *out);

/*
 * True when the sink takes 2-channel LPCM at 48 kHz: the CTA-861 basic audio bit, or a short
 * audio descriptor of format 1 (LPCM) whose rate mask carries 48 kHz (DTV_EDID_SR_48).  What
 * DtvEdid publishes as DtvEDIDAudio and the audio plug-ins read to choose the output device.
 */
bool dtv_edid_takes_lpcm48(const struct dtv_edid_info *info);

/*
 * The CTA-861 VIC table: true with the width, height and refresh (mHz) of `vic`, false for
 * a VIC the table does not cover.
 */
bool dtv_edid_vic(uint8_t vic, uint16_t *width, uint16_t *height, uint32_t *refresh_mhz);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_EDID_H */
