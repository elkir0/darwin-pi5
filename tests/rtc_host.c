/*
 * A fake firmware RTC, for a test of iokit/Kernel/arm/dtv_rtc.c on the host.
 * Built and run by tests/test_rtc.py, which compiles this file with
 * dtv_rtc.c included, under ASan and UBSan.
 *
 * The fake answers the core's single op, fw_property(), with the semantics
 * of the VideoCore GET/SET_RTC_REG tags (Linux drivers/rtc/rtc-rpi.c): a get
 * reads {reg, 0} and answers {reg, value}; a set writes {reg, value}.  It is
 * strict on purpose: it fails the test when the core writes any register but
 * RTC_TIME (the charge voltage of a battery is a safety matter, and the
 * alarm can switch the board on), when it writes a time before the floor,
 * or when it writes more often than the policy allows.
 *
 * The scenarios cover: a read of the time and of the battery voltage, a
 * write that the policy allows, a write skipped by the debounce (too soon,
 * too close), a write refused because it is before the floor, a write
 * refused because it is too far ahead, the first write always allowed, a
 * write after the window always allowed, a real step within the window
 * allowed, and the firmware refusing a call.
 *
 * Every check prints one line on failure; the last line is "N checks, F
 * failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_rtc.c"

#define FAKE_FLOOR 1796083200ull /* 2026-12-01 00:00 UTC, before any build */

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                       \
	do {                                                                                   \
		checks++;                                                                      \
		if (!(condition)) {                                                            \
			failures++;                                                            \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);            \
		}                                                                              \
	} while (0)

/* ---- The fake firmware ------------------------------------------------------------------ */

struct fake {
	/* The registers of the PMIC's RTC, as the firmware holds them. */
	uint32_t regs[8];
	/* Observation. */
	uint32_t gets;         /* GET_RTC_REG calls */
	uint32_t sets;         /* SET_RTC_REG calls */
	uint32_t last_set_reg; /* the register of the last SET (must be RTC_TIME) */
	uint32_t last_set_val;
	bool fail_next;        /* the next call fails (firmware refuses) */
	uint64_t now_us;
	/* Every SET ever made, for the "never but RTC_TIME" check. */
	uint32_t set_regs[64];
	uint32_t set_count;
};

static struct fake g_fake;

static void
fake_reset(struct fake *f)
{
	memset(f, 0, sizeof(*f));
}

static int
fake_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = (struct fake *)ctx;
	uint32_t *v = (uint32_t *)value;
	uint32_t reg;

	if (bytes != 8u) {
		printf("FAIL %s: call of %u bytes, not 8\n", __func__, bytes);
		failures++;
		return DTV_RTC_EINVAL;
	}
	if (f->fail_next) {
		f->fail_next = false;
		return DTV_RTC_EIO;
	}
	reg = v[0];
	if (reg > 7u) {
		printf("FAIL %s: register %u out of range\n", __func__, reg);
		failures++;
		return DTV_RTC_EINVAL;
	}
	switch (tag) {
	case DTV_RTC_TAG_GET:
		f->gets++;
		v[1] = f->regs[reg];
		return DTV_RTC_OK;
	case DTV_RTC_TAG_SET:
		f->sets++;
		f->last_set_reg = reg;
		f->last_set_val = v[1];
		if (f->set_count < 64u) {
			f->set_regs[f->set_count++] = reg;
		}
		/*
		 * Strict: the core must never write any register but RTC_TIME.
		 * The charge voltage of a battery is a safety matter, and the
		 * alarm can switch the board on.
		 */
		if (reg != DTV_RTC_REG_TIME) {
			printf("FAIL %s: SET of register %u, not RTC_TIME (%u)\n",
			    __func__, reg, DTV_RTC_REG_TIME);
			failures++;
			return DTV_RTC_EINVAL;
		}
		f->regs[reg] = v[1];
		return DTV_RTC_OK;
	default:
		printf("FAIL %s: unknown tag 0x%08x\n", __func__, tag);
		failures++;
		return DTV_RTC_EINVAL;
	}
}

static uint64_t
fake_now_us(void *ctx)
{
	struct fake *f = (struct fake *)ctx;

	return f->now_us;
}

static void
fake_log(void *ctx __unused, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

static const struct dtv_rtc_ops fake_ops = {
	.fw_property = fake_fw_property,
	.now_us = fake_now_us,
	.log = fake_log,
};

/* ---- The test harness -------------------------------------------------------------------- */

static void
fake_setup_rtc(struct dtv_rtc *rtc, struct fake *f, uint64_t floor_secs)
{
	memset(rtc, 0, sizeof(*rtc));
	rtc->ops = &fake_ops;
	rtc->ctx = f;
	rtc->floor_secs = floor_secs;
}

static void
test_read_time(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	uint32_t epoch = 0;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->regs[DTV_RTC_REG_TIME] = 1796083300u; /* floor + 100 s */

	rc = dtv_rtc_read_time(&rtc, &epoch);
	CHECK(rc == DTV_RTC_OK);
	CHECK(epoch == 1796083300u);
	CHECK(f->gets == 1u);
	CHECK(f->sets == 0u); /* a read never writes */
}

static void
test_read_battery(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	uint32_t uv = 0;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->regs[DTV_RTC_REG_BBAT_VOLTS] = 3100000u; /* 3.1 V in microvolts */

	rc = dtv_rtc_read_battery_uv(&rtc, &uv);
	CHECK(rc == DTV_RTC_OK);
	CHECK(uv == 3100000u);
	CHECK(f->sets == 0u);
}

static void
test_time_valid(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);

	CHECK(dtv_rtc_time_valid(&rtc, (uint32_t)FAKE_FLOOR));
	CHECK(dtv_rtc_time_valid(&rtc, (uint32_t)(FAKE_FLOOR + 100u)));
	CHECK(!dtv_rtc_time_valid(&rtc, (uint32_t)(FAKE_FLOOR - 1u)));
	CHECK(!dtv_rtc_time_valid(&rtc, 0u)); /* 1970: a battery-less board */
	/* Ten years ahead is the limit. */
	CHECK(dtv_rtc_time_valid(&rtc, (uint32_t)(FAKE_FLOOR + DTV_RTC_MAX_AHEAD_SECS)));
	CHECK(!dtv_rtc_time_valid(&rtc,
	    (uint32_t)(FAKE_FLOOR + DTV_RTC_MAX_AHEAD_SECS + 1u)));
	CHECK(!dtv_rtc_time_valid(NULL, (uint32_t)FAKE_FLOOR));
}

static void
test_write_first_always(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;

	/* The first write is always allowed. */
	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 500u));
	CHECK(rc == DTV_RTC_OK);
	CHECK(f->sets == 1u);
	CHECK(f->last_set_reg == DTV_RTC_REG_TIME);
	CHECK(f->last_set_val == (uint32_t)(FAKE_FLOOR + 500u));
	CHECK(f->regs[DTV_RTC_REG_TIME] == (uint32_t)(FAKE_FLOOR + 500u));
	CHECK(rtc.written);
}

static void
test_write_debounced(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;

	/* First write at t=1s. */
	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 500u));
	CHECK(rc == DTV_RTC_OK);
	CHECK(f->sets == 1u);

	/*
	 * 10 s later, a time 1 s from where the clock is (500 + 10 = 510,
	 * asked 511): within the window and less than 2 s off, skipped.
	 */
	f->now_us = 11000000ull;
	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 511u));
	CHECK(rc == DTV_RTC_OK); /* skipped is not an error */
	CHECK(f->sets == 1u);    /* but nothing was written */

	/*
	 * 10 s later, a time 5 s from where the clock is (510, asked 515):
	 * a real step, written even within the window.
	 */
	f->now_us = 11000000ull;
	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 515u));
	CHECK(rc == DTV_RTC_OK);
	CHECK(f->sets == 2u);
	CHECK(f->last_set_val == (uint32_t)(FAKE_FLOOR + 515u));
}

static void
test_write_after_window(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;

	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 500u));
	CHECK(rc == DTV_RTC_OK);
	CHECK(f->sets == 1u);

	/* 61 s later: outside the one-minute window, always written. */
	f->now_us = 62000000ull;
	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 501u));
	CHECK(rc == DTV_RTC_OK);
	CHECK(f->sets == 2u);
}

static void
test_write_before_floor_refused(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;

	/* A time before the floor is never written. */
	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR - 1u));
	CHECK(rc == DTV_RTC_EINVAL);
	CHECK(f->sets == 0u);

	rc = dtv_rtc_write_time(&rtc, 0u); /* 1970 */
	CHECK(rc == DTV_RTC_EINVAL);
	CHECK(f->sets == 0u);
}

static void
test_write_too_far_ahead_refused(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;

	/* More than ten years ahead of the floor is never written. */
	rc = dtv_rtc_write_time(&rtc,
	    (uint32_t)(FAKE_FLOOR + DTV_RTC_MAX_AHEAD_SECS + 1u));
	CHECK(rc == DTV_RTC_EINVAL);
	CHECK(f->sets == 0u);
}

static void
test_write_firmware_error(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;
	f->fail_next = true;

	rc = dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 500u));
	CHECK(rc == DTV_RTC_EIO);
	/* A failed write is not recorded in the limiter. */
	CHECK(!rtc.written);
}

static void
test_never_writes_other_registers(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	uint32_t epoch = 0;
	uint32_t uv = 0;
	uint32_t i;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);
	f->now_us = 1000000ull;

	/*
	 * Exercise every function of the core that could write: the reads, and
	 * several writes across the policy's decisions.  Not one SET may name
	 * a register but RTC_TIME.
	 */
	(void)dtv_rtc_read_time(&rtc, &epoch);
	(void)dtv_rtc_read_battery_uv(&rtc, &uv);
	for (i = 0u; i < 10u; i++) {
		f->now_us += 70000000ull; /* outside the window each time */
		(void)dtv_rtc_write_time(&rtc, (uint32_t)(FAKE_FLOOR + 1000u + i));
	}
	CHECK(f->set_count == f->sets);
	for (i = 0u; i < f->set_count; i++) {
		CHECK(f->set_regs[i] == DTV_RTC_REG_TIME);
	}
	/* The core has no function that writes another register: the fake
	 * would have failed the test above if one was called. */
	CHECK(f->sets == 10u);
}

static void
test_bad_args(void)
{
	struct dtv_rtc rtc;
	struct fake *f = &g_fake;
	uint32_t epoch = 0;
	int rc;

	fake_reset(f);
	fake_setup_rtc(&rtc, f, FAKE_FLOOR);

	rc = dtv_rtc_read_time(NULL, &epoch);
	CHECK(rc == DTV_RTC_EINVAL);
	rc = dtv_rtc_read_time(&rtc, NULL);
	CHECK(rc == DTV_RTC_EINVAL);
	rc = dtv_rtc_write_time(NULL, (uint32_t)FAKE_FLOOR);
	CHECK(rc == DTV_RTC_EINVAL);
	CHECK(f->sets == 0u);
	CHECK(f->gets == 0u);
}

int
main(void)
{
	test_read_time();
	test_read_battery();
	test_time_valid();
	test_write_first_always();
	test_write_debounced();
	test_write_after_window();
	test_write_before_floor_refused();
	test_write_too_far_ahead_refused();
	test_write_firmware_error();
	test_never_writes_other_registers();
	test_bad_args();

	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
