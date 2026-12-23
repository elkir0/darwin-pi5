/*
 * The fan of the Raspberry Pi 5's 4-pin connector, in darwin-pi5: a core that knows the policy
 * and the hardware and reaches the board only through struct dtv_fan_ops.
 *
 * See dtv_fan.c for the register map and the sources (M/ is Project Malum 95b707d, MIT; D/ is
 * the Raspberry Pi DTS; L/ is Linux rpi-6.18.y, read for the behaviour of the hardware only).
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvFan.cpp)
 * and on the host over a fake RP1 and a fake firmware (tests/dtv_fan_host.c).  It allocates
 * nothing of its own, has no floating point, no recursion and no VLA, and keeps its state in a
 * struct the caller owns.
 *
 * SAFE BY DESIGN: a temperature that cannot be read, a driver that is stopping, a system that
 * powers off, or any doubt, is FULL SPEED, never a stop.  Below 50 C the curve asks for duty 0:
 * that is the Raspberry Pi OS behaviour, and it is the only place the fan may stand still, with
 * a temperature read and the tachometer agreeing that there is nothing to cool.
 */

#ifndef DTV_FAN_H
#define DTV_FAN_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* The blocks of RP1 the fan uses, as offsets from RP1's peripherals (M/ vc_mailbox.cpp:1540-1543,
 * each confirmed by D/ rp1.dtsi: clocks@18000, pwm@9c000, gpio@d0000's bank 2 and its pads). */
#define DTV_FAN_RP1_CLKS 0x18000u /* clocks_main */
#define DTV_FAN_RP1_PWM1 0x9c000u /* pwm1 */
#define DTV_FAN_RP1_IO 0xd8000u	  /* io_bank0 + 0x8000: the control of GPIO 34..53 */
#define DTV_FAN_RP1_PADS 0xf8000u /* pads_bank0 + 0x8000 */
#define DTV_FAN_RP1_LEN 0x1000u	  /* each block is mapped this wide */

/*
 * The boot argument dtvfan=1|quiet|max|off.  An unknown word is 1, so that a typo never stops
 * the fan; without the argument the driver is off by default (its start() logs nothing).
 */
enum dtv_fan_mode {
	DTV_FAN_MODE_OFF = 0,	/* the hardware is left alone: nothing is written */
	DTV_FAN_MODE_PIOS = 1,	/* Raspberry Pi OS's curve (D/) */
	DTV_FAN_MODE_QUIET = 2, /* a later curve; never above 80 C without full speed */
	DTV_FAN_MODE_MAX = 3,	/* full speed */
};

/* What forces the duty, as bits of dtv_fan_state.flags. */
#define DTV_FAN_F_SPINUP (1u << 0)   /* the first seconds at full speed: the kick a fan needs */
#define DTV_FAN_F_TEMPFAIL (1u << 1) /* the temperature could not be read: doubt */
#define DTV_FAN_F_STALLED (1u << 2)  /* a duty above its threshold and no rotation for 5 s */
#define DTV_FAN_F_HOT (1u << 3)	     /* the die at or above its emergency limit (80 C, raw) */
#define DTV_FAN_F_STOPPING (1u << 4) /* the driver is stopping, or the system powers off */
#define DTV_FAN_F_NOTACH (1u << 6)   /* no tachometer pulse was ever seen (a 2-wire fan) */
#define DTV_FAN_F_UNREAD (1u << 7)   /* RP1's PWM block does not answer: the duty is unknown */

/*
 * What the core needs of the board.  fw_property answers 0 or the negative of a Darwin errno
 * (bsd/sys/errno.h).  None of them is called from a hard interrupt.  The core never waits: it
 * has no delay, and no loop that could become one.
 */
struct dtv_fan_ops {
	uint32_t (*rd32)(void *ctx, uint32_t block, uint32_t off); /* block: DTV_FAN_RP1_* */
	void (*wr32)(void *ctx, uint32_t block, uint32_t off, uint32_t val);
	/* One property call of the firmware (DtvPlatform.h): value holds the request's bytes and
	 * receives the answer.  Serialized and bounded by the kernel. */
	int (*fw_property)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	uint32_t (*now_ms)(void *ctx); /* wraps: every duration is a difference */
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

/* One step's reading, for the caller (the I/O Registry). */
struct dtv_fan_sample {
	uint32_t temp_millic; /* the die, in millidegrees Celsius; 0 when it could not be read */
	uint32_t duty;	      /* 0..255, what the hardware was last asked for */
	uint32_t rpm;	      /* the tachometer, as RP1's register gives it (a speed in RPM, M/) */
	uint32_t throttled;   /* the firmware's get_throttled word; kept from the last good read */
	bool temp_ok;	      /* the last temperature read succeeded */
	bool throttled_ok;    /* the last get_throttled read succeeded */
	bool tach_known;      /* a pulse was seen at least once, so rpm is a speed and not noise */
};

struct dtv_fan_state {
	const struct dtv_fan_ops *ops;
	void *ctx;
	bool running;  /* dtv_fan_start succeeded, and dtv_fan_stop was not called */
	bool stopping; /* dtv_fan_stop or dtv_fan_shutdown was called: full speed, for good */
	bool unread;   /* a register read failed since the last step */
	enum dtv_fan_mode mode;
	bool unknown_arg;  /* the boot argument named no mode: the log says so once */
	uint32_t start_ms; /* when the spin-up began */

	/* The curve's memory: its last level, kept across the hysteresis. */
	uint8_t level;

	/* Exponential moving average of the die temperature (alpha = 1/4, integer only,
	 * millidegrees C), used by the curve; emergency acts on the raw temperature. */
	uint32_t temp_ema;
	bool temp_ema_valid;

	/* The stall detector: the duty above its threshold with no rotation since stall_since_ms.
	 */
	bool stall_timing;
	uint32_t stall_since_ms;
	bool stalled;

	/* Whether a tachometer pulse was ever seen, and whether that was said. */
	bool tach_seen;
	bool notach_logged;

	/* The last step. */
	uint32_t target_duty; /* the duty the policy asked for before slew-rate limiting */
	uint32_t duty;	      /* the duty the hardware was last asked for */
	uint32_t flags;	      /* DTV_FAN_F_* of the last step */
	uint32_t last_log_ms; /* the last duty line */
	uint32_t last_logged_duty;
	bool first_step;
	struct dtv_fan_sample sample; /* what the last step read */
};

/*
 * The boot argument dtvfan=<word>: 1, quiet, max or off.  Without the argument the driver is
 * off; an unknown word is mode 1, with *unknown set, so that a typo never stops the fan.
 */
enum dtv_fan_mode dtv_fan_parse_arg(const char *arg, bool *unknown);

/*
 * Bring the fan up: the clock, the PWM channel, the pin and the pad, then full speed (the
 * spin-up kick).  Returns 0, or the negative of an errno: ENODEV when a register cannot be read
 * (RP1 is not there), in which case nothing was written.  Mode off writes nothing and returns
 * 0 without marking the state running: there is then nothing to step.
 */
int dtv_fan_start(struct dtv_fan_state *s, const struct dtv_fan_ops *ops, void *ctx,
		  enum dtv_fan_mode mode, bool unknown_arg, uint32_t now_ms);

/*
 * One step, once a second: read the temperature and the tachometer, run the policy, write the
 * duty.  It blocks for at most the firmware property calls' bound (half a second each,
 * DtvPlatform.h).  A step before start, or after stop, does nothing.
 */
void dtv_fan_step(struct dtv_fan_state *s, uint32_t now_ms);

/*
 * The driver stops: full speed once, and the steps end.  Idempotent; safe to call twice.
 */
void dtv_fan_stop(struct dtv_fan_state *s);

/*
 * The system is about to sleep or to shut down, from any thread: full speed at once, and
 * nothing else touched -- the clock, the PWM and the pin stay as they are, so the fan keeps
 * turning while the system goes down.  The steps go on: the fan is not let to stop while the
 * system lives.  The PMIC keeps the connector's 5 V until it powers the board off (M/
 * pwrbtn_bcm2712.hpp:13-15).  Idempotent.
 */
void dtv_fan_shutdown(struct dtv_fan_state *s);

/*
 * What DtvSMC reads through its ops' fan call: the fan as DtvFan knows it, exported by the
 * shell (DtvFan.cpp) -- never the tachometer register a second time.  present is false when
 * dtvfan is off, when the fan core is not running, or when DtvFan never started: there is
 * then no fan key at all.  speed_known is false when the tachometer has never seen a pulse,
 * and rpm is then not a speed.  This core never calls it; the declaration lives here because
 * the function is DtvFan's export, and DtvSMC.cpp includes this header to reach it.
 */
void dtv_fan_shared_reading(bool *present, bool *speed_known, uint32_t *rpm);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_FAN_H */
