/*
 * DtvClockgov: the load governor of the ARM cores' clock, the pure logic of DtvClock's
 * dtvclock=3 -- a C11 port of Pectin's drivers/power/cpu_dvfs_governor.hpp (MIT, commit
 * 3c57ff2; the copy of the file in build/ref-pectin), whose header carries the reasoning.
 * Credited here as that license requires; the policy is theirs, the C is this project's.
 *
 * The policy follows Linux's "ondemand" governor with the tunables Raspberry Pi OS ships for
 * this board (raspberrypi-sys-mods): up_threshold 50 %, sampling_rate 100 ms,
 * sampling_down_factor 50, and the frequency table Linux's raspberrypi-cpufreq builds from the
 * firmware's min/max ARM clock in 100 MHz steps (1500..2400 MHz on a stock Pi 5):
 *   - busiest CPU's load above up_threshold -> jump straight to the highest allowed level and,
 *     if that was a change, evaluate again only after down_factor samples (5 s): ondemand's
 *     boost, unchanged;
 *   - otherwise -> the level that would run the same work at the target load (4/5 of
 *     up_threshold, 40 %): freq_next = cur * load / target, nearest level.
 * Two deliberate differences from ondemand, both about the "otherwise" branch (Pectin's
 * header): scaling by the current clock (as schedutil does) puts the fixed point at ~40 %
 * load, below the boost threshold, so a steady load settles on one level instead of cycling;
 * and a proportional move is made only when freq_next is more than one step away from the
 * current clock (the hysteresis), because a level change here is a firmware mailbox round
 * trip, not a register write.  Boosts and caps are never delayed.
 *
 * The core is C11 with no kernel header and no ops: it is pure logic on structs the caller
 * owns, the same file built in the kext (by DtvClock.cpp) and on the host
 * (tests/dtv_clockgov_host.c).  It allocates nothing, has no floating point, no recursion and
 * no VLA.  The shell feeds it the busiest CPU's load (dtv_clockgov_load_permille, from the
 * kernel's per-processor idle ticks) and applies the level it picks through dtv_clock.c; the
 * core never touches the firmware itself.
 *
 * SAFE BY DESIGN: the table never holds a rate above the firmware's GET_MAX_CLOCK_RATE (the
 * max is always the top level, never rounded up past it) nor below its min; a table the
 * firmware did not answer (max 0) has count 0 and evaluate returns 0, which the shell treats
 * as "do not run"; every level the governor picks is an index into that table, so a rate the
 * shell writes is always one of the firmware's own bounds or a 100 MHz step between them.
 */

#ifndef DTV_CLOCKGOV_H
#define DTV_CLOCKGOV_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- The tunables (Pectin's defaults, Linux's ondemand as Raspberry Pi OS ships them) ------ */
#define DTV_CLOCKGOV_MAX_LEVELS 32u
#define DTV_CLOCKGOV_STEP_HZ 100000000u	       /* RASPBERRYPI_FREQ_INTERVAL, 100 MHz */
#define DTV_CLOCKGOV_SAMPLE_MS 100u	       /* ondemand sampling_rate */
#define DTV_CLOCKGOV_UP_PERMILLE 500u	       /* up_threshold 50 % */
#define DTV_CLOCKGOV_DOWN_FACTOR 50u	       /* sampling_down_factor: 50 samples = 5 s */
#define DTV_CLOCKGOV_HYSTERESIS_PERMILLE 1000u /* of one step: see the header comment */

/* The levels, ascending: hz[0] = the firmware's min, hz[count - 1] = its max. */
struct dtv_clockgov_table {
	uint32_t count; /* 0 when the firmware did not answer: the governor must not run */
	uint32_t hz[DTV_CLOCKGOV_MAX_LEVELS];
};

struct dtv_clockgov_params {
	uint32_t up_permille;	  /* boost when the busiest CPU's load is above this */
	uint32_t down_factor;	  /* samples to wait after a boost before re-evaluating */
	uint32_t target_permille; /* the load the proportional branch aims for (< up_permille) */
};

struct dtv_clockgov_state {
	uint32_t idx;	    /* the current level in the table */
	uint32_t rate_mult; /* samples until the next evaluation (1 = every sample) */
};

/* The defaults: up 50 %, hold 50 samples, target 40 % (4/5 of up, Pectin's make_params). */
struct dtv_clockgov_params dtv_clockgov_default_params(void);

/*
 * The levels like raspberrypi-cpufreq: min, min + 100 MHz, ... up to max.  The firmware's max
 * is always the top level (never rounded up past what it reported), so the table never asks
 * for a clock above GET_MAX_CLOCK_RATE.  max_hz 0 (the firmware did not answer) leaves count
 * 0; min_hz 0 or min >= max collapses to the single level max.
 */
void dtv_clockgov_build_table(uint32_t min_hz, uint32_t max_hz, struct dtv_clockgov_table *t);

/* The highest level at or below cap_hz (cap 0 = no cap: the top level).  Never below level 0. */
uint32_t dtv_clockgov_cap_index(const struct dtv_clockgov_table *t, uint32_t cap_hz);

/* The level nearest to hz (ties go to the faster level). */
uint32_t dtv_clockgov_nearest_index(const struct dtv_clockgov_table *t, uint64_t hz);

/*
 * Did the firmware do what SET_CLOCK_RATE(ARM, req) asked?  `ack` is the rate it answered.
 * 0, or more than half a step ABOVE the request: no (the clock did not come down; seen on the
 * Pi 5 with skip_turbo = 1 while turbo was on: 1500 MHz asked, 2400 MHz answered).  Within
 * half a step: yes.  Lower than asked: accepted, the firmware capped it (over-temperature /
 * under-voltage); the caller records the lower rate, never the request.
 */
bool dtv_clockgov_ack_accepted(uint32_t req_hz, uint32_t ack_hz);

/*
 * The busy fraction of one CPU over a sampling window, in permille, from the kernel's idle
 * accounting.  idle_ticks_prev/now: the PROCESSOR_CPU_LOAD_INFO cpu_ticks[CPU_STATE_IDLE]
 * counters (32-bit, wraps; the unsigned difference is correct across one wrap).  tick_ns:
 * 1e9 / the kernel's hz.  elapsed_ns: the wall time of the window.  Ticks are truncated
 * counts of 1/hz units, so the result is accurate to about one tick per window (10 % of a
 * 100 ms window at hz = 100).  A window of 0, or a tick_ns of 0, answers 0.
 */
uint32_t dtv_clockgov_load_permille(uint32_t idle_ticks_prev, uint32_t idle_ticks_now,
				    uint64_t tick_ns, uint64_t elapsed_ns);

/*
 * One governor evaluation.  busiest_permille: the highest per-CPU load of the window (all
 * four Cortex-A76 cores share the ARM clock, so the busiest core decides, as in Linux's
 * policy-wide dbs_update).  cap_hz: a ceiling on the level (0 = none).  Returns the new
 * level; the caller applies it when it differs from s->idx and then stores in s->idx the
 * level the firmware confirmed.  s->rate_mult is left at down_factor after a boost (the
 * caller's next evaluation waits that many samples) and at 1 otherwise.
 */
uint32_t dtv_clockgov_evaluate(const struct dtv_clockgov_table *t,
			       const struct dtv_clockgov_params *p, struct dtv_clockgov_state *s,
			       uint32_t busiest_permille, uint32_t cap_hz);

/*
 * One line, NUL-terminated and truncated to `size` bytes, of the time spent at each level:
 * "1500:12.3 1600:0.0 ... 2400:47.7" -- the MHz of each level, then the seconds there (0.1 s
 * resolution), for the shell's once-a-minute summary.  tis_ns[i] is the nanoseconds spent at
 * level i; NULL counts as all zero.
 */
void dtv_clockgov_format_tis(const struct dtv_clockgov_table *t, const uint64_t *tis_ns, char *buf,
			     uint32_t size);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_CLOCKGOV_H */
