/*
 * DtvClock: the ARM cores' clock through the VideoCore firmware, in darwin-pi5: the core (see
 * dtv_clock.h for the sources and the safety rules).
 *
 * The tag values and the clock ids are facts read from Linux's
 * include/soc/bcm2835/raspberrypi-firmware.h; the V3D re-request after an ARM change is after
 * Pectin's platform/bcm2712/vc_mailbox.cpp (dvfs_keep_v3d, commit 3c57ff2, MIT).  Nothing is
 * copied from either.  dtv_clock_set_arm, the one-level write the governor of dtv_clockgov.h
 * makes, dtv_clock_raise_v3d and dtv_clock_v3d_keep, the V3D raise and its watchdog, and
 * dtv_clock_raise_core and dtv_clock_core_keep, the same for the CORE clock, are this project's
 * own.
 */

#include "dtv_clock.h"

#include <stddef.h>
#include <string.h>

/* clang-format off */
/* Return codes: 0, or the negative of a Darwin errno (bsd/sys/errno.h). */
#define DTV_CLOCK_OK 0
#define DTV_CLOCK_EPERM (-1)	/* latched: the guard fired, raise refuses */
#define DTV_CLOCK_EINVAL (-22)	/* a bound read 0, could not be read, or min > max */
#define DTV_CLOCK_GUARD_DROPPED 1 /* the guard fired and the minimum was written */
#define DTV_CLOCK_REASKED 1	/* the watchdog re-asked the target */
/* clang-format on */

/* ---- The board, through the ops ------------------------------------------------------------- */

/*
 * One {id, value} tag: the request is {id, 0}, 8 bytes; the reply's word 1 replaces the 0.  An
 * answer for another id is not believed (the same check dtv_fan.c makes on the temperature).
 */
static bool get_word2(struct dtv_clock_state *s, uint32_t tag, uint32_t id, uint32_t *out)
{
	uint32_t value[2] = {id, 0u};

	if (s->ops->fw_property(s->ctx, tag, value, sizeof(value)) != 0) {
		return false;
	}
	if (value[0] != id) {
		return false;
	}
	*out = value[1];
	return true;
}

/* One SET_CLOCK_RATE: {id, rate, skip_setting_turbo = 0}, 12 bytes; the reply's word 1 is the
 * rate actually set. */
static int set_rate(struct dtv_clock_state *s, uint32_t id, uint32_t rate, uint32_t *answered)
{
	uint32_t value[3] = {id, rate, 0u};
	int rc = s->ops->fw_property(s->ctx, DTV_CLOCK_TAG_SET_CLOCK_RATE, value, sizeof(value));

	if (rc == 0 && answered != NULL) {
		*answered = value[1];
	}
	return rc;
}

/* The rate asked is always clamped into the clock's own [min, max]; the callers have checked
 * that both bounds are nonzero and min <= max. */
static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

/* Read a clock's [min, max]; false when either bound is unusable. */
static bool read_bounds(struct dtv_clock_state *s, uint32_t id, uint32_t *min_hz, uint32_t *max_hz)
{
	if (!get_word2(s, DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE, id, min_hz) ||
	    !get_word2(s, DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE, id, max_hz)) {
		return false;
	}
	return *min_hz != 0u && *max_hz != 0u && *min_hz <= *max_hz;
}

/* ---- The sample ----------------------------------------------------------------------------- */

void dtv_clock_sample(struct dtv_clock_state *s, struct dtv_clock_sample *out)
{
	/* The {id, value} tags, and the field of the sample each fills. */
	static const struct {
		uint32_t tag;
		uint32_t id;
		size_t off;
	} kTags[] = {
	    {DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_ARM,
	     offsetof(struct dtv_clock_sample, arm_hz)},
	    {DTV_CLOCK_TAG_GET_CLOCK_RATE_MEASURED, DTV_CLOCK_ID_ARM,
	     offsetof(struct dtv_clock_sample, arm_measured_hz)},
	    {DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE, DTV_CLOCK_ID_ARM,
	     offsetof(struct dtv_clock_sample, arm_min_hz)},
	    {DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE, DTV_CLOCK_ID_ARM,
	     offsetof(struct dtv_clock_sample, arm_max_hz)},
	    {DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_V3D,
	     offsetof(struct dtv_clock_sample, v3d_hz)},
	    {DTV_CLOCK_TAG_GET_CLOCK_RATE_MEASURED, DTV_CLOCK_ID_V3D,
	     offsetof(struct dtv_clock_sample, v3d_measured_hz)},
	    {DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE, DTV_CLOCK_ID_V3D,
	     offsetof(struct dtv_clock_sample, v3d_min_hz)},
	    {DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE, DTV_CLOCK_ID_V3D,
	     offsetof(struct dtv_clock_sample, v3d_max_hz)},
	    {DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_CORE,
	     offsetof(struct dtv_clock_sample, core_hz)},
	    {DTV_CLOCK_TAG_GET_MIN_CLOCK_RATE, DTV_CLOCK_ID_CORE,
	     offsetof(struct dtv_clock_sample, core_min_hz)},
	    {DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE, DTV_CLOCK_ID_CORE,
	     offsetof(struct dtv_clock_sample, core_max_hz)},
	    {DTV_CLOCK_TAG_GET_TEMPERATURE, 0u, offsetof(struct dtv_clock_sample, temp_millic)},
	    {DTV_CLOCK_TAG_GET_VOLTAGE, 1u, offsetof(struct dtv_clock_sample, core_uv)},
	};
	uint32_t i;
	uint32_t word = 0u;

	memset(out, 0, sizeof(*out));
	for (i = 0u; i < sizeof(kTags) / sizeof(kTags[0]); i++) {
		uint32_t value[2] = {kTags[i].id, 0u};
		uint32_t *field = (uint32_t *)((char *)out + kTags[i].off);

		if (s->ops->fw_property(s->ctx, kTags[i].tag, value, sizeof(value)) == 0 &&
		    value[0] == kTags[i].id) {
			*field = value[1];
		} else {
			out->failed++;
		}
	}
	/* get_throttled: one word in, one word out, no id (dtv_fan.c reads it the same way). */
	if (s->ops->fw_property(s->ctx, DTV_CLOCK_TAG_GET_THROTTLED, &word, sizeof(word)) == 0) {
		out->throttled = word;
	} else {
		out->failed++;
	}
}

/* ---- The line ------------------------------------------------------------------------------- */

/* The line is built by hand: the core has no printf of its own, in the kext or on the host.
 * `len` counts the bytes the line would need; only the first `size` - 1 are written, and the
 * caller's buffer is always NUL-terminated when size > 0. */
static void out_char(char *buf, uint32_t size, uint32_t *len, char c)
{
	if (*len + 1u < size) {
		buf[*len] = c;
	}
	(*len)++;
}

static void out_str(char *buf, uint32_t size, uint32_t *len, const char *str)
{
	while (*str != '\0') {
		out_char(buf, size, len, *str);
		str++;
	}
}

/* v in the given base (10 or 16), at least `width` digits, zero-padded. */
static void out_u32(char *buf, uint32_t size, uint32_t *len, uint32_t v, uint32_t base,
		    uint32_t width)
{
	char digits[16];
	uint32_t n = 0u;

	do {
		uint32_t d = v % base;

		digits[n++] = (char)(d < 10u ? '0' + d : 'a' + (d - 10u));
		v /= base;
	} while (v != 0u && n < 16u);
	while (n < width && n < 16u) {
		digits[n++] = '0';
	}
	while (n > 0u) {
		out_char(buf, size, len, digits[--n]);
	}
}

void dtv_clock_format(const struct dtv_clock_sample *s, char *buf, uint32_t size)
{
	uint32_t len = 0u;

	if (size == 0u) {
		return;
	}
	out_str(buf, size, &len, "dtvclock: arm ");
	out_u32(buf, size, &len, s->arm_hz / 1000000u, 10u, 1u);
	out_char(buf, size, &len, '/');
	out_u32(buf, size, &len, s->arm_measured_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, " MHz (min ");
	out_u32(buf, size, &len, s->arm_min_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, " max ");
	out_u32(buf, size, &len, s->arm_max_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, ") v3d ");
	out_u32(buf, size, &len, s->v3d_hz / 1000000u, 10u, 1u);
	out_char(buf, size, &len, '/');
	out_u32(buf, size, &len, s->v3d_measured_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, " (min ");
	out_u32(buf, size, &len, s->v3d_min_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, " max ");
	out_u32(buf, size, &len, s->v3d_max_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, ") core ");
	out_u32(buf, size, &len, s->core_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, " (min ");
	out_u32(buf, size, &len, s->core_min_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, " max ");
	out_u32(buf, size, &len, s->core_max_hz / 1000000u, 10u, 1u);
	out_str(buf, size, &len, ") temp ");
	out_u32(buf, size, &len, s->temp_millic / 1000u, 10u, 1u);
	out_char(buf, size, &len, '.');
	out_u32(buf, size, &len, (s->temp_millic % 1000u) / 100u, 10u, 1u);
	out_str(buf, size, &len, " C ");
	out_u32(buf, size, &len, s->core_uv / 1000000u, 10u, 1u);
	out_char(buf, size, &len, '.');
	out_u32(buf, size, &len, (s->core_uv % 1000000u) / 1000u, 10u, 3u);
	out_str(buf, size, &len, " V throttled 0x");
	out_u32(buf, size, &len, s->throttled, 16u, 1u);
	out_char(buf, size, &len, '\n');
	buf[len < size ? len : size - 1u] = '\0';
}

/* ---- The raise ------------------------------------------------------------------------------ */

int dtv_clock_raise(struct dtv_clock_state *s, struct dtv_clock_raise *out)
{
	uint32_t min_hz = 0u, max_hz = 0u;
	uint32_t v3d_before = 0u, v3d_after = 0u;
	uint32_t core_before = 0u, core_after = 0u;
	uint32_t asked, answered = 0u;
	int rc;

	memset(out, 0, sizeof(*out));
	if (s->latched) {
		/* The guard fired: never raise again in this boot, and no call is made. */
		return DTV_CLOCK_EPERM;
	}
	if (!read_bounds(s, DTV_CLOCK_ID_ARM, &min_hz, &max_hz)) {
		return DTV_CLOCK_EINVAL;
	}
	/* V3D as it is before the ARM change (P/ dvfs_keep_v3d). */
	(void)get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_V3D, &v3d_before);
	out->v3d_before_hz = v3d_before;
	/* CORE as it is before the ARM change, but only when a target was set (dtvclock_core=1):
	 * without one no CORE tag is called, exactly as before. */
	if (s->core_target_hz != 0u) {
		(void)get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_CORE, &core_before);
	}

	asked = clamp_u32(max_hz, min_hz, max_hz);
	rc = set_rate(s, DTV_CLOCK_ID_ARM, asked, &answered);
	if (rc != 0) {
		return rc;
	}
	out->asked_hz = asked;
	out->answered_hz = answered;

	/* V3D after: if the firmware moved it, the previous rate is asked back, clamped into
	 * V3D's own [min, max] (P/ vc_mailbox.cpp:1915) -- or, when a target was set, the target
	 * instead, so an ARM change never undoes the raise. */
	if (get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_V3D, &v3d_after)) {
		out->v3d_after_hz = v3d_after;
		if (v3d_before != 0u && v3d_after != v3d_before) {
			uint32_t vmin = 0u, vmax = 0u;

			if (read_bounds(s, DTV_CLOCK_ID_V3D, &vmin, &vmax)) {
				uint32_t want =
				    s->v3d_target_hz != 0u ? s->v3d_target_hz : v3d_before;
				uint32_t reask = clamp_u32(want, vmin, vmax);

				out->v3d_reasked_hz = reask;
				rc = set_rate(s, DTV_CLOCK_ID_V3D, reask, NULL);
				if (rc != 0) {
					return rc;
				}
			}
		}
	}
	/* CORE after: as V3D above, but only with a target set, and the target is always what is
	 * asked back, so an ARM change never undoes the raise. */
	if (s->core_target_hz != 0u && core_before != 0u &&
	    get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_CORE, &core_after) &&
	    core_after != core_before) {
		uint32_t cmin = 0u, cmax = 0u;

		if (read_bounds(s, DTV_CLOCK_ID_CORE, &cmin, &cmax)) {
			uint32_t reask = clamp_u32(s->core_target_hz, cmin, cmax);

			out->core_reasked_hz = reask;
			rc = set_rate(s, DTV_CLOCK_ID_CORE, reask, NULL);
			if (rc != 0) {
				return rc;
			}
		}
	}
	return DTV_CLOCK_OK;
}

/* ---- The raise of one clock to its maximum (V3D, CORE) ------------------------------------- */

/* Raise the clock `id` to the firmware's announced maximum and remember the asked rate in
 * `*target_hz` (the state's v3d_target_hz or core_target_hz): the target an ARM change
 * re-asks, the guard drops and the watchdog holds. */
static int raise_to_max(struct dtv_clock_state *s, uint32_t id, uint32_t *target_hz,
			struct dtv_clock_raise_one *out)
{
	uint32_t min_hz = 0u, max_hz = 0u;
	uint32_t asked, answered = 0u, readback = 0u;
	int rc;

	memset(out, 0, sizeof(*out));
	if (s->latched) {
		/* The guard fired: never raise again in this boot, and no call is made. */
		return DTV_CLOCK_EPERM;
	}
	if (!read_bounds(s, id, &min_hz, &max_hz)) {
		return DTV_CLOCK_EINVAL;
	}
	asked = clamp_u32(max_hz, min_hz, max_hz);
	rc = set_rate(s, id, asked, &answered);
	if (rc != 0) {
		return rc;
	}
	/* The rate read back, for the log: the answer is what the firmware said it set. */
	(void)get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, id, &readback);
	out->asked_hz = asked;
	out->answered_hz = answered;
	out->readback_hz = readback;
	*target_hz = asked;
	return DTV_CLOCK_OK;
}

int dtv_clock_raise_v3d(struct dtv_clock_state *s, struct dtv_clock_raise_one *out)
{
	return raise_to_max(s, DTV_CLOCK_ID_V3D, &s->v3d_target_hz, out);
}

int dtv_clock_raise_core(struct dtv_clock_state *s, struct dtv_clock_raise_one *out)
{
	return raise_to_max(s, DTV_CLOCK_ID_CORE, &s->core_target_hz, out);
}

/* ---- The governor's write ------------------------------------------------------------------ */

/* After an ARM write, put a clock that has a target set back at the target when the write
 * moved it off, clamped into its own [min, max] -- best effort: bounds or a rate that cannot
 * be read, or a failed re-ask, leave the clock as the firmware put it and the ARM write's
 * result stands; the watchdog tries again on its tick. */
static void reask_target(struct dtv_clock_state *s, uint32_t id, uint32_t target_hz)
{
	uint32_t min_hz = 0u, max_hz = 0u, after = 0u;

	if (read_bounds(s, id, &min_hz, &max_hz) &&
	    get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, id, &after)) {
		uint32_t want = clamp_u32(target_hz, min_hz, max_hz);

		if (after != want) {
			(void)set_rate(s, id, want, NULL);
		}
	}
}

int dtv_clock_set_arm(struct dtv_clock_state *s, uint32_t hz, uint32_t *asked_hz,
		      uint32_t *answered_hz)
{
	uint32_t min_hz = 0u, max_hz = 0u;
	uint32_t asked, answered = 0u;
	int rc;

	*asked_hz = 0u;
	*answered_hz = 0u;
	if (s->latched) {
		/* The guard fired: the governor stops for this boot, and no call is made. */
		return DTV_CLOCK_EPERM;
	}
	if (hz == 0u) {
		return DTV_CLOCK_EINVAL;
	}
	if (!read_bounds(s, DTV_CLOCK_ID_ARM, &min_hz, &max_hz)) {
		return DTV_CLOCK_EINVAL;
	}
	asked = clamp_u32(hz, min_hz, max_hz);
	rc = set_rate(s, DTV_CLOCK_ID_ARM, asked, &answered);
	if (rc != 0) {
		return rc;
	}
	*asked_hz = asked;
	*answered_hz = answered;
	/* With a target set, an ARM write must not move that clock off it: read it after and
	 * re-ask the target when it is no longer there, clamped into its own [min, max].  Best
	 * effort -- unreadable bounds or rate, or a failed re-ask, leave the clock as the
	 * firmware put it and the ARM write's result stands; the watchdog tries again on its
	 * tick.  Without a target no tag of that clock is called, exactly as before. */
	if (s->v3d_target_hz != 0u) {
		reask_target(s, DTV_CLOCK_ID_V3D, s->v3d_target_hz);
	}
	if (s->core_target_hz != 0u) {
		reask_target(s, DTV_CLOCK_ID_CORE, s->core_target_hz);
	}
	return DTV_CLOCK_OK;
}

/* ---- The guard ------------------------------------------------------------------------------ */

/* Drop a clock to its own minimum, clamped into its [min, max] -- best effort: bounds that
 * cannot be read or a failed SET leave the clock as the firmware put it and *asked_hz 0, the
 * latch holding either way, and a later hot sample tries again. */
static void drop_to_min(struct dtv_clock_state *s, uint32_t id, uint32_t *asked_hz)
{
	uint32_t min_hz = 0u, max_hz = 0u;

	*asked_hz = 0u;
	if (read_bounds(s, id, &min_hz, &max_hz)) {
		uint32_t asked = clamp_u32(min_hz, min_hz, max_hz);

		if (set_rate(s, id, asked, NULL) == 0) {
			*asked_hz = asked;
		}
	}
}

int dtv_clock_guard(struct dtv_clock_state *s, uint32_t temp_millic, uint32_t *asked_hz,
		    uint32_t *v3d_asked_hz, uint32_t *core_asked_hz)
{
	uint32_t min_hz = 0u, max_hz = 0u;
	uint32_t asked;
	int rc;

	*asked_hz = 0u;
	*v3d_asked_hz = 0u;
	*core_asked_hz = 0u;
	if (temp_millic < DTV_CLOCK_GUARD_MILLIC) {
		return DTV_CLOCK_OK;
	}
	/* Latched first: even when the minimum cannot be read or the call fails, the clock is
	 * never raised again in this boot. */
	s->latched = true;
	if (!read_bounds(s, DTV_CLOCK_ID_ARM, &min_hz, &max_hz)) {
		return DTV_CLOCK_EINVAL;
	}
	asked = clamp_u32(min_hz, min_hz, max_hz);
	rc = set_rate(s, DTV_CLOCK_ID_ARM, asked, NULL);
	if (rc != 0) {
		return rc;
	}
	*asked_hz = asked;
	/* A V3D or CORE target was set: that clock drops to its own minimum too. */
	if (s->v3d_target_hz != 0u) {
		drop_to_min(s, DTV_CLOCK_ID_V3D, v3d_asked_hz);
	}
	if (s->core_target_hz != 0u) {
		drop_to_min(s, DTV_CLOCK_ID_CORE, core_asked_hz);
	}
	return DTV_CLOCK_GUARD_DROPPED;
}

/* ---- The watchdogs (V3D, CORE) ------------------------------------------------------------- */

/* The watchdog of one clock, called on a guard tick: nothing is done and 0 is returned when no
 * target was set, when the state is latched, or when the clock's bounds or rate cannot be read
 * (the clock is left as the firmware put it).  Otherwise the clock is read: at the target,
 * clamped into its [min, max] as announced now -- 0, nothing written; away from it -- the
 * target is asked again, clamped: 1 is returned, *seen_hz holds the rate read and *asked_hz the
 * rate asked.  When the re-ask's SET fails, its own error is returned and *asked_hz stays 0. */
static int keep_target(struct dtv_clock_state *s, uint32_t id, uint32_t target_hz,
		       uint32_t *seen_hz, uint32_t *asked_hz)
{
	uint32_t min_hz = 0u, max_hz = 0u, seen = 0u, want;
	int rc;

	*seen_hz = 0u;
	*asked_hz = 0u;
	if (s->latched || target_hz == 0u) {
		return DTV_CLOCK_OK;
	}
	if (!read_bounds(s, id, &min_hz, &max_hz) ||
	    !get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, id, &seen)) {
		/* Unreadable: the clock is left as the firmware put it. */
		return DTV_CLOCK_OK;
	}
	*seen_hz = seen;
	want = clamp_u32(target_hz, min_hz, max_hz);
	if (seen == want) {
		return DTV_CLOCK_OK;
	}
	rc = set_rate(s, id, want, NULL);
	if (rc != 0) {
		return rc;
	}
	*asked_hz = want;
	return DTV_CLOCK_REASKED;
}

int dtv_clock_v3d_keep(struct dtv_clock_state *s, uint32_t *seen_hz, uint32_t *asked_hz)
{
	return keep_target(s, DTV_CLOCK_ID_V3D, s->v3d_target_hz, seen_hz, asked_hz);
}

int dtv_clock_core_keep(struct dtv_clock_state *s, uint32_t *seen_hz, uint32_t *asked_hz)
{
	return keep_target(s, DTV_CLOCK_ID_CORE, s->core_target_hz, seen_hz, asked_hz);
}
