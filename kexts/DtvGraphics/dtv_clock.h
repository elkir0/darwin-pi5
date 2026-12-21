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
 *      move V3D, so the rate V3D had before is asked back, clamped into V3D's own [min, max];
 *      when dtv_clock_raise_v3d has set a target, the target is asked back instead (this
 *      project's own).  The governor around it is ported in dtv_clockgov.h (dtvclock=3).
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by DtvClock.cpp)
 * and on the host over a fake firmware (tests/dtv_clock_host.c).  It allocates nothing, has no
 * floating point, no recursion and no VLA, and keeps its state in a struct the caller owns.
 *
 * SAFE BY DESIGN: the only clocks this core ever writes are ARM (id 3), CORE (id 4) and V3D
 * (id 5) -- ARM to its maximum or a governor level, V3D to put back the rate it had before an
 * ARM change or, when dtv_clock_raise_v3d has set a target, to that target, CORE only to the
 * target dtv_clock_raise_core has set; every rate asked is clamped into that clock's own
 * [min, max] as the firmware announced them; a tag that does not answer leaves its field 0 and
 * changes nothing; at or above 80 C the ARM clock is dropped to the minimum and, when a V3D or
 * CORE target was set, that clock to its own minimum, and none is raised again in this boot.
 * skip_setting_turbo is always 0, as Linux's clk-raspberrypi sends.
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
	bool latched;		 /* the guard fired: dtv_clock_raise refuses until the boot ends */
	uint32_t v3d_target_hz;	 /* the V3D rate dtv_clock_raise_v3d asked for, 0 when none: an
				  * ARM change re-asks it instead of the previous rate, the guard
				  * drops the V3D to its minimum while it is set, and
				  * dtv_clock_v3d_keep re-asks it when the V3D drifts from it */
	uint32_t core_target_hz; /* the CORE rate dtv_clock_raise_core asked for, 0 when none: an
				  * ARM change re-asks it when it moved the CORE, the guard drops
				  * the CORE to its minimum while it is set, and
				  * dtv_clock_core_keep re-asks it when the CORE drifts from it */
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
	uint32_t core_min_hz;	  /* GET_MIN_CLOCK_RATE(CORE), read only */
	uint32_t core_max_hz;	  /* GET_MAX_CLOCK_RATE(CORE), read only */
	uint32_t temp_millic;	  /* GET_TEMPERATURE(id 0), millidegrees C */
	uint32_t core_uv;	  /* GET_VOLTAGE(id 1 = core), microvolts */
	uint32_t throttled;	  /* GET_THROTTLED, the firmware's word */
	uint32_t failed;	  /* how many tags did not answer (or answered another id) */
};

/* What dtv_clock_raise did, for the caller's log. */
struct dtv_clock_raise {
	uint32_t asked_hz;	  /* the rate SET_CLOCK_RATE(ARM) was sent; 0 when refused */
	uint32_t answered_hz;	  /* the rate the firmware answered (word 1); 0 when refused */
	uint32_t v3d_before_hz;	  /* GET_CLOCK_RATE(V3D) before the ARM change */
	uint32_t v3d_after_hz;	  /* GET_CLOCK_RATE(V3D) after it; 0 when the read failed */
	uint32_t v3d_reasked_hz;  /* the V3D re-request's rate; 0 when none was made */
	uint32_t core_reasked_hz; /* the CORE re-request's rate; 0 when none was made -- a CORE
				   * re-request is only ever made when a CORE target was set */
};

/* What dtv_clock_raise_v3d or dtv_clock_raise_core did, for the caller's log. */
struct dtv_clock_raise_one {
	uint32_t asked_hz;    /* the rate SET_CLOCK_RATE was sent; 0 when refused */
	uint32_t answered_hz; /* the rate the firmware answered (word 1); 0 when refused */
	uint32_t readback_hz; /* GET_CLOCK_RATE of the clock afterwards; 0 when the read failed */
};

/*
 * Sample the clocks, the temperature, the core voltage and the throttle word: fourteen property
 * calls.  A tag that fails (the call answers an error, or the reply echoes another id) leaves
 * its field 0 and increments `failed`; nothing is written to the firmware.
 */
void dtv_clock_sample(struct dtv_clock_state *s, struct dtv_clock_sample *out);

/*
 * One line, NUL-terminated and newline-terminated, truncated to `size` bytes, such as
 * "dtvclock: arm 1500/1499 MHz (min 1500 max 2400) v3d 960/960 (min 500 max 960) core 910 (min
 * 500 max 1000) temp 52.3 C 1.000 V throttled 0x0".  Rates are printed in MHz (Hz / 1000000),
 * the temperature with one decimal, the voltage with three.  A field whose tag failed prints as
 * 0.
 */
void dtv_clock_format(const struct dtv_clock_sample *s, char *buf, uint32_t size);

/*
 * Raise the ARM clock to the firmware's announced maximum.  Refuses -- writes nothing and
 * returns an error -- when the state is latched (the guard fired), when either bound cannot be
 * read or reads 0, or when min > max.  The rate asked is always clamped into [min, max]; the
 * rate the firmware answers (word 1) is what `answered_hz` records, never the request.  V3D is
 * read before and after the ARM change: if the firmware moved it, the rate it had before is
 * asked back, clamped into V3D's own [min, max] (P/ vc_mailbox.cpp:1915, dvfs_keep_v3d) -- or,
 * when dtv_clock_raise_v3d has set a target, the target is asked back instead, so an ARM change
 * never undoes the raise; a V3D whose bounds cannot be read is left as the firmware put it
 * (v3d_reasked_hz stays 0).  CORE is read before and after only when dtv_clock_raise_core has
 * set a target, and when the ARM change moved it the target is asked back, clamped into CORE's
 * own [min, max] (core_reasked_hz); without a target no CORE tag is called, as before.  No
 * clock but ARM, CORE and V3D is ever written.  Returns 0, or the negative of an errno: -1
 * (EPERM) when latched, -22 (EINVAL) when the bounds are unusable, else the property call's own
 * error.
 */
int dtv_clock_raise(struct dtv_clock_state *s, struct dtv_clock_raise *out);

/*
 * Raise the V3D clock to the firmware's announced maximum (the shell's dtvclock_v3d=1).
 * Refuses -- writes nothing and returns an error -- when the state is latched (the guard
 * fired), when either V3D bound cannot be read or reads 0, or when min > max.  The rate asked
 * is the maximum clamped into [min, max]; the rate the firmware answers (word 1) is what
 * `answered_hz` records, never the request, and `readback_hz` is GET_CLOCK_RATE(V3D) afterwards
 * (0 when that read fails).  On success the asked rate is remembered in the state as
 * `v3d_target_hz`: an ARM change re-asks it instead of the previous rate (dtv_clock_raise,
 * dtv_clock_set_arm), the guard drops the V3D to its own minimum while it is set, and
 * dtv_clock_v3d_keep re-asks it when the V3D drifts from it.  Only V3D is written.  Returns 0,
 * or the negative of an errno: -1 (EPERM) when latched, -22 (EINVAL) when the bounds are
 * unusable, else the property call's own error.
 */
int dtv_clock_raise_v3d(struct dtv_clock_state *s, struct dtv_clock_raise_one *out);

/*
 * Raise the CORE clock to the firmware's announced maximum (the shell's dtvclock_core=1),
 * exactly as dtv_clock_raise_v3d does for the V3D: the same refusals (latched, a bound that
 * cannot be read or reads 0, min > max), the rate asked clamped into [min, max], `asked_hz`,
 * `answered_hz` and `readback_hz` recorded the same way, and on success the asked rate
 * remembered in the state as `core_target_hz`: an ARM change re-asks it when it moved the CORE
 * (dtv_clock_raise, dtv_clock_set_arm), the guard drops the CORE to its own minimum while it is
 * set, and dtv_clock_core_keep re-asks it when the CORE drifts from it.  Only CORE is written.
 * Returns 0, or the negative of an errno, as dtv_clock_raise_v3d.
 */
int dtv_clock_raise_core(struct dtv_clock_state *s, struct dtv_clock_raise_one *out);

/*
 * Set the ARM clock to `hz` -- one governor level -- clamped into the firmware's announced
 * [min, max], as dtv_clock_raise clamps.  Refuses -- writes nothing and returns an error --
 * when the state is latched (the guard fired), when either bound cannot be read or reads 0,
 * when min > max, or when `hz` is 0.  The rate the firmware answers (word 1) is what
 * `*answered_hz` records, never the request; both outputs stay 0 when the call refuses or
 * fails.  Without a V3D or CORE target only ARM is written, as before: no V3D or CORE tag is
 * called.  With a target (dtv_clock_raise_v3d, dtv_clock_raise_core), that clock is read after
 * the ARM write and, no longer at the target clamped into its own [min, max], the target is
 * asked again, so a governor write never moves it off the raise -- best effort: bounds or a
 * rate that cannot be read, or a failed re-ask, leave the clock as the firmware put it and the
 * ARM write's result stands.  Returns 0,
 * or the negative of an errno: -1 (EPERM) when latched, -22 (EINVAL) when the bounds are
 * unusable or `hz` is 0, else the property call's own error.
 */
int dtv_clock_set_arm(struct dtv_clock_state *s, uint32_t hz, uint32_t *asked_hz,
		      uint32_t *answered_hz);

/*
 * The thermal guard, called on a sample's temperature.  Below DTV_CLOCK_GUARD_MILLIC nothing is
 * done and 0 is returned.  At or above it the state is latched FIRST (dtv_clock_raise,
 * dtv_clock_raise_v3d and dtv_clock_raise_core refuse from then on, whatever follows), then
 * SET_CLOCK_RATE(ARM, min) is asked, the rate clamped into [min, max]: 1 is returned and
 * *asked_hz holds the rate asked; when the bounds cannot be read or the call fails, the
 * negative of an errno is returned and *asked_hz stays 0 -- latched all the same.  When a V3D
 * target was set, the V3D is dropped to its own minimum too, clamped into its [min, max], and
 * *v3d_asked_hz holds that rate; when a CORE target was set, the CORE is dropped to its own
 * minimum too and *core_asked_hz holds that rate -- best effort for both: bounds that cannot be
 * read or a failed SET leave the clock as the firmware put it and its *asked_hz 0, the latch
 * holding either way.  An already-latched state is not an error: a hot sample writes the minima
 * again.
 */
int dtv_clock_guard(struct dtv_clock_state *s, uint32_t temp_millic, uint32_t *asked_hz,
		    uint32_t *v3d_asked_hz, uint32_t *core_asked_hz);

/*
 * The V3D watchdog, called on a guard tick.  Nothing is done and 0 is returned when no target
 * was set, when the state is latched, or when V3D's bounds or rate cannot be read (the V3D is
 * left as the firmware put it).  Otherwise the V3D is read: at the target, clamped into its
 * [min, max] as announced now -- 0, nothing written; away from it -- the target is asked again,
 * clamped: 1 is returned, *seen_hz holds the rate read and *asked_hz the rate asked.  When the
 * re-ask's SET fails, its own error is returned and *asked_hz stays 0.
 */
int dtv_clock_v3d_keep(struct dtv_clock_state *s, uint32_t *seen_hz, uint32_t *asked_hz);

/*
 * The CORE watchdog, called on a guard tick: exactly dtv_clock_v3d_keep for the CORE clock and
 * its `core_target_hz`.
 */
int dtv_clock_core_keep(struct dtv_clock_state *s, uint32_t *seen_hz, uint32_t *asked_hz);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_CLOCK_H */
