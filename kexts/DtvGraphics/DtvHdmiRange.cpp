/*
 * DtvHdmiRange: the shell of dtv_hdmirange.h (see that file for what is wrong without it, the
 * registers and their source).
 *
 * Off by default: without the boot argument dtvhdmirange=1 nothing is mapped, read nor written.
 * DtvMobileFramebuffer calls it once as it starts.  The boot console of XNU, drawn before, is seen
 * with the firmware's levels until then.
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvHdmiRange.h"
#include "DtvPlatform.h"
#include "dtv_hdmirange.h"

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

static uint32_t
rangeRead(void *ctx, uint32_t off)
{
	return static_cast<volatile uint32_t *>(ctx)[off / 4u];
}

static void
rangeWrite(void *ctx, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory"); /* the matrix whole before it is on */
	static_cast<volatile uint32_t *>(ctx)[off / 4u] = val;
}

void
dtvHdmiRangeStart(void)
{
	static const char *const names[] = { "no display, or one without packets",
	    "a packet not understood: left as it is", "0 to 255", "16 to 235" };
	static const struct dtv_hdmirange_ops ops = { rangeRead, rangeWrite };
	uint32_t on = 0;

	if (!PE_parse_boot_argn("dtvhdmirange", &on, sizeof(on)) || on != 1) {
		return;
	}
	void *io = const_cast<void *>(dtv_platform_map(0x1000000000ull + DTV_HDMI_BLOCKS, DTV_HDMI_BLOCKS_LEN));
	if (io == nullptr) {
		IOLog("DtvHdmiRange: dtvhdmirange=1: off: no map of the HDMI blocks\n");
		return;
	}
	for (uint32_t port = 0; port < 2; port++) {
		struct dtv_hdmirange_said said;

		dtv_hdmirange_correct(&said, &ops, io, port);
		IOLog("DtvHdmiRange: HDMI%u: the display takes %s (format %u, range bits %u, matrix %#x, crossbar %#x)%s\n", port,
		    names[said.range], said.vic, said.q, said.ctl, said.xbar,
		    said.corrected ? ": the levels are scaled to it" : "");
	}
}
