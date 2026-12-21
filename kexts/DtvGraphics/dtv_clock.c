/*
 * DtvClock: the ARM cores' clock through the VideoCore firmware, in darwin-pi5: the core (see
 * dtv_clock.h for the sources and the safety rules).
 *
 * The tag values and the clock ids are facts read from Linux's
 * include/soc/bcm2835/raspberrypi-firmware.h; the V3D re-request after an ARM change is after
 * Pectin's platform/bcm2712/vc_mailbox.cpp (dvfs_keep_v3d, commit 3c57ff2, MIT).  Nothing is
 * copied from either.  dtv_clock_set_arm, the one-level write the governor of dtv_clockgov.h
 * makes, is this project's own.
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
	out_str(buf, size, &len, " temp ");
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

	asked = clamp_u32(max_hz, min_hz, max_hz);
	rc = set_rate(s, DTV_CLOCK_ID_ARM, asked, &answered);
	if (rc != 0) {
		return rc;
	}
	out->asked_hz = asked;
	out->answered_hz = answered;

	/* V3D after: if the firmware moved it, the previous rate is asked back, clamped into
	 * V3D's own [min, max] (P/ vc_mailbox.cpp:1915). */
	if (get_word2(s, DTV_CLOCK_TAG_GET_CLOCK_RATE, DTV_CLOCK_ID_V3D, &v3d_after)) {
		out->v3d_after_hz = v3d_after;
		if (v3d_before != 0u && v3d_after != v3d_before) {
			uint32_t vmin = 0u, vmax = 0u;

			if (read_bounds(s, DTV_CLOCK_ID_V3D, &vmin, &vmax)) {
				uint32_t reask = clamp_u32(v3d_before, vmin, vmax);

				out->v3d_reasked_hz = reask;
				rc = set_rate(s, DTV_CLOCK_ID_V3D, reask, NULL);
				if (rc != 0) {
					return rc;
				}
			}
		}
	}
	return DTV_CLOCK_OK;
}

/* ---- The governor's write ------------------------------------------------------------------ */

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
	return DTV_CLOCK_OK;
}

/* ---- The guard ------------------------------------------------------------------------------ */

int dtv_clock_guard(struct dtv_clock_state *s, uint32_t temp_millic, uint32_t *asked_hz)
{
	uint32_t min_hz = 0u, max_hz = 0u;
	uint32_t asked;
	int rc;

	*asked_hz = 0u;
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
	return DTV_CLOCK_GUARD_DROPPED;
}
