/*
 * A fake gio block of BCM2712, for a test of the power button core kexts/DtvGraphics/dtv_pwrbtn.c
 * on the host.  Built and run by tests/test_dtv_pwrbtn.py, which compiles this file with
 * dtv_pwrbtn.c under ASan and UBSan.
 *
 * The fake is strict on purpose: it fails the test on what the real block refuses, or on a use
 * that would be a bug -- a write (the driver reconfigures nothing), a read of a register the
 * driver has no business reading (anything but bank 0's DATA and IODIR), an unaligned or
 * out-of-range address, a poll two of which come less than the polling period apart, a press
 * reported before the line was seen released.
 *
 * The line is scripted: pressed(t) is decided by a list of [start, end) intervals in
 * microseconds.  Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_pwrbtn.c"

#define F_BANKS 2u
#define F_BANK_BYTES 0x20u
#define F_LOG_SIZE (32u * 1024u)
#define F_LOG_LINES 128u
#define F_INTERVALS 64u
#define F_EDGES 64u
#define F_MS(ms) ((uint64_t)(ms) * 1000u)
#define kF25 F_MS(25) /* the bounce burst: 25 ms, two 12.5 ms pulses */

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

/* ---- The scripted line ---------------------------------------------------------------------- */

struct interval {
	uint64_t start, end; /* [start, end): the button is held */
};

struct line {
	struct interval held[F_INTERVALS];
	uint32_t count;
	bool stuck_low; /* the line never reads high */
};

static void line_hold(struct line *l, uint64_t start_us, uint64_t end_us)
{
	if (l->count < F_INTERVALS) {
		l->held[l->count].start = start_us;
		l->held[l->count].end = end_us;
		l->count++;
	}
}

static bool line_pressed(const struct line *l, uint64_t t)
{
	uint32_t i;

	if (l->stuck_low) {
		return true;
	}
	for (i = 0; i < l->count; i++) {
		if (t >= l->held[i].start && t < l->held[i].end) {
			return true;
		}
	}
	return false;
}

/*
 * Bounce around an edge: from t0 for duration, the line alternates every half-period; it
 * starts at `starts_pressed` and ends the other way.
 */
static void line_bounce(struct line *l, uint64_t t0, uint64_t duration, uint64_t half,
			bool starts_pressed)
{
	uint64_t t = t0;
	bool pressed = starts_pressed;

	while (t < t0 + duration) {
		uint64_t end = t + half > t0 + duration ? t0 + duration : t + half;

		if (pressed) {
			line_hold(l, t, end);
		}
		pressed = !pressed;
		t = end;
	}
}

/* ---- The fake gio block --------------------------------------------------------------------- */

struct fake {
	uint32_t regs[F_BANKS][F_BANK_BYTES / 4u];
	bool present;  /* false: every read answers 0xffffffff */
	bool readable; /* false after start: the block went away mid-run */
	uint32_t reads;
	uint32_t last_read_off;
	struct line line;
	uint64_t now_us;
	uint64_t last_poll_us;
	bool polled_before;
	uint32_t polls_too_close;
	char log[F_LOG_SIZE];
	uint32_t log_lines;
	char *log_line[F_LOG_LINES];
	/* What was reported. */
	struct {
		uint32_t edge;
		uint64_t at_us;
	} reported[F_EDGES];
	uint32_t nreported;
};

static uint32_t f_rd32(void *ctx, uint32_t off)
{
	struct fake *f = ctx;
	uint32_t bank = off / F_BANK_BYTES;
	uint32_t in = off % F_BANK_BYTES;

	f->reads++;
	f->last_read_off = off;
	if (off >= F_BANKS * F_BANK_BYTES || (off & 3u) != 0u) {
		printf("FAIL %s:%d: read of gio +0x%x: out of the block, or unaligned\n", __func__,
		       __LINE__, off);
		failures++;
		return 0xffffffffu;
	}
	/* Only bank 0's DATA and IODIR are the driver's to read (the brief: read, reconfigure
	 * nothing). */
	if (bank != 0u || (in != 0x04u && in != 0x08u)) {
		printf("FAIL %s:%d: read of gio +0x%x: not bank 0's DATA or IODIR\n", __func__,
		       __LINE__, off);
		failures++;
		return 0xffffffffu;
	}
	if (!f->present || !f->readable) {
		return 0xffffffffu; /* an unreachable block reads as ones */
	}
	if (in == 0x04u) {
		/* The levels: PWR_GPIO (bit 20) is low while the scripted button is held; the
		 * other lines are whatever the firmware left (a few high). */
		uint32_t data = 0x00f0f0f0u;

		if (line_pressed(&f->line, f->now_us)) {
			data &= ~(1u << 20);
		} else {
			data |= 1u << 20;
		}
		return data;
	}
	return f->regs[bank][in / 4u];
}

static uint64_t f_now_us(void *ctx)
{
	return ((struct fake *)ctx)->now_us;
}

static void f_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	va_list ap;
	size_t at = strlen(f->log);

	if (f->log_lines >= F_LOG_LINES || at + 512u >= F_LOG_SIZE) {
		printf("FAIL %s:%d: the log is flooded (%u lines)\n", __func__, __LINE__,
		       f->log_lines);
		failures++;
		return;
	}
	f->log_line[f->log_lines] = f->log + at;
	va_start(ap, fmt);
	vsnprintf(f->log + at, 480u, fmt, ap);
	va_end(ap);
	f->log_lines++;
}

static const struct dtv_pwrbtn_ops kOps = {f_rd32, f_now_us, f_log};

static void fake_reset(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	f->present = true;
	f->readable = true;
	/* As the firmware leaves it: gpio20 an input (IODIR bit 20 set), the pull-up holds it
	 * high; DATA is served live. */
	f->regs[0][0x08u / 4u] = 1u << 20;
	f->now_us = F_MS(1000);
}

static int start(struct fake *f, struct dtv_pwrbtn_state *s)
{
	int rc = dtv_pwrbtn_start(s, &kOps, f, 0u);

	CHECK(rc == 0 || rc == DTV_PWRBTN_ENODEV);
	return rc;
}

/* One poll on the 20 ms grid; the strict check: never two closer than the period. */
static enum dtv_pwrbtn_edge poll(struct fake *f, struct dtv_pwrbtn_state *s)
{
	enum dtv_pwrbtn_edge e;

	if (f->polled_before && f->now_us - f->last_poll_us < F_MS(20)) {
		f->polls_too_close++;
		printf("FAIL %s:%d: polls %llu us apart, under the 20 ms period\n", __func__,
		       __LINE__, (unsigned long long)(f->now_us - f->last_poll_us));
		failures++;
	}
	f->polled_before = true;
	f->last_poll_us = f->now_us;
	e = dtv_pwrbtn_poll(s, f->now_us);
	if (e != DTV_PWRBTN_NONE && f->nreported < F_EDGES) {
		f->reported[f->nreported].edge = (uint32_t)e;
		f->reported[f->nreported].at_us = s->candidate_since_us;
		f->nreported++;
	}
	return e;
}

/* Run the scripted line from f->now_us for the given milliseconds, polling every 20 ms. */
static void run(struct fake *f, struct dtv_pwrbtn_state *s, uint64_t ms)
{
	uint64_t until = f->now_us + F_MS(ms);

	while (f->now_us < until) {
		(void)poll(f, s);
		f->now_us += F_MS(20);
	}
}

static uint32_t count_log(const struct fake *f, const char *needle)
{
	uint32_t i, n = 0;

	for (i = 0; i < f->log_lines; i++) {
		const char *line = f->log_line[i];
		size_t len = strcspn(line, "\n");
		size_t want = strlen(needle);
		size_t j;
		bool found = false;

		for (j = 0; j + want <= len; j++) {
			if (memcmp(line + j, needle, want) == 0) {
				found = true;
			}
		}
		n += found ? 1u : 0u;
	}
	return n;
}

/* ---- The scenarios -------------------------------------------------------------------------- */

static void test_start_on_an_input(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	CHECK(s.running);
	CHECK(s.usable);
	CHECK(!s.armed);     /* nothing seen yet */
	CHECK(f.reads == 2); /* IODIR and DATA, once */
	CHECK(f.log_lines == 1);
	CHECK(strstr(f.log, "gio 20 input, level high (released)") != NULL);
	/* A write would be the bug the brief forbids: the ops have no write at all. */
	CHECK(sizeof(kOps) == sizeof(void *) * 3u);
}

static void test_line_left_an_output(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;
	uint32_t i;

	/* The firmware left gpio20 an output: said once, nothing changed, no event ever. */
	fake_reset(&f);
	f.regs[0][0x08u / 4u] = 0u; /* an output */
	CHECK(start(&f, &s) == 0);
	CHECK(!s.usable);
	CHECK(f.log_lines == 1);
	CHECK(strstr(f.log, "is not an input (IODIR 0x00000000)") != NULL);
	line_hold(&f.line, F_MS(2000), F_MS(2200));
	for (i = 0; i < 100u; i++) {
		CHECK(poll(&f, &s) == DTV_PWRBTN_NONE);
		f.now_us += F_MS(20);
	}
	CHECK(f.nreported == 0);
	CHECK(f.regs[0][0x08u / 4u] == 0u); /* unchanged */
	CHECK(count_log(&f, "not an input") == 1);
}

static void test_block_gone(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	/* An unreachable block reads as ones: the start gives up quietly (ENODEV). */
	fake_reset(&f);
	f.present = false;
	CHECK(dtv_pwrbtn_start(&s, &kOps, &f, 0u) == DTV_PWRBTN_ENODEV);
	CHECK(!s.running);
	CHECK(f.log_lines == 0);
	CHECK(dtv_pwrbtn_poll(&s, f.now_us) == DTV_PWRBTN_NONE);
	/* And one that goes away mid-run: said once, no edge trusted. */
	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 200); /* armed */
	CHECK(s.armed);
	f.readable = false;
	line_hold(&f.line, F_MS(1400), F_MS(1500));
	run(&f, &s, 1000);
	CHECK(f.nreported == 0);
	CHECK(count_log(&f, "reads all ones") == 1);
	CHECK(s.reads_failed > 0);
}

static void test_clean_press(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	/* Released for a while: armed. */
	run(&f, &s, 100);
	CHECK(s.armed);
	CHECK(count_log(&f, "armed") == 1);
	/* A press of 200 ms. */
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(300));
	run(&f, &s, 600);
	CHECK(f.nreported == 2);
	CHECK(f.reported[0].edge == DTV_PWRBTN_PRESS);
	CHECK(f.reported[1].edge == DTV_PWRBTN_RELEASE);
	CHECK(s.presses == 1);
	/* The press is reported once it lasted the debounce: at most 30 ms + one poll after it
	 * began, and its time is when the line went low, not when it was believed. */
	CHECK(f.reported[0].at_us == f.now_us - F_MS(600) + F_MS(100));
	CHECK(f.reported[1].at_us == f.now_us - F_MS(600) + F_MS(300));
	/* The hold is the truth, to the poll: 200 ms. */
	CHECK(s.last_hold_ms == 200);
}

static void test_bounce_is_filtered(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;
	uint64_t t0;

	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 100); /* armed: the line was released, stably */

	/*
	 * Contact bounce around a real 300 ms press, on closing and on opening: a burst of 25 ms
	 * (two alternating 12.5 ms pulses, each shorter than a poll, the burst shorter than the
	 * debounce), so at most one poll lands in a low pulse of each burst: without the debounce
	 * that poll would be a press, and the next, in the real press, another one.
	 */
	t0 = f.now_us + F_MS(200);
	line_bounce(&f.line, t0 - kF25, kF25, kF25 / 2u, false);
	line_hold(&f.line, t0, t0 + F_MS(300));
	line_bounce(&f.line, t0 + F_MS(300), kF25, kF25 / 2u, true);
	run(&f, &s, 800);
	CHECK(f.nreported == 2); /* one press, one release */
	CHECK(f.reported[0].edge == DTV_PWRBTN_PRESS);
	CHECK(f.reported[1].edge == DTV_PWRBTN_RELEASE);
	CHECK(s.presses == 1);
	/*
	 * The release is dated when the line opened.  The press is dated when its run began: the
	 * real press, or the last low pulse of the closing bounce when a poll landed in it (the
	 * two are one run to any sampler).  So the press is never dated before the burst began,
	 * and the hold it reports is the real 300 ms, give or take that burst.
	 */
	CHECK(f.reported[0].at_us >= t0 - kF25 && f.reported[0].at_us <= t0);
	CHECK(f.reported[1].at_us >= t0 + F_MS(300) &&
	      f.reported[1].at_us <= t0 + F_MS(300) + kF25);
	CHECK(s.last_hold_ms >= 275u && s.last_hold_ms <= 325u);
	/* Every phase of the bounce against the poll grid: still one pair. */
	for (uint32_t phase = 0; phase < 20u; phase++) {
		fake_reset(&f);
		CHECK(start(&f, &s) == 0);
		run(&f, &s, 100 + phase);
		t0 = f.now_us + F_MS(200);
		line_bounce(&f.line, t0 - kF25, kF25, kF25 / 2u, false);
		line_hold(&f.line, t0, t0 + F_MS(300));
		line_bounce(&f.line, t0 + F_MS(300), kF25, kF25 / 2u, true);
		run(&f, &s, 800);
		CHECK(f.nreported == 2);
		CHECK(s.presses == 1);
	}
	/*
	 * Nothing shorter than the debounce is a press: a 25 ms tap -- longer than a poll, so
	 * every phase of the grid samples it at least once, and shorter than the window -- gives
	 * nothing.  This is the check a missing debounce fails: without it, every tap is a pair.
	 */
	for (uint32_t phase = 0; phase < 20u; phase++) {
		line_hold(&f.line, f.now_us + F_MS(100) + phase * 1000u,
			  f.now_us + F_MS(100) + phase * 1000u + F_MS(25));
		run(&f, &s, 400);
		CHECK(f.nreported == 2);
		CHECK(s.presses == 1);
	}
	/* A press that outlasts the window by two polls is always one, whatever its phase against
	 * the grid (the samples must agree for 30 ms, and they come every 20 ms: a press of
	 * debounce + 2 * poll = 70 ms holds three of them at least). */
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(170));
	run(&f, &s, 400);
	CHECK(f.nreported == 4);
	CHECK(f.reported[2].edge == DTV_PWRBTN_PRESS);
	CHECK(f.reported[3].edge == DTV_PWRBTN_RELEASE);
}

static void test_a_glitch_shorter_than_the_debounce(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 100);
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(120)); /* 20 ms < 30 */
	run(&f, &s, 400);
	CHECK(f.nreported == 0);
}

static void test_long_press_one_pair(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	/* A 10 s hold: one press, one release, nothing in between: holding is macOS's business. */
	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 100);
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(10100));
	run(&f, &s, 11000);
	CHECK(f.nreported == 2);
	CHECK(s.presses == 1);
	CHECK(s.last_hold_ms == 10000);
}

static void test_press_before_the_start_gives_no_event(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	/* Held from before the driver starts until 3 s: no event (never seen released before). */
	fake_reset(&f);
	line_hold(&f.line, 0, F_MS(3000));
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 5000);
	CHECK(f.nreported == 0);
	CHECK(!s.presses);
	/* A later real press is reported, after the release armed it. */
	CHECK(s.armed);
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(600));
	run(&f, &s, 1000);
	CHECK(f.nreported == 2);
	CHECK(f.reported[0].edge == DTV_PWRBTN_PRESS);
}

static void test_stuck_low_never_arms(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	fake_reset(&f);
	f.line.stuck_low = true;
	CHECK(start(&f, &s) == 0);
	CHECK(strstr(f.log, "LOW (pressed)") != NULL);
	run(&f, &s, 60000);
	CHECK(f.nreported == 0);
	CHECK(!s.armed);
}

static void test_double_press(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 100);
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(250));
	line_hold(&f.line, f.now_us + F_MS(400), f.now_us + F_MS(550));
	run(&f, &s, 1000);
	CHECK(f.nreported == 4);
	CHECK(f.reported[0].edge == DTV_PWRBTN_PRESS);
	CHECK(f.reported[1].edge == DTV_PWRBTN_RELEASE);
	CHECK(f.reported[2].edge == DTV_PWRBTN_PRESS);
	CHECK(f.reported[3].edge == DTV_PWRBTN_RELEASE);
	CHECK(s.presses == 2);
}

static void test_the_poll_grid(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;
	uint32_t phase;

	/* For every phase of a 70 ms press against the 20 ms grid (debounce + two polls: the
	 * shortest a poll grid of 20 ms always sees through a 30 ms window), exactly one press and
	 * one release; and a 20 ms one, at every phase, never one. */
	for (phase = 0; phase < 20; phase++) {
		fake_reset(&f);
		CHECK(start(&f, &s) == 0);
		run(&f, &s, 100);
		line_hold(&f.line, f.now_us + F_MS(100) + phase * 1000u,
			  f.now_us + F_MS(100) + phase * 1000u + F_MS(70));
		run(&f, &s, 400);
		CHECK(f.nreported == 2);
		CHECK(f.polls_too_close == 0);
		fake_reset(&f);
		CHECK(start(&f, &s) == 0);
		run(&f, &s, 100);
		line_hold(&f.line, f.now_us + F_MS(100) + phase * 1000u,
			  f.now_us + F_MS(100) + phase * 1000u + F_MS(20));
		run(&f, &s, 400);
		CHECK(f.nreported == 0);
	}
}

static void test_stop(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;

	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	run(&f, &s, 100);
	line_hold(&f.line, f.now_us + F_MS(100), f.now_us + F_MS(600));
	run(&f, &s, 140); /* the press is on, not yet believed */
	CHECK(f.nreported == 0);
	dtv_pwrbtn_stop(&s);
	CHECK(!s.running);
	/* Nothing follows a stop, whatever the line does. */
	run(&f, &s, 1000);
	CHECK(f.nreported == 0);
	dtv_pwrbtn_stop(&s); /* idempotent */
}

static void test_a_clock_that_steps_back(void)
{
	struct fake f;
	struct dtv_pwrbtn_state s;
	uint64_t t_press;

	/* now_us is 64 bits and does not wrap in practice; a clock that steps backwards is the
	 * accident to survive: a run is never believed younger than it is, and no false edge
	 * comes of it.  This scenario calls the core directly: it is off the poll grid on
	 * purpose. */
	fake_reset(&f);
	CHECK(start(&f, &s) == 0);
	for (f.now_us = F_MS(1000); f.now_us < F_MS(2000); f.now_us += F_MS(20)) {
		(void)dtv_pwrbtn_poll(&s, f.now_us);
	}
	CHECK(s.armed);
	t_press = f.now_us + F_MS(100);
	line_hold(&f.line, t_press, t_press + F_MS(600));
	for (f.now_us = t_press - F_MS(20); f.now_us < t_press + F_MS(140); f.now_us += F_MS(20)) {
		(void)dtv_pwrbtn_poll(&s, f.now_us);
	}
	CHECK(s.presses == 1);
	/* The clock steps back one second while the button is held: nothing changes. */
	f.now_us -= F_MS(1000);
	CHECK(dtv_pwrbtn_poll(&s, f.now_us) == DTV_PWRBTN_NONE);
	CHECK(s.presses == 1);
	CHECK(s.reported); /* still pressed, as told */
	f.now_us += F_MS(1000) + F_MS(20);
	for (; f.now_us < t_press + F_MS(1000); f.now_us += F_MS(20)) {
		(void)dtv_pwrbtn_poll(&s, f.now_us);
	}
	CHECK(s.presses == 1);
	CHECK(!s.reported); /* released once the line is high again and believed */
	CHECK(s.last_hold_ms == 600);
}

int main(void)
{
	test_start_on_an_input();
	test_line_left_an_output();
	test_block_gone();
	test_clean_press();
	test_bounce_is_filtered();
	test_a_glitch_shorter_than_the_debounce();
	test_long_press_one_pair();
	test_press_before_the_start_gives_no_event();
	test_stuck_low_never_arms();
	test_double_press();
	test_the_poll_grid();
	test_stop();
	test_a_clock_that_steps_back();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
