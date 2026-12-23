/*
 * The fan of the Raspberry Pi 5's 4-pin connector, in darwin-pi5: the core (see dtv_fan.h).
 *
 * The device logic is ported from Project Malum 95b707d (MIT):
 *   malum-kext/vc_mailbox.cpp:1534-1651  the clock, the PWM channel, the pin and the pad, and
 *                                       the duty write with the update bit;
 *   malum-kext/fan_control.hpp:107-118   the Raspberry Pi OS curve and its hysteresis;
 *   malum-kext/board_info.hpp:30-48      the firmware's reply format and how to check it;
 *   malum-kext/mbox_protocol.hpp:137-146 which temperatures are plausible.
 * Their policy (the PI controller, the 68 C overclock lock, three failed reads, a 6 s stall) is
 * not ported: the brief's policy is here -- the Raspberry Pi OS curve, a quiet curve that never
 * lets 80 C go without full speed, doubt at the first failed read, a 5 s stall.
 *
 * Sources, cited by section below:
 *   D/  bcm2712-rpi-5-b.dts and rp1.dtsi of raspberrypi/linux rpi-6.18.y (GPL-2.0; read only):
 *       cooling_fan: pwms = <&rp1_pwm1 3 41566 PWM_POLARITY_INVERTED>, rpm-offset = <0x3c>,
 *       cooling-levels = <0 75 125 175 250>; the trips cpu-tepid, cpu-warm, cpu-hot, cpu-vhot
 *       at 50000, 60000, 67500, 75000 with 5000 of hysteresis; rp1_pwm1: pwm@9c000, 0x100 bytes,
 *       assigned-clock-rates = <50000000>; rp1_pwm1_gpio45: function "pwm1", bias-pull-down.
 *   M/  Project Malum 95b707d, malum-kext/ (MIT).
 *   L/  Linux rpi-6.18.y (GPL-2.0; read for the behaviour of the hardware, never copied):
 *       drivers/pwm/pwm-rp1.c          the channel registers and the update bit;
 *       drivers/clk/clk-rp1.c          the clock control word: bit 11 enable, 9:5 the aux
 *                                      source, 1:0 the source (1 = aux); xosc is aux source 2;
 *       drivers/pinctrl/pinctrl-rp1.c  the IO bank's control word, the pad word, the banks.
 */

#include "dtv_fan.h"

#include <string.h>

/* clang-format off */
/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_FAN_OK 0
#define DTV_FAN_ENODEV (-19)

/* ---- The firmware's property tags (Linux include/soc/bcm2835/raspberrypi-firmware.h) ----------- */
#define DTV_FAN_TAG_GET_TEMPERATURE 0x00030006u /* id 0: the SoC's temperature, millidegrees */
#define DTV_FAN_TAG_GET_THROTTLED 0x00030046u   /* one word: bits 0..3 now, 16..19 in the past */

/* ---- clk_pwm1, in RP1's clocks (L/ clk-rp1.c: CLK_PWM1_*) ---------------------------------- */
#define DTV_FAN_CLK_PWM1_CTRL 0x84u
#define DTV_FAN_CLK_PWM1_DIV_INT 0x88u
#define DTV_FAN_CLK_PWM1_DIV_FRAC 0x8cu
#define DTV_FAN_CLK_ENABLE (1u << 11)  /* L/: CLK_CTRL_ENABLE */
#define DTV_FAN_CLK_AUX_MASK 0x3e0u    /* L/: bits 9:5, the auxiliary source */
#define DTV_FAN_CLK_AUX_XOSC (2u << 5) /* L/: the 50 MHz crystal, the third of the aux list */
#define DTV_FAN_CLK_SRC_MASK 0x3u      /* L/: bits 1:0, the source; 1 is the auxiliary list */

/* ---- PWM1, channel 3 (L/ pwm-rp1.c; D/: pwms = <&rp1_pwm1 3 ...>) --------------------------- */
#define DTV_FAN_PWM_GLOBAL 0x00u
#define DTV_FAN_PWM_CHAN 3u
#define DTV_FAN_PWM_CTRL (0x14u + DTV_FAN_PWM_CHAN * 16u)
#define DTV_FAN_PWM_RANGE (0x18u + DTV_FAN_PWM_CHAN * 16u)
#define DTV_FAN_PWM_DUTY (0x20u + DTV_FAN_PWM_CHAN * 16u)
#define DTV_FAN_PWM_TACH 0x3cu         /* D/: rpm-offset; one word, read only */
#define DTV_FAN_PWM_UPDATE (1u << 31)  /* L/: SET_UPDATE, in the global register */
#define DTV_FAN_PWM_CH_ENABLE (1u << DTV_FAN_PWM_CHAN) /* L/: PWM_CHANNEL_ENABLE */
#define DTV_FAN_PWM_MODE_MS 0x1u       /* L/: PWM_CHANNEL_DEFAULT: trailing edge M/S */
#define DTV_FAN_PWM_FIFO_POP (1u << 8) /* L/: the other half of PWM_CHANNEL_DEFAULT */
#define DTV_FAN_PWM_INVERTED (1u << 3) /* L/: PWM_POLARITY; D/: PWM_POLARITY_INVERTED */
/* 2078 counts at 50 MHz make 41.56 us, the DTS's 41566 ns (M/ vc_mailbox.cpp:1564, "like Linux"). */
#define DTV_FAN_PWM_RANGE_COUNTS 2078u

/* ---- GPIO 45, in IO bank 2 and its pads (L/ pinctrl-rp1.c: rp1_iobanks and the pin table) ---- */
#define DTV_FAN_GPIO_INDEX (45u - 34u) /* L/: bank 2 holds GPIO 34..53 */
#define DTV_FAN_IO_CTRL (DTV_FAN_GPIO_INDEX * 8u + 4u) /* L/: two words per pin; CTRL is the second */
#define DTV_FAN_IO_FUNCSEL_MASK 0x1fu                    /* L/: bits 4:0 */
#define DTV_FAN_IO_FUNCSEL_PWM1 0x0u /* L/: PIN(45, pwm1, ...): pwm1 is the first function, ALT0 */
#define DTV_FAN_IO_OUTOVER_MASK (0x3u << 12) /* L/: OUTOVER: 0 = the peripheral drives the value */
#define DTV_FAN_IO_OEOVER_MASK (0x3u << 14) /* L/: OEOVER: 0 = the peripheral drives the enable */
#define DTV_FAN_PAD_REG (0x4u + DTV_FAN_GPIO_INDEX * 4u) /* L/: pads_offset 0x8004 of bank 2 */
#define DTV_FAN_PAD_IN_ENABLE (1u << 6)                 /* L/: the pad's input buffer */
#define DTV_FAN_PAD_OUT_DISABLE (1u << 7)               /* L/: set = the pad's output is off */
#define DTV_FAN_PAD_PULL_MASK 0xcu                      /* L/: bits 3:2: 0 none, 1 down, 2 up */
#define DTV_FAN_PAD_PULL_DOWN 0x4u                      /* D/: bias-pull-down */

/* ---- The policy ------------------------------------------------------------------------------ */
#define DTV_FAN_SPINUP_MS 4000u    /* full speed from the start: M/ fan_control.hpp:56 */
#define DTV_FAN_LOG_EVERY_MS 10000u /* a duty line at most this often */
#define DTV_FAN_STALL_MS 5000u     /* no rotation this long, above the duty: a stall (the brief) */
#define DTV_FAN_STALL_DUTY 77u     /* 30% of 255: M/ fan_control.hpp:57 */
#define DTV_FAN_TACH_STOPPED 64u   /* below this the fan is not turning (M/: thousands when it is) */
#define DTV_FAN_TEMP_MIN (-40000)  /* -40 C: below this a reading is not believed (M/) */
#define DTV_FAN_TEMP_MAX 150000u   /* +150 C: above this, either */
#define DTV_FAN_HOT_LIMIT 80000u   /* emergency: at or above 80 C (raw), full speed at once */
#define DTV_FAN_HOT_OFF 75000u	   /* ... until the die is back at or below 75 C */
/* Acoustic slew-rate limiter (after Pectin, drivers/sensors/fan_control.hpp, commit 6b0047b,
 * MIT): +10/s up, -8/s down, min spin-up duty 75 from rest, clean cutoff below 40 on spindown. */
#define DTV_FAN_SLEW_UP 10u
#define DTV_FAN_SLEW_DOWN 8u
#define DTV_FAN_SLEW_MIN_SPIN 75u
#define DTV_FAN_SLEW_CUTOFF 40u
/* clang-format on */

/* ---- The policy: pure ---------------------------------------------------------------------- */

/*
 * The curve of a mode: its trips and the duty of its levels.  Raspberry Pi OS's is the DTS's
 * (D/): four trips, five levels.  Quiet's is ours (the brief: "starts later", and never above
 * 80 C without full speed): three steps 10 C later than Raspberry Pi OS's, and the fourth is
 * not a step but the latch at DTV_FAN_QUIET_LIMIT, full speed until DTV_FAN_QUIET_OFF.
 */
#define DTV_FAN_TRIPS 4u

struct dtv_fan_curve {
	uint32_t
	    trips[DTV_FAN_TRIPS]; /* a trip the curve does not have is beyond DTV_FAN_TEMP_MAX */
	uint32_t duties[DTV_FAN_TRIPS]; /* level 1..4: the duty of each trip entered */
	uint32_t floor;			/* level 0: below the first trip */
};

static const struct dtv_fan_curve kPios = {
    {50000u, 60000u, 67500u, 75000u}, {75u, 125u, 175u, 250u}, 0u};
/* Quiet's third step ends at 77.5 C: below 80 C, so the latch always comes first. */
static const struct dtv_fan_curve kQuiet = {
    {60000u, 70000u, 77500u, DTV_FAN_TEMP_MAX + 1000u}, {55u, 105u, 155u, 0u}, 0u};

/*
 * The level the curve asks for at a temperature, with 5 C of hysteresis on the way down: a
 * level is left only 5 C below the trip that entered it (D/: hysteresis = <5000>; M/
 * fan_control.hpp:107-118).  A temperature that enters a higher trip raises the level at once.
 */
static uint32_t curve_level(const struct dtv_fan_curve *c, uint32_t temp, uint32_t prev)
{
	uint32_t want = 0;
	uint32_t i;

	for (i = 0; i < DTV_FAN_TRIPS; i++) {
		if (temp >= c->trips[i] || (prev > i && temp + 5000u >= c->trips[i])) {
			want = i + 1u;
		}
	}
	return want;
}

static uint32_t curve_duty(const struct dtv_fan_curve *c, uint32_t level)
{
	return level == 0u ? c->floor : c->duties[level - 1u];
}

/*
 * Exponential moving average of the die temperature (alpha = 1/4, integer arithmetic only):
 * smooths brief sensor jitter so the fan does not hunt across a trip, and moves at least
 * 1 mC toward raw whenever raw != ema so a steady temperature converges to the exact
 * millidegree without an integer rounding dead zone.  The first valid reading seeds the
 * filter; readings at or above the emergency threshold bypass filtering immediately.
 * After Pectin, drivers/sensors/fan_control.hpp, commit 6b0047b (MIT).
 */
static uint32_t temp_ema_update(struct dtv_fan_state *s, uint32_t raw, uint32_t bypass)
{
	uint32_t ema;

	if (!s->temp_ema_valid || raw >= bypass) {
		s->temp_ema = raw;
		s->temp_ema_valid = true;
		return raw;
	}
	ema = s->temp_ema;
	if (raw > ema) {
		uint32_t step = (raw - ema + 2u) / 4u;

		ema += step > 0u ? step : 1u;
	} else if (raw < ema) {
		uint32_t step = (ema - raw + 2u) / 4u;

		ema -= step > 0u ? step : 1u;
	}
	s->temp_ema = ema;
	return ema;
}

/*
 * Acoustic slew-rate limiter for automatic PWM transitions: ramps up quickly (+10/s) and down
 * slowly (-8/s), jumps straight to min(target, 75) from rest so the fan spins up cleanly,
 * cuts cleanly to 0 below 40 on spindown, and snaps immediately on snap or full-speed
 * emergency (target >= 255).  After Pectin, drivers/sensors/fan_control.hpp, commit 6b0047b
 * (MIT).
 */
static uint32_t slew_step(uint32_t current, uint32_t target, bool snap)
{
	if (snap || target >= 255u || target == current) {
		return target > 255u ? 255u : target;
	}
	if (target > current) {
		uint32_t delta;

		if (current == 0u) {
			return target < DTV_FAN_SLEW_MIN_SPIN ? target : DTV_FAN_SLEW_MIN_SPIN;
		}
		delta = target - current;
		return current + (delta < DTV_FAN_SLEW_UP ? delta : DTV_FAN_SLEW_UP);
	} else {
		uint32_t delta = current - target;
		uint32_t next = current - (delta < DTV_FAN_SLEW_DOWN ? delta : DTV_FAN_SLEW_DOWN);

		if (target == 0u && next < DTV_FAN_SLEW_CUTOFF) {
			next = 0u;
		}
		return next;
	}
}

static uint32_t elapsed(uint32_t later, uint32_t earlier)
{
	return later - earlier; /* unsigned: the wrap of the millisecond clock is harmless */
}

/* ---- The board, through the ops ------------------------------------------------------------- */

static uint32_t rd(struct dtv_fan_state *s, uint32_t block, uint32_t off)
{
	uint32_t v = s->ops->rd32(s->ctx, block, off);

	if (v == 0xffffffffu) {
		/* An unreachable register reads as ones: what follows cannot be trusted. */
		s->unread = true;
	}
	return v;
}

static void wr(struct dtv_fan_state *s, uint32_t block, uint32_t off, uint32_t val)
{
	s->ops->wr32(s->ctx, block, off, val);
}

/* The duty, 0..255, into the channel's DUTY register, then the update bit (M/
 * vc_mailbox.cpp:1583-1588). */
static void set_duty(struct dtv_fan_state *s, uint32_t duty)
{
	if (duty > 255u) {
		duty = 255u;
	}
	wr(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_DUTY, DTV_FAN_PWM_RANGE_COUNTS * duty / 255u);
	wr(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_GLOBAL,
	   rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_GLOBAL) | DTV_FAN_PWM_UPDATE);
	s->duty = duty;
}

/*
 * Read the die's temperature: the value is {id, millidegrees}, the message around it and the
 * check that the firmware answered the tag are the kernel's (DtvPlatform.h).  An answer for
 * another id, or a temperature outside [-40, +150] C, is not believed (M/ board_info.hpp:30-48,
 * mbox_protocol.hpp:137-146): doubt is full speed.
 */
static bool read_temperature(struct dtv_fan_state *s, uint32_t *temp)
{
	uint32_t value[2] = {0u, 0u};
	int32_t millic;

	if (s->ops->fw_property(s->ctx, DTV_FAN_TAG_GET_TEMPERATURE, value, sizeof(value)) != 0) {
		return false;
	}
	if (value[0] != 0u) {
		return false;
	}
	/*
	 * 0xffffffff is what a dead sensor answers (M/ mbox_protocol.hpp:142): as a signed word it
	 * is -1, inside the window, and would cool the fan to a stop.  Nor is 0 believed: it is
	 * what the request held, so an answer that was never written would read as a cold die.
	 */
	if (value[1] == 0xffffffffu || value[1] == 0u) {
		return false;
	}
	millic = (int32_t)value[1];
	if (millic < DTV_FAN_TEMP_MIN || millic > (int32_t)DTV_FAN_TEMP_MAX) {
		return false;
	}
	*temp = millic < 0 ? 0u : (uint32_t)millic;
	return true;
}

/* get_throttled: one word in, one word out, no id (M/ vc_mailbox.cpp:125-130, 184-196).  The word
 * sent is a mask of the "has happened" bits to clear: none, they are for whoever reads next. */
static bool read_throttled(struct dtv_fan_state *s, uint32_t *throttled)
{
	uint32_t value = 0u;

	if (s->ops->fw_property(s->ctx, DTV_FAN_TAG_GET_THROTTLED, &value, sizeof(value)) != 0) {
		return false;
	}
	*throttled = value;
	return true;
}

/* ---- The core -------------------------------------------------------------------------------- */

enum dtv_fan_mode dtv_fan_parse_arg(const char *arg, bool *unknown)
{
	if (unknown != NULL) {
		*unknown = false;
	}
	if (arg == NULL || arg[0] == '\0') {
		return DTV_FAN_MODE_OFF;
	}
	if (strcmp(arg, "1") == 0) {
		return DTV_FAN_MODE_PIOS;
	}
	if (strcmp(arg, "quiet") == 0) {
		return DTV_FAN_MODE_QUIET;
	}
	if (strcmp(arg, "max") == 0) {
		return DTV_FAN_MODE_MAX;
	}
	if (strcmp(arg, "off") == 0) {
		return DTV_FAN_MODE_OFF;
	}
	/* An unknown word is 1: a typo must never stop the fan. */
	if (unknown != NULL) {
		*unknown = true;
	}
	return DTV_FAN_MODE_PIOS;
}

static const char *mode_name(enum dtv_fan_mode mode)
{
	switch (mode) {
	case DTV_FAN_MODE_OFF:
		return "off";
	case DTV_FAN_MODE_PIOS:
		return "1";
	case DTV_FAN_MODE_QUIET:
		return "quiet";
	case DTV_FAN_MODE_MAX:
		return "max";
	}
	return "?";
}

int dtv_fan_start(struct dtv_fan_state *s, const struct dtv_fan_ops *ops, void *ctx,
		  enum dtv_fan_mode mode, bool unknown_arg, uint32_t now_ms)
{
	uint32_t clk0, div0, io0, pad0, g0, c0;

	/* Mode off leaves the hardware alone: nothing is read or written. */
	if (mode == DTV_FAN_MODE_OFF) {
		return DTV_FAN_OK;
	}
	memset(s, 0, sizeof(*s));
	s->ops = ops;
	s->ctx = ctx;
	s->mode = mode;
	s->unknown_arg = unknown_arg;
	s->start_ms = now_ms;
	s->first_step = true;
	s->target_duty = 255u;
	s->duty = 255u;
	s->running = true;

	/* The four blocks as the firmware left them, for the log. */
	clk0 = rd(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_CTRL);
	div0 = rd(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_DIV_INT);
	io0 = rd(s, DTV_FAN_RP1_IO, DTV_FAN_IO_CTRL);
	pad0 = rd(s, DTV_FAN_RP1_PADS, DTV_FAN_PAD_REG);
	g0 = rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_GLOBAL);
	c0 = rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_CTRL);
	if (s->unread) {
		/* RP1 does not answer: nothing was written, and the caller gives up quietly. */
		s->running = false;
		return DTV_FAN_ENODEV;
	}

	/*
	 * clk_pwm1 = xosc / 1 = 50 MHz (D/: assigned-clock-rates = <50000000>; M/
	 * vc_mailbox.cpp:1608-1612).  The clock is disabled while its source is changed and
	 * its divider written, as one changes a clock; it is enabled last.
	 */
	wr(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_CTRL,
	   (clk0 & ~(DTV_FAN_CLK_AUX_MASK | DTV_FAN_CLK_ENABLE)) | DTV_FAN_CLK_AUX_XOSC);
	wr(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_DIV_INT, 1u);
	wr(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_DIV_FRAC, 0u);
	wr(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_CTRL,
	   rd(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_CTRL) | DTV_FAN_CLK_ENABLE);

	/*
	 * PWM1 channel 3: inverted, trailing-edge M/S, FIFO_POP; the period; the duty at full for
	 * the spin-up kick; the channel on, and the update bit that makes the new period and duty
	 * take effect together (M/ vc_mailbox.cpp:1614-1618; L/ pwm-rp1.c: rp1_pwm_apply).
	 */
	wr(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_CTRL,
	   DTV_FAN_PWM_FIFO_POP | DTV_FAN_PWM_MODE_MS | DTV_FAN_PWM_INVERTED);
	wr(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_RANGE, DTV_FAN_PWM_RANGE_COUNTS);
	wr(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_DUTY, DTV_FAN_PWM_RANGE_COUNTS);
	wr(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_GLOBAL,
	   rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_GLOBAL) | DTV_FAN_PWM_CH_ENABLE |
	       DTV_FAN_PWM_UPDATE);

	/*
	 * GPIO 45 -> function pwm1, the peripheral drives its value and its enable (L/
	 * pinctrl-rp1.c: rp1_set_fsel); the pad: the input buffer on, the output buffer on, the
	 * pull-down (D/: bias-pull-down; M/ vc_mailbox.cpp:1620-1622).  Every other field of the
	 * two words stays as the firmware left it.
	 */
	wr(s, DTV_FAN_RP1_PADS, DTV_FAN_PAD_REG,
	   (pad0 & ~(DTV_FAN_PAD_OUT_DISABLE | DTV_FAN_PAD_PULL_MASK)) | DTV_FAN_PAD_IN_ENABLE |
	       DTV_FAN_PAD_PULL_DOWN);
	wr(s, DTV_FAN_RP1_IO, DTV_FAN_IO_CTRL,
	   (io0 & ~(DTV_FAN_IO_FUNCSEL_MASK | DTV_FAN_IO_OUTOVER_MASK | DTV_FAN_IO_OEOVER_MASK)) |
	       DTV_FAN_IO_FUNCSEL_PWM1);

	s->ops->log(
	    s->ctx,
	    "dtv fan: RP1 clk_pwm1 ctrl 0x%x->0x%x div %u->1, gpio45 ctrl 0x%x->0x%x pad "
	    "0x%x->0x%x, pwm glob 0x%x->0x%x ch3 0x%x->0x%x tach=%u; spin-up at 100%%\n",
	    clk0, rd(s, DTV_FAN_RP1_CLKS, DTV_FAN_CLK_PWM1_CTRL), div0, io0,
	    rd(s, DTV_FAN_RP1_IO, DTV_FAN_IO_CTRL), pad0, rd(s, DTV_FAN_RP1_PADS, DTV_FAN_PAD_REG),
	    g0, rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_GLOBAL), c0,
	    rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_CTRL), rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_TACH));
	s->ops->log(s->ctx, "dtv fan: mode=%s (%s)%s\n", mode_name(mode),
		    mode == DTV_FAN_MODE_QUIET
			? "the steps 10 C later, full speed from 80 C until 75 C"
			: (mode == DTV_FAN_MODE_PIOS
			       ? "the Raspberry Pi OS curve: 50, 60, 67.5, 75 C"
			       : "full speed"),
		    s->unknown_arg ? "; an unknown word was given, 1 is the default" : "");
	return DTV_FAN_OK;
}

/*
 * The fan is let go: full speed is written at once, so it holds whether or not a step follows,
 * and every later step writes it again.  The hardware stays as it was set: the clock, the
 * channel and the pin keep running, which is what a fan left behind must do.
 */
void dtv_fan_stop(struct dtv_fan_state *s)
{
	if (s->running && !s->stopping) {
		s->stopping = true;
		s->target_duty = 255u;
		set_duty(s, 255u);
		s->ops->log(s->ctx, "dtv fan: let go: full speed written, and kept\n");
	}
}

void dtv_fan_shutdown(struct dtv_fan_state *s)
{
	dtv_fan_stop(s);
}

void dtv_fan_step(struct dtv_fan_state *s, uint32_t now_ms)
{
	const struct dtv_fan_curve *curve = s->mode == DTV_FAN_MODE_QUIET ? &kQuiet : &kPios;
	uint32_t temp = 0;
	uint32_t filtered = 0;
	uint32_t tach;
	uint32_t want;
	uint32_t next_duty;
	uint32_t flags = 0;
	bool temp_ok;
	bool snap = false;

	if (!s->running) {
		return;
	}
	s->unread = false;

	/* What the board says.  A step that stops does not read: the answer is known. */
	if (s->stopping) {
		temp_ok = false;
	} else {
		temp_ok = read_temperature(s, &temp);
		if (read_throttled(s, &s->sample.throttled)) {
			s->sample.throttled_ok = true;
		} else {
			s->sample.throttled_ok = false; /* kept from the last good read */
		}
	}
	tach = rd(s, DTV_FAN_RP1_PWM1, DTV_FAN_PWM_TACH);
	s->sample.temp_millic = temp;
	s->sample.temp_ok = temp_ok;

	/*
	 * A tachometer pulse seen once tells that the fan has a tachometer (a 3- or 4-wire fan); a
	 * 2-wire fan has none and its register stays at 0.  The driver regulates either way, on
	 * the temperature; without a tachometer there is no stall to detect, and it says so once.
	 */
	if (tach >= DTV_FAN_TACH_STOPPED) {
		s->tach_seen = true;
		s->sample.rpm = tach;
	} else {
		s->sample.rpm = 0;
	}
	s->sample.tach_known = s->tach_seen;
	if (!s->tach_seen) {
		flags |= DTV_FAN_F_NOTACH;
		if (!s->notach_logged &&
		    elapsed(now_ms, s->start_ms) >= DTV_FAN_SPINUP_MS + DTV_FAN_STALL_MS) {
			s->notach_logged = true;
			s->ops->log(
			    s->ctx,
			    "dtv fan: no tachometer pulse since the start: a 2-wire fan, or none; "
			    "regulating on the temperature alone\n");
		}
	}

	/*
	 * The stall: the duty asked is above its threshold, the fan has a tachometer, and it has
	 * not turned for 5 s (the brief).  Full speed is tried until the tachometer turns again:
	 * a stalled fan that is let back to its curve would only stall again.
	 */
	if (s->tach_seen && s->duty >= DTV_FAN_STALL_DUTY && tach < DTV_FAN_TACH_STOPPED) {
		if (!s->stall_timing) {
			s->stall_timing = true;
			s->stall_since_ms = now_ms;
		}
		if (elapsed(now_ms, s->stall_since_ms) >= DTV_FAN_STALL_MS && !s->stalled) {
			s->stalled = true;
			s->ops->log(
			    s->ctx,
			    "dtv fan: stalled: duty %u/255 with no rotation for %u s -> full "
			    "speed\n",
			    DTV_FAN_STALL_DUTY, DTV_FAN_STALL_MS / 1000u);
		}
	} else {
		s->stall_timing = false;
		if (tach >= DTV_FAN_TACH_STOPPED && s->stalled) {
			s->stalled = false;
			s->ops->log(s->ctx, "dtv fan: turning again (tach %u)\n", tach);
		}
	}

	/* What forces the duty.  Doubt first: it outranks every curve. */
	if (elapsed(now_ms, s->start_ms) < DTV_FAN_SPINUP_MS) {
		flags |= DTV_FAN_F_SPINUP;
	}
	if (s->stopping) {
		flags |= DTV_FAN_F_STOPPING;
	}
	if (!temp_ok) {
		flags |= DTV_FAN_F_TEMPFAIL;
	}
	if (s->stalled) {
		flags |= DTV_FAN_F_STALLED;
	}
	/* A register that did not answer: the duty written may not have taken. */
	if (s->unread) {
		flags |= DTV_FAN_F_UNREAD;
	}

	if (temp_ok) {
		filtered = temp_ema_update(s, temp, DTV_FAN_HOT_LIMIT);
	}

	if (flags & (DTV_FAN_F_SPINUP | DTV_FAN_F_STOPPING | DTV_FAN_F_TEMPFAIL |
		     DTV_FAN_F_STALLED | DTV_FAN_F_UNREAD)) {
		/*
		 * The curve's memory keeps the level it last computed, so the fan comes back from a
		 * latch to where the curve was and the hysteresis still holds.
		 */
		want = 255u;
		snap = true;
	} else if (s->mode == DTV_FAN_MODE_MAX) {
		want = 255u;
		snap = true;
	} else if (temp >= DTV_FAN_HOT_LIMIT ||
		   ((s->flags & DTV_FAN_F_HOT) != 0u && temp > DTV_FAN_HOT_OFF)) {
		/*
		 * Emergency (our hottest threshold, 80 C): acts on the RAW temperature at once
		 * and at full speed, latched until raw <= 75 C.
		 */
		flags |= DTV_FAN_F_HOT;
		s->level = (uint8_t)curve_level(curve, temp, s->level);
		want = 255u;
		snap = true;
	} else {
		uint32_t level = curve_level(curve, filtered, s->level);

		want = curve_duty(curve, level);
		s->level = (uint8_t)level;
	}

	s->target_duty = want;
	next_duty = slew_step(s->duty, want, snap);
	if (next_duty != s->duty || (flags & DTV_FAN_F_UNREAD) != 0u) {
		set_duty(s, next_duty);
	}

	/*
	 * A line when the duty step changes, at most one every 10 s; a flag's change is said at
	 * once, with the duty.
	 */
	if (s->first_step || flags != s->flags ||
	    (s->duty != s->last_logged_duty &&
	     elapsed(now_ms, s->last_log_ms) >= DTV_FAN_LOG_EVERY_MS)) {
		s->ops->log(s->ctx, "dtv fan: die %s%u.%u C -> fan %u/255 tach=%u%s%s%s%s%s%s\n",
			    temp_ok ? "" : "(unread) ", temp / 1000u, (temp % 1000u) / 100u,
			    s->duty, tach, (flags & DTV_FAN_F_SPINUP) ? " [spinup]" : "",
			    (flags & DTV_FAN_F_TEMPFAIL) ? " [tempfail]" : "",
			    (flags & DTV_FAN_F_STALLED) ? " [stalled]" : "",
			    (flags & DTV_FAN_F_HOT) ? " [hot]" : "",
			    (flags & DTV_FAN_F_STOPPING) ? " [stopping]" : "",
			    (flags & DTV_FAN_F_UNREAD) ? " [unread]" : "");
		s->last_log_ms = now_ms;
		s->last_logged_duty = s->duty;
	}
	s->first_step = false;
	s->flags = flags;
	s->sample.duty = s->duty;
}
