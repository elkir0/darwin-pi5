/*
 * A fake BCM2712 power manager watchdog (pm@7d200000), for a test of kexts/DtvGraphics/dtv_wdog.c
 * on the host.  Built and run by tests/test_dtv_wdog.py, which compiles this file with dtv_wdog.c
 * under ASan and UBSan.
 *
 * The fake runs a 20-bit counter at 65536 ticks/s as time advances, and is strict on purpose:
 *   - every register write must carry password 0x5a000000 in bits 31:24;
 *   - only RSTC (+0x1c) and WDOG (+0x24) may be written, 4-byte aligned;
 *   - arming RSTC with WDOG == 0 triggers an immediate reset (wrong arming order);
 *   - WDOG writes may only set bits 19:0 besides the password;
 *   - when armed (RSTC bits 5:4 == 0x20), advancing time decrements the counter at 65536 ticks/s
 *     and triggers a hardware reset when the counter reaches 0.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_wdog.c"

#define F_LOG_SIZE (16u * 1024u)
#define F_LOG_LINES 64u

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

struct fake_pm {
	bool present;
	uint32_t rstc;	       /* low 24 bits of PM_RSTC */
	uint32_t wdog_ticks;   /* remaining 20-bit counter ticks (65536 ticks/s) */
	uint64_t frac_num;     /* sub-tick remainder (numerator over 1000 ms) */
	uint32_t now_ms;       /* simulated millisecond clock (wraps at 2^32) */
	uint32_t resets;       /* hardware resets triggered by counter reaching 0 */

	struct {
		uint32_t off;
		uint32_t val;
	} writes[256];
	uint32_t nwrites;
	uint32_t nreads;

	char log[F_LOG_SIZE];
	uint32_t log_lines;
	char *log_line[F_LOG_LINES];
};

static bool pm_is_armed(const struct fake_pm *f)
{
	return (f->rstc & DTV_WDOG_RSTC_WRCFG_MASK) == DTV_WDOG_RSTC_FULL_RESET;
}

static uint32_t f_rd32(void *ctx, uint32_t off)
{
	struct fake_pm *f = ctx;

	f->nreads++;
	if (off >= DTV_WDOG_PM_SIZE || (off & 3u) != 0u) {
		printf("FAIL %s:%d: invalid PM read at 0x%x\n", __func__, __LINE__, off);
		failures++;
		return 0xffffffffu;
	}
	if (!f->present) {
		return 0xffffffffu;
	}
	if (off == DTV_WDOG_REG_RSTC) {
		return f->rstc;
	}
	if (off == DTV_WDOG_REG_WDOG) {
		return f->wdog_ticks & DTV_WDOG_TIME_MASK;
	}
	printf("FAIL %s:%d: unexpected PM read at 0x%x\n", __func__, __LINE__, off);
	failures++;
	return 0u;
}

static void f_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake_pm *f = ctx;

	if (off >= DTV_WDOG_PM_SIZE || (off & 3u) != 0u) {
		printf("FAIL %s:%d: invalid PM write at 0x%x\n", __func__, __LINE__, off);
		failures++;
		return;
	}
	/* Every BCM2712 PM register write requires password 0x5a000000 in bits 31:24. */
	if ((val & 0xff000000u) != DTV_WDOG_PASSWORD) {
		printf("FAIL %s:%d: write to +0x%x value 0x%08x lacks password 0x5a000000\n",
		       __func__, __LINE__, off, val);
		failures++;
		return;
	}
	if (off != DTV_WDOG_REG_RSTC && off != DTV_WDOG_REG_WDOG) {
		printf("FAIL %s:%d: write to unexpected PM register +0x%x\n", __func__, __LINE__,
		       off);
		failures++;
		return;
	}
	if (f->nwrites < 256u) {
		f->writes[f->nwrites].off = off;
		f->writes[f->nwrites].val = val;
		f->nwrites++;
	}
	if (!f->present) {
		return;
	}
	if (off == DTV_WDOG_REG_WDOG) {
		if ((val & 0x00f00000u) != 0u) {
			printf("FAIL %s:%d: WDOG write 0x%08x sets bits outside 19:0\n", __func__,
			       __LINE__, val);
			failures++;
		}
		f->wdog_ticks = val & DTV_WDOG_TIME_MASK;
		f->frac_num = 0u;
	} else if (off == DTV_WDOG_REG_RSTC) {
		f->rstc = val & 0x00ffffffu;
		if (pm_is_armed(f) && f->wdog_ticks == 0u) {
			/* Arming RSTC while WDOG is 0 immediately resets the board! */
			f->resets++;
		}
	}
}

static uint32_t f_now_ms(void *ctx)
{
	return ((struct fake_pm *)ctx)->now_ms;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake_pm *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (f->log_lines >= F_LOG_LINES || at + 512u >= F_LOG_SIZE) {
		printf("FAIL %s:%d: watchdog log overflow\n", __func__, __LINE__);
		failures++;
		return;
	}
	f->log_line[f->log_lines] = f->log + at;
	va_start(ap, fmt);
	vsnprintf(f->log + at, 480u, fmt, ap);
	va_end(ap);
	f->log_lines++;
}

static const struct dtv_wdog_ops kOps = {f_rd32, f_wr32, f_now_ms, f_log};

static void pm_reset(struct fake_pm *f)
{
	memset(f, 0, sizeof(*f));
	f->present = true;
	f->rstc = 0x00000102u; /* disarmed default */
	f->wdog_ticks = 0u;
	f->now_ms = 1000u;
}

/* Advance simulated time by ms milliseconds and decrement the hardware counter if armed. */
static void pm_advance(struct fake_pm *f, uint32_t ms)
{
	f->now_ms += ms;
	if (!pm_is_armed(f)) {
		return;
	}
	/* Exact ticks elapsed: (ms * 65536 + frac_num) / 1000. */
	{
		uint64_t num = (uint64_t)ms * (uint64_t)DTV_WDOG_TICKS_PER_SEC + f->frac_num;
		uint64_t ticks = num / 1000u;

		f->frac_num = num % 1000u;
		if (ticks >= f->wdog_ticks) {
			f->wdog_ticks = 0u;
			f->resets++;
		} else {
			f->wdog_ticks -= (uint32_t)ticks;
		}
	}
}

/* ---- Scenarios ------------------------------------------------------------------------------ */

static void test_parse_arg(void)
{
	bool clamped, invalid;

	CHECK(dtv_wdog_parse_arg(NULL, &clamped, &invalid) == 0u && !clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("", &clamped, &invalid) == 0u && !clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("0", &clamped, &invalid) == 0u && !clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("00", &clamped, &invalid) == 0u && !clamped && !invalid);

	/* Valid range 5..15: exact, never clamped. */
	CHECK(dtv_wdog_parse_arg("5", &clamped, &invalid) == 5u && !clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("9", &clamped, &invalid) == 9u && !clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("15", &clamped, &invalid) == 15u && !clamped && !invalid);

	/* Positive values outside [5, 15] clamp cleanly into [5, 15]. */
	CHECK(dtv_wdog_parse_arg("1", &clamped, &invalid) == 5u && clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("4", &clamped, &invalid) == 5u && clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("16", &clamped, &invalid) == 15u && clamped && !invalid);
	CHECK(dtv_wdog_parse_arg("9999999999", &clamped, &invalid) == 15u && clamped && !invalid);

	/* Malformed strings return 0 and mark invalid (never arm on garbage). */
	CHECK(dtv_wdog_parse_arg("-5", &clamped, &invalid) == 0u && !clamped && invalid);
	CHECK(dtv_wdog_parse_arg("abc", &clamped, &invalid) == 0u && !clamped && invalid);
	CHECK(dtv_wdog_parse_arg("10s", &clamped, &invalid) == 0u && !clamped && invalid);
	CHECK(dtv_wdog_parse_arg(" 10", &clamped, &invalid) == 0u && !clamped && invalid);
}

static void test_off_touches_nothing(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;

	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 0u, f.now_ms) == DTV_WDOG_OK);
	CHECK(!s.armed);
	CHECK(f.nreads == 0u);
	CHECK(f.nwrites == 0u);
	CHECK(f.log_lines == 0u);
	CHECK(dtv_wdog_feed(&s, f.now_ms + 1000u) == DTV_WDOG_EINVAL);
	dtv_wdog_disarm(&s);
	CHECK(f.nwrites == 0u);
	pm_advance(&f, 60000u);
	CHECK(f.resets == 0u);
}

static void test_absent_hardware(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;

	pm_reset(&f);
	f.present = false;
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_ENODEV);
	CHECK(!s.armed);
	CHECK(f.nwrites == 0u);
	CHECK(f.log_lines == 0u); /* non-Pi gives up quietly */
	dtv_wdog_disarm(&s);
	CHECK(f.nwrites == 0u);
}

static void test_arm_order_and_password(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t i;

	pm_reset(&f);
	/* Non-WRCFG bits in RSTC (e.g. 0x00001102) must be preserved when arming. */
	f.rstc = 0x00001102u;
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 12u, f.now_ms) == DTV_WDOG_OK);
	CHECK(s.armed);
	CHECK(s.timeout_sec == 12u);
	CHECK(s.feed_ms == 4000u);
	CHECK(f.resets == 0u);
	CHECK(f.nwrites == 2u);
	/* WDOG MUST be written before RSTC so an empty counter cannot trigger an instant reset. */
	CHECK(f.writes[0].off == DTV_WDOG_REG_WDOG);
	CHECK(f.writes[0].val == (DTV_WDOG_PASSWORD | (12u << 16)));
	CHECK(f.writes[1].off == DTV_WDOG_REG_RSTC);
	CHECK(f.writes[1].val == (DTV_WDOG_PASSWORD | 0x00001122u));
	CHECK(f.wdog_ticks == (12u << 16));
	CHECK(pm_is_armed(&f));
	CHECK(f.log_lines == 1u);
	CHECK(strstr(f.log, "watchdog armed") != NULL);

	/* Every single write carries the password in the top byte. */
	for (i = 0u; i < f.nwrites; i++) {
		CHECK((f.writes[i].val & 0xff000000u) == DTV_WDOG_PASSWORD);
	}

	/* Out-of-range timeouts passed directly to dtv_wdog_arm are refused. */
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 4u, f.now_ms) == DTV_WDOG_EINVAL);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 16u, f.now_ms) == DTV_WDOG_EINVAL);
}

static void test_fed_in_time_and_late(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t i;

	/* 15 s timeout: feed period = 5000 ms (one third). */
	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_OK);
	CHECK(s.feed_ms == 5000u);

	/* Regular feeding for 20 periods (100 s): never resets, counter stays >= 10 s. */
	for (i = 0u; i < 20u; i++) {
		pm_advance(&f, s.feed_ms);
		CHECK(f.resets == 0u);
		CHECK(f.wdog_ticks >= (10u << 16));
		CHECK(dtv_wdog_feed(&s, f.now_ms) == DTV_WDOG_OK);
		CHECK(f.wdog_ticks == (15u << 16));
	}
	CHECK(s.feeds == 20u);

	/* A feed delayed by a full extra period (2 periods since last feed = 10 s): still 5 s left. */
	pm_advance(&f, 2u * s.feed_ms);
	CHECK(f.resets == 0u);
	CHECK(f.wdog_ticks >= (5u << 16));
	CHECK(dtv_wdog_feed(&s, f.now_ms) == DTV_WDOG_OK);
	CHECK(f.wdog_ticks == (15u << 16));

	/* 5 s timeout: feed period = 1666 ms; even a feed 2 full periods late after its due time
	 * (3 * 1666 = 4998 ms elapsed) arrives before the 5000 ms hardware counter expires! */
	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 5u, f.now_ms) == DTV_WDOG_OK);
	CHECK(s.feed_ms == 1666u);
	pm_advance(&f, 3u * s.feed_ms);
	CHECK(f.resets == 0u);
	CHECK(f.wdog_ticks > 0u);
	CHECK(dtv_wdog_feed(&s, f.now_ms) == DTV_WDOG_OK);
	CHECK(f.wdog_ticks == (5u << 16));

	/* Verify every feed write carried the password. */
	for (i = 0u; i < f.nwrites; i++) {
		CHECK((f.writes[i].val & 0xff000000u) == DTV_WDOG_PASSWORD);
	}
}

static void test_expires_without_feeds(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;

	/* Modeling a panic, frozen kernel or dead scheduler: feeding stops and the counter runs out. */
	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 10u, f.now_ms) == DTV_WDOG_OK);
	pm_advance(&f, 9999u);
	CHECK(f.resets == 0u);
	CHECK(f.wdog_ticks > 0u);
	pm_advance(&f, 1u);
	CHECK(f.resets == 1u);
	CHECK(f.wdog_ticks == 0u);
}

static void test_disarm_on_shutdown(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t writes_after_disarm;

	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 5u, f.now_ms) == DTV_WDOG_OK);
	pm_advance(&f, s.feed_ms);
	CHECK(dtv_wdog_feed(&s, f.now_ms) == DTV_WDOG_OK);

	/* Shutdown / stop disarms with 0x5a000102 so a slow shutdown is never cut. */
	dtv_wdog_disarm(&s);
	CHECK(!s.armed);
	CHECK(s.disarmed);
	CHECK(!pm_is_armed(&f));
	CHECK(f.writes[f.nwrites - 1u].off == DTV_WDOG_REG_RSTC);
	CHECK(f.writes[f.nwrites - 1u].val == (DTV_WDOG_PASSWORD | DTV_WDOG_RSTC_RESET));
	CHECK(strstr(f.log, "disarmed") != NULL);

	/* Even a 60 s shutdown never triggers a reset once disarmed. */
	pm_advance(&f, 60000u);
	CHECK(f.resets == 0u);

	/* Idempotent: calling disarm again (e.g. stop after systemWillShutdown) writes nothing,
	 * and a late feed does nothing either. */
	writes_after_disarm = f.nwrites;
	dtv_wdog_disarm(&s);
	CHECK(dtv_wdog_feed(&s, f.now_ms) == DTV_WDOG_EINVAL);
	CHECK(f.nwrites == writes_after_disarm);
}

static void test_refuse_already_armed(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t wrcfg_vals[3] = {0x10u, 0x20u, 0x30u};
	uint32_t i;

	for (i = 0u; i < 3u; i++) {
		pm_reset(&f);
		f.rstc = 0x00000102u | wrcfg_vals[i];
		f.wdog_ticks = 10u << 16;

		CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_EBUSY);
		CHECK(!s.armed);
		CHECK(s.busy);
		CHECK(f.nwrites == 0u); /* touched nothing */
		CHECK(f.log_lines == 1u);
		CHECK(strstr(f.log, "refusing to arm") != NULL);

		/* Stopping / shutting down after refusing MUST NOT disarm the other owner's watchdog! */
		dtv_wdog_disarm(&s);
		CHECK(f.nwrites == 0u);
		CHECK(f.rstc == (0x00000102u | wrcfg_vals[i]));
	}
}

static void test_clock_wrap(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;

	pm_reset(&f);
	f.now_ms = 0xfffff800u;
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 9u, f.now_ms) == DTV_WDOG_OK);
	CHECK(s.feed_ms == 3000u);
	pm_advance(&f, s.feed_ms);
	CHECK(f.now_ms < 0x1000u); /* wrapped past 2^32 */
	CHECK(f.resets == 0u);
	CHECK(dtv_wdog_feed(&s, f.now_ms) == DTV_WDOG_OK);
	CHECK(f.wdog_ticks == (9u << 16));
	dtv_wdog_disarm(&s);
	CHECK(f.resets == 0u);
}

/* The heartbeat of an interrupt, one a second, with threads that run and threads that do not. */
static void test_beat_with_busy_threads(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t i;

	pm_reset(&f);
	f.now_ms = 0xffff0000u; /* and the clock wraps on the way */
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_OK);
	/* An hour in which a thread runs only once in 100 seconds: the board is never reset. */
	for (i = 1u; i <= 3600u; i++) {
		pm_advance(&f, 1000u);
		(void)dtv_wdog_beat(&s, f.now_ms);
		if (i % 100u == 0u) {
			dtv_wdog_alive(&s, f.now_ms);
		}
	}
	CHECK(f.resets == 0u && !s.stuck);
	CHECK(s.feeds == 3600u / 5u);
	CHECK(s.max_feed_gap == 5000u && s.max_alive_gap == 100000u);
	/* A thread that says it is alive a little after the interrupt read its clock: no silence. */
	dtv_wdog_alive(&s, f.now_ms + 3u);
	(void)dtv_wdog_beat(&s, f.now_ms);
	CHECK(!s.stuck);
}

static void test_beat_without_threads(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t i;

	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_OK);
	for (i = 0u; i < 120u; i++) {
		pm_advance(&f, 1000u);
		(void)dtv_wdog_beat(&s, f.now_ms);
	}
	CHECK(!s.stuck && f.resets == 0u);
	for (i = 0u; i < 20u && f.resets == 0u; i++) {
		pm_advance(&f, 1000u);
		(void)dtv_wdog_beat(&s, f.now_ms);
	}
	CHECK(s.stuck);
	CHECK(f.resets == 1u);
	CHECK(i <= 16u); /* 15 seconds after the last feed */
	/* A thread that comes back too late does not change it. */
	dtv_wdog_alive(&s, f.now_ms);
	CHECK(!dtv_wdog_beat(&s, f.now_ms));
}

/* A panic ends the heartbeat, and a disarmed counter is not fed any more. */
static void test_beat_ends(void)
{
	struct fake_pm f;
	struct dtv_wdog_state s;
	uint32_t written;

	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_OK);
	pm_advance(&f, 4999u);
	CHECK(!dtv_wdog_beat(&s, f.now_ms)); /* not due yet */
	pm_advance(&f, 1u);
	CHECK(dtv_wdog_beat(&s, f.now_ms));
	pm_advance(&f, 15001u); /* no beat for 15 seconds */
	CHECK(f.resets == 1u);

	pm_reset(&f);
	CHECK(dtv_wdog_arm(&s, &kOps, &f, 15u, f.now_ms) == DTV_WDOG_OK);
	dtv_wdog_disarm(&s);
	written = f.nwrites;
	pm_advance(&f, 60000u);
	CHECK(!dtv_wdog_beat(&s, f.now_ms));
	CHECK(f.nwrites == written && f.resets == 0u);
	CHECK(!dtv_wdog_beat(NULL, 0u));
	dtv_wdog_alive(NULL, 0u);
}

int main(void)
{
	test_parse_arg();
	test_off_touches_nothing();
	test_absent_hardware();
	test_arm_order_and_password();
	test_fed_in_time_and_late();
	test_expires_without_feeds();
	test_disarm_on_shutdown();
	test_refuse_already_armed();
	test_clock_wrap();
	test_beat_with_busy_threads();
	test_beat_without_threads();
	test_beat_ends();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
