/*
 * The hardware watchdog of BCM2712 (pm@7d200000), in darwin-pi5: the core (see dtv_wdog.h).
 *
 * Register layout and arming sequence after Pectin, platform/bcm2712/vc_mailbox.cpp, commit
 * b831063 (MIT): password 0x5a000000 in the top byte of every write, WDOG at +0x24 (20 bits,
 * 65536 ticks/s, 15 s max) written before RSTC at +0x1c (bits 5:4 = 0x20 for full reset;
 * 0x102 disarms).
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_wdog.h"

#include <stddef.h>
#include <string.h>

uint32_t dtv_wdog_parse_arg(const char *arg, bool *clamped, bool *invalid)
{
	uint32_t val = 0u;
	const char *p;

	if (clamped != NULL) {
		*clamped = false;
	}
	if (invalid != NULL) {
		*invalid = false;
	}
	if (arg == NULL || arg[0] == '\0') {
		return 0u;
	}
	for (p = arg; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			if (invalid != NULL) {
				*invalid = true;
			}
			return 0u;
		}
		if (val <= 1000u) {
			val = val * 10u + (uint32_t)(*p - '0');
		}
	}
	if (val == 0u) {
		return 0u;
	}
	if (val < DTV_WDOG_MIN_SEC) {
		if (clamped != NULL) {
			*clamped = true;
		}
		return DTV_WDOG_MIN_SEC;
	}
	if (val > DTV_WDOG_MAX_SEC) {
		if (clamped != NULL) {
			*clamped = true;
		}
		return DTV_WDOG_MAX_SEC;
	}
	return val;
}

uint32_t dtv_wdog_feed_interval_ms(uint32_t timeout_sec)
{
	return (timeout_sec * 1000u) / 3u;
}

static uint32_t wdog_word(uint32_t timeout_sec)
{
	uint32_t ticks = (timeout_sec * DTV_WDOG_TICKS_PER_SEC) & DTV_WDOG_TIME_MASK;

	return DTV_WDOG_PASSWORD | ticks;
}

int dtv_wdog_arm(struct dtv_wdog_state *s, const struct dtv_wdog_ops *ops, void *ctx,
		 uint32_t timeout_sec, uint32_t now_ms)
{
	uint32_t rstc;

	if (s == NULL) {
		return DTV_WDOG_EINVAL;
	}
	memset(s, 0, sizeof(*s));
	if (timeout_sec == 0u) {
		return DTV_WDOG_OK;
	}
	if (ops == NULL || ops->rd32 == NULL || ops->wr32 == NULL || ops->now_ms == NULL ||
	    ops->log == NULL || timeout_sec < DTV_WDOG_MIN_SEC || timeout_sec > DTV_WDOG_MAX_SEC) {
		return DTV_WDOG_EINVAL;
	}

	s->ops = ops;
	s->ctx = ctx;

	rstc = ops->rd32(ctx, DTV_WDOG_REG_RSTC);
	if (rstc == 0xffffffffu) {
		/* Absent hardware (not a Pi 5): give up quietly, touch nothing. */
		return DTV_WDOG_ENODEV;
	}
	if ((rstc & DTV_WDOG_RSTC_WRCFG_MASK) != 0u) {
		/* Another owner already armed the PM watchdog: refuse and touch nothing. */
		s->busy = true;
		ops->log(ctx,
			 "dtv wdog: RSTC 0x%x already shows an armed watchdog (wrcfg 0x%x): "
			 "refusing to arm\n",
			 rstc, rstc & DTV_WDOG_RSTC_WRCFG_MASK);
		return DTV_WDOG_EBUSY;
	}

	s->timeout_sec = timeout_sec;
	s->feed_ms = dtv_wdog_feed_interval_ms(timeout_sec);
	s->arm_ms = now_ms;
	s->last_feed_ms = now_ms;
	s->alive_ms = now_ms;

	/*
	 * Load WDOG BEFORE arming RSTC (Pectin commit b831063, MIT): if WDOG held 0 from a
	 * previous boot, enabling WRCFG first would trigger an immediate reset.
	 */
	ops->wr32(ctx, DTV_WDOG_REG_WDOG, wdog_word(timeout_sec));
	ops->wr32(ctx, DTV_WDOG_REG_RSTC,
		  DTV_WDOG_PASSWORD | (rstc & DTV_WDOG_RSTC_WRCFG_CLR) | DTV_WDOG_RSTC_FULL_RESET);
	s->armed = true;

	ops->log(ctx,
		 "dtv wdog: BCM2712 PM watchdog armed (timeout=%us, feed=%ums)\n",
		 s->timeout_sec, s->feed_ms);
	return DTV_WDOG_OK;
}

int dtv_wdog_feed(struct dtv_wdog_state *s, uint32_t now_ms)
{
	if (s == NULL || !s->armed) {
		return DTV_WDOG_EINVAL;
	}
	s->ops->wr32(s->ctx, DTV_WDOG_REG_WDOG, wdog_word(s->timeout_sec));
	if (now_ms - s->last_feed_ms > s->max_feed_gap) {
		s->max_feed_gap = now_ms - s->last_feed_ms;
	}
	s->last_feed_ms = now_ms;
	s->feeds++;
	return DTV_WDOG_OK;
}

void dtv_wdog_alive(struct dtv_wdog_state *s, uint32_t now_ms)
{
	if (s == NULL || !s->armed) {
		return;
	}
	if (now_ms - s->alive_ms > s->max_alive_gap) {
		s->max_alive_gap = now_ms - s->alive_ms;
	}
	s->alive_ms = now_ms;
}

bool dtv_wdog_beat(struct dtv_wdog_state *s, uint32_t now_ms)
{
	uint32_t silent;

	if (s == NULL || !s->armed || s->stuck) {
		return false;
	}
	/* the thread may have written alive_ms after now_ms was read: that is no silence */
	silent = now_ms - s->alive_ms;
	if (silent > DTV_WDOG_STUCK_MS && silent < 0x80000000u) {
		s->stuck = true;
		return false;
	}
	if (now_ms - s->last_feed_ms < s->feed_ms) {
		return false;
	}
	return dtv_wdog_feed(s, now_ms) == DTV_WDOG_OK;
}

void dtv_wdog_disarm(struct dtv_wdog_state *s)
{
	if (s == NULL || !s->armed) {
		return;
	}
	s->ops->wr32(s->ctx, DTV_WDOG_REG_RSTC, DTV_WDOG_PASSWORD | DTV_WDOG_RSTC_RESET);
	s->armed = false;
	s->disarmed = true;
	s->ops->log(s->ctx, "dtv wdog: BCM2712 PM watchdog disarmed (%u feeds)\n", s->feeds);
}
