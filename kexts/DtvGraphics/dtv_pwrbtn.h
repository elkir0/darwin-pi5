/*
 * The power button of the Raspberry Pi 5 (J2, the on-board one), in darwin-pi5: a core that
 * reads the line, debounces it, and tells its caller the edges (see dtv_pwrbtn.c).
 *
 * The core is C11 with no kernel header: the same file is built in the kext (by
 * DtvPowerButton.cpp) and on the host over a fake gio block (tests/dtv_pwrbtn_host.c).  It
 * allocates nothing of its own, has no floating point, no recursion and no VLA, and keeps its
 * state in a struct the caller owns.
 *
 * The line is READ and never written: the firmware set it up (the DTS's pwr_button_pins:
 * function "gpio", bias-pull-up), and this driver reconfigures nothing (the brief).
 */

#ifndef DTV_PWRBTN_H
#define DTV_PWRBTN_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* The block of BCM2712 the button is on (D/: gio: gpio@7d508500, 0x40 bytes; M/
 * pwrbtn_bcm2712.hpp:38). */
#define DTV_PWRBTN_GIO 0x7d508500u /* the DTS's address: the shell adds the SoC's base */
#define DTV_PWRBTN_GIO_LEN 0x40u
#define DTV_PWRBTN_POLL_US 20000u     /* the shell polls every 20 ms (the brief) */
#define DTV_PWRBTN_DEBOUNCE_US 30000u /* 30 ms (the brief; the DTS says 50, Malum 50) */

/* What the core needs of the board. */
struct dtv_pwrbtn_ops {
	/* off: the offset of a register of the gio block (0x00..0x3f). */
	uint32_t (*rd32)(void *ctx, uint32_t off);
	uint64_t (*now_us)(void *ctx); /* monotonic: the debounce is a difference */
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

enum dtv_pwrbtn_edge {
	DTV_PWRBTN_NONE = 0,	/* nothing to report at this sample */
	DTV_PWRBTN_PRESS = 1,	/* the button went down: the line was seen low, stably */
	DTV_PWRBTN_RELEASE = 2, /* it came back up: the line was seen high, stably */
};

struct dtv_pwrbtn_state {
	const struct dtv_pwrbtn_ops *ops;
	void *ctx;
	bool running;	  /* dtv_pwrbtn_start succeeded, and dtv_pwrbtn_stop was not called */
	bool usable;	  /* the line is an input: events may be reported */
	bool armed;	  /* a stable release was seen once: presses count from there */
	bool reported;	  /* the state the caller was last told: true = pressed */
	bool have_sample; /* a first sample was taken */
	bool candidate;	  /* the level of the run in progress: true = pressed */
	uint64_t candidate_since_us; /* when the run began */
	uint32_t debounce_us;
	uint32_t presses;      /* the presses reported since the start */
	uint64_t press_at_us;  /* when the last reported press began */
	uint64_t last_hold_ms; /* how long it was held */
	uint32_t samples;      /* the samples taken since the start */
	uint32_t changes;      /* the edges the line made, bounce included */
	uint32_t rejected;     /* runs shorter than the debounce: the bounce that was filtered */
	uint32_t reads_failed; /* the reads that answered all ones (the block is gone) */
	bool gone_logged;      /* said once */
};

/*
 * Start: read the line's direction once.  When it is not an input (the firmware left it
 * otherwise), nothing is changed, usable stays false, and the caller reports no event: the log
 * says so, once.  Returns 0, or the negative of ENODEV when the block does not answer (every
 * word reads as ones).
 */
int dtv_pwrbtn_start(struct dtv_pwrbtn_state *s, const struct dtv_pwrbtn_ops *ops, void *ctx,
		     uint32_t debounce_us);

/*
 * One sample of the line, now_us: the caller polls every 20 ms.  Returns the edge to report, if
 * any.  A press that began before the driver started (the line was never seen released) gives no
 * event; a bounce shorter than the debounce gives none either.  The hold is macOS's business.
 */
enum dtv_pwrbtn_edge dtv_pwrbtn_poll(struct dtv_pwrbtn_state *s, uint64_t now_us);

/* The driver stops: no event follows.  Idempotent. */
void dtv_pwrbtn_stop(struct dtv_pwrbtn_state *s);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_PWRBTN_H */
