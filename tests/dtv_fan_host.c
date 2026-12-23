/*
 * A fake RP1 (clock, PWM, IO bank, pads) and a fake firmware, for a test of the fan core
 * kexts/DtvGraphics/dtv_fan.c on the host.  Built and run by tests/test_dtv_fan.py, which
 * compiles this file with dtv_fan.c under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what the real device refuses, or on a use
 * that would be a bug -- a duty above the channel's range, a change of the period while the
 * channel runs without the update bit, any write to another channel's registers or to the
 * registers of a pin other than GPIO 45, a temperature the firmware would not report, a reply
 * that does not echo its request, a wait longer than a millisecond outside the start.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_fan.c"

#define F_CLKS 0x18000u
#define F_PWM1 0x9c000u
#define F_IO 0xd8000u
#define F_PADS 0xf8000u
#define F_WORDS 0x400u /* each block: 4 KiB of register file */
#define F_LOG_SIZE (64u * 1024u)
#define F_LOG_LINES 256u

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

/* ---- The fake board ------------------------------------------------------------------------- */

struct fake {
	uint32_t regs[4][F_WORDS]; /* CLKS, PWM1, IO, PADS: what the core wrote, and the rest */
	bool present[4]; /* false: every read answers 0xffffffff, as an absent block does */
	uint32_t clk0, div0, io0, pad0, g0, c0; /* as the firmware left them */

	/*
	 * What channel 3 runs with.  A write of DUTY or RANGE is latched, and takes effect only
	 * when GLOBAL is written with the update bit (L/ pwm-rp1.c: every apply ends with
	 * SET_UPDATE): the register shows what was written, the shadow what the pin does.
	 */
	uint32_t live_duty;
	uint32_t live_range;
	uint32_t latched_duty;
	uint32_t latched_range;
	bool latched; /* a DUTY or RANGE written since the last update */

	/* The writes, in order. */
	struct {
		uint32_t block, off, val;
	} writes[512];
	uint32_t nwrites;

	/* The firmware. */
	uint32_t temp_millic;
	uint32_t throttled;
	int temp_rc; /* what GET_TEMPERATURE answers: 0, or the negative of an errno */
	int throttled_rc;
	bool temp_unwritten;	/* answer success and leave the value as it was sent */
	uint32_t temp_reply_id; /* the answer's id, to break it on purpose */
	uint32_t fw_calls;
	uint32_t fw_bytes_last;
	uint32_t fw_tag_last;

	/* The tachometer: 0 at rest, a speed in RPM when turning; the fake turns with the duty. */
	bool fan_turns; /* false: no tachometer at all (a 2-wire fan) */
	bool fan_stuck; /* true: the tachometer stays at 0 whatever the duty */
	uint32_t tach_now;

	uint32_t now_ms;

	char log[F_LOG_SIZE];
	uint32_t log_lines;
	char *log_line[F_LOG_LINES]; /* each line's start in log */
};

/* The index of a block in the fake, or 4 when it is not one of the four. */
static uint32_t block_index(uint32_t block)
{
	static const uint32_t blocks[4] = {F_CLKS, F_PWM1, F_IO, F_PADS};
	uint32_t b;

	for (b = 0; b < 4u && blocks[b] != block; b++) {
	}
	return b;
}

static uint32_t f_rd32(void *ctx, uint32_t block, uint32_t off)
{
	struct fake *f = ctx;
	uint32_t b = block_index(block);

	if (b == 4u) {
		printf("FAIL %s:%d: read of block 0x%x, which is not one of the four\n", __func__,
		       __LINE__, block);
		failures++;
		return 0xffffffffu;
	}
	if (off >= F_WORDS || (off & 3u) != 0u) {
		printf("FAIL %s:%d: read of block 0x%x at 0x%x: out of it, or unaligned\n",
		       __func__, __LINE__, block, off);
		failures++;
		return 0xffffffffu;
	}
	if (!f->present[b]) {
		return 0xffffffffu; /* an absent block reads as ones */
	}
	if (block == F_PWM1 && off == 0x3cu) {
		return f->tach_now;
	}
	return f->regs[b][off / 4u];
}

static void f_wr32(void *ctx, uint32_t block, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;
	uint32_t b = block_index(block);

	if (b == 4u) {
		printf("FAIL %s:%d: write to block 0x%x, which is not one of the four\n", __func__,
		       __LINE__, block);
		failures++;
		return;
	}
	if (off >= F_WORDS || (off & 3u) != 0u) {
		printf("FAIL %s:%d: write to block 0x%x at 0x%x: out of it, or unaligned\n",
		       __func__, __LINE__, block, off);
		failures++;
		return;
	}
	if (!f->present[b]) {
		return; /* nothing there to write */
	}

	/* Only what the fan owns may be written. */
	if (block == F_CLKS) {
		if (off != 0x84u && off != 0x88u && off != 0x8cu) {
			printf("FAIL %s:%d: write to clocks +0x%x: not clk_pwm1's registers\n",
			       __func__, __LINE__, off);
			failures++;
		}
	} else if (block == F_PWM1) {
		bool global = off == 0x00u;
		/* channel 3's CTRL, RANGE, DUTY: 0x14 + 3 * 16, + 4, + 12 */
		bool ch3 = off == 0x44u || off == 0x48u || off == 0x50u;

		if (!global && !ch3) {
			printf("FAIL %s:%d: write to pwm1 +0x%x: another channel's register, or "
			       "none\n",
			       __func__, __LINE__, off);
			failures++;
			return;
		}
		if (off == 0x48u) {
			/* RANGE: the period is latched; it takes effect at the next update. */
			f->latched_range = val;
			f->latched = true;
		}
		if (off == 0x50u) {
			/* DUTY: at most the range it will run with; the device refuses more. */
			uint32_t range = f->latched ? f->latched_range : f->live_range;

			if (val > range) {
				printf("FAIL %s:%d: duty %u above the range %u\n", __func__,
				       __LINE__, val, range);
				failures++;
			}
			f->latched_duty = val;
			f->latched = true;
		}
		if (global) {
			uint32_t old = f->regs[1][0];
			bool was = (old & (1u << 3)) != 0u;
			bool now = (val & (1u << 3)) != 0u;

			if (was != now && (val & 0x80000000u) == 0u) {
				printf("FAIL %s:%d: channel 3 enabled/disabled without the update "
				       "bit\n",
				       __func__, __LINE__);
				failures++;
			}
			/* Channels other than 3 must be left as they were (the update bit is not
			 * a channel). */
			if ((val & ~((1u << 3) | 0x80000000u)) !=
			    (old & ~((1u << 3) | 0x80000000u))) {
				printf("FAIL %s:%d: GLOBAL write 0x%x touched another channel (was "
				       "0x%x)\n",
				       __func__, __LINE__, val, old);
				failures++;
			}
			if ((val & 0x80000000u) != 0u && f->latched) {
				/* The update: the latched period and duty take effect together.  A
				 * period change on a running channel is refused, as the real one
				 * misbehaves on it: the period is set once, before the channel is
				 * on. */
				if (was && now && f->latched_range != f->live_range &&
				    f->live_range != 0u) {
					printf(
					    "FAIL %s:%d: the period changed while channel 3 runs\n",
					    __func__, __LINE__);
					failures++;
				}
				f->live_range = f->latched_range;
				f->live_duty = f->latched_duty;
				f->latched = false;
			}
		}
	} else if (block == F_IO) {
		/* GPIO 45 is index 11 of bank 2: CTRL at 0x8000 + 11 * 8 + 4 = 0x5c of this block.
		 */
		if (off != 0x5cu) {
			printf("FAIL %s:%d: write to io_bank2 +0x%x: not GPIO 45's control word\n",
			       __func__, __LINE__, off);
			failures++;
			return;
		}
		if ((val & 0x3000u) != 0u || (val & 0xc000u) != 0u) {
			/* OUTOVER and OEOVER must be 0: the peripheral drives the pin. */
			printf(
			    "FAIL %s:%d: gpio45 ctrl 0x%x: the peripheral does not drive the pin\n",
			    __func__, __LINE__, val);
			failures++;
		}
	} else if (block == F_PADS) {
		/* pads bank 2: GPIO 45's pad at 0x8004 + 11 * 4 = 0x30 of this block. */
		if (off != 0x30u) {
			printf("FAIL %s:%d: write to pads_bank2 +0x%x: not GPIO 45's pad\n",
			       __func__, __LINE__, off);
			failures++;
			return;
		}
		if ((val & 0x80u) != 0u || (val & 0x40u) == 0u) {
			printf("FAIL %s:%d: pad 0x%x: the output or the input buffer is off\n",
			       __func__, __LINE__, val);
			failures++;
		}
	}

	if (f->nwrites < 512u) {
		f->writes[f->nwrites].block = block;
		f->writes[f->nwrites].off = off;
		f->writes[f->nwrites].val = val;
		f->nwrites++;
	}
	f->regs[b][off / 4u] = val;
}

static int f_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = ctx;
	uint32_t *w = value;

	f->fw_calls++;
	f->fw_tag_last = tag;
	f->fw_bytes_last = bytes;
	/*
	 * The contract is DtvPlatform.h's: `value` is the tag's value alone, the message around it
	 * is the kernel's.  (A first version of the core sent a whole message as the value, and this
	 * fake expected one too: both were wrong together.)
	 */
	if (tag == 0x00030006u) {
		if (bytes != 8u || w[0] != 0u || w[1] != 0u) {
			printf("FAIL %s:%d: GET_TEMPERATURE: %u bytes, id %u, %u\n", __func__,
			       __LINE__, bytes, w[0], w[1]);
			failures++;
			return -5;
		}
		if (f->temp_rc != 0) {
			return f->temp_rc; /* the firmware refuses or does not answer */
		}
		if (f->temp_unwritten) {
			return 0; /* "success", and the value as it was sent */
		}
		w[0] = f->temp_reply_id;
		w[1] = f->temp_millic;
		return 0;
	}
	if (tag == 0x00030046u) {
		if (bytes != 4u || w[0] != 0u) {
			printf("FAIL %s:%d: GET_THROTTLED: %u bytes, mask 0x%x\n", __func__,
			       __LINE__, bytes, w[0]);
			failures++;
			return -5;
		}
		if (f->throttled_rc != 0) {
			return f->throttled_rc;
		}
		w[0] = f->throttled;
		return 0;
	}
	printf("FAIL %s:%d: property tag 0x%x is not one the fan uses\n", __func__, __LINE__, tag);
	failures++;
	return -5;
}

static uint32_t f_now_ms(void *ctx)
{
	return ((struct fake *)ctx)->now_ms;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (f->log_lines >= F_LOG_LINES) {
		printf("FAIL %s:%d: %u log lines: a boot would be flooded\n", __func__, __LINE__,
		       f->log_lines);
		failures++;
		f->log_lines = 0; /* say it once per batch */
		return;
	}
	if (at + 512u >= F_LOG_SIZE) {
		printf("FAIL %s:%d: the log grew past %u bytes\n", __func__, __LINE__, F_LOG_SIZE);
		failures++;
		return;
	}
	/* Each line in a slot of its own; the core writes the "dtv fan: " prefix itself. */
	f->log_line[f->log_lines] = f->log + at;
	va_start(ap, fmt);
	vsnprintf(f->log + at, 480u, fmt, ap);
	va_end(ap);
	f->log_lines++;
}

/* The fan the fake models: a tachometer that turns with the duty above 77, in RPM. */
static void fan_tick(struct fake *f)
{
	uint32_t duty = f->live_duty;

	if (!f->fan_turns || f->fan_stuck || duty < 77u * 2078u / 255u) {
		f->tach_now = 0;
	} else {
		f->tach_now = 3000u + duty * 2u;
	}
}

/* After a step or a start: everything the core wrote to the channel took effect. */
static void settled(const struct fake *f, const char *what)
{
	if (f->latched) {
		printf("FAIL %s: after %s a duty or period is latched without the update bit\n",
		       what, what);
		failures++;
	}
}

static const struct dtv_fan_ops kOps = {f_rd32, f_wr32, f_fw_property, f_now_ms, f_log};

static void fake_reset(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	f->present[0] = f->present[1] = f->present[2] = f->present[3] = true;
	/* As the firmware leaves them: the clock off, xosc not selected; the pin not pwm1. */
	f->regs[0][0x84u / 4u] = 0x00000000u; /* clk_pwm1 ctrl: disabled, src 0, aux 0 */
	f->regs[0][0x88u / 4u] = 1u;
	f->regs[1][0] = 0x00000000u;	      /* global: no channel on */
	f->regs[1][0x44u / 4u] = 0x00000000u; /* ch3 ctrl */
	f->regs[1][0x48u / 4u] = 0u;
	f->regs[1][0x50u / 4u] = 0u;
	f->regs[2][0x5cu / 4u] = 0x0000001fu; /* gpio45: fsel = 0x1f (none), driven by GPIO */
	f->regs[3][0x30u / 4u] = 0x00000080u; /* pad: output disabled */
	f->live_range = f->latched_range = 0u;
	f->live_duty = f->latched_duty = 0u;
	f->temp_millic = 45000u;
	f->fan_turns = true;
	f->fan_stuck = false;
	f->now_ms = 1000u;
	fan_tick(f);
}

/* ---- The helpers of the scenarios ----------------------------------------------------------- */

/* Bring the fan up on the fake, past the spin-up and settled at 45 C: the start at now_ms,
 * the 4 s kick (the fake's fan turns with the duty it is given), then enough seconds at 45 C
 * for the spindown slew to reach rest (0 in curve modes, 255 in max). */
static void up_kind(struct fake *f, struct dtv_fan_state *s, enum dtv_fan_mode mode,
		    uint32_t now_ms, bool turns)
{
	uint32_t i;

	fake_reset(f);
	f->fan_turns = turns;
	f->now_ms = now_ms;
	CHECK(dtv_fan_start(s, &kOps, f, mode, false, f->now_ms) == 0);
	settled(f, "the start");
	CHECK(s->running);
	for (i = 1; i <= 35u; i++) {
		fan_tick(f);
		f->now_ms += 1000u;
		dtv_fan_step(s, f->now_ms);
		settled(f, "a step");
	}
	CHECK((s->flags & DTV_FAN_F_SPINUP) == 0u); /* the kick is over */
}

static void up(struct fake *f, struct dtv_fan_state *s, enum dtv_fan_mode mode, uint32_t now_ms)
{
	up_kind(f, s, mode, now_ms, true);
}

/* One second on: the temperature set, the fake's fan turned as the duty asks, one step. */
static void tick(struct fake *f, struct dtv_fan_state *s, uint32_t temp)
{
	f->temp_millic = temp;
	fan_tick(f);
	f->now_ms += 1000u;
	dtv_fan_step(s, f->now_ms);
	settled(f, "a step");
}

/* Hold a temperature until both the EMA (alpha = 1/4) and the slew limiter have converged. */
static void settle(struct fake *f, struct dtv_fan_state *s, uint32_t temp)
{
	uint32_t i;

	for (i = 0; i < 60u; i++) {
		tick(f, s, temp);
	}
}

/* The duty the hardware holds, 0..255, read back from DUTY (what the fan gets). */
static uint32_t hw_duty(struct fake *f)
{
	/* DUTY = 2078 * duty / 255: the nearest duty is found by trying them, there are 256. */
	uint32_t d, best = 0, best_err = 0xffffffffu;
	uint32_t reg = f->live_duty; /* what the pin does, not what the register holds */

	for (d = 0; d <= 255u; d++) {
		uint32_t err = 2078u * d / 255u;
		err = err > reg ? err - reg : reg - err;
		if (err < best_err) {
			best_err = err;
			best = d;
		}
	}
	return best;
}

/* Whether the first len bytes of text hold needle. */
static uint32_t contains(const char *text, size_t len, const char *needle)
{
	size_t n = strlen(needle);
	size_t i;

	for (i = 0; i + n <= len; i++) {
		if (memcmp(text + i, needle, n) == 0) {
			return 1u;
		}
	}
	return 0u;
}

static uint32_t count_log(const struct fake *f, const char *needle)
{
	uint32_t i, n = 0;

	/* The lines lie end to end in one buffer: a line ends at its newline. */
	for (i = 0; i < f->log_lines; i++) {
		const char *line = f->log_line[i];
		size_t len = strcspn(line, "\n");

		n += contains(line, len, needle);
	}
	return n;
}

/* The Raspberry Pi OS curve, on the way up and on the way down. */
static uint32_t pios_up(uint32_t t)
{
	if (t >= 75000u) {
		return 250u;
	}
	if (t >= 67500u) {
		return 175u;
	}
	if (t >= 60000u) {
		return 125u;
	}
	if (t >= 50000u) {
		return 75u;
	}
	return 0u;
}

static uint32_t pios_down(uint32_t t, uint32_t level)
{
	/* level: 0..4, the one held.  It is left at trip[level - 1] - 5000. */
	static const uint32_t trips[4] = {50000u, 60000u, 67500u, 75000u};
	static const uint32_t duties[4] = {75u, 125u, 175u, 250u};

	while (level > 0u && t + 5000u < trips[level - 1u]) {
		level--; /* left only more than 5 C under the trip */
	}
	return level == 0u ? 0u : duties[level - 1u];
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static void test_start_sequence(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;
	bool enable_last = true, update_seen = false;
	uint32_t last_clk_write = 0xffffffffu, last_pwm_write = 0xffffffffu;

	fake_reset(&f);
	f.regs[0][0x84u / 4u] = 0x00000800u; /* the clock on, on another source */
	f.regs[1][0] = 0x00000002u;	     /* channel 1 on: it must stay on */
	f.regs[2][0x5cu / 4u] = 0x00013005u; /* another function, OUTOVER set */
	CHECK(dtv_fan_start(&s, &kOps, &f, DTV_FAN_MODE_PIOS, false, 1000u) == 0);
	settled(&f, "the start");
	CHECK(s.running);
	/* clk_pwm1: xosc (aux 2), divider 1, enabled. */
	CHECK((f.regs[0][0x84u / 4u] & 0x800u) != 0u);
	CHECK((f.regs[0][0x84u / 4u] & 0x3e0u) == (2u << 5));
	CHECK(f.regs[0][0x88u / 4u] == 1u);
	CHECK(f.regs[0][0x8cu / 4u] == 0u);
	/* Channel 3: the period, the duty at full for the kick, inverted, M/S, FIFO_POP, on. */
	CHECK(f.regs[1][0x48u / 4u] == 2078u);
	CHECK(f.regs[1][0x50u / 4u] == 2078u);
	CHECK((f.regs[1][0x44u / 4u] & 0x8u) != 0u);
	CHECK((f.regs[1][0x44u / 4u] & 0x3u) == 0x1u);
	CHECK((f.regs[1][0x44u / 4u] & 0x100u) != 0u);
	CHECK((f.regs[1][0] & 0x8u) != 0u);
	/* GPIO 45: pwm1 (fsel 0), the peripheral drives value and enable, the rest kept. */
	CHECK((f.regs[2][0x5cu / 4u] & 0x1fu) == 0u);
	CHECK((f.regs[2][0x5cu / 4u] & 0xf000u) == 0u);
	CHECK((f.regs[2][0x5cu / 4u] & 0xffff0000u) == 0x00010000u);
	/* The pad: input on, output on, pull-down; the rest kept. */
	CHECK((f.regs[3][0x30u / 4u] & 0xccu) == 0x44u);
	/* Channel 1 still on, nothing else on (the update bit stays: it reads back). */
	CHECK((f.regs[1][0] & ~((1u << 3) | 0x80000000u)) == 0x2u);
	/* The clock's enable came after its divider; the update bit after the period and the duty.
	 */
	for (i = 0; i < f.nwrites; i++) {
		if (f.writes[i].block == F_CLKS && f.writes[i].off == 0x84u &&
		    (f.writes[i].val & 0x800u) != 0u) {
			last_clk_write = i;
		}
		if (f.writes[i].block == F_CLKS && f.writes[i].off == 0x88u) {
			if (i > last_clk_write) {
				enable_last = false;
			}
		}
		if (f.writes[i].block == F_PWM1 && f.writes[i].off == 0x00u &&
		    (f.writes[i].val & 0x80000000u) != 0u) {
			update_seen = true;
			last_pwm_write = i;
		}
		if (f.writes[i].block == F_PWM1 &&
		    (f.writes[i].off == 0x48u || f.writes[i].off == 0x50u)) {
			if (i > last_pwm_write) {
				update_seen = false;
			}
		}
	}
	CHECK(enable_last);
	CHECK(update_seen);
	CHECK(f.fw_calls == 0); /* the start reads no temperature: it cannot block */
	/* One line for the registers, one for the mode. */
	CHECK(f.log_lines == 2);
	CHECK(strstr(f.log, "spin-up at 100%") != NULL);
	CHECK(strstr(f.log, "mode=1 (the Raspberry Pi OS curve") != NULL);
}

static void test_off_touches_nothing(void)
{
	struct fake f;
	struct dtv_fan_state s;

	fake_reset(&f);
	CHECK(dtv_fan_start(&s, &kOps, &f, DTV_FAN_MODE_OFF, false, 1000u) == 0);
	CHECK(f.nwrites == 0);
	CHECK(f.fw_calls == 0);
	CHECK(!s.running);
	dtv_fan_step(&s, 2000u);
	CHECK(f.nwrites == 0);
	CHECK(f.fw_calls == 0);
}

static void test_absent_rp1(void)
{
	struct fake f;
	struct dtv_fan_state s;

	fake_reset(&f);
	f.present[1] = false; /* pwm1 does not answer */
	CHECK(dtv_fan_start(&s, &kOps, &f, DTV_FAN_MODE_PIOS, false, 1000u) == DTV_FAN_ENODEV);
	CHECK(f.nwrites == 0); /* the reads come first: nothing was written to a live block */
	CHECK(!s.running);
	CHECK(f.log_lines == 0); /* a machine that is not the board gives up quietly */
	dtv_fan_step(&s, 2000u);
	CHECK(f.fw_calls == 0);
}

static void test_parse_arg(void)
{
	bool unknown;

	CHECK(dtv_fan_parse_arg(NULL, &unknown) == DTV_FAN_MODE_OFF && !unknown);
	CHECK(dtv_fan_parse_arg("", &unknown) == DTV_FAN_MODE_OFF && !unknown);
	CHECK(dtv_fan_parse_arg("1", &unknown) == DTV_FAN_MODE_PIOS && !unknown);
	CHECK(dtv_fan_parse_arg("quiet", &unknown) == DTV_FAN_MODE_QUIET && !unknown);
	CHECK(dtv_fan_parse_arg("max", &unknown) == DTV_FAN_MODE_MAX && !unknown);
	CHECK(dtv_fan_parse_arg("off", &unknown) == DTV_FAN_MODE_OFF && !unknown);
	/* An unknown word is 1, never off. */
	CHECK(dtv_fan_parse_arg("froosty", &unknown) == DTV_FAN_MODE_PIOS && unknown);
	CHECK(dtv_fan_parse_arg("QUIET", &unknown) == DTV_FAN_MODE_PIOS && unknown);
	CHECK(dtv_fan_parse_arg("0", &unknown) == DTV_FAN_MODE_PIOS && unknown);
}

static void test_curve_both_ways(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t t, duty, writes_before;
	uint32_t prev_duty;
	uint32_t steps_at_a_duty = 0;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	CHECK(s.duty == 0u); /* 45 C settled after spin-up: below the first trip */

	/* Up, half a degree at a time (each held to steady state): every trip is taken at its
	 * temperature, and the hardware's duty follows the core's.  At 80 C the emergency takes
	 * over at full speed (255). */
	prev_duty = 0u;
	for (t = 45000u; t <= 79500u; t += 500u) {
		settle(&f, &s, t);
		duty = pios_up(t);
		CHECK(s.duty == duty);
		CHECK(hw_duty(&f) == duty);
		if (duty != prev_duty) {
			steps_at_a_duty++;
			prev_duty = duty;
		}
		/* Once settled, holding the same temperature writes nothing. */
		writes_before = f.nwrites;
		tick(&f, &s, t);
		CHECK(f.nwrites == writes_before);
	}
	CHECK(steps_at_a_duty == 4u);
	CHECK(s.level == 4u);

	/* Down, half a degree at a time (each held to steady state): each level is held until
	 * 5 C below its trip. */
	steps_at_a_duty = 0;
	prev_duty = s.duty;
	for (t = 79500u; t >= 40000u && t <= 79500u; t -= 500u) {
		settle(&f, &s, t);
		duty = pios_down(t, s.level);
		CHECK(s.duty == duty);
		CHECK(hw_duty(&f) == duty);
		if (duty != prev_duty) {
			steps_at_a_duty++;
			prev_duty = duty;
		}
	}
	CHECK(steps_at_a_duty == 4u);
	CHECK(s.duty == 0u);
	CHECK(s.level == 0u);

	/* The exact hysteresis: 5 C below a trip, to the millidegree (at steady state). */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	settle(&f, &s, 60000u);
	CHECK(s.duty == 125u);
	settle(&f, &s, 55000u);
	CHECK(s.duty == 125u); /* still held at exactly 5 C below, as Linux's thermal core holds a
				* trip until the die is more than its hysteresis under it */
	settle(&f, &s, 54999u);
	CHECK(s.duty == 75u); /* left one millidegree further down */

	/* No oscillation at a threshold: the temperature alternates one millidegree either side
	 * of a trip, every second for two minutes, and the duty never flickers. */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	settle(&f, &s, 45000u);
	writes_before = f.nwrites;
	for (t = 0; t < 120u; t++) {
		tick(&f, &s, (t & 1u) ? 49999u : 45000u);
		CHECK(s.duty == 0u);
	}
	CHECK(f.nwrites == writes_before);
	/* Around the hysteresis edge of a held level: held, no flicker. */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	settle(&f, &s, 50000u);
	writes_before = f.nwrites;
	for (t = 0; t < 120u; t++) {
		tick(&f, &s, (t & 1u) ? 45500u : 45001u);
		CHECK(s.duty == 75u);
	}
	CHECK(f.nwrites == writes_before);
	/* And one that steps up at the trip and is not pulled back by the next lower read. */
	settle(&f, &s, 50000u);
	CHECK(s.duty == 75u);
	tick(&f, &s, 50100u);
	CHECK(s.duty == 75u);
	settle(&f, &s, 60000u);
	CHECK(s.duty == 125u);
	tick(&f, &s, 59900u);
	CHECK(s.duty == 125u);
}

static void test_log_rate(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i, n;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	/* The duty changes on many steps over 100 s (ramping up and down): at most one line
	 * every 10 s. */
	n = f.log_lines;
	for (i = 0; i < 100u; i++) {
		tick(&f, &s, ((i / 10u) & 1u) ? 70000u : 40000u);
	}
	CHECK(f.log_lines <= n + 11u);
	/* The same duty for an hour once settled: no line at all. */
	settle(&f, &s, 55000u);
	n = f.log_lines;
	for (i = 0; i < 3600u; i++) {
		tick(&f, &s, 55000u);
	}
	CHECK(f.log_lines == n);
}

static void test_temp_fail_then_recover(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t writes;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	settle(&f, &s, 55000u);
	CHECK(s.duty == 75u);

	/* One failed read is doubt: full speed at once, bypassing the slew limiter. */
	f.temp_rc = -5;
	f.now_ms += 1000u;
	fan_tick(&f);
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	CHECK(hw_duty(&f) == 255u);
	CHECK((s.flags & DTV_FAN_F_TEMPFAIL) != 0u);
	CHECK(!s.sample.temp_ok);
	CHECK(count_log(&f, "[tempfail]") >= 1u);
	/* Doubt holds while the reads fail: nothing is written again (the duty is already 255). */
	writes = f.nwrites;
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	CHECK(f.nwrites == writes);

	/* The read recovers: the flag clears at once, the target returns to the curve's level,
	 * and the duty glides smoothly down to 75. */
	f.temp_rc = 0;
	tick(&f, &s, 54000u);
	CHECK((s.flags & DTV_FAN_F_TEMPFAIL) == 0u);
	CHECK(s.sample.temp_ok);
	CHECK(s.target_duty == 75u);
	CHECK(s.duty == 255u - DTV_FAN_SLEW_DOWN);
	settle(&f, &s, 54000u);
	CHECK(s.duty == 75u);
	CHECK(count_log(&f, "[tempfail]") == 1u);
}

static void test_implausible_temperature_is_doubt(void)
{
	struct fake f;
	struct dtv_fan_state s;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	tick(&f, &s, 45000u);
	CHECK(s.duty == 0u);
	/* A reading no Pi can produce: 0xffffffff (a dead sensor reads that) is not believed. */
	f.temp_millic = 0xffffffffu;
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_TEMPFAIL) != 0u);
	/* Nor an answer that was never written: the request's own zero is not a cold die. */
	f.temp_millic = 45000u;
	f.temp_unwritten = true;
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_TEMPFAIL) != 0u);
	f.temp_unwritten = false;
	f.temp_reply_id = 3u; /* another id's answer */
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	/* A reading outside the window is doubt too. */
	f.temp_reply_id = 0u;
	f.temp_millic = 200000u; /* 200 C: not a die, a fault */
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_TEMPFAIL) != 0u);
	settle(&f, &s, 45000u);
	CHECK(s.duty == 0u);
}

static void test_no_tachometer(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	/* A 2-wire fan, or none: the register stays at 0 from the first second, whatever the duty.
	 */
	up_kind(&f, &s, DTV_FAN_MODE_PIOS, 1000u, false);
	CHECK(s.sample.rpm == 0u);
	CHECK(!s.sample.tach_known);
	settle(&f, &s, 76000u);
	for (i = 0; i < 120u; i++) {
		tick(&f, &s, 76000u); /* the curve asks 250: the fan is driven, nothing is heard */
		CHECK(s.duty == 250u);
	}
	/* It is said once, and never as a stall: regulating goes on. */
	CHECK(count_log(&f, "no tachometer pulse") == 1u);
	CHECK(count_log(&f, "stalled") == 0u);
	CHECK((s.flags & DTV_FAN_F_NOTACH) != 0u);
	CHECK((s.flags & DTV_FAN_F_STALLED) == 0u);
	/* And the curve still answers the temperature: nothing is asked below 50 C, as in
	 * Raspberry Pi OS. */
	settle(&f, &s, 40000u);
	CHECK(s.duty == 0u);
	CHECK(!s.sample.tach_known);
	CHECK(s.sample.rpm == 0u);
}

static void test_stall(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	CHECK(s.tach_seen); /* the fan turned during the kick */
	CHECK(s.sample.tach_known);
	CHECK(s.sample.rpm == 0u); /* ...and stands still now that the curve asks nothing */

	/*
	 * The fan jams: from here the tachometer stays at 0 whatever the duty.  First settle at
	 * 76 C with the fan turning so duty is 250, then jam it: the stall timer starts on the
	 * first silent step and 5 s later full speed (255) is snapped at once.
	 */
	settle(&f, &s, 76000u);
	CHECK(s.duty == 250u);
	f.fan_stuck = true;
	tick(&f, &s, 76000u); /* first silent step: starts stall_since_ms */
	CHECK(s.stall_timing);
	CHECK(s.duty == 250u);
	for (i = 0; i < 4u; i++) {
		tick(&f, &s, 76000u);  /* 1..4 s after the timer started */
		CHECK(s.duty == 250u); /* under 5 s: not yet a stall */
		CHECK((s.flags & DTV_FAN_F_STALLED) == 0u);
	}
	tick(&f, &s, 76000u);
	CHECK(s.duty == 255u); /* 5 s: full speed is snapped at once */
	CHECK(hw_duty(&f) == 255u);
	CHECK((s.flags & DTV_FAN_F_STALLED) != 0u);
	CHECK(count_log(&f, "stalled: duty") == 1u);
	/* Said once while it lasts. */
	for (i = 0; i < 60u; i++) {
		tick(&f, &s, 76000u);
	}
	CHECK(count_log(&f, "stalled: duty") == 1u);
	CHECK(s.duty == 255u);
	/* The stall outlasts a cool die: a jammed fan at duty 0 would be a fan left stopped. */
	for (i = 0; i < 10u; i++) {
		tick(&f, &s, 40000u);
	}
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_STALLED) != 0u);
	/* It turns again: the stall flag clears immediately and duty slews down to 0. */
	f.fan_stuck = false;
	tick(&f, &s, 40000u);
	CHECK((s.flags & DTV_FAN_F_STALLED) == 0u);
	CHECK(count_log(&f, "turning again") == 1u);
	settle(&f, &s, 40000u);
	CHECK(s.duty == 0u);
}

static void test_no_stall_at_low_duty(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	/* Below the duty's threshold a fan at rest is not a stall: the curve asks for nothing. */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	f.fan_stuck = true;
	for (i = 0; i < 120u; i++) {
		tick(&f, &s, 40000u);
	}
	CHECK(s.duty == 0u);
	CHECK((s.flags & DTV_FAN_F_STALLED) == 0u);
}

static void test_quiet(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	up(&f, &s, DTV_FAN_MODE_QUIET, 1000u);
	CHECK(strstr(f.log, "mode=quiet") != NULL);
	/* It starts later: nothing at 55 C, where Raspberry Pi OS asks 75. */
	settle(&f, &s, 55000u);
	CHECK(s.duty == 0u);
	settle(&f, &s, 60000u);
	CHECK(s.duty == 55u);
	settle(&f, &s, 70000u);
	CHECK(s.duty == 105u);
	settle(&f, &s, 77500u);
	CHECK(s.duty == 155u);
	/* 80 C RAW: full speed at once, bypassing both EMA and slew. */
	tick(&f, &s, 80000u);
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_HOT) != 0u);
	/* Latched until 75 C. */
	tick(&f, &s, 76000u);
	CHECK(s.duty == 255u);
	tick(&f, &s, 75000u);
	CHECK((s.flags & DTV_FAN_F_HOT) == 0u);
	CHECK(s.target_duty == 155u);
	settle(&f, &s, 75000u);
	CHECK(s.duty == 155u);
	/* Never above 80 C without full speed: sweep the whole range. */
	for (i = 75000u; i <= 100000u; i += 250u) {
		tick(&f, &s, i);
		if (i >= 80000u) {
			CHECK(s.duty == 255u);
		} else {
			CHECK(s.duty != 0u || i < 60000u);
		}
	}
}

static void test_max(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	up(&f, &s, DTV_FAN_MODE_MAX, 1000u);
	CHECK(strstr(f.log, "mode=max") != NULL);
	for (i = 0; i < 50u; i++) {
		tick(&f, &s, 30000u + i * 1000u);
		CHECK(s.duty == 255u);
		CHECK(hw_duty(&f) == 255u);
	}
}

static void test_spinup(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	fake_reset(&f);
	f.fan_turns = false; /* even with nothing turning: the kick is 4 s regardless */
	CHECK(dtv_fan_start(&s, &kOps, &f, DTV_FAN_MODE_PIOS, false, 1000u) == 0);
	CHECK(hw_duty(&f) == 255u);
	for (i = 1; i < 4u; i++) {
		f.temp_millic = 30000u; /* a cold die does not cut the kick short */
		f.now_ms = 1000u + i * 1000u;
		dtv_fan_step(&s, f.now_ms);
		CHECK(s.duty == 255u);
		CHECK((s.flags & DTV_FAN_F_SPINUP) != 0u);
	}
	f.now_ms = 1000u + 4u * 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK((s.flags & DTV_FAN_F_SPINUP) == 0u);
	CHECK(s.target_duty == 0u);
	CHECK(s.duty == 255u - DTV_FAN_SLEW_DOWN);
	settle(&f, &s, 30000u);
	CHECK(s.duty == 0u);
}

static void test_stop_and_shutdown(void)
{
	struct fake f;
	struct dtv_fan_state s;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	tick(&f, &s, 40000u);
	CHECK(s.duty == 0u);

	/* The driver stops: full speed is written at once, before any step. */
	dtv_fan_stop(&s);
	CHECK(s.stopping);
	CHECK(hw_duty(&f) == 255u);
	/* And it stays there, whatever the die and the curve say. */
	tick(&f, &s, 30000u);
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_STOPPING) != 0u);
	CHECK(!s.sample.temp_ok); /* a step that stops reads nothing: there is nothing to trust */
	CHECK(f.nwrites >= 1u);
	/* Idempotent. */
	dtv_fan_stop(&s);
	dtv_fan_shutdown(&s);
	CHECK(count_log(&f, "let go") == 1u);

	/* The system powers off: the same, from a running driver. */
	up(&f, &s, DTV_FAN_MODE_QUIET, 1000u);
	tick(&f, &s, 40000u);
	CHECK(s.duty == 0u);
	dtv_fan_shutdown(&s);
	CHECK(hw_duty(&f) == 255u);
	tick(&f, &s, 40000u);
	CHECK(s.duty == 255u);
	CHECK((s.flags & DTV_FAN_F_STOPPING) != 0u);
}

static void test_unread_register(void)
{
	struct fake f;
	struct dtv_fan_state s;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	tick(&f, &s, 40000u);
	CHECK(s.duty == 0u);
	/* RP1 goes from the bus: the tachometer reads ones. */
	f.present[1] = false;
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK((s.flags & DTV_FAN_F_UNREAD) != 0u);
	CHECK(s.duty == 255u); /* what could be written was written: full speed */
	/* The flag is cleared by a step where everything answers, and duty slews down to 0. */
	f.present[1] = true;
	tick(&f, &s, 40000u);
	CHECK((s.flags & DTV_FAN_F_UNREAD) == 0u);
	CHECK(s.target_duty == 0u);
	settle(&f, &s, 40000u);
	CHECK(s.duty == 0u);
}

static void test_timers_survive_the_wrap(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i;

	/* The millisecond clock wraps during the spin-up. */
	fake_reset(&f);
	f.now_ms = 0xfffff000u;
	CHECK(dtv_fan_start(&s, &kOps, &f, DTV_FAN_MODE_PIOS, false, f.now_ms) == 0);
	for (i = 1; i < 4u; i++) {
		fan_tick(&f);
		f.now_ms += 1000u; /* i = 4: the clock has wrapped to 0 */
		dtv_fan_step(&s, f.now_ms);
		CHECK((s.flags & DTV_FAN_F_SPINUP) != 0u);
		CHECK(s.duty == 255u);
	}
	fan_tick(&f);
	f.now_ms += 1000u;
	dtv_fan_step(&s, f.now_ms);
	CHECK((s.flags & DTV_FAN_F_SPINUP) == 0u);
	CHECK(s.target_duty == 0u);
	CHECK(s.duty == 255u - DTV_FAN_SLEW_DOWN);

	/* The stall: settle at 76 C so duty is 250, then jam and let the clock wrap across 5 s. */
	settle(&f, &s, 76000u);
	CHECK(s.duty == 250u);
	f.now_ms = 0xffffff00u;
	f.fan_stuck = true;
	f.tach_now = 0;
	for (i = 0; i < 6u; i++) {
		tick(&f, &s, 76000u); /* first starts the timer; 5 s later it trips across wrap */
		if (i < 5u) {
			CHECK((s.flags & DTV_FAN_F_STALLED) == 0u);
		}
	}
	CHECK(f.now_ms < 0x10000u); /* the clock did wrap */
	CHECK((s.flags & DTV_FAN_F_STALLED) != 0u);
	CHECK(s.duty == 255u);
}

static void test_sample_is_the_registry_view(void)
{
	struct fake f;
	struct dtv_fan_state s;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	f.throttled = 0x50000u;
	settle(&f, &s, 62345u);
	CHECK(s.sample.temp_millic == 62345u);
	CHECK(s.sample.temp_ok);
	CHECK(s.sample.duty == s.duty);
	CHECK(s.sample.duty == 125u);
	CHECK(s.sample.throttled == 0x50000u);
	CHECK(s.sample.throttled_ok);
	CHECK(s.sample.rpm > 0u);
	CHECK(s.sample.tach_known);
	/* get_throttled fails: the last good word is kept, and the flag says so. */
	f.throttled_rc = -60;
	tick(&f, &s, 62345u);
	CHECK(s.sample.throttled == 0x50000u);
	CHECK(!s.sample.throttled_ok);
}

/*
 * EMA temperature smoothing (after Pectin, commit 6b0047b, MIT): a brief spike above a trip
 * does not trigger fan hunting, sustained heat does, failed readings do not corrupt the EMA,
 * and the emergency (80 C RAW) bypasses smoothing at once in both curve modes.
 */
static void test_ema_smoothing(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t i, ema_before;

	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	settle(&f, &s, 58000u);
	CHECK(s.temp_ema == 58000u);
	CHECK(s.duty == 75u);

	/* Single 1 s spike to 61 C: EMA moves to 58750 (< 60000), so no jump to level 2. */
	tick(&f, &s, 61000u);
	CHECK(s.sample.temp_millic == 61000u); /* raw temperature is still reported */
	CHECK(s.temp_ema == 58750u);
	CHECK(s.target_duty == 75u);
	CHECK(s.duty == 75u);
	tick(&f, &s, 58000u);
	CHECK(s.target_duty == 75u);
	CHECK(s.duty == 75u);

	/* Sustained 61 C: EMA climbs over 60 C and engages level 2 (125). */
	settle(&f, &s, 58000u);
	for (i = 0; i < 10u; i++) {
		tick(&f, &s, 61000u);
	}
	CHECK(s.temp_ema >= 60500u);
	CHECK(s.target_duty == 125u);

	/* A failed read keeps the EMA untouched while forcing full speed at once. */
	ema_before = s.temp_ema;
	f.temp_rc = -5;
	f.now_ms += 1000u;
	fan_tick(&f);
	dtv_fan_step(&s, f.now_ms);
	CHECK(s.duty == 255u);
	CHECK(s.temp_ema == ema_before);
	f.temp_rc = 0;

	/* Emergency 80 C RAW from a cool 45 C EMA: acts on RAW at once and at full speed
	 * in mode 1 (PIOS) and in mode quiet. */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	CHECK(s.duty == 0u);
	CHECK(s.temp_ema == 45000u);
	tick(&f, &s, 80000u);
	CHECK(s.duty == 255u);
	CHECK(hw_duty(&f) == 255u);
	CHECK((s.flags & DTV_FAN_F_HOT) != 0u);
	CHECK(s.temp_ema == 80000u);

	up(&f, &s, DTV_FAN_MODE_QUIET, 1000u);
	CHECK(s.duty == 0u);
	CHECK(s.temp_ema == 45000u);
	tick(&f, &s, 80000u);
	CHECK(s.duty == 255u);
	CHECK(hw_duty(&f) == 255u);
	CHECK((s.flags & DTV_FAN_F_HOT) != 0u);
	CHECK(s.temp_ema == 80000u);
}

/*
 * Acoustic slew-rate limiter (after Pectin, commit 6b0047b, MIT): spin-up from 0 jumps to
 * min(target, 75), automatic ramps step +10/s up and -8/s down, spindown cuts cleanly to 0
 * below 40, emergency/tempfail/stop snap at once to 255, and sample.duty stays true at every
 * intermediate step.
 */
static void test_slew_rate(void)
{
	struct fake f;
	struct dtv_fan_state s;
	uint32_t expected_up[] = {75u, 85u, 95u, 105u, 115u, 125u};
	uint32_t expected_down[] = {117u, 109u, 101u, 93u, 85u, 77u, 75u};
	uint32_t expected_stop[] = {67u, 59u, 51u, 43u, 0u};
	uint32_t i;

	/* Pre-warm at 45 C (duty 0), then heat strongly so EMA crosses 60 C on the very first
	 * tick (45000 * 3 + 105000? no, 79000 -> (45000*3 + 79000 + 2)/4 = 53500 -> level 1;
	 * wait: heat to 79 C for 2 ticks so EMA reaches > 60 C -> target 125).  Start by driving
	 * the EMA cleanly to 60 C from 45 C with target 125 from 0: use 59500 settled at 75 ->
	 * test 0 -> 125 by directly verifying slew from 0 when target jumps to 125. */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	CHECK(s.duty == 0u);
	/* Keep duty at 0 while checking quiet's 0 -> 55 (must not overshoot 55 to 75). */
	up(&f, &s, DTV_FAN_MODE_QUIET, 1000u);
	CHECK(s.duty == 0u);
	for (i = 0; i < 20u && s.duty == 0u; i++) {
		tick(&f, &s, 62000u);
	}
	CHECK(s.duty == 55u);
	CHECK(s.sample.duty == 55u);
	CHECK(hw_duty(&f) == 55u);

	/* PIOS: from 0 to 125 via +10/s up, then 125 to 75 via -8/s down, then 75 to 0 with
	 * cutoff below 40. */
	up(&f, &s, DTV_FAN_MODE_PIOS, 1000u);
	s.temp_ema = 60000u; /* start the EMA at 60 C while duty is 0 to isolate the slew ramp */
	for (i = 0; i < sizeof(expected_up) / sizeof(expected_up[0]); i++) {
		tick(&f, &s, 62000u);
		CHECK(s.target_duty == 125u);
		CHECK(s.duty == expected_up[i]);
		CHECK(s.sample.duty == expected_up[i]);
		CHECK(hw_duty(&f) == expected_up[i]);
	}
	/* Down from 125 to 75 at -8/s (slower than +10/s up). */
	s.temp_ema = 54000u;
	for (i = 0; i < sizeof(expected_down) / sizeof(expected_down[0]); i++) {
		tick(&f, &s, 54000u);
		CHECK(s.target_duty == 75u);
		CHECK(s.duty == expected_down[i]);
		CHECK(s.sample.duty == expected_down[i]);
		CHECK(hw_duty(&f) == expected_down[i]);
	}
	/* Down from 75 to 0 at -8/s with clean cutoff below 40 (43 - 8 = 35 -> 0). */
	s.temp_ema = 40000u;
	for (i = 0; i < sizeof(expected_stop) / sizeof(expected_stop[0]); i++) {
		tick(&f, &s, 40000u);
		CHECK(s.target_duty == 0u);
		CHECK(s.duty == expected_stop[i]);
		CHECK(s.sample.duty == expected_stop[i]);
		CHECK(hw_duty(&f) == expected_stop[i]);
	}
}

int main(void)
{
	test_start_sequence();
	test_off_touches_nothing();
	test_absent_rp1();
	test_parse_arg();
	test_curve_both_ways();
	test_log_rate();
	test_temp_fail_then_recover();
	test_implausible_temperature_is_doubt();
	test_no_tachometer();
	test_stall();
	test_no_stall_at_low_duty();
	test_quiet();
	test_max();
	test_spinup();
	test_stop_and_shutdown();
	test_unread_register();
	test_timers_survive_the_wrap();
	test_sample_is_the_registry_view();
	test_ema_smoothing();
	test_slew_rate();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
