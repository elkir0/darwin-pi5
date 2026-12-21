/*
 * A host test of the clock governor kexts/DtvGraphics/dtv_clockgov.c (the pure logic of
 * DtvClock's dtvclock=3, Pectin's cpu_dvfs_governor.hpp ported to C11, MIT, commit 3c57ff2)
 * and of dtv_clock.c's dtv_clock_set_arm, the one-level write the governor makes.  Built and
 * run by tests/test_dtv_clockgov.py, which compiles this file with both cores under
 * AddressSanitizer and UndefinedBehaviorSanitizer.
 *
 * The governor core is pure logic: no fake is needed for it, the scenarios drive its
 * functions directly.  dtv_clock_set_arm reaches the firmware through struct dtv_clock_ops,
 * so a small strict fake answers it: it fails the test on a SET_CLOCK_RATE to a clock other
 * than ARM, on a rate outside the announced [min, max], on a skip_setting_turbo other than 0,
 * on a wrong byte count, and on any tag the governor's write does not use; it records every
 * SET whether or not it honours it, so "no SET at all" is checkable, and it models a firmware
 * that caps the rate it actually sets and answers that.
 *
 * The scenarios cover Pectin's cases: the table from the firmware's bounds (never a level
 * above the max), the cap and the nearest level, the answered-rate check, the sampling
 * arithmetic with the idle ticks wrapping at 32 bits, a steady load settling on one level
 * without cycling, a burst boosting at once, the hold after a boost, the levels clamped to
 * the bounds, the one-step hysteresis, the summary line, and the governor's write over the
 * fake (clamped, refused without a call, the answered rate recorded, never out of range,
 * never another clock).
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dtv_clockgov.c"
#include "dtv_clock.c"

#define F_MHZ 1000000u
#define F_SETS 32u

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

/* ---- The fake firmware, for dtv_clock_set_arm only ------------------------------------------ */

struct fake {
	uint32_t arm_min_hz, arm_max_hz;
	uint32_t arm_set_max_hz; /* what the fake actually allows in SET (0 = the announced max) */
	int rc_min, rc_max, rc_set;
	bool bad_id; /* every reply echoes another id */
	struct {
		uint32_t id, rate, skip;
	} sets[F_SETS];
	uint32_t nsets;
	uint32_t fw_calls;
};

static int f_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = ctx;
	uint32_t *w = value;

	f->fw_calls++;
	switch (tag) {
	case DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE:
	case DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE:
		if (bytes != 8u || w[0] != DTV_CLOCK_ID_ARM) {
			printf("FAIL %s:%d: tag 0x%x: %u bytes, id %u\n", __func__, __LINE__, tag,
			       bytes, w[0]);
			failures++;
			return -5;
		}
		if (tag == DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE && f->rc_min != 0) {
			return f->rc_min;
		}
		if (tag == DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE && f->rc_max != 0) {
			return f->rc_max;
		}
		w[1] = (tag == DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE) ? f->arm_min_hz : f->arm_max_hz;
		break;
	case DTV_CLOCK_TAG_SET_CLOCK_RATE:
		if (bytes != 12u) {
			printf("FAIL %s:%d: SET_CLOCK_RATE: %u bytes, not 12\n", __func__, __LINE__,
			       bytes);
			failures++;
			return -5;
		}
		if (w[0] != DTV_CLOCK_ID_ARM) {
			printf("FAIL %s:%d: SET_CLOCK_RATE to clock %u: the governor writes ARM "
			       "only\n",
			       __func__, __LINE__, w[0]);
			failures++;
			return -5;
		}
		if (w[2] != 0u) {
			printf("FAIL %s:%d: SET_CLOCK_RATE: skip_setting_turbo %u, not 0\n",
			       __func__, __LINE__, w[2]);
			failures++;
			return -5;
		}
		if (w[1] < f->arm_min_hz || w[1] > f->arm_max_hz) {
			printf("FAIL %s:%d: SET ARM %u Hz outside [%u, %u]\n", __func__, __LINE__,
			       w[1], f->arm_min_hz, f->arm_max_hz);
			failures++;
			return -5;
		}
		if (f->nsets >= F_SETS) {
			printf("FAIL %s:%d: more than %u SET calls\n", __func__, __LINE__, F_SETS);
			failures++;
			return -5;
		}
		f->sets[f->nsets].id = w[0];
		f->sets[f->nsets].rate = w[1];
		f->sets[f->nsets].skip = w[2];
		f->nsets++;
		if (f->rc_set != 0) {
			return f->rc_set;
		}
		/* The rate actually set: capped by what the fake allows, and answered. */
		if (f->arm_set_max_hz != 0u && w[1] > f->arm_set_max_hz) {
			w[1] = f->arm_set_max_hz;
		}
		return 0;
	default:
		printf("FAIL %s:%d: property tag 0x%x is not one the governor's write uses\n",
		       __func__, __LINE__, tag);
		failures++;
		return -5;
	}
	if (f->bad_id) {
		w[0] += 1u; /* the reply echoes another id: not believed */
	}
	return 0;
}

static const struct dtv_clock_ops kOps = {f_fw_property};

static void fake_reset(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	f->arm_min_hz = 1500u * F_MHZ;
	f->arm_max_hz = 2400u * F_MHZ;
}

static void state_init(struct dtv_clock_state *s, struct fake *f)
{
	memset(s, 0, sizeof(*s));
	s->ops = &kOps;
	s->ctx = f;
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static void test_table_from_the_firmware_bounds(void)
{
	struct dtv_clockgov_table t;
	uint32_t i;

	/* A stock Pi 5: 1500..2400 MHz in 100 MHz steps, the max the top level. */
	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	CHECK(t.count == 10u);
	CHECK(t.hz[0] == 1500u * F_MHZ);
	CHECK(t.hz[t.count - 1u] == 2400u * F_MHZ);
	for (i = 0u; i + 1u < t.count; i++) {
		CHECK(t.hz[i + 1u] - t.hz[i] == DTV_CLOCKGOV_STEP_HZ);
	}

	/* The firmware did not answer: no table, the governor must not run. */
	dtv_clockgov_build_table(1500u * F_MHZ, 0u, &t);
	CHECK(t.count == 0u);
	dtv_clockgov_build_table(0u, 0u, &t);
	CHECK(t.count == 0u);

	/* No usable min: the single level is the max. */
	dtv_clockgov_build_table(0u, 2400u * F_MHZ, &t);
	CHECK(t.count == 1u && t.hz[0] == 2400u * F_MHZ);
	dtv_clockgov_build_table(2400u * F_MHZ, 2400u * F_MHZ, &t);
	CHECK(t.count == 1u && t.hz[0] == 2400u * F_MHZ);
	dtv_clockgov_build_table(2500u * F_MHZ, 2400u * F_MHZ, &t);
	CHECK(t.count == 1u && t.hz[0] == 2400u * F_MHZ);

	/* A max off the 100 MHz grid: the top level is exactly the max, never above it. */
	dtv_clockgov_build_table(1500u * F_MHZ, 2450u * F_MHZ, &t);
	CHECK(t.count == 11u);
	CHECK(t.hz[t.count - 1u] == 2450u * F_MHZ);
	CHECK(t.hz[t.count - 2u] == 2400u * F_MHZ);

	/* A range wider than the table: capped at MAX_LEVELS, the top still the max. */
	dtv_clockgov_build_table(100u * F_MHZ, 4000u * F_MHZ, &t);
	CHECK(t.count == DTV_CLOCKGOV_MAX_LEVELS);
	CHECK(t.hz[t.count - 1u] == 4000u * F_MHZ);

	/* A sweep of bounds: every level inside [min, max], ascending, the ends exact. */
	{
		static const uint32_t bounds[][2] = {
		    {1500u, 2400u}, {200u, 2400u},  {1500u, 1500u}, {1000u, 1000u},
		    {100u, 4000u},  {2399u, 2400u}, {1u, 2u},       {0u, 2400u},
		    {2400u, 0u},    {0u, 0u},       {1u, 1u},
		};

		for (i = 0u; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
			uint32_t lo = bounds[i][0] * F_MHZ;
			uint32_t hi = bounds[i][1] * F_MHZ;
			uint32_t j;

			dtv_clockgov_build_table(lo, hi, &t);
			if (hi == 0u) {
				CHECK(t.count == 0u);
				continue;
			}
			CHECK(t.count >= 1u && t.count <= DTV_CLOCKGOV_MAX_LEVELS);
			CHECK(t.hz[t.count - 1u] == hi); /* the top is never above the max */
			for (j = 0u; j < t.count; j++) {
				CHECK(t.hz[j] <= hi);
				if (lo != 0u && lo < hi) {
					CHECK(t.hz[j] >= lo);
				}
				if (j != 0u) {
					CHECK(t.hz[j] > t.hz[j - 1u]);
				}
			}
			if (lo != 0u && lo < hi) {
				CHECK(t.hz[0] == lo);
			}
		}
	}
}

static void test_cap_and_nearest(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_table empty;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	dtv_clockgov_build_table(1500u * F_MHZ, 0u, &empty);

	/* The cap: the highest level at or below it; 0 means no cap. */
	CHECK(dtv_clockgov_cap_index(&t, 0u) == 9u);
	CHECK(dtv_clockgov_cap_index(&t, 2400u * F_MHZ) == 9u);
	CHECK(dtv_clockgov_cap_index(&t, 2350u * F_MHZ) == 8u); /* 2300 MHz */
	CHECK(dtv_clockgov_cap_index(&t, 2000u * F_MHZ) == 5u);
	CHECK(dtv_clockgov_cap_index(&t, 1500u * F_MHZ) == 0u);
	CHECK(dtv_clockgov_cap_index(&t, 100u * F_MHZ) == 0u); /* never below level 0 */
	CHECK(dtv_clockgov_cap_index(&empty, 0u) == 0u);
	CHECK(dtv_clockgov_cap_index(&empty, 2000u * F_MHZ) == 0u);

	/* The nearest level; a tie goes to the faster level. */
	CHECK(dtv_clockgov_nearest_index(&t, 1800u * F_MHZ) == 3u); /* exact */
	CHECK(dtv_clockgov_nearest_index(&t, 1550u * F_MHZ) == 1u); /* tie -> 1600 */
	CHECK(dtv_clockgov_nearest_index(&t, 1549u * F_MHZ) == 0u);
	CHECK(dtv_clockgov_nearest_index(&t, 1551u * F_MHZ) == 1u);
	CHECK(dtv_clockgov_nearest_index(&t, 0u) == 0u);
	CHECK(dtv_clockgov_nearest_index(&t, 9999000000ull) == 9u);
	CHECK(dtv_clockgov_nearest_index(&empty, 1800u * F_MHZ) == 0u);
}

static void test_ack_accepted(void)
{
	/* 0, or more than half a step above the request: not honoured. */
	CHECK(!dtv_clockgov_ack_accepted(1500u * F_MHZ, 0u));
	CHECK(dtv_clockgov_ack_accepted(1500u * F_MHZ, 1500u * F_MHZ));
	CHECK(dtv_clockgov_ack_accepted(1500u * F_MHZ, 1500u * F_MHZ + DTV_CLOCKGOV_STEP_HZ / 2u));
	CHECK(!dtv_clockgov_ack_accepted(1500u * F_MHZ,
					 1500u * F_MHZ + DTV_CLOCKGOV_STEP_HZ / 2u + 1u));
	/* Lower than asked: accepted, the firmware capped it. */
	CHECK(dtv_clockgov_ack_accepted(2400u * F_MHZ, 2000u * F_MHZ));
	CHECK(dtv_clockgov_ack_accepted(2400u * F_MHZ, 1500u * F_MHZ));
	/* The Pi 5 case from Pectin's header: 1500 asked, 2400 answered. */
	CHECK(!dtv_clockgov_ack_accepted(1500u * F_MHZ, 2400u * F_MHZ));
}

static void test_load_permille_and_the_wrap(void)
{
	const uint64_t tick_ns = 10000000ull; /* hz = 100: one tick is 10 ms */
	const uint64_t window_ns = 100000000ull; /* 100 ms = 10 ticks */

	/* A fully idle window, a fully busy one, half of each. */
	CHECK(dtv_clockgov_load_permille(100u, 110u, tick_ns, window_ns) == 0u);
	CHECK(dtv_clockgov_load_permille(100u, 100u, tick_ns, window_ns) == 1000u);
	CHECK(dtv_clockgov_load_permille(100u, 105u, tick_ns, window_ns) == 500u);
	/* More idle ticks than the window holds: clamped, never negative. */
	CHECK(dtv_clockgov_load_permille(100u, 112u, tick_ns, window_ns) == 0u);
	/* A zero window or an unknown tick answers 0. */
	CHECK(dtv_clockgov_load_permille(100u, 105u, tick_ns, 0u) == 0u);
	CHECK(dtv_clockgov_load_permille(100u, 105u, 0u, window_ns) == 0u);

	/* The 32-bit idle counter wraps: the unsigned difference is correct across one
	 * wrap.  prev 0xFFFFFFE0, now 0x04 -> 36 ticks of idle in a 1 s window (100 ticks
	 * at hz 100) -> 640 permille busy. */
	CHECK(dtv_clockgov_load_permille(0xFFFFFFE0u, 0x04u, tick_ns, 1000000000ull) == 640u);
	/* The same across the very top of the counter: 0xFFFFFFF0 -> 0x0F is 31 ticks. */
	CHECK(dtv_clockgov_load_permille(0xFFFFFFF0u, 0x0Fu, tick_ns, 1000000000ull) == 690u);
	/* No idle ticks counted at all reads fully busy. */
	CHECK(dtv_clockgov_load_permille(0xFFFFFF00u, 0xFFFFFF00u, tick_ns, 1000000000ull) ==
	      1000u);
}

/* The load a fixed amount of work shows at a clock: `work` is in permille-MHz, so the load
 * at `hz` is work / (hz in MHz).  720000 is 30 % of the top clock: 300 permille at 2400 MHz,
 * 400 at 1800 MHz, 480 at 1500 MHz. */
static uint32_t load_of_work(uint32_t work, uint32_t hz)
{
	uint32_t mhz = hz / F_MHZ;

	return mhz != 0u ? work / mhz : 1000u;
}

static void test_steady_load_settles(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_params p = dtv_clockgov_default_params();
	struct dtv_clockgov_state st = {0u, 1u}; /* the boot clock: the minimum */
	const uint32_t work = 720000u;
	uint32_t i;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	/* The shell's loop: evaluate, apply the level (the firmware honours every request
	 * here), repeat. */
	for (i = 0u; i < 50u; i++) {
		uint32_t load = load_of_work(work, t.hz[st.idx]);

		st.idx = dtv_clockgov_evaluate(&t, &p, &st, load, 0u);
	}
	/* The fixed point: 1800 MHz, where the same work is the target 40 % -- below the
	 * 50 % boost threshold, which is why it cannot cycle. */
	CHECK(st.idx == 3u);
	CHECK(t.hz[st.idx] == 1800u * F_MHZ);
	CHECK(load_of_work(work, t.hz[st.idx]) == 400u);
	CHECK(load_of_work(work, t.hz[st.idx]) <= p.up_permille);
	/* Two hundred more evaluations: the level never moves again. */
	for (i = 0u; i < 200u; i++) {
		uint32_t load = load_of_work(work, t.hz[st.idx]);
		uint32_t next = dtv_clockgov_evaluate(&t, &p, &st, load, 0u);

		CHECK(next == st.idx);
	}
	CHECK(st.rate_mult == 1u);
}

static void test_burst_boosts_at_once(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_params p = dtv_clockgov_default_params();
	struct dtv_clockgov_state st = {3u, 1u}; /* 1800 MHz */
	uint32_t next;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	/* One evaluation, from any level below the top, returns the top: no ramp. */
	next = dtv_clockgov_evaluate(&t, &p, &st, 600u, 0u);
	CHECK(next == 9u);
	CHECK(next == t.count - 1u);
	/* From the very bottom, the same. */
	st.idx = 0u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 501u, 0u);
	CHECK(next == 9u);
	/* Exactly at the threshold is not a boost. */
	st.idx = 3u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 500u, 0u);
	CHECK(next != 9u);
}

static void test_the_hold_after_a_boost(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_params p = dtv_clockgov_default_params();
	struct dtv_clockgov_state st = {3u, 1u};
	uint32_t next;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	/* The boost arms the hold: down_factor samples (50 x 100 ms = 5 s) before the next
	 * evaluation -- the shell stretches its window by rate_mult. */
	next = dtv_clockgov_evaluate(&t, &p, &st, 600u, 0u);
	CHECK(next == 9u);
	CHECK(st.rate_mult == p.down_factor);
	CHECK(st.rate_mult == 50u);
	/* The caller applied the top; still busy: the top again, and the hold is kept (the
	 * shell goes on with 5 s windows while the busiest CPU stays above the threshold). */
	st.idx = next;
	next = dtv_clockgov_evaluate(&t, &p, &st, 600u, 0u);
	CHECK(next == 9u);
	CHECK(st.rate_mult == 50u);
	/* The load drops: back to every sample, and the proportional branch runs at once. */
	next = dtv_clockgov_evaluate(&t, &p, &st, 300u, 0u);
	CHECK(st.rate_mult == 1u);
	CHECK(next == 3u); /* 2400 * 300 / 400 = 1800 MHz */
	/* A down_factor of 0 still means every sample, never a stuck governor. */
	{
		struct dtv_clockgov_params p0 = {500u, 0u, 400u};
		struct dtv_clockgov_state s0 = {3u, 0u};

		next = dtv_clockgov_evaluate(&t, &p0, &s0, 600u, 0u);
		CHECK(next == 9u);
		CHECK(s0.rate_mult == 1u);
	}
	/* A rate_mult of 0 in the state is raised to 1, not left at 0. */
	{
		struct dtv_clockgov_state s1 = {9u, 0u};

		next = dtv_clockgov_evaluate(&t, &p, &s1, 600u, 0u);
		CHECK(next == 9u);
		CHECK(s1.rate_mult == 1u);
	}
}

static void test_levels_clamped_to_the_bounds(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_params p = dtv_clockgov_default_params();
	struct dtv_clockgov_state st;
	uint32_t next;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	/* A cap below the top: the boost goes to the cap, not past it. */
	st.idx = 3u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 600u, 2000u * F_MHZ);
	CHECK(next == 5u); /* 2000 MHz */
	CHECK(st.rate_mult == 50u); /* the hold is armed all the same */
	/* A new cap below the current level applies at once, even in the calm branch. */
	st.idx = 5u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 100u, 1800u * F_MHZ);
	CHECK(next == 3u);
	/* The proportional pick above the cap is clamped to it. */
	st.idx = 0u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 480u, 1600u * F_MHZ);
	CHECK(next == 1u); /* 1500 * 480 / 400 = 1800 -> nearest 3, capped to 1 */
	/* A cap below the minimum still never goes below level 0. */
	st.idx = 3u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 600u, 1000u * F_MHZ);
	CHECK(next == 0u);
}

static void test_hysteresis_one_step(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_params p = dtv_clockgov_default_params();
	struct dtv_clockgov_state st = {5u, 1u}; /* 2000 MHz */
	uint32_t next;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	/* 2000 * 410 / 400 = 2050 MHz: the nearest level is 2100 (a tie goes up), but the
	 * move is within one step of the current clock -- a mailbox round trip is not made
	 * for it. */
	next = dtv_clockgov_evaluate(&t, &p, &st, 410u, 0u);
	CHECK(next == 5u);
	/* 2000 * 421 / 400 = 2105 MHz: more than one step away, the move is made. */
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 421u, 0u);
	CHECK(next == 6u);
	/* Downward, exactly one step (2000 * 380 / 400 = 1900 MHz): held. */
	st.idx = 5u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 380u, 0u);
	CHECK(next == 5u);
	/* Downward, more than one step (2000 * 379 / 400 = 1895 MHz): made. */
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 379u, 0u);
	CHECK(next == 4u);
	/* Boosts and caps are never delayed by the hysteresis (see the other scenarios). */
	st.idx = 5u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 600u, 0u);
	CHECK(next == 9u);
}

static void test_evaluate_edges(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_table empty;
	struct dtv_clockgov_params p = dtv_clockgov_default_params();
	struct dtv_clockgov_state st;
	uint32_t next;

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	dtv_clockgov_build_table(1500u * F_MHZ, 0u, &empty);
	/* No table: 0, and nothing else moves. */
	st.idx = 7u;
	st.rate_mult = 3u;
	next = dtv_clockgov_evaluate(&empty, &p, &st, 600u, 0u);
	CHECK(next == 0u);
	CHECK(st.idx == 7u && st.rate_mult == 3u);
	/* An idx past the end is clamped into the table first. */
	st.idx = 99u;
	st.rate_mult = 1u;
	next = dtv_clockgov_evaluate(&t, &p, &st, 0u, 0u);
	CHECK(st.idx == t.count - 1u);
	CHECK(next == 0u); /* no load: the proportional branch walks down to the min */
	/* A load above 1000 permille is clamped (with a threshold above 1000 to reach the
	 * proportional branch): 2000 * 1000 / 1600 = 1250 MHz -> the minimum. */
	{
		struct dtv_clockgov_params p2 = {2000u, 50u, 1600u};

		st.idx = 5u;
		st.rate_mult = 1u;
		next = dtv_clockgov_evaluate(&t, &p2, &st, 1500u, 0u);
		CHECK(next == 0u);
	}
	/* A target of 0 is raised to 1, never a division by zero. */
	{
		struct dtv_clockgov_params p0 = {500u, 50u, 0u};

		st.idx = 9u;
		st.rate_mult = 1u;
		next = dtv_clockgov_evaluate(&t, &p0, &st, 400u, 0u);
		CHECK(next == 9u);
	}
}

static void test_format_tis(void)
{
	struct dtv_clockgov_table t;
	struct dtv_clockgov_table empty;
	uint64_t tis[DTV_CLOCKGOV_MAX_LEVELS] = {};
	char line[512];
	char tiny[8];
	char zero[4] = {'x', 'x', 'x', 'x'};

	dtv_clockgov_build_table(1500u * F_MHZ, 2400u * F_MHZ, &t);
	dtv_clockgov_build_table(1500u * F_MHZ, 0u, &empty);
	dtv_clockgov_format_tis(&t, tis, line, sizeof(line));
	CHECK(strcmp(line, "1500:0.0 1600:0.0 1700:0.0 1800:0.0 1900:0.0 2000:0.0 2100:0.0 "
			   "2200:0.0 2300:0.0 2400:0.0") == 0);
	/* 12.3 s at the minimum, 47.7 s at the top (tis is in nanoseconds). */
	tis[0] = 12300000000ull;
	tis[9] = 47700000000ull;
	dtv_clockgov_format_tis(&t, tis, line, sizeof(line));
	CHECK(strcmp(line, "1500:12.3 1600:0.0 1700:0.0 1800:0.0 1900:0.0 2000:0.0 2100:0.0 "
			   "2200:0.0 2300:0.0 2400:47.7") == 0);
	/* A NULL history counts as all zero. */
	dtv_clockgov_format_tis(&t, NULL, line, sizeof(line));
	CHECK(strstr(line, "1500:0.0") == line);
	/* An empty table formats as the empty string. */
	dtv_clockgov_format_tis(&empty, tis, line, sizeof(line));
	CHECK(line[0] == '\0');
	/* Truncated buffers stay NUL-terminated; size 0 writes nothing. */
	dtv_clockgov_format_tis(&t, tis, tiny, sizeof(tiny));
	CHECK(tiny[sizeof(tiny) - 1u] == '\0');
	CHECK(strlen(tiny) < sizeof(tiny));
	dtv_clockgov_format_tis(&t, tis, zero, 0u);
	CHECK(zero[0] == 'x' && zero[3] == 'x');
}

static void test_set_arm_over_the_fake(void)
{
	struct fake f;
	struct dtv_clock_state s;
	uint32_t asked = 0u, answered = 0u;
	uint32_t calls;
	uint32_t i;
	/* Rates to try, inside and outside the announced [min, max]. */
	static const uint32_t requests[] = {
	    1u * F_MHZ,   100u * F_MHZ, 1499u * F_MHZ, 1500u * F_MHZ, 1800u * F_MHZ,
	    2400u * F_MHZ, 2401u * F_MHZ, 3000u * F_MHZ, 4000u * F_MHZ,
	};

	/* One level, honoured as asked. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(asked == 1800u * F_MHZ);
	CHECK(answered == 1800u * F_MHZ);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.sets[0].rate == 1800u * F_MHZ);
	CHECK(f.sets[0].skip == 0u);

	/* Clamped into the firmware's [min, max], as dtv_clock_raise clamps. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_set_arm(&s, 3000u * F_MHZ, &asked, &answered) == 0);
	CHECK(asked == 2400u * F_MHZ && answered == 2400u * F_MHZ);
	CHECK(f.sets[0].rate == 2400u * F_MHZ);
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_set_arm(&s, 100u * F_MHZ, &asked, &answered) == 0);
	CHECK(asked == 1500u * F_MHZ && answered == 1500u * F_MHZ);
	CHECK(f.sets[0].rate == 1500u * F_MHZ);

	/* The answered rate is recorded, never the request: the fake caps at 2000 MHz. */
	fake_reset(&f);
	state_init(&s, &f);
	f.arm_set_max_hz = 2000u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 2400u * F_MHZ, &asked, &answered) == 0);
	CHECK(asked == 2400u * F_MHZ);
	CHECK(answered == 2000u * F_MHZ);

	/* Refusals write nothing. */
	fake_reset(&f);
	state_init(&s, &f);
	calls = f.fw_calls;
	CHECK(dtv_clock_set_arm(&s, 0u, &asked, &answered) == DTV_CLOCK_EINVAL);
	CHECK(f.fw_calls == calls && f.nsets == 0u);
	CHECK(asked == 0u && answered == 0u);
	fake_reset(&f);
	state_init(&s, &f);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls && f.nsets == 0u);
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_min = -5;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	fake_reset(&f);
	state_init(&s, &f);
	f.arm_max_hz = 0u;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	fake_reset(&f);
	state_init(&s, &f);
	f.arm_min_hz = 2500u * F_MHZ; /* min > max */
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	/* A reply echoing another id is not believed. */
	fake_reset(&f);
	state_init(&s, &f);
	f.bad_id = true;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	/* The SET itself fails: the call's own error, the attempt recorded, nothing set. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_set = -5;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == -5);
	CHECK(f.nsets == 1u);
	CHECK(asked == 0u && answered == 0u);

	/* A sweep of requests: every SET inside [min, max], to ARM only (the fake fails the
	 * test otherwise), and 0 never reaches the firmware. */
	for (i = 0u; i < sizeof(requests) / sizeof(requests[0]); i++) {
		uint32_t j;

		fake_reset(&f);
		state_init(&s, &f);
		CHECK(dtv_clock_set_arm(&s, requests[i], &asked, &answered) == 0);
		CHECK(f.nsets == 1u);
		for (j = 0u; j < f.nsets; j++) {
			CHECK(f.sets[j].id == DTV_CLOCK_ID_ARM);
			CHECK(f.sets[j].rate >= f.arm_min_hz);
			CHECK(f.sets[j].rate <= f.arm_max_hz);
		}
	}
}

int main(void)
{
	test_table_from_the_firmware_bounds();
	test_cap_and_nearest();
	test_ack_accepted();
	test_load_permille_and_the_wrap();
	test_steady_load_settles();
	test_burst_boosts_at_once();
	test_the_hold_after_a_boost();
	test_levels_clamped_to_the_bounds();
	test_hysteresis_one_step();
	test_evaluate_edges();
	test_format_tis();
	test_set_arm_over_the_fake();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
