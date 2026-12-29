/*
 * The hardware watchdog of BCM2712 (pm@7d200000), in darwin-pi5: a core that arms, feeds and
 * disarms the power manager's 20-bit watchdog counter and reaches the board only through
 * struct dtv_wdog_ops.
 *
 * Register layout and sequence after Pectin, platform/bcm2712/vc_mailbox.cpp, commit b831063
 * (MIT), confirmed by the Raspberry Pi 5 device tree (watchdog@7d200000, compatible
 * "brcm,bcm2712-pm", "brcm,bcm2835-pm-wdt") and Linux drivers/watchdog/bcm2835_wdt.c (GPL-2.0,
 * read for hardware behaviour only, no line copied).
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvHardwareReset.cpp)
 * and on the host over a fake PM counter (tests/dtv_wdog_host.c).  It allocates nothing of its
 * own, has no floating point, no recursion and no VLA, and keeps its state in a struct the
 * caller owns.
 *
 * Absent or 0 touches nothing.  With dtvwatchdog=N the counter is fed by a heartbeat from the timer's
 * interrupt (dtv_wdog_beat()): a panic ends the heartbeat, a core that is stuck gives none, and one
 * without any thread of the kernel for two minutes feeds no more.  The board starts again N seconds later.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_WDOG_H
#define DTV_WDOG_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_WDOG_OK 0
#define DTV_WDOG_EBUSY (-16)  /* RSTC already shows an armed watchdog of somebody else */
#define DTV_WDOG_ENODEV (-19) /* PM block does not answer (not a Pi 5) */
#define DTV_WDOG_EINVAL (-22) /* invalid argument or state */

/* clang-format off */
/* BCM2712 power manager (pm@7d200000, Pectin commit b831063, MIT). */
#define DTV_WDOG_PM_PHYS 0x107d200000ULL /* CPU physical base of BCM2712 PM */
#define DTV_WDOG_PM_SIZE 0x1000u	 /* register window mapped with dtv_platform_map */
#define DTV_WDOG_PASSWORD 0x5a000000u	 /* top byte required on every write */
#define DTV_WDOG_REG_RSTC 0x1cu		 /* reset control */
#define DTV_WDOG_REG_WDOG 0x24u		 /* 20-bit down-counter, 65536 ticks/s */

/* RSTC fields (Pectin commit b831063, Linux drivers/watchdog/bcm2835_wdt.c). */
#define DTV_WDOG_RSTC_WRCFG_MASK 0x00000030u /* bits 5:4: watchdog reset config */
#define DTV_WDOG_RSTC_WRCFG_CLR 0xffffffcfu  /* clear bits 5:4, preserve the rest */
#define DTV_WDOG_RSTC_FULL_RESET 0x00000020u /* bits 5:4 = 0x20: full reset on expiry */
#define DTV_WDOG_RSTC_RESET 0x00000102u	     /* disarm value (written with password) */

/* WDOG counter: 20 bits at 65536 Hz (15.99998 s max -> 15 s whole-second limit). */
#define DTV_WDOG_TIME_MASK 0x000fffffu
#define DTV_WDOG_TICKS_PER_SEC 65536u
#define DTV_WDOG_MIN_SEC 5u
#define DTV_WDOG_MAX_SEC 15u

/* dtv_wdog_beat() stops feeding when no thread of the kernel has run for this long. */
#define DTV_WDOG_STUCK_MS 120000u
/* clang-format on */

/*
 * What the core needs of the board.  rd32, wr32 and now_ms are called from a hard interrupt too
 * (dtv_wdog_beat()), log never is, and the core never waits or sleeps.
 */
struct dtv_wdog_ops {
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void (*wr32)(void *ctx, uint32_t off, uint32_t val);
	uint32_t (*now_ms)(void *ctx); /* wraps: every duration is a difference */
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

struct dtv_wdog_state {
	const struct dtv_wdog_ops *ops;
	void *ctx;
	bool armed;	    /* we armed the counter and have not disarmed it yet */
	bool disarmed;	    /* dtv_wdog_disarm ran */
	bool busy;	    /* refused to arm: RSTC already had an armed watchdog */
	uint32_t timeout_sec; /* armed timeout in seconds (5..15) */
	uint32_t feed_ms;     /* feed period in milliseconds (one third of timeout) */
	uint32_t arm_ms;
	uint32_t last_feed_ms;
	uint32_t feeds;
	uint32_t alive_ms;	/* when a thread of the kernel last ran: dtv_wdog_alive() */
	bool stuck;		/* no thread ran for DTV_WDOG_STUCK_MS: the board is left to reset */
	uint32_t max_feed_gap;	/* the longest time between two feeds, ms */
	uint32_t max_alive_gap; /* the longest time between two dtv_wdog_alive(), ms */
};

/*
 * Parse boot argument dtvwatchdog=N (seconds, 5 to 15).
 * Absent, empty or 0 returns 0 (*clamped = false, *invalid = false): the driver does not start
 * and touches nothing.  Malformed strings return 0 with *invalid = true.  Positive values
 * outside [5, 15] are clamped into [5, 15] with *clamped = true.
 */
uint32_t dtv_wdog_parse_arg(const char *arg, bool *clamped, bool *invalid);

/* Feed period in milliseconds for an armed timeout: one third of timeout_sec. */
uint32_t dtv_wdog_feed_interval_ms(uint32_t timeout_sec);

/*
 * Arm the BCM2712 PM watchdog for timeout_sec (5..15 s).
 * Writes WDOG before RSTC, always with DTV_WDOG_PASSWORD in bits 31:24.
 * Returns:
 *   DTV_WDOG_OK     armed (or timeout_sec == 0: nothing touched, s->armed == false);
 *   DTV_WDOG_ENODEV PM block unreadable (0xffffffff): nothing written, nothing logged;
 *   DTV_WDOG_EBUSY  RSTC already shows an armed watchdog of somebody else: logged, nothing
 *                   written;
 *   DTV_WDOG_EINVAL bad arguments or timeout outside 5..15 (when nonzero).
 */
int dtv_wdog_arm(struct dtv_wdog_state *s, const struct dtv_wdog_ops *ops, void *ctx,
		 uint32_t timeout_sec, uint32_t now_ms);

/*
 * Feed (reload) the counter with timeout_sec * 65536 ticks and the password.
 * No-op returning DTV_WDOG_EINVAL if not armed.
 */
int dtv_wdog_feed(struct dtv_wdog_state *s, uint32_t now_ms);

/* A thread of the kernel ran: said by a thread call, as often as the caller likes. */
void dtv_wdog_alive(struct dtv_wdog_state *s, uint32_t now_ms);

/*
 * The heartbeat, from a hard interrupt: feeds when feed_ms have passed since the last feed.  A
 * busy kernel can keep a thread from running for seconds, not an interrupt, so the threads have
 * DTV_WDOG_STUCK_MS: when none of them ran for so long the heartbeat feeds no more, for good, and
 * the counter resets the board.  Returns whether it fed.
 */
bool dtv_wdog_beat(struct dtv_wdog_state *s, uint32_t now_ms);

/*
 * Disarm the watchdog by writing DTV_WDOG_PASSWORD | DTV_WDOG_RSTC_RESET (0x5a000102) to RSTC.
 * Safe and idempotent: does nothing if we never armed it (so another owner's watchdog is never
 * touched) or if already disarmed.
 */
void dtv_wdog_disarm(struct dtv_wdog_state *s);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_WDOG_H */
