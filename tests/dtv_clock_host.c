/*
 * A fake VideoCore firmware, for a test of the clock core kexts/DtvGraphics/dtv_clock.c on the
 * host.  Built and run by tests/test_dtv_clock.py, which compiles this file with dtv_clock.c
 * under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what the real firmware refuses, or on a
 * use that would be a bug -- a SET_CLOCK_RATE to a clock other than ARM (3), CORE (4) or V3D
 * (5), a rate outside the clock's announced [min, max], a skip_setting_turbo other than 0, a
 * wrong byte count, an unknown tag, an id the tag does not take.  A SET is recorded whether or
 * not it is honoured, so "no SET at all" is checkable.
 *
 * The fake also models a firmware that caps: SET_CLOCK_RATE sets the rate clamped into its own
 * [set_min, set_max] (0 = the announced bound) and answers the rate actually set, and an ARM
 * change can move V3D and CORE (the turbo grouping, Pectin's dvfs_keep_v3d).
 *
 * Besides the ARM raise and the guard, the scenarios cover the V3D raise of dtvclock_v3d=1
 * (dtv_clock_raise_v3d) and the CORE raise of dtvclock_core=1 (dtv_clock_raise_core): the
 * target each remembers, re-asked by an ARM change or a governor ARM write that moves the
 * clock, the guard's drop of the clocks to their minima, and the watchdogs (dtv_clock_v3d_keep,
 * dtv_clock_core_keep) that re-ask the target when the clock drifts from it.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_clock.c"

#define F_MHZ 1000000u
#define F_SETS 16u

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

/* ---- The fake firmware ---------------------------------------------------------------------- */

struct fake {
	/* The clocks and the sensors, as the GET tags answer them. */
	uint32_t arm_hz, arm_measured_hz, arm_min_hz, arm_max_hz;
	uint32_t v3d_hz, v3d_measured_hz, v3d_min_hz, v3d_max_hz;
	uint32_t core_hz, core_min_hz, core_max_hz;
	uint32_t temp_millic;
	uint32_t core_uv;
	uint32_t throttled;

	/* What SET_CLOCK_RATE actually sets: the rate clamped into the fake's own [set_min,
	 * set_max] for the clock (0 = the announced bound), and answered as the rate actually
	 * set. */
	uint32_t arm_set_min_hz, arm_set_max_hz;
	uint32_t v3d_set_min_hz, v3d_set_max_hz;
	uint32_t core_set_min_hz, core_set_max_hz;

	/* Failure injection: the rc the tag answers (0 = answer normally). */
	int rc_rate, rc_measured, rc_min, rc_max, rc_temp, rc_voltage, rc_throttled, rc_set;
	int rc_v3d_min, rc_v3d_max;   /* min/max for V3D alone */
	int rc_v3d_set;		      /* SET_CLOCK_RATE for V3D alone */
	int rc_core_min, rc_core_max; /* min/max for CORE alone */
	int rc_core_set;	      /* SET_CLOCK_RATE for CORE alone */
	bool bad_id;		      /* every {id, value} reply echoes another id */

	/* An ARM change moves V3D and CORE to these rates (the turbo grouping). */
	bool v3d_follows_arm;
	uint32_t v3d_moved_to_hz;
	bool core_follows_arm;
	uint32_t core_moved_to_hz;

	/* The SET calls, in order, honoured or not. */
	struct {
		uint32_t id, rate, skip;
	} sets[F_SETS];
	uint32_t nsets;
	uint32_t fw_calls;
};

static uint32_t f_clamp(uint32_t v, uint32_t lo, uint32_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static int f_fw_property(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	struct fake *f = ctx;
	uint32_t *w = value;

	f->fw_calls++;
	switch (tag) {
	case DTV_CLOCK_TAG_GET_CLOCK_RATE:
	case DTV_CLOCK_TAG_GET_CLOCK_RATE_MEASURED:
	case DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE:
	case DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE:
		if (bytes != 8u) {
			printf("FAIL %s:%d: tag 0x%x: %u bytes, not 8\n", __func__, __LINE__, tag,
			       bytes);
			failures++;
			return -5;
		}
		if (w[0] != DTV_CLOCK_ID_ARM && w[0] != DTV_CLOCK_ID_CORE &&
		    w[0] != DTV_CLOCK_ID_V3D) {
			printf("FAIL %s:%d: tag 0x%x: clock id %u is not ARM, CORE or V3D\n",
			       __func__, __LINE__, tag, w[0]);
			failures++;
			return -5;
		}
		break;
	case DTV_CLOCK_TAG_GET_TEMPERATURE:
		if (bytes != 8u || w[0] != 0u) {
			printf("FAIL %s:%d: GET_TEMPERATURE: %u bytes, id %u\n", __func__, __LINE__,
			       bytes, w[0]);
			failures++;
			return -5;
		}
		break;
	case DTV_CLOCK_TAG_GET_VOLTAGE:
		if (bytes != 8u || w[0] != 1u) {
			printf("FAIL %s:%d: GET_VOLTAGE: %u bytes, id %u (1 = core)\n", __func__,
			       __LINE__, bytes, w[0]);
			failures++;
			return -5;
		}
		break;
	case DTV_CLOCK_TAG_GET_THROTTLED:
		if (bytes != 4u) {
			printf("FAIL %s:%d: GET_THROTTLED: %u bytes, not 4\n", __func__, __LINE__,
			       bytes);
			failures++;
			return -5;
		}
		break;
	case DTV_CLOCK_TAG_SET_CLOCK_RATE:
		if (bytes != 12u) {
			printf("FAIL %s:%d: SET_CLOCK_RATE: %u bytes, not 12\n", __func__, __LINE__,
			       bytes);
			failures++;
			return -5;
		}
		if (w[0] != DTV_CLOCK_ID_ARM && w[0] != DTV_CLOCK_ID_CORE &&
		    w[0] != DTV_CLOCK_ID_V3D) {
			printf("FAIL %s:%d: SET_CLOCK_RATE to clock %u: only ARM (3), CORE (4) and "
			       "V3D (5) may be written\n",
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
		/* Never a SET below the clock's min or above its max, as announced. */
		if (w[0] == DTV_CLOCK_ID_ARM) {
			if (w[1] < f->arm_min_hz || w[1] > f->arm_max_hz) {
				printf("FAIL %s:%d: SET ARM %u Hz outside [%u, %u]\n", __func__,
				       __LINE__, w[1], f->arm_min_hz, f->arm_max_hz);
				failures++;
				return -5;
			}
		} else if (w[0] == DTV_CLOCK_ID_V3D) {
			if (w[1] < f->v3d_min_hz || w[1] > f->v3d_max_hz) {
				printf("FAIL %s:%d: SET V3D %u Hz outside [%u, %u]\n", __func__,
				       __LINE__, w[1], f->v3d_min_hz, f->v3d_max_hz);
				failures++;
				return -5;
			}
		} else if (w[1] < f->core_min_hz || w[1] > f->core_max_hz) {
			printf("FAIL %s:%d: SET CORE %u Hz outside [%u, %u]\n", __func__, __LINE__,
			       w[1], f->core_min_hz, f->core_max_hz);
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
			return f->rc_set; /* refused: nothing is set */
		}
		if (w[0] == DTV_CLOCK_ID_V3D && f->rc_v3d_set != 0) {
			return f->rc_v3d_set; /* refused: nothing is set */
		}
		if (w[0] == DTV_CLOCK_ID_CORE && f->rc_core_set != 0) {
			return f->rc_core_set; /* refused: nothing is set */
		}
		/* The rate actually set: clamped into what the fake allows, and answered. */
		if (w[0] == DTV_CLOCK_ID_ARM) {
			uint32_t lo = f->arm_set_min_hz != 0u ? f->arm_set_min_hz : f->arm_min_hz;
			uint32_t hi = f->arm_set_max_hz != 0u ? f->arm_set_max_hz : f->arm_max_hz;

			f->arm_hz = f_clamp(w[1], lo, hi);
			w[1] = f->arm_hz;
			if (f->v3d_follows_arm) {
				f->v3d_hz = f->v3d_moved_to_hz;
			}
			if (f->core_follows_arm) {
				f->core_hz = f->core_moved_to_hz;
			}
		} else if (w[0] == DTV_CLOCK_ID_V3D) {
			uint32_t lo = f->v3d_set_min_hz != 0u ? f->v3d_set_min_hz : f->v3d_min_hz;
			uint32_t hi = f->v3d_set_max_hz != 0u ? f->v3d_set_max_hz : f->v3d_max_hz;

			f->v3d_hz = f_clamp(w[1], lo, hi);
			w[1] = f->v3d_hz;
		} else {
			uint32_t lo =
			    f->core_set_min_hz != 0u ? f->core_set_min_hz : f->core_min_hz;
			uint32_t hi =
			    f->core_set_max_hz != 0u ? f->core_set_max_hz : f->core_max_hz;

			f->core_hz = f_clamp(w[1], lo, hi);
			w[1] = f->core_hz;
		}
		return 0;
	default:
		printf("FAIL %s:%d: property tag 0x%x is not one the clock core uses\n", __func__,
		       __LINE__, tag);
		failures++;
		return -5;
	}

	/* The GET tags, with their failure injection. */
	switch (tag) {
	case DTV_CLOCK_TAG_GET_CLOCK_RATE:
		if (f->rc_rate != 0) {
			return f->rc_rate;
		}
		w[1] = w[0] == DTV_CLOCK_ID_ARM
			   ? f->arm_hz
			   : (w[0] == DTV_CLOCK_ID_V3D ? f->v3d_hz : f->core_hz);
		break;
	case DTV_CLOCK_TAG_GET_CLOCK_RATE_MEASURED:
		if (f->rc_measured != 0) {
			return f->rc_measured;
		}
		w[1] = w[0] == DTV_CLOCK_ID_ARM ? f->arm_measured_hz : f->v3d_measured_hz;
		break;
	case DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE:
		if (w[0] == DTV_CLOCK_ID_V3D && f->rc_v3d_min != 0) {
			return f->rc_v3d_min;
		}
		if (w[0] == DTV_CLOCK_ID_CORE && f->rc_core_min != 0) {
			return f->rc_core_min;
		}
		if (f->rc_min != 0) {
			return f->rc_min;
		}
		w[1] = w[0] == DTV_CLOCK_ID_ARM
			   ? f->arm_min_hz
			   : (w[0] == DTV_CLOCK_ID_V3D ? f->v3d_min_hz : f->core_min_hz);
		break;
	case DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE:
		if (w[0] == DTV_CLOCK_ID_V3D && f->rc_v3d_max != 0) {
			return f->rc_v3d_max;
		}
		if (w[0] == DTV_CLOCK_ID_CORE && f->rc_core_max != 0) {
			return f->rc_core_max;
		}
		if (f->rc_max != 0) {
			return f->rc_max;
		}
		w[1] = w[0] == DTV_CLOCK_ID_ARM
			   ? f->arm_max_hz
			   : (w[0] == DTV_CLOCK_ID_V3D ? f->v3d_max_hz : f->core_max_hz);
		break;
	case DTV_CLOCK_TAG_GET_TEMPERATURE:
		if (f->rc_temp != 0) {
			return f->rc_temp;
		}
		w[1] = f->temp_millic;
		break;
	case DTV_CLOCK_TAG_GET_VOLTAGE:
		if (f->rc_voltage != 0) {
			return f->rc_voltage;
		}
		w[1] = f->core_uv;
		break;
	case DTV_CLOCK_TAG_GET_THROTTLED:
		if (f->rc_throttled != 0) {
			return f->rc_throttled;
		}
		w[0] = f->throttled;
		break;
	default:
		break;
	}
	if (f->bad_id && tag != DTV_CLOCK_TAG_GET_THROTTLED) {
		w[0] += 1u; /* the reply echoes another id: not believed */
	}
	return 0;
}

static const struct dtv_clock_ops kOps = {f_fw_property};

static void fake_reset(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	/* A stock Pi 5, at the boot clock. */
	f->arm_hz = 1500u * F_MHZ;
	f->arm_measured_hz = 1499u * F_MHZ;
	f->arm_min_hz = 1500u * F_MHZ;
	f->arm_max_hz = 2400u * F_MHZ;
	f->v3d_hz = 960u * F_MHZ;
	f->v3d_measured_hz = 960u * F_MHZ;
	f->v3d_min_hz = 500u * F_MHZ;
	f->v3d_max_hz = 1000u * F_MHZ;
	f->core_hz = 910u * F_MHZ;
	f->core_min_hz = 500u * F_MHZ;
	f->core_max_hz = 1000u * F_MHZ;
	f->temp_millic = 52300u;
	f->core_uv = 1000000u;
	f->throttled = 0u;
}

static void state_init(struct dtv_clock_state *s, struct fake *f)
{
	memset(s, 0, sizeof(*s));
	s->ops = &kOps;
	s->ctx = f;
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static void test_sample_and_format(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_sample sample;
	char line[160];
	char tiny[8];
	char zero[4] = {'x', 'x', 'x', 'x'};

	fake_reset(&f);
	state_init(&s, &f);
	dtv_clock_sample(&s, &sample);
	CHECK(sample.arm_hz == 1500u * F_MHZ);
	CHECK(sample.arm_measured_hz == 1499u * F_MHZ);
	CHECK(sample.arm_min_hz == 1500u * F_MHZ);
	CHECK(sample.arm_max_hz == 2400u * F_MHZ);
	CHECK(sample.v3d_hz == 960u * F_MHZ);
	CHECK(sample.v3d_measured_hz == 960u * F_MHZ);
	CHECK(sample.core_hz == 910u * F_MHZ);
	CHECK(sample.core_min_hz == 500u * F_MHZ);
	CHECK(sample.core_max_hz == 1000u * F_MHZ);
	CHECK(sample.temp_millic == 52300u);
	CHECK(sample.core_uv == 1000000u);
	CHECK(sample.throttled == 0u);
	CHECK(sample.failed == 0u);
	CHECK(f.fw_calls == 14u); /* thirteen {id, value} tags and the throttled word */
	CHECK(f.nsets == 0u);	  /* a sample writes nothing */

	dtv_clock_format(&sample, line, sizeof(line));
	CHECK(strcmp(line, "dtvclock: arm 1500/1499 MHz (min 1500 max 2400) v3d 960/960 (min 500 "
			   "max 1000) core 910 (min 500 max 1000) "
			   "temp 52.3 C 1.000 V throttled 0x0\n") == 0);

	/* A throttled word with bits set, and a voltage with millivolts. */
	f.throttled = 0x50005u;
	f.core_uv = 1234567u;
	f.temp_millic = 8u * 1000u + 50u; /* 8.05 C -> 8.0 */
	dtv_clock_sample(&s, &sample);
	dtv_clock_format(&sample, line, sizeof(line));
	CHECK(strcmp(line, "dtvclock: arm 1500/1499 MHz (min 1500 max 2400) v3d 960/960 (min 500 "
			   "max 1000) core 910 (min 500 max 1000) "
			   "temp 8.0 C 1.234 V throttled 0x50005\n") == 0);

	/* Truncated buffers stay NUL-terminated and write nothing when size is 0. */
	dtv_clock_format(&sample, tiny, sizeof(tiny));
	CHECK(tiny[sizeof(tiny) - 1u] == '\0');
	CHECK(strlen(tiny) < sizeof(tiny));
	dtv_clock_format(&sample, zero, 0u);
	CHECK(zero[0] == 'x' && zero[3] == 'x');
}

static void test_sample_counts_failures(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_sample sample;
	char line[160];

	fake_reset(&f);
	state_init(&s, &f);
	f.rc_temp = -5;
	f.rc_throttled = -60;
	dtv_clock_sample(&s, &sample);
	CHECK(sample.failed == 2u);
	CHECK(sample.temp_millic == 0u);
	CHECK(sample.throttled == 0u);
	CHECK(sample.arm_hz == 1500u * F_MHZ); /* the others still answer */
	dtv_clock_format(&sample, line, sizeof(line));
	CHECK(strstr(line, "temp 0.0 C") != NULL);
	CHECK(strstr(line, "throttled 0x0") != NULL);

	/* Every {id, value} reply echoing another id is not believed; the throttled word has no
	 * id and still answers. */
	fake_reset(&f);
	state_init(&s, &f);
	f.bad_id = true;
	dtv_clock_sample(&s, &sample);
	CHECK(sample.failed == 13u);
	CHECK(sample.arm_hz == 0u && sample.core_uv == 0u && sample.temp_millic == 0u);
	CHECK(sample.throttled == 0u);
}

static void test_raise_sets_exactly_max(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;

	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(r.asked_hz == 2400u * F_MHZ);
	CHECK(r.answered_hz == 2400u * F_MHZ);
	CHECK(r.v3d_before_hz == 960u * F_MHZ);
	CHECK(r.v3d_after_hz == 960u * F_MHZ);
	CHECK(r.v3d_reasked_hz == 0u); /* V3D did not move: no re-request */
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.sets[0].rate == 2400u * F_MHZ);
	CHECK(f.sets[0].skip == 0u);
	CHECK(f.arm_hz == 2400u * F_MHZ);
	CHECK(f.v3d_hz == 960u * F_MHZ);
}

static void test_raise_records_the_answered_rate(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;

	/* The fake announces 2400 MHz but allows only 2000 MHz in SET: the rate actually set is
	 * clamped by the firmware, and the core records the answer, never the request. */
	fake_reset(&f);
	state_init(&s, &f);
	f.arm_set_max_hz = 2000u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(r.asked_hz == 2400u * F_MHZ);    /* clamped into the announced [min, max] */
	CHECK(r.answered_hz == 2000u * F_MHZ); /* what the firmware actually set */
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].rate == 2400u * F_MHZ);
	CHECK(f.arm_hz == 2000u * F_MHZ);
}

static void test_raise_refused_writes_nothing(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	uint32_t calls;

	/* The max tag fails. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_max = -5;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	CHECK(r.asked_hz == 0u && r.answered_hz == 0u);

	/* The max answers 0. */
	fake_reset(&f);
	state_init(&s, &f);
	f.arm_max_hz = 0u;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* min > max. */
	fake_reset(&f);
	state_init(&s, &f);
	f.arm_min_hz = 2500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* The min tag fails. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_min = -5;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* The SET itself fails: the error is the call's own, and nothing was set. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_set = -5;
	CHECK(dtv_clock_raise(&s, &r) == -5);
	CHECK(f.nsets == 1u);		  /* the attempt is recorded */
	CHECK(f.arm_hz == 1500u * F_MHZ); /* ... and honoured nowhere */

	/* Latched: no call at all. */
	fake_reset(&f);
	state_init(&s, &f);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 0u);
}

static void test_v3d_reasked_only_when_moved(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;

	/* The ARM change moves V3D (the turbo grouping): the previous rate is asked back. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM && f.sets[0].rate == 2400u * F_MHZ);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[1].rate == 960u * F_MHZ); /* the rate V3D had before */
	CHECK(f.sets[1].skip == 0u);
	CHECK(r.v3d_before_hz == 960u * F_MHZ);
	CHECK(r.v3d_after_hz == 500u * F_MHZ);
	CHECK(r.v3d_reasked_hz == 960u * F_MHZ);
	CHECK(f.v3d_hz == 960u * F_MHZ); /* put back */

	/* V3D unmoved: no re-request (also asserted in test_raise_sets_exactly_max). */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 1u);
	CHECK(r.v3d_reasked_hz == 0u);

	/* The previous V3D rate above V3D's own max is clamped into [min, max]. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_hz = 1200u * F_MHZ; /* the firmware boosted it past the announced max */
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[1].rate == 1000u * F_MHZ); /* clamped to V3D's max */
	CHECK(r.v3d_reasked_hz == 1000u * F_MHZ);

	/* The previous V3D rate below V3D's own min is clamped up into [min, max]. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_hz = 100u * F_MHZ;
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 800u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[1].rate == 500u * F_MHZ); /* clamped to V3D's min */
	CHECK(r.v3d_reasked_hz == 500u * F_MHZ);

	/* V3D moved but its bounds cannot be read: no re-request, the ARM raise stands. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	f.rc_v3d_min = -5;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 1u);
	CHECK(r.v3d_reasked_hz == 0u);
	CHECK(r.v3d_before_hz == 960u * F_MHZ && r.v3d_after_hz == 500u * F_MHZ);
}

static void test_guard_drops_to_min_and_latches(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	uint32_t asked = 0u;
	uint32_t v3d_asked = 0u;
	uint32_t core_asked = 0u;
	uint32_t calls;

	fake_reset(&f);
	state_init(&s, &f);

	/* 79.999 C: nothing. */
	CHECK(dtv_clock_guard(&s, 79999u, &asked, &v3d_asked, &core_asked) == 0);
	CHECK(asked == 0u);
	CHECK(v3d_asked == 0u);
	CHECK(core_asked == 0u);
	CHECK(f.nsets == 0u);
	CHECK(!s.latched);

	/* 80.000 C: the minimum is written, and the state latches.  No V3D or CORE target was
	 * set, so neither is touched, exactly as today. */
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(v3d_asked == 0u);
	CHECK(core_asked == 0u);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.sets[0].rate == 1500u * F_MHZ);
	CHECK(f.sets[0].skip == 0u);
	CHECK(f.arm_hz == 1500u * F_MHZ);
	CHECK(f.v3d_hz == 960u * F_MHZ);
	CHECK(f.core_hz == 910u * F_MHZ);
	CHECK(s.latched);

	/* A later raise does nothing at all. */
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 1u);

	/* Still hot: the minimum is written again (idempotent), and the latch holds. */
	CHECK(dtv_clock_guard(&s, 85000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[1].rate == 1500u * F_MHZ);
	CHECK(v3d_asked == 0u);

	/* Cooled down: the guard does nothing, but the latch holds and raise still refuses. */
	CHECK(dtv_clock_guard(&s, 40000u, &asked, &v3d_asked, &core_asked) == 0);
	CHECK(f.nsets == 2u);
	CHECK(s.latched);
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
}

static void test_guard_latches_even_when_the_write_fails(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	uint32_t asked = 0u;
	uint32_t v3d_asked = 0u;
	uint32_t core_asked = 0u;
	uint32_t calls;

	/* The bounds cannot be read: no SET, but latched all the same. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_min = -5;
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == DTV_CLOCK_EINVAL);
	CHECK(asked == 0u);
	CHECK(v3d_asked == 0u);
	CHECK(f.nsets == 0u);
	CHECK(s.latched);
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);

	/* The SET itself fails: the error is the call's own, and latched all the same. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_set = -5;
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == -5);
	CHECK(asked == 0u);
	CHECK(f.nsets == 1u);
	CHECK(f.arm_hz == 1500u * F_MHZ);
	CHECK(s.latched);
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
}

static void test_never_a_set_out_of_range(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	struct dtv_clock_raise_one rv;
	uint32_t asked = 0u;
	uint32_t v3d_asked = 0u;
	uint32_t core_asked = 0u;
	uint32_t i;
	/* Bounds to try, including min == max and a wide range. */
	static const uint32_t bounds[][2] = {
	    {1500u, 2400u},
	    {1500u, 1500u},
	    {200u, 2400u},
	    {1000u, 1000u},
	};

	for (i = 0u; i < sizeof(bounds) / sizeof(bounds[0]); i++) {
		uint32_t j;

		fake_reset(&f);
		state_init(&s, &f);
		f.arm_min_hz = bounds[i][0] * F_MHZ;
		f.arm_max_hz = bounds[i][1] * F_MHZ;
		CHECK(dtv_clock_raise(&s, &r) == 0);
		CHECK(f.nsets >= 1u);
		for (j = 0u; j < f.nsets; j++) {
			if (f.sets[j].id == DTV_CLOCK_ID_ARM) {
				CHECK(f.sets[j].rate >= f.arm_min_hz);
				CHECK(f.sets[j].rate <= f.arm_max_hz);
			} else if (f.sets[j].id == DTV_CLOCK_ID_V3D) {
				CHECK(f.sets[j].rate >= f.v3d_min_hz);
				CHECK(f.sets[j].rate <= f.v3d_max_hz);
			} else {
				CHECK(f.sets[j].rate >= f.core_min_hz);
				CHECK(f.sets[j].rate <= f.core_max_hz);
			}
		}
		/* The guard asks the minimum, never below it. */
		fake_reset(&f);
		state_init(&s, &f);
		f.arm_min_hz = bounds[i][0] * F_MHZ;
		f.arm_max_hz = bounds[i][1] * F_MHZ;
		CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
		CHECK(asked == f.arm_min_hz);
		CHECK(v3d_asked == 0u);	 /* no target: the V3D is not touched */
		CHECK(core_asked == 0u); /* no target: the CORE is not touched either */
		CHECK(f.nsets == 1u);
		CHECK(f.sets[0].rate >= f.arm_min_hz && f.sets[0].rate <= f.arm_max_hz);

		/* The same over the V3D bounds with a target set: the raise, the guard's drop
		 * of both clocks and every re-ask stay inside the bounds announced. */
		fake_reset(&f);
		state_init(&s, &f);
		f.v3d_min_hz = bounds[i][0] * F_MHZ;
		f.v3d_max_hz = bounds[i][1] * F_MHZ;
		CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
		CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
		CHECK(v3d_asked == f.v3d_min_hz);
		CHECK(core_asked == 0u);
		for (j = 0u; j < f.nsets; j++) {
			if (f.sets[j].id == DTV_CLOCK_ID_ARM) {
				CHECK(f.sets[j].rate >= f.arm_min_hz);
				CHECK(f.sets[j].rate <= f.arm_max_hz);
			} else if (f.sets[j].id == DTV_CLOCK_ID_V3D) {
				CHECK(f.sets[j].rate >= f.v3d_min_hz);
				CHECK(f.sets[j].rate <= f.v3d_max_hz);
			} else {
				CHECK(f.sets[j].rate >= f.core_min_hz);
				CHECK(f.sets[j].rate <= f.core_max_hz);
			}
		}

		/* The same over the CORE bounds with a target set. */
		fake_reset(&f);
		state_init(&s, &f);
		f.core_min_hz = bounds[i][0] * F_MHZ;
		f.core_max_hz = bounds[i][1] * F_MHZ;
		CHECK(dtv_clock_raise_core(&s, &rv) == 0);
		CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
		CHECK(core_asked == f.core_min_hz);
		CHECK(v3d_asked == 0u);
		for (j = 0u; j < f.nsets; j++) {
			if (f.sets[j].id == DTV_CLOCK_ID_ARM) {
				CHECK(f.sets[j].rate >= f.arm_min_hz);
				CHECK(f.sets[j].rate <= f.arm_max_hz);
			} else if (f.sets[j].id == DTV_CLOCK_ID_V3D) {
				CHECK(f.sets[j].rate >= f.v3d_min_hz);
				CHECK(f.sets[j].rate <= f.v3d_max_hz);
			} else {
				CHECK(f.sets[j].rate >= f.core_min_hz);
				CHECK(f.sets[j].rate <= f.core_max_hz);
			}
		}
	}
}

static void test_raise_v3d_sets_exactly_max(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one rv;

	/* The stock fake: V3D [500, 1000] MHz at 960. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	CHECK(rv.asked_hz == 1000u * F_MHZ); /* exactly the announced max */
	CHECK(rv.answered_hz == 1000u * F_MHZ);
	CHECK(rv.readback_hz == 1000u * F_MHZ);	 /* read back with GET_CLOCK_RATE */
	CHECK(s.v3d_target_hz == 1000u * F_MHZ); /* the target is remembered */
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[0].rate == 1000u * F_MHZ);
	CHECK(f.sets[0].skip == 0u);
	CHECK(f.v3d_hz == 1000u * F_MHZ);
	CHECK(f.arm_hz == 1500u * F_MHZ); /* ARM is not touched */

	/* A max the firmware will not honour: the fake caps the SET at 800 MHz and answers
	 * what it actually set.  The ask stays the announced max (inside [min, max], so the
	 * strict fake accepts it); the answered and read-back rates are the clamped ones,
	 * never the request. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_set_max_hz = 800u * F_MHZ;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	CHECK(rv.asked_hz == 1000u * F_MHZ);
	CHECK(rv.answered_hz == 800u * F_MHZ);
	CHECK(rv.readback_hz == 800u * F_MHZ);
	CHECK(s.v3d_target_hz == 1000u * F_MHZ); /* the target is the rate asked */
	CHECK(f.v3d_hz == 800u * F_MHZ);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].rate == 1000u * F_MHZ);
}

static void test_raise_v3d_refused_writes_nothing(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one rv;
	uint32_t calls;

	/* Latched: no call at all. */
	fake_reset(&f);
	state_init(&s, &f);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 0u);
	CHECK(s.v3d_target_hz == 0u);
	CHECK(rv.asked_hz == 0u && rv.answered_hz == 0u && rv.readback_hz == 0u);

	/* The V3D min tag fails (the ARM bounds are fine: only V3D's count). */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_v3d_min = -5;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	CHECK(s.v3d_target_hz == 0u);

	/* The V3D max tag fails. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_v3d_max = -5;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* A bound reads 0. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_min_hz = 0u;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_max_hz = 0u;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* min > max. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_min_hz = 1200u * F_MHZ;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* The SET itself fails: the call's own error, the attempt recorded, nothing set, no
	 * target remembered. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_set = -5;
	CHECK(dtv_clock_raise_v3d(&s, &rv) == -5);
	CHECK(f.nsets == 1u);		 /* the attempt is recorded */
	CHECK(f.v3d_hz == 960u * F_MHZ); /* ... and honoured nowhere */
	CHECK(s.v3d_target_hz == 0u);
	CHECK(rv.asked_hz == 0u && rv.answered_hz == 0u);
}

static void test_arm_raise_reasks_the_target_when_set(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	struct dtv_clock_raise_one rv;

	/* With a target set, an ARM change that moves the V3D re-asks the TARGET, not the
	 * previous rate: the V3D drifted to 700 MHz after the raise, the ARM change moves it
	 * to 500, and the re-ask asks the 1000 MHz target (the previous rate would be 700). */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.v3d_hz = 700u * F_MHZ; /* drifted since the raise */
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_V3D); /* the raise_v3d above */
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM && f.sets[1].rate == 2400u * F_MHZ);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[2].rate == 1000u * F_MHZ); /* the target, not the previous 700 */
	CHECK(r.v3d_before_hz == 700u * F_MHZ);
	CHECK(r.v3d_after_hz == 500u * F_MHZ);
	CHECK(r.v3d_reasked_hz == 1000u * F_MHZ);
	CHECK(f.v3d_hz == 1000u * F_MHZ);

	/* Without a target, the same drift re-asks the previous rate, as today. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_hz = 700u * F_MHZ;
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[1].rate == 700u * F_MHZ); /* the previous rate */
	CHECK(r.v3d_reasked_hz == 700u * F_MHZ);

	/* A target above the max the firmware announces now is clamped down on the re-ask:
	 * never a SET outside the announced [min, max] (the strict fake fails the test
	 * otherwise). */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0); /* target 1000 MHz */
	f.v3d_max_hz = 800u * F_MHZ;		  /* the announced max drops */
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[2].rate == 800u * F_MHZ); /* clamped, not the 1000 MHz target */
	CHECK(r.v3d_reasked_hz == 800u * F_MHZ);
	CHECK(f.v3d_hz == 800u * F_MHZ);

	/* And a target below the min announced now is clamped up. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0); /* target 1000 MHz */
	f.v3d_min_hz = 1200u * F_MHZ;
	f.v3d_max_hz = 1500u * F_MHZ;
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 1300u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[2].rate == 1200u * F_MHZ); /* clamped up to the min */
	CHECK(r.v3d_reasked_hz == 1200u * F_MHZ);
}

static void test_governor_write_reasks_the_target_when_set(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one rv;
	uint32_t asked = 0u, answered = 0u;
	uint32_t calls;

	/* Without a target, a governor write touches ARM only, exactly as today: three
	 * firmware calls (the two bounds and the SET), no V3D tag, and a V3D the ARM write
	 * moved is left as the firmware put it. */
	fake_reset(&f);
	state_init(&s, &f);
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(asked == 1800u * F_MHZ && answered == 1800u * F_MHZ);
	CHECK(f.fw_calls == 3u);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.v3d_hz == 500u * F_MHZ); /* left as the firmware put it */

	/* With a target set, the same write reads the V3D after and re-asks the target. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.v3d_follows_arm = true;
	f.v3d_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM && f.sets[1].rate == 1800u * F_MHZ);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_V3D);
	CHECK(f.sets[2].rate == 1000u * F_MHZ); /* the target */
	CHECK(f.v3d_hz == 1000u * F_MHZ);

	/* The V3D at the target and unmoved: no re-ask. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 2u); /* the raise_v3d SET and the ARM SET, nothing more */
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM);
	CHECK(f.v3d_hz == 1000u * F_MHZ);

	/* A V3D drifted from the target is re-asked even when the ARM write did not move
	 * it. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.v3d_hz = 700u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_V3D && f.sets[2].rate == 1000u * F_MHZ);
	CHECK(f.v3d_hz == 1000u * F_MHZ);

	/* V3D bounds unreadable: the ARM write stands, no re-ask, no error. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.rc_v3d_min = -5;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 2u);
	CHECK(f.v3d_hz == 1000u * F_MHZ);

	/* Latched: the write refuses before any call, target or not. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 1u);
}

static void test_guard_drops_v3d_too_when_a_target_is_set(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	struct dtv_clock_raise_one rv;
	uint32_t asked = 0u, answered = 0u;
	uint32_t v3d_asked = 0u;
	uint32_t core_asked = 0u;
	uint32_t calls;

	/* With a target set, the guard drops BOTH clocks to their minima and its result says
	 * what it wrote. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);	  /* the ARM minimum */
	CHECK(v3d_asked == 500u * F_MHZ); /* the V3D minimum */
	CHECK(core_asked == 0u);	  /* no CORE target: the CORE is not touched */
	CHECK(f.nsets == 3u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM && f.sets[1].rate == 1500u * F_MHZ);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_V3D && f.sets[2].rate == 500u * F_MHZ);
	CHECK(f.arm_hz == 1500u * F_MHZ);
	CHECK(f.v3d_hz == 500u * F_MHZ);
	CHECK(s.latched);

	/* Neither clock is raised again in the boot: every raise refuses without a call. */
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == DTV_CLOCK_EPERM);
	CHECK(dtv_clock_set_arm(&s, 2400u * F_MHZ, &asked, &answered) == DTV_CLOCK_EPERM);
	{
		uint32_t seen = 0u, reasked = 0u;

		CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 0);
	}
	CHECK(f.fw_calls == calls);

	/* Still hot: both minima are written again. */
	CHECK(dtv_clock_guard(&s, 85000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ && v3d_asked == 500u * F_MHZ);
	CHECK(f.nsets == 5u);

	/* Without a target the guard writes ARM only, exactly as today. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(v3d_asked == 0u);
	CHECK(core_asked == 0u);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.v3d_hz == 960u * F_MHZ);
	CHECK(f.core_hz == 910u * F_MHZ);

	/* With a target but the V3D bounds unreadable: ARM drops, the V3D is left as the
	 * firmware put it, and the latch holds. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.rc_v3d_max = -5;
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(v3d_asked == 0u);
	CHECK(f.nsets == 2u); /* the raise_v3d SET and the ARM drop */
	CHECK(f.v3d_hz == 1000u * F_MHZ);
	CHECK(s.latched);

	/* With a target but the V3D SET refused: best effort -- the ARM drop and the latch
	 * stand, and the result says the V3D was not written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.rc_v3d_set = -5;
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(v3d_asked == 0u);
	CHECK(f.nsets == 3u);		  /* both attempts are recorded */
	CHECK(f.v3d_hz == 1000u * F_MHZ); /* not dropped */
	CHECK(s.latched);
}

static void test_v3d_keep_reasks_the_target_on_drift(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one rv;
	uint32_t seen = 0u, reasked = 0u;
	uint32_t calls;

	/* No target: nothing at all, no call. */
	fake_reset(&f);
	state_init(&s, &f);
	calls = f.fw_calls;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 0);
	CHECK(f.fw_calls == calls);
	CHECK(seen == 0u && reasked == 0u);

	/* At the target: read and compared, nothing written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 0);
	CHECK(seen == 1000u * F_MHZ);
	CHECK(reasked == 0u);
	CHECK(f.nsets == 1u); /* only the raise_v3d SET */

	/* Drifted: the target is asked again. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.v3d_hz = 500u * F_MHZ;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 1);
	CHECK(seen == 500u * F_MHZ);
	CHECK(reasked == 1000u * F_MHZ);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_V3D && f.sets[1].rate == 1000u * F_MHZ);
	CHECK(f.v3d_hz == 1000u * F_MHZ);

	/* The target above the max announced now is clamped down on the re-ask. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.v3d_max_hz = 800u * F_MHZ;
	f.v3d_hz = 500u * F_MHZ;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 1);
	CHECK(reasked == 800u * F_MHZ);
	CHECK(f.sets[1].rate == 800u * F_MHZ);
	CHECK(f.v3d_hz == 800u * F_MHZ);

	/* Latched: no call at all, even with a target set. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 0);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 1u);

	/* The rate unreadable: nothing written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.rc_rate = -5;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 0);
	CHECK(seen == 0u && reasked == 0u);
	CHECK(f.nsets == 1u);

	/* The bounds unreadable: nothing written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.rc_v3d_min = -5;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == 0);
	CHECK(f.nsets == 1u);

	/* The re-ask's SET fails: the call's own error, the attempt recorded, nothing
	 * asked. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
	f.v3d_hz = 500u * F_MHZ;
	f.rc_v3d_set = -5;
	CHECK(dtv_clock_v3d_keep(&s, &seen, &reasked) == -5);
	CHECK(seen == 500u * F_MHZ);
	CHECK(reasked == 0u);
	CHECK(f.nsets == 2u);
	CHECK(f.v3d_hz == 500u * F_MHZ);
}

static void test_raise_core_sets_exactly_max(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one r;

	/* The stock fake: CORE [500, 1000] MHz at 910. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r) == 0);
	CHECK(r.asked_hz == 1000u * F_MHZ); /* exactly the announced max */
	CHECK(r.answered_hz == 1000u * F_MHZ);
	CHECK(r.readback_hz == 1000u * F_MHZ);	  /* read back with GET_CLOCK_RATE */
	CHECK(s.core_target_hz == 1000u * F_MHZ); /* the target is remembered */
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_CORE);
	CHECK(f.sets[0].rate == 1000u * F_MHZ);
	CHECK(f.sets[0].skip == 0u);
	CHECK(f.core_hz == 1000u * F_MHZ);
	CHECK(f.arm_hz == 1500u * F_MHZ); /* ARM is not touched */
	CHECK(f.v3d_hz == 960u * F_MHZ);  /* nor is the V3D */

	/* A max the firmware will not honour: the fake caps the SET at 800 MHz and answers
	 * what it actually set.  The ask stays the announced max (inside [min, max], so the
	 * strict fake accepts it); the answered and read-back rates are the clamped ones,
	 * never the request. */
	fake_reset(&f);
	state_init(&s, &f);
	f.core_set_max_hz = 800u * F_MHZ;
	CHECK(dtv_clock_raise_core(&s, &r) == 0);
	CHECK(r.asked_hz == 1000u * F_MHZ);
	CHECK(r.answered_hz == 800u * F_MHZ);
	CHECK(r.readback_hz == 800u * F_MHZ);
	CHECK(s.core_target_hz == 1000u * F_MHZ); /* the target is the rate asked */
	CHECK(f.core_hz == 800u * F_MHZ);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].rate == 1000u * F_MHZ);
}

static void test_raise_core_refused_writes_nothing(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one r;
	uint32_t calls;

	/* Latched: no call at all. */
	fake_reset(&f);
	state_init(&s, &f);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_raise_core(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 0u);
	CHECK(s.core_target_hz == 0u);
	CHECK(r.asked_hz == 0u && r.answered_hz == 0u && r.readback_hz == 0u);

	/* The CORE min tag fails (the ARM bounds are fine: only CORE's count). */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_core_min = -5;
	CHECK(dtv_clock_raise_core(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	CHECK(s.core_target_hz == 0u);

	/* The CORE max tag fails. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_core_max = -5;
	CHECK(dtv_clock_raise_core(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* A bound reads 0. */
	fake_reset(&f);
	state_init(&s, &f);
	f.core_min_hz = 0u;
	CHECK(dtv_clock_raise_core(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);
	fake_reset(&f);
	state_init(&s, &f);
	f.core_max_hz = 0u;
	CHECK(dtv_clock_raise_core(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* min > max. */
	fake_reset(&f);
	state_init(&s, &f);
	f.core_min_hz = 1200u * F_MHZ;
	CHECK(dtv_clock_raise_core(&s, &r) == DTV_CLOCK_EINVAL);
	CHECK(f.nsets == 0u);

	/* The SET itself fails: the call's own error, the attempt recorded, nothing set, no
	 * target remembered. */
	fake_reset(&f);
	state_init(&s, &f);
	f.rc_core_set = -5;
	CHECK(dtv_clock_raise_core(&s, &r) == -5);
	CHECK(f.nsets == 1u);		  /* the attempt is recorded */
	CHECK(f.core_hz == 910u * F_MHZ); /* ... and honoured nowhere */
	CHECK(s.core_target_hz == 0u);
	CHECK(r.asked_hz == 0u && r.answered_hz == 0u);
}

static void test_arm_raise_reasks_core_target_when_set(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	struct dtv_clock_raise_one r1;
	uint32_t calls;

	/* With a target set, an ARM change that moves the CORE re-asks the TARGET: the CORE
	 * drifted to 700 MHz after the raise, the ARM change moves it to 500, and the re-ask
	 * asks the 1000 MHz target. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_hz = 700u * F_MHZ; /* drifted since the raise */
	f.core_follows_arm = true;
	f.core_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_CORE); /* the raise_core above */
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM && f.sets[1].rate == 2400u * F_MHZ);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_CORE);
	CHECK(f.sets[2].rate == 1000u * F_MHZ); /* the target */
	CHECK(r.core_reasked_hz == 1000u * F_MHZ);
	CHECK(f.core_hz == 1000u * F_MHZ);

	/* Without a target, the same ARM change writes no CORE and calls no CORE tag: the
	 * CORE is left as the firmware put it, exactly as today. */
	fake_reset(&f);
	state_init(&s, &f);
	f.core_follows_arm = true;
	f.core_moved_to_hz = 500u * F_MHZ;
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(r.core_reasked_hz == 0u);
	CHECK(f.core_hz == 500u * F_MHZ); /* left as the firmware put it */
	/* The calls are exactly today's: the ARM bounds, the V3D before and after, the SET. */
	CHECK(f.fw_calls - calls == 5u);

	/* A target above the max the firmware announces now is clamped down on the re-ask:
	 * never a SET outside the announced [min, max] (the strict fake fails the test
	 * otherwise). */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0); /* target 1000 MHz */
	f.core_max_hz = 800u * F_MHZ;		   /* the announced max drops */
	f.core_follows_arm = true;
	f.core_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_CORE);
	CHECK(f.sets[2].rate == 800u * F_MHZ); /* clamped, not the 1000 MHz target */
	CHECK(r.core_reasked_hz == 800u * F_MHZ);
	CHECK(f.core_hz == 800u * F_MHZ);

	/* CORE moved but its bounds cannot be read: no re-request, the ARM raise stands. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_follows_arm = true;
	f.core_moved_to_hz = 500u * F_MHZ;
	f.rc_core_min = -5;
	CHECK(dtv_clock_raise(&s, &r) == 0);
	CHECK(f.nsets == 2u); /* the raise_core SET and the ARM SET */
	CHECK(r.core_reasked_hz == 0u);
	CHECK(f.core_hz == 500u * F_MHZ);
}

static void test_governor_write_reasks_core_target_when_set(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one r1;
	uint32_t asked = 0u, answered = 0u;
	uint32_t calls;

	/* Without a target, a governor write touches ARM only, exactly as today: three
	 * firmware calls (the two bounds and the SET), no CORE tag, and a CORE the ARM write
	 * moved is left as the firmware put it. */
	fake_reset(&f);
	state_init(&s, &f);
	f.core_follows_arm = true;
	f.core_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(asked == 1800u * F_MHZ && answered == 1800u * F_MHZ);
	CHECK(f.fw_calls == 3u);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.core_hz == 500u * F_MHZ); /* left as the firmware put it */

	/* With a target set, the same write reads the CORE after and re-asks the target. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_follows_arm = true;
	f.core_moved_to_hz = 500u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM && f.sets[1].rate == 1800u * F_MHZ);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_CORE);
	CHECK(f.sets[2].rate == 1000u * F_MHZ); /* the target */
	CHECK(f.core_hz == 1000u * F_MHZ);

	/* The CORE at the target and unmoved: no re-ask. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 2u); /* the raise_core SET and the ARM SET, nothing more */
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM);
	CHECK(f.core_hz == 1000u * F_MHZ);

	/* A CORE drifted from the target is re-asked even when the ARM write did not move
	 * it. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_hz = 700u * F_MHZ;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 3u);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_CORE && f.sets[2].rate == 1000u * F_MHZ);
	CHECK(f.core_hz == 1000u * F_MHZ);

	/* CORE bounds unreadable: the ARM write stands, no re-ask, no error. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.rc_core_min = -5;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == 0);
	CHECK(f.nsets == 2u);
	CHECK(f.core_hz == 1000u * F_MHZ);

	/* Latched: the write refuses before any call, target or not. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_set_arm(&s, 1800u * F_MHZ, &asked, &answered) == DTV_CLOCK_EPERM);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 1u);
}

static void test_guard_drops_core_too_when_a_target_is_set(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise r;
	struct dtv_clock_raise_one r1;
	uint32_t asked = 0u, answered = 0u;
	uint32_t v3d_asked = 0u;
	uint32_t core_asked = 0u;
	uint32_t calls;

	/* With a target set, the guard drops BOTH clocks to their minima and its result says
	 * what it wrote. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);	   /* the ARM minimum */
	CHECK(v3d_asked == 0u);		   /* no V3D target: the V3D is not touched */
	CHECK(core_asked == 500u * F_MHZ); /* the CORE minimum */
	CHECK(f.nsets == 3u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_ARM && f.sets[1].rate == 1500u * F_MHZ);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_CORE && f.sets[2].rate == 500u * F_MHZ);
	CHECK(f.arm_hz == 1500u * F_MHZ);
	CHECK(f.core_hz == 500u * F_MHZ);
	CHECK(f.v3d_hz == 960u * F_MHZ);
	CHECK(s.latched);

	/* No clock is raised again in the boot: every raise refuses without a call. */
	calls = f.fw_calls;
	CHECK(dtv_clock_raise(&s, &r) == DTV_CLOCK_EPERM);
	CHECK(dtv_clock_raise_core(&s, &r1) == DTV_CLOCK_EPERM);
	CHECK(dtv_clock_set_arm(&s, 2400u * F_MHZ, &asked, &answered) == DTV_CLOCK_EPERM);
	{
		uint32_t seen = 0u, reasked = 0u;

		CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 0);
	}
	CHECK(f.fw_calls == calls);

	/* Still hot: both minima are written again. */
	CHECK(dtv_clock_guard(&s, 85000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ && core_asked == 500u * F_MHZ);
	CHECK(f.nsets == 5u);

	/* With both targets set, the guard drops ARM, then the V3D, then the CORE. */
	fake_reset(&f);
	state_init(&s, &f);
	{
		struct dtv_clock_raise_one rv;

		CHECK(dtv_clock_raise_v3d(&s, &rv) == 0);
		CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	}
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(v3d_asked == 500u * F_MHZ);
	CHECK(core_asked == 500u * F_MHZ);
	CHECK(f.nsets == 5u);
	CHECK(f.sets[2].id == DTV_CLOCK_ID_ARM);
	CHECK(f.sets[3].id == DTV_CLOCK_ID_V3D && f.sets[3].rate == 500u * F_MHZ);
	CHECK(f.sets[4].id == DTV_CLOCK_ID_CORE && f.sets[4].rate == 500u * F_MHZ);

	/* Without a target the guard writes ARM only, exactly as today. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(v3d_asked == 0u && core_asked == 0u);
	CHECK(f.nsets == 1u);
	CHECK(f.sets[0].id == DTV_CLOCK_ID_ARM);
	CHECK(f.core_hz == 910u * F_MHZ);

	/* With a target but the CORE bounds unreadable: ARM drops, the CORE is left as the
	 * firmware put it, and the latch holds. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.rc_core_max = -5;
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(core_asked == 0u);
	CHECK(f.nsets == 2u); /* the raise_core SET and the ARM drop */
	CHECK(f.core_hz == 1000u * F_MHZ);
	CHECK(s.latched);

	/* With a target but the CORE SET refused: best effort -- the ARM drop and the latch
	 * stand, and the result says the CORE was not written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.rc_core_set = -5;
	CHECK(dtv_clock_guard(&s, 80000u, &asked, &v3d_asked, &core_asked) == 1);
	CHECK(asked == 1500u * F_MHZ);
	CHECK(core_asked == 0u);
	CHECK(f.nsets == 3u);		   /* both attempts are recorded */
	CHECK(f.core_hz == 1000u * F_MHZ); /* not dropped */
	CHECK(s.latched);
}

static void test_core_keep_reasks_the_target_on_drift(void)
{
	struct fake f;
	struct dtv_clock_state s;
	struct dtv_clock_raise_one r1;
	uint32_t seen = 0u, reasked = 0u;
	uint32_t calls;

	/* No target: nothing at all, no call. */
	fake_reset(&f);
	state_init(&s, &f);
	calls = f.fw_calls;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 0);
	CHECK(f.fw_calls == calls);
	CHECK(seen == 0u && reasked == 0u);

	/* At the target: read and compared, nothing written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 0);
	CHECK(seen == 1000u * F_MHZ);
	CHECK(reasked == 0u);
	CHECK(f.nsets == 1u); /* only the raise_core SET */

	/* Drifted: the target is asked again. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_hz = 500u * F_MHZ;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 1);
	CHECK(seen == 500u * F_MHZ);
	CHECK(reasked == 1000u * F_MHZ);
	CHECK(f.nsets == 2u);
	CHECK(f.sets[1].id == DTV_CLOCK_ID_CORE && f.sets[1].rate == 1000u * F_MHZ);
	CHECK(f.core_hz == 1000u * F_MHZ);

	/* The target above the max announced now is clamped down on the re-ask. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_max_hz = 800u * F_MHZ;
	f.core_hz = 500u * F_MHZ;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 1);
	CHECK(reasked == 800u * F_MHZ);
	CHECK(f.sets[1].rate == 800u * F_MHZ);
	CHECK(f.core_hz == 800u * F_MHZ);

	/* Latched: no call at all, even with a target set. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	s.latched = true;
	calls = f.fw_calls;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 0);
	CHECK(f.fw_calls == calls);
	CHECK(f.nsets == 1u);

	/* The rate unreadable: nothing written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.rc_rate = -5;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 0);
	CHECK(seen == 0u && reasked == 0u);
	CHECK(f.nsets == 1u);

	/* The bounds unreadable: nothing written. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.rc_core_min = -5;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == 0);
	CHECK(f.nsets == 1u);

	/* The re-ask's SET fails: the call's own error, the attempt recorded, nothing
	 * asked. */
	fake_reset(&f);
	state_init(&s, &f);
	CHECK(dtv_clock_raise_core(&s, &r1) == 0);
	f.core_hz = 500u * F_MHZ;
	f.rc_core_set = -5;
	CHECK(dtv_clock_core_keep(&s, &seen, &reasked) == -5);
	CHECK(seen == 500u * F_MHZ);
	CHECK(reasked == 0u);
	CHECK(f.nsets == 2u);
	CHECK(f.core_hz == 500u * F_MHZ);
}

int main(void)
{
	test_sample_and_format();
	test_sample_counts_failures();
	test_raise_sets_exactly_max();
	test_raise_records_the_answered_rate();
	test_raise_refused_writes_nothing();
	test_v3d_reasked_only_when_moved();
	test_guard_drops_to_min_and_latches();
	test_guard_latches_even_when_the_write_fails();
	test_never_a_set_out_of_range();
	test_raise_v3d_sets_exactly_max();
	test_raise_v3d_refused_writes_nothing();
	test_arm_raise_reasks_the_target_when_set();
	test_governor_write_reasks_the_target_when_set();
	test_guard_drops_v3d_too_when_a_target_is_set();
	test_v3d_keep_reasks_the_target_on_drift();
	test_raise_core_sets_exactly_max();
	test_raise_core_refused_writes_nothing();
	test_arm_raise_reasks_core_target_when_set();
	test_governor_write_reasks_core_target_when_set();
	test_guard_drops_core_too_when_a_target_is_set();
	test_core_keep_reasks_the_target_on_drift();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
