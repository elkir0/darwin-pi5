/*
 * The power button of the Raspberry Pi 5 (J2, the on-board one), in darwin-pi5: the core
 * (see dtv_pwrbtn.h).
 *
 * The device logic is ported from Project Malum 95b707d (MIT):
 *   malum-kext/pwrbtn_bcm2712.hpp:37-49, 94-104  the gio block, its registers and line 20;
 *   malum-kext/pwrbtn_bcm2712.hpp:135-174          the debouncer: a level is reported once it
 *                                                  was seen stable for the window, and nothing
 *                                                  is reported before a stable release;
 *   malum-kext/pwrbtn_bcm2712.hpp:176-190          the press statistics.
 * Malum's pin setup (muxing gpio20 to GPIO with a pull-up, and forcing it an input, because its
 * sdio writes run first) is NOT ported: this driver reconfigures nothing (the brief).
 *
 * Sources, cited by section below:
 *   D/  bcm2712.dtsi and bcm2712-rpi-5-b.dts of raspberrypi/linux rpi-6.18.y (GPL-2.0; read
 *       only): pwr_button: pwr { gpios = <&gio 20 GPIO_ACTIVE_LOW>; debounce-interval = <50> };
 *       pwr_button_pins: function "gpio", pins "gpio20", bias-pull-up; gio: gpio@7d508500, 0x40
 *       bytes, "brcm,bcm7445-gpio" / "brcm,brcmstb-gpio"; gpio-line-names[20] = "PWR_GPIO".
 *   M/  Project Malum 95b707d, malum-kext/ (MIT).
 *   L/  Linux rpi-6.18.y, drivers/gpio/gpio-brcmstb.c (GPL-2.0; read for the behaviour of the
 *       hardware, never copied): a bank is 0x20 bytes; ODEN +0x00, DATA +0x04, IODIR +0x08 (a
 *       set bit is an input), EC +0x0c, EI +0x10, MASK +0x14, LEVEL +0x18, STAT +0x1c.
 */

#include "dtv_pwrbtn.h"

#include <string.h>

/* clang-format off */
/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_PWRBTN_OK 0
#define DTV_PWRBTN_ENODEV (-19)

/* ---- The gio block's bank 0 (L/ gpio-brcmstb.c: GIO_*) -------------------------------------- */
#define DTV_PWRBTN_GIO_DATA 0x04u /* the levels of the bank's lines */
#define DTV_PWRBTN_GIO_IODIR 0x08u /* 1 = input */
#define DTV_PWRBTN_LINE 20u /* D/: gpios = <&gio 20 GPIO_ACTIVE_LOW> */
#define DTV_PWRBTN_BIT (1u << DTV_PWRBTN_LINE)
#define DTV_PWRBTN_ALL_ONES 0xffffffffu /* what an unreachable block reads as */
/* clang-format on */

int dtv_pwrbtn_start(struct dtv_pwrbtn_state *s, const struct dtv_pwrbtn_ops *ops, void *ctx,
		     uint32_t debounce_us)
{
	uint32_t iodir, data;

	/* The state is the core's to initialise: the caller's may be anything (the kext zeroes
	 * it; a host test may not), and a stale flag here would be a false press. */
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->ctx = ctx;
	s->debounce_us = debounce_us == 0u ? DTV_PWRBTN_DEBOUNCE_US : debounce_us;

	/*
	 * The direction, read only: the firmware left gpio20 an input with its pull-up (D/
	 * pwr_button_pins).  When it did not, the line is not the button's to read, and nothing
	 * is changed: said once, and the driver stays silent.
	 */
	iodir = ops->rd32(ctx, DTV_PWRBTN_GIO_IODIR);
	data = ops->rd32(ctx, DTV_PWRBTN_GIO_DATA);
	if (iodir == DTV_PWRBTN_ALL_ONES && data == DTV_PWRBTN_ALL_ONES) {
		/* An unreachable block reads as ones (M/ pwrbtn_bcm2712.hpp:101-104). */
		return DTV_PWRBTN_ENODEV;
	}
	s->running = true;
	if ((iodir & DTV_PWRBTN_BIT) == 0u) {
		s->usable = false;
		ops->log(
		    ctx,
		    "dtv pwrbtn: PWR_GPIO (gio 20) is not an input (IODIR 0x%08x): the firmware "
		    "left it otherwise; nothing is changed and no event will come\n",
		    iodir);
		return DTV_PWRBTN_OK;
	}
	s->usable = true;
	ops->log(ctx, "dtv pwrbtn: PWR_GPIO gio 20 input, level %s (DATA 0x%08x), debounce %u ms\n",
		 (data & DTV_PWRBTN_BIT) == 0u ? "LOW (pressed)" : "high (released)", data,
		 s->debounce_us / 1000u);
	return DTV_PWRBTN_OK;
}

enum dtv_pwrbtn_edge dtv_pwrbtn_poll(struct dtv_pwrbtn_state *s, uint64_t now_us)
{
	enum dtv_pwrbtn_edge edge = DTV_PWRBTN_NONE;
	uint32_t data;
	bool pressed;

	if (!s->running || !s->usable) {
		return DTV_PWRBTN_NONE; /* nothing to read, or a line that is not ours */
	}
	data = s->ops->rd32(s->ctx, DTV_PWRBTN_GIO_DATA);
	if (data == DTV_PWRBTN_ALL_ONES) {
		/* The block stopped answering: no edge can be trusted from here. */
		s->reads_failed++;
		if (!s->gone_logged) {
			s->gone_logged = true;
			s->ops->log(s->ctx, "dtv pwrbtn: gio reads all ones: the block is gone\n");
		}
		return DTV_PWRBTN_NONE;
	}
	s->samples++;

	/* PWR_GPIO is active low with a pull-up: a cleared bit is a press (D/; M/:
	 * level_is_pressed). */
	pressed = (data & DTV_PWRBTN_BIT) == 0u;

	/*
	 * The debounce (M/ pwrbtn_bcm2712.hpp:155-173): the line's level becomes a run when it
	 * changes; the run is a fact once it lasted the window.  Every sample of the run must
	 * agree, so a bounce shorter than the window never reaches the caller.
	 */
	if (!s->have_sample || pressed != s->candidate) {
		if (s->have_sample) {
			s->changes++;
		}
		s->have_sample = true;
		s->candidate = pressed;
		s->candidate_since_us = now_us;
		return DTV_PWRBTN_NONE;
	}
	if (now_us < s->candidate_since_us || now_us - s->candidate_since_us < s->debounce_us) {
		return DTV_PWRBTN_NONE; /* too young to be believed */
	}
	if (!s->armed) {
		/*
		 * Nothing is reported before the line was seen released, stably: a button held
		 * from before the driver started, or a line that never reads high (a stuck one),
		 * gives no event at all.
		 */
		if (!s->candidate) {
			s->armed = true;
			s->ops->log(s->ctx, "dtv pwrbtn: PWR_GPIO idle high: armed\n");
		}
		return DTV_PWRBTN_NONE;
	}
	if (s->candidate == s->reported) {
		return DTV_PWRBTN_NONE; /* already told */
	}
	s->reported = s->candidate;
	if (s->reported) {
		s->presses++;
		s->press_at_us = s->candidate_since_us;
		edge = DTV_PWRBTN_PRESS;
	} else {
		if (s->candidate_since_us >= s->press_at_us) {
			s->last_hold_ms = (s->candidate_since_us - s->press_at_us) / 1000u;
		}
		edge = DTV_PWRBTN_RELEASE;
	}
	return edge;
}

void dtv_pwrbtn_stop(struct dtv_pwrbtn_state *s)
{
	s->running = false;
	s->usable = false;
}
