/*
 * dtv_hdmirange_host.c: the rules of kexts/DtvGraphics/dtv_hdmirange.h over false registers.
 *
 * SPDX-License-Identifier: MIT
 */
#include "dtv_hdmirange.h"

#include <stdio.h>
#include <string.h>

static uint32_t regs[DTV_HDMI_BLOCKS_LEN / 4];
static uint32_t wrote[32], writes; /* the offsets, in order */
static unsigned checks, failed;

static uint32_t rd32(void *ctx, uint32_t off)
{
	(void)ctx;
	return regs[off / 4];
}

static void wr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	regs[off / 4] = val;
	wrote[writes++ % 32] = off;
}

static const struct dtv_hdmirange_ops ops = {rd32, wr32};

static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failed++;
		printf("FAIL: %s\n", what);
	}
}

/* A port as the firmware leaves it, with an AVI packet of our choice and a right checksum. */
static void firmware(uint32_t port, uint32_t pixels, uint32_t q, uint32_t vic)
{
	uint8_t b[21] = {0x82, 2, 13, 0, (uint8_t)(0x10 | pixels << 5), 0xa8, (uint8_t)(0x80 | q << 2),
			 (uint8_t)vic};
	uint32_t base = port * 0x5000, sum = 0;

	memset(regs, 0, sizeof(regs));
	writes = 0;
	for (int i = 0; i < 17; i++) {
		sum += b[i];
	}
	b[16] = 0x5a; /* (the last one the checksum counts) */
	b[3] = (uint8_t)-(sum + b[16]);
	for (int pair = 0; pair < 3; pair++) {
		const uint8_t *p = b + 7 * pair;

		regs[(base + 0x3848 + 8 * pair) / 4] = p[0] | p[1] << 8 | (uint32_t)p[2] << 16;
		regs[(base + 0x384c + 8 * pair) / 4] =
			p[3] | p[4] << 8 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 24;
	}
	regs[(base + 0x14c4) / 4] = 0x00010014;
	regs[(0x100 + 0x80 * port) / 4] = 0x3b;
	regs[(base + 0x10f4) / 4] = 0x543210;
}

static struct dtv_hdmirange_said correct(uint32_t port)
{
	struct dtv_hdmirange_said said;

	dtv_hdmirange_correct(&said, &ops, NULL, port);
	return said;
}

/* What the display is sent of a colour, red 0, green 1, blue 2: the rows of the matrix have 13 bits
 * of coefficients and 6 of the constant, and come out as the blue, the red and the green, as
 * m27-hw-177 showed with the rows in the other order. */
static uint32_t through(uint32_t port, uint32_t channel, const uint32_t rgb[3])
{
	const uint32_t *w = &regs[(0x104 + 0x80 * port) / 4] + 2 * ((channel + 1) % 3);
	uint32_t sum = (w[0] & 0xffff) * rgb[0] + (w[0] >> 16) * rgb[1] + (w[1] & 0xffff) * rgb[2];

	return (sum + ((w[1] >> 16) << 7) + 0x1000) >> 13;
}

int main(void)
{
	struct dtv_hdmirange_said said;

	/* the board's own words of m27-hw-176 */
	firmware(1, 0, 0, 16);
	check(regs[0x8848 / 4] == 0x000d0282 && regs[0x884c / 4] == 0x80a810cd && regs[0x8850 / 4] == 0x10,
	      "the packet of the test is the board's, its last byte and its checksum apart");
	said = correct(1);
	check(said.range == DTV_HDMIRANGE_LIMITED && said.vic == 16 && said.q == 0 && said.ctl == 0x3b,
	      "1080p60 that says nothing of its range is limited");
	check(said.corrected && regs[0x180 / 4] == 7 && regs[0x1ac / 4] == 0, "the matrix is on");
	check(writes == 8 && wrote[7] == 0x180, "and is turned on last");
	for (uint32_t i = 0; i < 8; i++) {
		check(wrote[i] >= 0x180 && wrote[i] <= 0x1ac, "nothing else is written");
	}
	for (uint32_t row = 0; row < 3; row++) {
		uint32_t black[3] = {0, 0, 0}, white[3] = {255, 255, 255}, one[3] = {0, 0, 0};

		one[row] = 255;
		check(through(1, row, black) == 16 && through(1, row, white) == 235, "black is 16, white 235");
		check(through(1, row, one) == 235, "a colour comes out as itself");
	}
	said = correct(1);
	check(!said.corrected && writes == 8 && said.range == DTV_HDMIRANGE_LIMITED,
	      "a matrix that is on is left alone");

	for (uint32_t port = 0; port < 2; port++) {
		firmware(port, 0, 0, 0);
		check(correct(port).range == DTV_HDMIRANGE_FULL && writes == 0,
		      "a monitor's own format is full, and nothing is written");
		firmware(port, 0, 0, 1);
		check(correct(port).range == DTV_HDMIRANGE_FULL && writes == 0, "640x480 is full");
		firmware(port, 0, 2, 16);
		check(correct(port).range == DTV_HDMIRANGE_FULL && writes == 0, "full when the packet says so");
		firmware(port, 0, 1, 0);
		check(correct(port).corrected && regs[(0x100 + 0x80 * port) / 4] == 7,
		      "limited when the packet says so");
		firmware(port, 0, 3, 16);
		check(correct(port).range == DTV_HDMIRANGE_ODD && writes == 0, "a reserved range is odd");
		firmware(port, 1, 0, 16);
		check(correct(port).range == DTV_HDMIRANGE_ODD && writes == 0, "pixels that are not RGB are odd");
		firmware(port, 0, 0, 16);
		regs[(port * 0x5000 + 0x3850) / 4] ^= 0x100;
		check(correct(port).range == DTV_HDMIRANGE_ODD && writes == 0, "a wrong checksum is odd");
		firmware(port, 0, 0, 16);
		regs[(port * 0x5000 + 0x3848) / 4] = 0x000d0283;
		check(correct(port).range == DTV_HDMIRANGE_ODD && writes == 0, "another packet is odd");
		firmware(port, 0, 0, 16);
		check(correct(1 - port).range == DTV_HDMIRANGE_NONE && writes == 0, "the other port has none");
		regs[(port * 0x5000 + 0x14c4) / 4] = 0x00010010;
		check(correct(port).range == DTV_HDMIRANGE_NONE && writes == 0, "a packet that is not sent");
		firmware(port, 0, 0, 16);
		regs[(port * 0x5000 + 0x10f4) / 4] = 0x354021;
		check(!correct(port).corrected && writes == 0, "another order of the channels is not ours");
		regs[(port * 0x5000 + 0x14c4) / 4] = 0x00000014;
		check(correct(port).range == DTV_HDMIRANGE_NONE && writes == 0, "packets that are off (DVI)");
	}
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
