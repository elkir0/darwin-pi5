/*
 * dtv_hdmirange.h: the levels sent over HDMI, 0 to 255 or 16 to 235.  Pure C with no kernel
 * header, built in the kext (DtvHdmiRange.cpp) and on the host (tests/dtv_hdmirange_host.c).
 *
 * What a pixel of RGB means is told by the AVI InfoFrame: its bits Q say limited (16 to 235) or
 * full, and when they say nothing, the video format does: limited for every format of CTA-861
 * but 640x480.  The Pi 5's firmware leaves 1920x1080 at 60 Hz (VIC 16) with Q = 0 and the
 * block's colour matrix off, so it sends 0 to 255 to a display that takes 16 for black and 235
 * for white: the dark and the light ends are lost (m27-hw-176: 97 seen as 94, 138 as 145, and
 * every grey above 235 as white).  The matrix below brings the frame to what the packet says; the
 * packet is not touched.
 *
 * The registers and the matrix are Linux's (drivers/gpu/drm/vc4/vc4_hdmi.c, vc5_hdmi_set_csc and
 * vc5_hdmi_csc_full_rgb_to_rgb; facts, not code).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_HDMIRANGE_H
#define DTV_HDMIRANGE_H

#include <stdbool.h>
#include <stdint.h>

/* From the start of the two HDMI blocks, 0x10_7c700000. */
#define DTV_HDMI_BLOCKS 0x7c700000u
#define DTV_HDMI_BLOCKS_LEN 0xc000u
#define DTV_HDMI_PORT_STRIDE 0x5000u /* HDMI1's registers after HDMI0's */
#define DTV_HDMI_CSC 0x100u	     /* CSC_CTL, then six words of matrix; HDMI1's is 0x80 further */
#define DTV_HDMI_CSC_STRIDE 0x80u
#define DTV_HDMI_CSC_CHANNEL 0x2cu
#define DTV_HDMI_XBAR 0x10f4u	/* which channel goes out where, a digit each, for two pixels */
#define DTV_HDMI_XBAR_STRAIGHT 0x543210u /* each to its own: the firmware's */
#define DTV_HDMI_RAM_CONFIG 0x14c4u /* bit 16: the packets are sent; bit n: packet n is */
#define DTV_HDMI_AVI_PACKET 0x3848u /* packet 2 of 0x24 bytes: words of 3 and 4 bytes in turn */

#define DTV_HDMI_CSC_ENABLE (1u << 2)
#define DTV_HDMI_CSC_ON 0x7u /* enabled, a matrix of ours */

struct dtv_hdmirange_ops {
	uint32_t (*rd32)(void *ctx, uint32_t off); /* from DTV_HDMI_BLOCKS */
	void (*wr32)(void *ctx, uint32_t off, uint32_t val);
};

enum dtv_hdmirange {
	DTV_HDMIRANGE_NONE = 0, /* no packet: a port with nothing on it, or a DVI display */
	DTV_HDMIRANGE_ODD,	/* a packet that is not a sound one of RGB: nothing is done */
	DTV_HDMIRANGE_FULL,	/* the display takes 0 to 255 */
	DTV_HDMIRANGE_LIMITED,	/* the display takes 16 to 235 */
};

struct dtv_hdmirange_said {
	enum dtv_hdmirange range;
	uint32_t vic;	/* the video format of CTA-861, 0: another one */
	uint32_t q;	/* what the packet says of the range: 0 nothing, 1 limited, 2 full */
	uint32_t ctl;	/* the matrix's control word, before */
	uint32_t xbar;	/* the crossbar after the matrix */
	bool corrected; /* the matrix was off and is on now */
};

/* What the display of a port takes, by the packet it is sent. */
static inline void dtv_hdmirange_read(struct dtv_hdmirange_said *said,
				      const struct dtv_hdmirange_ops *ops, void *ctx, uint32_t port)
{
	uint32_t base = port * DTV_HDMI_PORT_STRIDE;
	uint32_t config = ops->rd32(ctx, base + DTV_HDMI_RAM_CONFIG);
	uint8_t b[21]; /* 3 of header, the checksum, 13 of data: three pairs of words hold them */
	uint32_t sum = 0;

	said->range = DTV_HDMIRANGE_NONE;
	said->vic = said->q = 0;
	said->ctl = ops->rd32(ctx, DTV_HDMI_CSC + port * DTV_HDMI_CSC_STRIDE);
	said->xbar = ops->rd32(ctx, base + DTV_HDMI_XBAR);
	said->corrected = false;
	if (config == 0xffffffffu || (config & (1u << 16)) == 0 || (config & (1u << 2)) == 0) {
		return;
	}
	for (uint32_t pair = 0; pair < 3u; pair++) {
		uint32_t at = base + DTV_HDMI_AVI_PACKET + pair * 8u;
		uint32_t three = ops->rd32(ctx, at), four = ops->rd32(ctx, at + 4u);

		for (uint32_t i = 0; i < 3u; i++) {
			b[pair * 7u + i] = (uint8_t)(three >> (8u * i));
		}
		for (uint32_t i = 0; i < 4u; i++) {
			b[pair * 7u + 3u + i] = (uint8_t)(four >> (8u * i));
		}
	}
	said->range = DTV_HDMIRANGE_ODD;
	if (b[0] != 0x82u || b[1] < 2u || b[2] != 13u) {
		return;
	}
	for (uint32_t i = 0; i < 17u; i++) {
		sum += b[i];
	}
	if ((sum & 0xffu) != 0 || (b[4] >> 5) != 0) {
		return; /* a wrong checksum, or pixels that are not RGB */
	}
	said->q = (b[6] >> 2) & 3u;
	said->vic = b[7];
	if (said->q == 3u) {
		return; /* reserved */
	}
	said->range = said->q == 1u || (said->q == 0 && said->vic > 1u) ? DTV_HDMIRANGE_LIMITED
									: DTV_HDMIRANGE_FULL;
}

/* The matrix from 0..255 to 16..235, when the display asks for it and nobody set one, nor another
 * order of the channels. */
static inline void dtv_hdmirange_correct(struct dtv_hdmirange_said *said,
					 const struct dtv_hdmirange_ops *ops, void *ctx,
					 uint32_t port)
{
	/* Rows of {R, G, B, 1}, the first cell in the low half; 0x2000 is one, 0x0400 is 16.
	 * The rows give blue, red, green: the way through the matrix turns the channels by one
	 * (m27-hw-177 had blue on green, red on blue), which Linux and Pectin undo in the
	 * crossbar (0x354021).  The firmware's crossbar is left as it is. */
	static const uint32_t words[6] = {0x00000000u, 0x04001b80u, 0x00001b80u,
					  0x04000000u, 0x1b800000u, 0x04000000u};
	uint32_t csc = DTV_HDMI_CSC + port * DTV_HDMI_CSC_STRIDE;

	dtv_hdmirange_read(said, ops, ctx, port);
	if (said->range != DTV_HDMIRANGE_LIMITED || (said->ctl & DTV_HDMI_CSC_ENABLE) != 0 ||
	    said->xbar != DTV_HDMI_XBAR_STRAIGHT) {
		return;
	}
	for (uint32_t i = 0; i < 6u; i++) {
		ops->wr32(ctx, csc + 4u + 4u * i, words[i]);
	}
	ops->wr32(ctx, csc + DTV_HDMI_CSC_CHANNEL, 0);
	ops->wr32(ctx, csc, DTV_HDMI_CSC_ON);
	said->corrected = true;
}

#endif /* DTV_HDMIRANGE_H */
