/*
 * DtvClock: the ARM cores' clock through the VideoCore firmware, in darwin-pi5: a core that
 * knows the property tags and the policy and reaches the board only through struct
 * dtv_clock_ops.
 *
 * Sources (facts, not code):
 *   L/ Linux include/soc/bcm2835/raspberrypi-firmware.h (GPL-2.0; read for the tag values and
 *      the clock ids only): GET_CLOCK_RATE 0x00030002, GET_VOLTAGE 0x00030003,
 *      GET_MAX_CLOCK_RATE 0x00030004, GET_TEMPERATURE 0x00030006, GET_MIN_CLOCK_RATE 0x00030007,
 *      GET_THROTTLED 0x00030046, GET_CLOCK_RATE_MEASURED 0x00030047, SET_CLOCK_RATE 0x00038002;
 *      clock ids ARM 3, CORE 4, V3D 5.  The temperature and throttled tags are the same values
 *      dtv_fan.c uses.
 *   P/ Pectin (MIT, commit 3c57ff2), platform/bcm2712/vc_mailbox.cpp: the V3D re-request after
 *      an ARM change (dvfs_keep_v3d, vc_mailbox.cpp:1915) -- a change of the ARM turbo state can
 *      move V3D, so the rate V3D had before is asked back, clamped into V3D's own [min, max].
 *      The governor around it is ported in dtv_clockgov.h (dtvclock=3), which writes ARM only.
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvClock.cpp)
 * and on the host over a fake firmware (tests/dtv_clock_host.c).  It allocates nothing, has no
 * floating point, no recursion and no VLA, and keeps its state in a struct the caller owns.
 *
 * SAFE BY DESIGN: the only clock this core ever writes is ARM (id 3), and V3D (id 5) only to put
 * back the rate it had before an ARM change; every rate asked is clamped into that clock's own
 * [min, max] as the firmware announced them; a tag that does not answer leaves its field 0 and
 * changes nothing; at or above 80 C the ARM clock is dropped to the minimum and never raised
 * again in this boot.  skip_setting_turbo is always 0, as Linux's clk-raspberrypi sends.
 */

#ifndef DTV_CLOCK_H
#define DTV_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- The firmware's property tags (Linux include/soc/bcm2835/raspberrypi-firmware.h) -------- */
#define DTV_CLOCK_TAG_GET_CLOCK_RATE 0x00030002u	  /* {id, Hz} */
#define DTV_CLOCK_TAG_GET_VOLTAGE 0x00030003u		  /* {id, microvolts}; id 1 = core */
#define DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE 0x00030004u	  /* {id, Hz} */
#define DTV_CLOCK_TAG_GET_TEMPERATURE 0x00030006u	  /* {id 0, millidegrees C} */
#define DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE 0x00030007u	  /* {id, Hz} */
#define DTV_CLOCK_TAG_GET_THROTTLED 0x00030046u		  /* one word */
#define DTV_CLOCK_TAG_GET_CLOCK_RATE_MEASURED 0x00030047u /* {id, Hz} */
#define DTV_CLOCK_TAG_SET_CLOCK_RATE 0x00038002u	  /* {id, Hz, skip_setting_turbo} */

/* ---- The clock ids (L/; P/ vc_mailbox.hpp:9-11) ---------------------------------------------- */
#define DTV_CLOCK_ID_ARM 3u
#define DTV_CLOCK_ID_CORE 4u
#define DTV_CLOCK_ID_V3D 5u

/* The thermal guard: at or above this many millidegrees (80 C) the ARM clock drops to its
 * minimum and is never raised again in this boot. */
#define DTV_CLOCK_GUARD_MILLIC 80000u

/*
 * What the core needs of the board: one property call of the firmware (DtvPlatform.h -- `value`
 * holds the request's bytes and receives the answer, serialized and bounded by the kernel),
 * and the opaque context it is called with.  None of it is called from a hard interrupt.  The
 * core never waits: it has no delay, and no loop that could become one.
 */
struct dtv_clock_ops {
	int (*fw_property)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
};

struct dtv_clock_state {
	const struct dtv_clock_ops *ops;
	void *ctx;
	bool latched; /* the guard fired: dtv_clock_raise refuses until the boot ends */
};

/* One sample of the clocks and the sensors.  A tag that failed leaves its field 0 and is
 * counted in `failed`. */
struct dtv_clock_sample {
	uint32_t arm_hz;	  /* GET_CLOCK_RATE(ARM) */
	uint32_t arm_measured_hz; /* GET_CLOCK_RATE_MEASURED(ARM) */
	uint32_t arm_min_hz;	  /* GET_MIN_CLOCK_RATE(ARM) */
	uint32_t arm_max_hz;	  /* GET_MAX_CLOCK_RATE(ARM) */
	uint32_t v3d_hz;	  /* GET_CLOCK_RATE(V3D) */
	uint32_t v3d_measured_hz; /* GET_CLOCK_RATE_MEASURED(V3D) */
	uint32_t v3d_min_hz;	  /* GET_MIN_CLOCK_RATE(V3D), read only */
	uint32_t v3d_max_hz;	  /* GET_MAX_CLOCK_RATE(V3D), read only */
	uint32_t core_hz;	  /* GET_CLOCK_RATE(CORE) */
	uint32_t temp_millic;	  /* GET_TEMPERATURE(id 0), millidegrees C */
	uint32_t core_uv;	  /* GET_VOLTAGE(id 1 = core), microvolts */
	uint32_t throttled;	  /* GET_THROTTLED, the firmware's word */
	uint32_t failed;	  /* how many tags did not answer (or answered another id) */
};

/* What dtv_clock_raise did, for the caller's log. */
struct dtv_clock_raise {
	uint32_t asked_hz;	 /* the rate SET_CLOCK_RATE(ARM) was sent; 0 when refused */
	uint32_t answered_hz;	 /* the rate the firmware answered (word 1); 0 when refused */
	uint32_t v3d_before_hz;	 /* GET_CLOCK_RATE(V3D) before the ARM change */
	uint32_t v3d_after_hz;	 /* GET_CLOCK_RATE(V3D) after it; 0 when the read failed */
	uint32_t v3d_reasked_hz; /* the V3D re-request's rate; 0 when none was made */
};

/*
 * Sample the clocks, the temperature, the core voltage and the throttle word: ten property
 * calls.  A tag that fails (the call answers an error, or the reply echoes another id) leaves
 * its field 0 and increments `failed`; nothing is written to the firmware.
 */
void dtv_clock_sample(struct dtv_clock_state *s, struct dtv_clock_sample *out);

/*
 * One line, NUL-terminated and newline-terminated, truncated to `size` bytes, such as
 * "dtvclock: arm 1500/1499 MHz (min 1500 max 2400) v3d 960/960 (min 500 max 960) core 910 temp
 * 52.3 C 1.000 V throttled 0x0".  Rates are printed in MHz (Hz / 1000000), the temperature with
 * one decimal, the voltage with three.  A field whose tag failed prints as 0.
 */
void dtv_clock_format(const struct dtv_clock_sample *s, char *buf, uint32_t size);

/*
 * Raise the ARM clock to the firmware's announced maximum.  Refuses -- writes nothing and
 * returns an error -- when the state is latched (the guard fired), when either bound cannot be
 * read or reads 0, or when min > max.  The rate asked is always clamped into [min, max]; the
 * rate the firmware answers (word 1) is what `answered_hz` records, never the request.  V3D is
 * read before and after the ARM change: if the firmware moved it, the rate it had before is
 * asked back, clamped into V3D's own [min, max] (P/ vc_mailbox.cpp:1915, dvfs_keep_v3d); a V3D
 * whose bounds cannot be read is left as the firmware put it (v3d_reasked_hz stays 0).  No
 * other clock is ever written.  Returns 0, or the negative of an errno: -1 (EPERM) when
 * latched, -22 (EINVAL) when the bounds are unusable, else the property call's own error.
 */
int dtv_clock_raise(struct dtv_clock_state *s, struct dtv_clock_raise *out);

/*
 * Set the ARM clock to `hz` -- one governor level -- clamped into the firmware's announced
 * [min, max], as dtv_clock_raise clamps.  Refuses -- writes nothing and returns an error --
 * when the state is latched (the guard fired), when either bound cannot be read or reads 0,
 * when min > max, or when `hz` is 0.  Only ARM is written: unlike dtv_clock_raise, no V3D
 * re-request is made (the governor writes no clock but ARM; a firmware that moves V3D with
 * the ARM turbo state is left as it put it).  The rate the firmware answers (word 1) is what
 * `*answered_hz` records, never the request; both outputs stay 0 when the call refuses or
 * fails.  Returns 0, or the negative of an errno: -1 (EPERM) when latched, -22 (EINVAL) when
 * the bounds are unusable or `hz` is 0, else the property call's own error.
 */
int dtv_clock_set_arm(struct dtv_clock_state *s, uint32_t hz, uint32_t *asked_hz,
		      uint32_t *answered_hz);

/*
 * The thermal guard, called on a sample's temperature.  Below DTV_CLOCK_GUARD_MILLIC nothing is
 * done and 0 is returned.  At or above it the state is latched FIRST (dtv_clock_raise refuses
 * from then on, whatever follows), then SET_CLOCK_RATE(ARM, min) is asked, the rate clamped
 * into [min, max]: 1 is returned and *asked_hz holds the rate asked; when the bounds cannot be
 * read or the call fails, the negative of an errno is returned and *asked_hz stays 0 -- latched
 * all the same.  An already-latched state is not an error: a hot sample writes the minimum
 * again.
 */
int dtv_clock_guard(struct dtv_clock_state *s, uint32_t temp_millic, uint32_t *asked_hz);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_CLOCK_H */
