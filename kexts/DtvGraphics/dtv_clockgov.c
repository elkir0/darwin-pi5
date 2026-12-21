/*
 * DtvClockgov: the load governor of the ARM cores' clock, in darwin-pi5 -- the C11 port of
 * Pectin's drivers/power/cpu_dvfs_governor.hpp (MIT, commit 3c57ff2; the copy in
 * build/ref-pectin), whose header carries the reasoning and the two deliberate differences
 * from Linux's ondemand.  See dtv_clockgov.h for the policy and the safety rules.  Pure
 * logic: no kernel header, no ops, nothing of the board -- the shell (DtvClock.cpp) feeds it
 * the load and applies the level through dtv_clock.c.
 */

#include "dtv_clockgov.h"

#include <stddef.h>

struct dtv_clockgov_params dtv_clockgov_default_params(void)
{
	struct dtv_clockgov_params p;

	p.up_permille = DTV_CLOCKGOV_UP_PERMILLE;
	p.down_factor = DTV_CLOCKGOV_DOWN_FACTOR;
	p.target_permille = (DTV_CLOCKGOV_UP_PERMILLE * 4u) / 5u;
	return p;
}

void dtv_clockgov_build_table(uint32_t min_hz, uint32_t max_hz, struct dtv_clockgov_table *t)
{
	uint64_t f;
	uint32_t i;

	t->count = 0u;
	for (i = 0u; i < DTV_CLOCKGOV_MAX_LEVELS; i++) {
		t->hz[i] = 0u;
	}
	if (max_hz == 0u) {
		return; /* count 0: the governor must not run */
	}
	if (min_hz == 0u || min_hz >= max_hz) {
		t->count = 1u;
		t->hz[0] = max_hz;
		return;
	}
	f = min_hz;
	while (f < (uint64_t)max_hz && t->count < DTV_CLOCKGOV_MAX_LEVELS - 1u) {
		t->hz[t->count++] = (uint32_t)f;
		f += DTV_CLOCKGOV_STEP_HZ;
	}
	t->hz[t->count++] = max_hz;
}

uint32_t dtv_clockgov_cap_index(const struct dtv_clockgov_table *t, uint32_t cap_hz)
{
	uint32_t i;

	if (t->count == 0u) {
		return 0u;
	}
	if (cap_hz == 0u) {
		return t->count - 1u;
	}
	i = t->count - 1u;
	while (i > 0u && t->hz[i] > cap_hz) {
		i--;
	}
	return i;
}

uint32_t dtv_clockgov_nearest_index(const struct dtv_clockgov_table *t, uint64_t hz)
{
	uint64_t best_d = ~0ull;
	uint32_t best = 0u;
	uint32_t i;

	if (t->count == 0u) {
		return 0u;
	}
	for (i = 0u; i < t->count; i++) {
		uint64_t d =
		    ((uint64_t)t->hz[i] > hz) ? ((uint64_t)t->hz[i] - hz) : (hz - t->hz[i]);

		if (d <= best_d) { /* a tie goes to the faster level */
			best = i;
			best_d = d;
		}
	}
	return best;
}

bool dtv_clockgov_ack_accepted(uint32_t req_hz, uint32_t ack_hz)
{
	if (ack_hz == 0u) {
		return false;
	}
	return (uint64_t)ack_hz <= (uint64_t)req_hz + DTV_CLOCKGOV_STEP_HZ / 2u;
}

uint32_t dtv_clockgov_load_permille(uint32_t idle_ticks_prev, uint32_t idle_ticks_now,
				    uint64_t tick_ns, uint64_t elapsed_ns)
{
	uint64_t idle_ns;
	uint32_t idle_ticks;

	if (elapsed_ns == 0u || tick_ns == 0u) {
		return 0u;
	}
	/* The unsigned difference is correct across one wrap of the 32-bit counter. */
	idle_ticks = idle_ticks_now - idle_ticks_prev;
	/* idle_ticks <= 2^32 and tick_ns is ~1e7: the product fits in 64 bits. */
	idle_ns = (uint64_t)idle_ticks * tick_ns;
	if (idle_ns > elapsed_ns) {
		idle_ns = elapsed_ns;
	}
	return (uint32_t)(((elapsed_ns - idle_ns) * 1000u) / elapsed_ns);
}

uint32_t dtv_clockgov_evaluate(const struct dtv_clockgov_table *t,
			       const struct dtv_clockgov_params *p, struct dtv_clockgov_state *s,
			       uint32_t busiest_permille, uint32_t cap_hz)
{
	uint64_t load, target, next_hz, cur_hz, d;
	uint32_t top, cur, next;

	if (t->count == 0u) {
		return 0u;
	}
	top = dtv_clockgov_cap_index(t, cap_hz);
	if (s->idx >= t->count) {
		s->idx = t->count - 1u;
	}
	if (busiest_permille > p->up_permille) {
		/* ondemand: "If switching to max speed, apply sampling_down_factor". */
		if (s->idx < top) {
			s->rate_mult = (p->down_factor > 0u) ? p->down_factor : 1u;
		}
		if (s->rate_mult == 0u) {
			s->rate_mult = 1u;
		}
		return top;
	}
	s->rate_mult = 1u; /* no longer fully busy */
	if (s->idx > top) {
		return top; /* a new cap always applies at once */
	}
	cur = s->idx;
	load = (busiest_permille > 1000u) ? 1000u : busiest_permille;
	target = (p->target_permille != 0u) ? p->target_permille : 1u;
	next_hz = ((uint64_t)t->hz[cur] * load) / target;
	next = dtv_clockgov_nearest_index(t, next_hz);
	if (next > top) {
		next = top;
	}
	if (next != cur) {
		/* A proportional move only when freq_next is more than one step away: a level
		 * change is a firmware mailbox round trip, not a register write. */
		cur_hz = t->hz[cur];
		d = (next_hz > cur_hz) ? (next_hz - cur_hz) : (cur_hz - next_hz);
		if (d * 1000u <=
		    (uint64_t)DTV_CLOCKGOV_STEP_HZ * DTV_CLOCKGOV_HYSTERESIS_PERMILLE) {
			return cur;
		}
	}
	return next;
}

/* ---- The summary line ---------------------------------------------------------------------- */

/* The line is built by hand, as dtv_clock.c's: `len` counts the bytes the line would need;
 * only the first `size` - 1 are written, and the caller's buffer is always NUL-terminated
 * when size > 0. */
static void tis_char(char *buf, uint32_t size, uint32_t *len, char c)
{
	if (*len + 1u < size) {
		buf[*len] = c;
	}
	(*len)++;
}

static void tis_u64(char *buf, uint32_t size, uint32_t *len, uint64_t v)
{
	char digits[20];
	uint32_t n = 0u;

	do {
		digits[n++] = (char)('0' + (v % 10u));
		v /= 10u;
	} while (v != 0u && n < 20u);
	while (n > 0u) {
		tis_char(buf, size, len, digits[--n]);
	}
}

void dtv_clockgov_format_tis(const struct dtv_clockgov_table *t, const uint64_t *tis_ns, char *buf,
			     uint32_t size)
{
	uint32_t len = 0u;
	uint32_t i;

	if (size == 0u) {
		return;
	}
	for (i = 0u; i < t->count && i < DTV_CLOCKGOV_MAX_LEVELS; i++) {
		uint64_t ds =
		    (tis_ns != NULL) ? tis_ns[i] / 100000000ull : 0u; /* tenths of a second */

		if (i != 0u) {
			tis_char(buf, size, &len, ' ');
		}
		tis_u64(buf, size, &len, t->hz[i] / 1000000u);
		tis_char(buf, size, &len, ':');
		tis_u64(buf, size, &len, ds / 10u);
		tis_char(buf, size, &len, '.');
		tis_u64(buf, size, &len, ds % 10u);
	}
	buf[len < size ? len : size - 1u] = '\0';
}
