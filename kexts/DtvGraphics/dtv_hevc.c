/*
 * dtv_hevc.c: the HEVC decoder of BCM2712, the engine: the start-up, the ownership, IOMMU2 and
 * the interrupt rules (dtv_hevc.h says what the caller may ask and what it is answered).
 *
 * A port of Pectin's drivers/video/hevc_engine.cpp, hevc_bus.cpp and hevc_irq_bus.cpp (MIT,
 * commit 83945a2).  Its first comment stands: "Start-up, ownership, IOMMU2 and interrupt rules
 * were tested on the Pi 5 C0. There is no reset sequence. The first thing that does not match
 * stops all register access for this boot."  Every register sequence, the order of the checks
 * and the barriers are Pectin's.  What differs, on purpose:
 *
 *   - nothing here reads the PiSP back end (0x1000880000) nor its clock: nobody drives it on
 *     this system.  peaceful() is only "IOMMU4's and IOMMU5's controls read 0".
 *   - there is no device tree node and no hypervisor relay: the interrupt is a GIC SPI that
 *     the kernel masks before the handler runs (DtvPlatform.h), and that the handler gives
 *     back itself when it may (dtv_hevc_interrupt).
 *   - the clock is asked through the firmware's property tags (clock_hold), before the first
 *     register read: a clock that does not answer "on" is a refusal and not a death.
 *   - the heat that refuses a job is 80 C (Pectin: 75 C), and the firmware's "throttled now"
 *     refuses a start and a job (Pectin: any of the low sixteen bits).
 *   - after a death nothing at all reaches a register: every access of this file goes through
 *     rd(), wr(), irq_read(), irq_write(), issue() and apb(), which refuse once the engine is
 *     dead, and the two reads of the fault registers are made by die() itself, directly.  The
 *     handler unmasks the GIC line itself, at its end, once the block's latches are clear.
 *   - a phase is not armed, and not one register of the decoder is written for it, while the
 *     interrupt state is not quiet (Pectin looked only under the arm's lock, after its five
 *     writes); that is its own reason, DTV_HEVC_WHY_LEFTOVER, and not "the interrupt was not
 *     the awaited one".
 *
 * The facts -- the addresses, the register fields and their reset words -- are Pectin's, which
 * read them from the BCM2712 device tree and established them by its tests on the Pi 5 C0.  The
 * clock id and the tags are Linux's (include/soc/bcm2835/raspberrypi-firmware.h, as
 * dtv_clock.h has them).  The interrupt's SPI number is DtvHevc.cpp's (DTV_HEVC_SPI): this file
 * never names it, the shell's bind_irq does.
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_hevc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* clang-format off */
/* The firmware's property tags and ids (dtv_clock.h has the same). */
#define TAG_GET_CLOCK_STATE 0x00030001u   /* {id, state}: 1 on, 0 off */
#define TAG_SET_CLOCK_STATE 0x00038001u   /* {id, state} */
#define TAG_GET_CLOCK_RATE 0x00030002u    /* {id, Hz} */
#define TAG_GET_MAX_CLOCK_RATE 0x00030004u /* {id, Hz} */
#define TAG_SET_CLOCK_RATE 0x00038002u    /* {id, Hz, skip_setting_turbo} */
#define TAG_GET_TEMPERATURE 0x00030006u   /* {id 0, millidegrees} */
#define TAG_GET_THROTTLED 0x00030046u     /* one word: bit 2 is "throttled now" */
#define TAG_BOARD_REVISION 0x00010002u    /* one word */
#define CLOCK_HEVC 11u                    /* RPI_FIRMWARE_HEVC_CLK_ID, codec@800000 */

/* IOMMU2's registers: offsets in the IOMMU window (Pectin hevc_bus.cpp's base, 0x1100, plus
 * hevc_bus.hpp's Reg).  IOMMU4's and IOMMU5's controls, read only, and the shared translation
 * cache IOMMUC are in the same page. */
#define R_CONTROL 0x1100u
#define R_ROOT 0x1104u
#define R_CAP 0x1114u
#define R_SHOOT 0x1118u
#define R_START 0x111cu
#define R_END 0x1120u
#define R_MISC 0x1124u
#define R_ILLEGAL 0x1130u
#define R_VIOLATION 0x1134u
#define R_DEBUG 0x1138u
#define R_CONTROL4 0x1200u
#define R_CONTROL5 0x1280u
#define R_SHARED 0x1b00u

/* The decoder's words the engine reads, by byte offset in the decoder window. */
#define D_STATUS 56u
#define D_VERSION 60u
#define D_COUNT 112u
#define D_CONSUMED 116u

/* The interrupt block has one register, at offset 0. */
#define I_REG 0u

/* The C0 state (hevc_engine.cpp). */
#define OPERATING ((1u << 26) | (1u << 19) | (1u << 16) | (1u << 11) | 3u)
#define CLEAR_TLB 4u
#define CLEARING 128u
#define SHARED_BUSY 4u
#define C0_DISABLED 0x80000000u
#define C0_ENABLED 0x80000001u
#define SINGLE (1u << 31)
#define CAP 0x8000000fu
#define DEBUG_C0 0x20804774u
#define MISC_C0 0x80003ffcu
#define ENABLED_HEVC 0x44u /* the block's two HEVC sources, enabled */
#define LATCH 0x11u	   /* the block's two HEVC latches */
#define RAM_END (16ull << 30)
#define VERSION 0x202u

#define PHASE_LIMIT_US 500000u  /* a phase that has not interrupted after this is dead */
#define FLUSH_LIMIT_US 50u      /* a flush is given this long */
#define HEALTH_INTERVAL_US 1000000u
#define HOT_MILLIC 80000u       /* at or above this the die refuses a job */
#define THROTTLED_NOW 4u	   /* get_throttled's bit 2 */
/* clang-format on */

enum { PHASE_OK = 0, PHASE_BROKEN, PHASE_MISSING, PHASE_LEFTOVER };

/* ---- Life and reason ----------------------------------------------------------------------- */

static uint32_t life_now(const struct dtv_hevc_engine *e)
{
	return __atomic_load_n(&e->life, __ATOMIC_ACQUIRE);
}

static bool dead(const struct dtv_hevc_engine *e)
{
	return life_now(e) == DTV_HEVC_DEAD;
}

enum dtv_hevc_life dtv_hevc_life(const struct dtv_hevc_engine *e)
{
	return (enum dtv_hevc_life)life_now(e);
}

enum dtv_hevc_why dtv_hevc_reason(const struct dtv_hevc_engine *e)
{
	/* Stored before life says dead (die), so an engine read as dead has its reason. */
	return (enum dtv_hevc_why)__atomic_load_n(&e->why, __ATOMIC_ACQUIRE);
}

const char *dtv_hevc_reason_name(enum dtv_hevc_why why)
{
	static const char *const names[DTV_HEVC_WHY_LIMIT] = {
	    [DTV_HEVC_WHY_NONE] = "none",
	    [DTV_HEVC_WHY_NOT_C0] = "the disabled C0 state was not found",
	    [DTV_HEVC_WHY_DIRTY] = "the root, illegal or start register is not zero",
	    [DTV_HEVC_WHY_RESET_WORD] = "a reset word was not read",
	    [DTV_HEVC_WHY_VERSION] = "the decoder's version is not 0x202",
	    [DTV_HEVC_WHY_IRQ_BLOCK] = "the interrupt block's startup word or mask test",
	    [DTV_HEVC_WHY_IRQ_BIND] = "the interrupt could not be taken",
	    [DTV_HEVC_WHY_PROGRAMMED] = "IOMMU2 does not read what was written",
	    [DTV_HEVC_WHY_PEACE] = "IOMMU4 or IOMMU5 is not idle",
	    [DTV_HEVC_WHY_SHARED_FLUSH] = "the shared cache's flush went wrong",
	    [DTV_HEVC_WHY_IOMMU_FLUSH] = "IOMMU2's flush went wrong",
	    [DTV_HEVC_WHY_TRANSLATING] = "translation is not on as expected",
	    [DTV_HEVC_WHY_SELECT] = "a session's tables could not be selected",
	    [DTV_HEVC_WHY_PHASE1] = "phase one's interrupt was not the awaited one",
	    [DTV_HEVC_WHY_PHASE1_MISSING] = "phase one never interrupted",
	    [DTV_HEVC_WHY_PHASE2] = "phase two's interrupt was not the awaited one",
	    [DTV_HEVC_WHY_PHASE2_MISSING] = "phase two never interrupted",
	    [DTV_HEVC_WHY_COMMANDS] = "the decoder's command count is not the job's",
	    [DTV_HEVC_WHY_LEFTOVER] =
		"the interrupt block was not quiet when a phase was to be armed",
	    [DTV_HEVC_WHY_FAULT1] = "the fault page was written during phase one",
	    [DTV_HEVC_WHY_FAULT2] = "the fault page was written during phase two",
	    [DTV_HEVC_WHY_ISOLATE] = "a closed session's tables could not be flushed out",
	};
	return why < DTV_HEVC_WHY_LIMIT && names[why] != NULL ? names[why] : "unknown";
}

/*
 * The first mismatch is the reason and stops everything until the reboot.  A second call on
 * an engine already dead does nothing: no register is touched after death, except the two
 * reads of the fault registers made here, once, for the log.
 */
static void die(struct dtv_hevc_engine *e, enum dtv_hevc_why why)
{
	uint32_t none = DTV_HEVC_WHY_NONE;

	if (!__atomic_compare_exchange_n(&e->why, &none, (uint32_t)why, false, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE)) {
		return;
	}
	__atomic_store_n(&e->life, DTV_HEVC_DEAD, __ATOMIC_RELEASE);
	e->dead_control = e->ops->rd32(e->ctx, DTV_HEVC_WIN_IOMMU, R_CONTROL);
	e->dead_violation = e->ops->rd32(e->ctx, DTV_HEVC_WIN_IOMMU, R_VIOLATION);
	e->ops->log(e->ctx,
		    "dtv hevc: the decoder is stopped until the reboot: %s (control 0x%08x, "
		    "violation 0x%08x)\n",
		    dtv_hevc_reason_name(why), e->dead_control, e->dead_violation);
}

/* ---- The registers, through the ops -------------------------------------------------------- */

/* Nothing below reaches a register once the engine is dead: the access is refused and said. */
static void refused(const struct dtv_hevc_engine *e, const char *what)
{
	e->ops->log(e->ctx, "dtv hevc: %s after death: refused, nothing was touched\n", what);
}

static uint32_t rd(struct dtv_hevc_engine *e, uint32_t off)
{
	if (dead(e)) {
		refused(e, "a read");
		return 0u;
	}
	return e->ops->rd32(e->ctx, DTV_HEVC_WIN_IOMMU, off);
}

static void wr(struct dtv_hevc_engine *e, uint32_t off, uint32_t value)
{
	if (dead(e)) {
		refused(e, "a write");
		return;
	}
	/* Whitelist the existing MMU2 configuration registers and IOMMUC. */
	switch (off) {
	case R_CONTROL:
	case R_ROOT:
	case R_CAP:
	case R_START:
	case R_END:
	case R_MISC:
	case R_ILLEGAL:
	case R_SHARED:
		e->ops->wr32(e->ctx, DTV_HEVC_WIN_IOMMU, off, value);
		break;
	default:
		break;
	}
}

static uint32_t irq_read(struct dtv_hevc_engine *e)
{
	if (dead(e)) {
		refused(e, "a read of the interrupt block");
		return 0u;
	}
	return e->ops->rd32(e->ctx, DTV_HEVC_WIN_IRQ, I_REG);
}

static void irq_write(struct dtv_hevc_engine *e, uint32_t value)
{
	if (dead(e)) {
		refused(e, "a write to the interrupt block");
		return;
	}
	e->ops->wr32(e->ctx, DTV_HEVC_WIN_IRQ, I_REG, value);
}

/* A write to the decoder, ordered both ways. */
static void issue(struct dtv_hevc_engine *e, uint32_t reg, uint32_t value)
{
	if (dead(e)) {
		refused(e, "a write to the decoder");
		return;
	}
	e->ops->barrier(e->ctx);
	e->ops->wr32(e->ctx, DTV_HEVC_WIN_DECODER, reg, value);
	e->ops->barrier(e->ctx);
}

/* A read of the decoder's APB, ordered after (Pectin: dmb ld; dsb sy is stronger). */
static uint32_t apb(struct dtv_hevc_engine *e, uint32_t off)
{
	uint32_t value;

	if (dead(e)) {
		refused(e, "a read of the decoder");
		return 0u;
	}
	value = e->ops->rd32(e->ctx, DTV_HEVC_WIN_DECODER, off);
	e->ops->barrier(e->ctx);
	return value;
}

/* ---- The firmware ------------------------------------------------------------------------- */

/* One {id, value} tag: the request is {id, 0}; an answer for another id is not believed. */
static bool fw_get(struct dtv_hevc_engine *e, uint32_t tag, uint32_t id, uint32_t *out)
{
	uint32_t value[2] = {id, 0u};

	if (e->ops->fw(e->ctx, tag, value, sizeof(value)) != 0 || value[0] != id) {
		return false;
	}
	*out = value[1];
	return true;
}

bool dtv_hevc_suitable(struct dtv_hevc_engine *e)
{
	uint32_t rev = 0u;

	if (!e->board_known) {
		if (e->ops->fw(e->ctx, TAG_BOARD_REVISION, &rev, sizeof(rev)) != 0 || rev == 0u) {
			return false;
		}
		e->board_rev = rev;
		e->suitable = (rev & (1u << 23)) != 0u && ((rev >> 12) & 0xfu) == 4u;
		e->board_known = true;
	}
	return e->suitable;
}

/*
 * Cool, and not throttled now: the board this was proven on, a temperature that was read and
 * is under HOT_MILLIC, and the firmware's throttle word without its "now" bit.  What was read
 * is copied out when asked (the log).
 */
struct health {
	uint32_t temp_millic;
	uint32_t throttled;
};

static bool healthy(struct dtv_hevc_engine *e, struct health *h)
{
	uint32_t value[2] = {0u, 0u};
	uint32_t temp = 0u, throttled = 0u;
	bool ok;

	ok = dtv_hevc_suitable(e) &&
	     e->ops->fw(e->ctx, TAG_GET_TEMPERATURE, value, sizeof(value)) == 0 && value[0] == 0u;
	if (ok) {
		temp = value[1];
		value[0] = 0u;
		value[1] = 0u;
		/* get_throttled: one word in, one word out, no id. */
		ok = e->ops->fw(e->ctx, TAG_GET_THROTTLED, value, sizeof(value[0])) == 0;
		if (ok) {
			throttled = value[0];
		}
	}
	if (h != NULL) {
		h->temp_millic = temp;
		h->throttled = throttled;
	}
	return ok && temp != 0u && temp < HOT_MILLIC && (throttled & THROTTLED_NOW) == 0u;
}

/*
 * The decoder's clock, id 11, for this boot: on, and at the maximum the firmware gives (never
 * above it), read back.  One vote per boot, kept until the reboot: the rate of a dead or idle
 * decoder is left alone.  False is a refusal: no register was touched.
 */
static bool clock_hold(struct dtv_hevc_engine *e)
{
	uint32_t state = 0u, rate = 0u, max = 0u;
	uint32_t value[3];

	if (!fw_get(e, TAG_GET_CLOCK_STATE, CLOCK_HEVC, &state) ||
	    !fw_get(e, TAG_GET_MAX_CLOCK_RATE, CLOCK_HEVC, &max) || max == 0u ||
	    !fw_get(e, TAG_GET_CLOCK_RATE, CLOCK_HEVC, &rate) || rate > max) {
		return false;
	}
	/* The work rate: the maximum, as Linux's and Pectin's drivers ask it, with turbo left
	 * to the firmware. */
	value[0] = CLOCK_HEVC;
	value[1] = max;
	value[2] = 0u;
	if (e->ops->fw(e->ctx, TAG_SET_CLOCK_RATE, value, sizeof(value)) != 0 ||
	    value[0] != CLOCK_HEVC) {
		return false;
	}
	if (state != 1u) {
		value[0] = CLOCK_HEVC;
		value[1] = 1u;
		if (e->ops->fw(e->ctx, TAG_SET_CLOCK_STATE, value, sizeof(value[0]) * 2u) != 0 ||
		    value[0] != CLOCK_HEVC) {
			return false;
		}
	}
	/* Read back: on, and at the rate that was asked for. */
	if (!fw_get(e, TAG_GET_CLOCK_STATE, CLOCK_HEVC, &state) || state != 1u ||
	    !fw_get(e, TAG_GET_CLOCK_RATE, CLOCK_HEVC, &rate) || rate != max) {
		return false;
	}
	e->clock_hz = rate;
	return true;
}

/* ---- The state of IOMMU2 ------------------------------------------------------------------- */

/* No peer on the shared translation cache: IOMMU4's and IOMMU5's controls read 0. */
static bool peaceful(struct dtv_hevc_engine *e)
{
	return !rd(e, R_CONTROL4) && !rd(e, R_CONTROL5);
}

static bool programmed(struct dtv_hevc_engine *e)
{
	return rd(e, R_DEBUG) == DEBUG_C0 && rd(e, R_MISC) == (MISC_C0 & ~SINGLE) &&
	       !rd(e, R_SHOOT) && rd(e, R_ROOT) == e->root_page &&
	       rd(e, R_ILLEGAL) == (SINGLE | e->illegal_page) && rd(e, R_CAP) == CAP &&
	       !rd(e, R_START) && !rd(e, R_END);
}

static bool translating(struct dtv_hevc_engine *e)
{
	return rd(e, R_CONTROL) == OPERATING && rd(e, R_SHARED) == C0_ENABLED && programmed(e);
}

/*
 * Requests a flush and waits at most FLUSH_LIMIT_US for it.  Done is done: being descheduled
 * meanwhile must not look like a fault, so the clock only counts while the unit still reports
 * busy.
 */
static bool flush(struct dtv_hevc_engine *e, uint32_t reg, uint32_t value, uint32_t request,
		  uint32_t busy, uint32_t expected)
{
	uint64_t start;

	wr(e, reg, value);
	e->ops->barrier(e->ctx);
	start = e->ops->usec(e->ctx);
	for (;;) {
		/* Taken before the read it judges. */
		const bool late = e->ops->usec(e->ctx) - start >= FLUSH_LIMIT_US;
		const uint32_t v = rd(e, reg);

		if ((v & ~(busy | request)) != expected) {
			return false; /* includes every fault bit */
		}
		if (!(v & busy)) {
			return v == expected;
		}
		if (late) {
			return false;
		}
	}
}

/* Shared cache first, then IOMMU2, which this also enables the first time. */
static bool translate(struct dtv_hevc_engine *e, enum dtv_hevc_why *why)
{
	*why = DTV_HEVC_WHY_PEACE;
	if (!peaceful(e)) {
		return false;
	}
	*why = DTV_HEVC_WHY_SHARED_FLUSH;
	if (!flush(e, R_SHARED, 3u, 2u, SHARED_BUSY, C0_ENABLED)) {
		return false;
	}
	*why = DTV_HEVC_WHY_PROGRAMMED;
	if (!programmed(e)) {
		return false;
	}
	*why = DTV_HEVC_WHY_PEACE;
	if (!peaceful(e)) {
		return false;
	}
	*why = DTV_HEVC_WHY_IOMMU_FLUSH;
	if (!flush(e, R_CONTROL, OPERATING | CLEAR_TLB, CLEAR_TLB, CLEARING, OPERATING)) {
		return false;
	}
	*why = DTV_HEVC_WHY_TRANSLATING;
	return translating(e);
}

/* No abandoned access was redirected to the fault page. */
static bool clean(struct dtv_hevc_engine *e)
{
	uint32_t i;

	e->ops->acquire(e->ctx, e->fault, DTV_HEVC_HOST_PAGE);
	for (i = 0; i < DTV_HEVC_HOST_PAGE / 4u; ++i) {
		if (e->fault[i]) {
			return false;
		}
	}
	return true;
}

static void publish_root(const struct dtv_hevc_engine *e, const struct dtv_hevc_space *s)
{
	uint32_t i;

	for (i = 0; i < DTV_HEVC_TABLE_COUNT; ++i) {
		e->root[i] = s && i < s->count ? s->l1[i] : 0u;
	}
	e->ops->publish(e->ctx, e->root, DTV_HEVC_HOST_PAGE);
	e->ops->barrier(e->ctx);
}

static bool select(struct dtv_hevc_engine *e, struct dtv_hevc_space *s, enum dtv_hevc_why *why)
{
	if (e->current == s) {
		return true;
	}
	s->reachable = true; /* before the first store, and it stays if this fails */
	publish_root(e, s);
	if (!translate(e, why)) {
		return false;
	}
	if (e->current) {
		e->current->reachable = false;
	}
	e->current = s;
	return true;
}

/* ---- The interrupt ------------------------------------------------------------------------ */

bool dtv_hevc_interrupt(struct dtv_hevc_engine *e)
{
	const uint64_t now = e->ops->usec(e->ctx);
	const bool on = e->ops->lock(e->ctx);
	uint32_t value;
	bool again;

	if (dead(e)) {
		/* Nothing is touched any more, and the line stays masked: whatever is latched
		 * will not be answered. */
		e->ops->unlock(e->ctx, on);
		return false;
	}
	value = irq_read(e);
	/* Acknowledge only our own latches and leave everything masked until the next arm. */
	irq_write(e, value & LATCH);
	/* Any other bit, a second or an unasked interrupt is final. */
	if (irq_read(e) || e->line.pending || !e->line.triggered || !e->line.wanted ||
	    value != e->line.wanted) {
		e->line.broken = true;
	}
	if (!e->line.broken && e->line.wanted == 0x45u) {
		e->line.consumed = apb(e, D_CONSUMED);
		e->line.count = apb(e, D_COUNT);
		e->line.status = apb(e, D_STATUS);
	}
	e->line.value = value;
	e->line.ended = now;
	e->line.triggered = false;
	e->line.wanted = 0u;
	e->line.pending = true;
	/* Also when broken: the sleeper must come and see it. */
	e->ops->wake(e->ctx, &e->line.pending);
	again = !e->line.broken;
	e->ops->unlock(e->ctx, on);
	return again;
}

/*
 * The interrupt block's startup word, then its two-way mask test (Pectin's bind): the exact C0
 * word, twice; 0 written reads 0, twice; 0x44 written reads 0x44, and 0 again reads 0.  Then
 * the handler is registered and the GIC line enabled, and stays so until the reboot.
 */
static enum dtv_hevc_why bind(struct dtv_hevc_engine *e)
{
	uint32_t on;

	if (irq_read(e) != 0x444444u || irq_read(e) != 0x444444u) {
		return DTV_HEVC_WHY_IRQ_BLOCK;
	}
	irq_write(e, 0u);
	if (irq_read(e) || irq_read(e)) {
		return DTV_HEVC_WHY_IRQ_BLOCK;
	}
	irq_write(e, ENABLED_HEVC);
	on = irq_read(e);
	irq_write(e, 0u);
	if (on != ENABLED_HEVC || irq_read(e)) {
		return DTV_HEVC_WHY_IRQ_BLOCK;
	}
	return e->ops->bind_irq(e->ctx) == 0 ? DTV_HEVC_WHY_NONE : DTV_HEVC_WHY_IRQ_BIND;
}

/*
 * Writes one phase's registers, starts it and sleeps until its interrupt.  Nothing is written
 * while the line is not quiet (an interrupt left over from before, or a block that does not
 * read 0): PHASE_LEFTOVER, before any register of the decoder is touched.  Nothing after the
 * sleep tells a time-out from a late wake-up: only a missing interrupt is one.
 */
static int phase(struct dtv_hevc_engine *e, const struct hfe_write *w, uint32_t n, uint32_t wanted)
{
	bool on;
	bool stale;
	uint32_t i;
	int result = PHASE_BROKEN;

	on = e->ops->lock(e->ctx);
	stale =
	    e->line.broken || e->line.pending || e->line.triggered || e->line.wanted || irq_read(e);
	e->ops->unlock(e->ctx, on);
	if (stale) {
		return PHASE_LEFTOVER;
	}
	for (i = 0; i < n - 1u; ++i) {
		issue(e, w[i].reg, w[i].value);
	}
	on = e->ops->lock(e->ctx);
	if (e->line.broken || e->line.pending || e->line.triggered || e->line.wanted ||
	    irq_read(e)) {
		e->ops->unlock(e->ctx, on);
		return PHASE_LEFTOVER; /* came between the two looks */
	}
	irq_write(e, ENABLED_HEVC);
	if (irq_read(e) != ENABLED_HEVC) {
		irq_write(e, 0u);
		e->ops->unlock(e->ctx, on);
		return PHASE_LEFTOVER; /* the sources' mask does not take */
	}
	e->line.wanted = wanted;
	e->line.triggered = true;
	e->line.began = e->ops->usec(e->ctx);
	issue(e, w[n - 1u].reg, w[n - 1u].value);
	e->ops->unlock(e->ctx, on);

	e->ops->sleep_until_irq(e->ctx, &e->line.pending, e->line.began + PHASE_LIMIT_US);

	on = e->ops->lock(e->ctx);
	if (!e->line.pending) {
		/* The phase was armed and never answered: the sources are masked, for good. */
		irq_write(e, 0u);
		e->line.broken = true;
		e->line.wanted = 0u;
		result = PHASE_MISSING;
	} else {
		e->line.pending = false;
		result = !e->line.broken && e->line.value == wanted ? PHASE_OK : PHASE_BROKEN;
	}
	e->ops->unlock(e->ctx, on);
	return result;
}

static uint32_t micros(uint64_t from, uint64_t to)
{
	return to > from ? (uint32_t)(to - from) : 0u;
}

/* ---- Life --------------------------------------------------------------------------------- */

/*
 * Called again, with the pages, once the caller has them (the first OPEN): the pages are zeroed
 * and published here, so the decoder reads an empty root table and a clean fault page.  Without
 * them the engine answers QUERY (life, board) and refuses to start.
 */
void dtv_hevc_init(struct dtv_hevc_engine *e, const struct dtv_hevc_ops *ops, void *ctx,
		   uint32_t *root, uint32_t root_page, uint32_t *fault, uint32_t illegal_page)
{
	uint32_t i;

	e->ops = ops;
	e->ctx = ctx;
	e->root = root;
	e->fault = fault;
	e->root_page = root_page;
	e->illegal_page = illegal_page;
	e->current = NULL;
	e->version = 0u;
	e->clock_hz = 0u;
	e->asked = 0u;
	e->dead_control = 0u;
	e->dead_violation = 0u;
	e->board_rev = 0u;
	e->board_known = false;
	e->suitable = false;
	e->line.triggered = false;
	e->line.pending = false;
	e->line.broken = false;
	e->line.wanted = 0u;
	e->line.value = 0u;
	e->line.consumed = 0u;
	e->line.count = 0u;
	e->line.status = 0u;
	e->line.began = 0u;
	e->line.ended = 0u;
	for (i = 0; i < DTV_HEVC_TABLE_COUNT && root != NULL; ++i) {
		root[i] = 0u;
	}
	for (i = 0; i < DTV_HEVC_HOST_PAGE / 4u && fault != NULL; ++i) {
		fault[i] = 0u;
	}
	if (root != NULL) {
		ops->publish(ctx, root, DTV_HEVC_HOST_PAGE);
	}
	if (fault != NULL) {
		ops->publish(ctx, fault, DTV_HEVC_HOST_PAGE);
	}
	__atomic_store_n(&e->why, DTV_HEVC_WHY_NONE, __ATOMIC_RELEASE);
	__atomic_store_n(&e->life, DTV_HEVC_COLD, __ATOMIC_RELEASE);
}

bool dtv_hevc_usable(const struct dtv_hevc_engine *e)
{
	return !dead(e);
}

/* Two whole host pages below RAM_END, as Pectin's table() demands of the ones it allocates. */
static bool table_ok(const uint32_t *cpu, uint32_t page)
{
	return cpu != NULL && page % (DTV_HEVC_HOST_PAGE / DTV_HEVC_LEAF) == 0u &&
	       (uint64_t)page * DTV_HEVC_LEAF <= RAM_END - DTV_HEVC_HOST_PAGE;
}

enum dtv_hevc_start dtv_hevc_start(struct dtv_hevc_engine *e, enum dtv_hevc_refusal *refusal)
{
	struct health h = {0u, 0u};
	enum dtv_hevc_why why = DTV_HEVC_WHY_NONE;
	uint32_t version;

	*refusal = DTV_HEVC_REFUSAL_NONE;
	if (!dtv_hevc_usable(e)) {
		return DTV_HEVC_START_DEAD;
	}
	if (life_now(e) == DTV_HEVC_RUNNING) {
		return DTV_HEVC_STARTED;
	}
	/* Up to here a refusal can be repeated later.  No decoder access yet. */
	if (!dtv_hevc_suitable(e)) {
		*refusal = DTV_HEVC_REFUSAL_BOARD;
		return DTV_HEVC_START_REFUSED;
	}
	if (!healthy(e, &h)) {
		*refusal = DTV_HEVC_REFUSAL_HEALTH;
		return DTV_HEVC_START_REFUSED;
	}
	if (!table_ok(e->root, e->root_page) || !table_ok(e->fault, e->illegal_page)) {
		*refusal = DTV_HEVC_REFUSAL_TABLES;
		return DTV_HEVC_START_REFUSED;
	}
	if (!clock_hold(e)) {
		*refusal = DTV_HEVC_REFUSAL_CLOCK;
		return DTV_HEVC_START_REFUSED;
	}
	/* From here every failure is final. */
#define MUST(condition, reason)                                                                    \
	do {                                                                                       \
		if (!(condition)) {                                                                \
			die(e, (reason));                                                          \
			return DTV_HEVC_START_DEAD;                                                \
		}                                                                                  \
	} while (0)
	/* The exact disabled C0 state, so nobody else has ever set up IOMMU2. */
	MUST(rd(e, R_DEBUG) == DEBUG_C0 && rd(e, R_MISC) == MISC_C0 && !rd(e, R_CONTROL) &&
		 !rd(e, R_SHOOT),
	     DTV_HEVC_WHY_NOT_C0);
	MUST(!rd(e, R_ROOT) && !rd(e, R_ILLEGAL) && !rd(e, R_START), DTV_HEVC_WHY_DIRTY);
	MUST(rd(e, R_CAP) == 0xfffu && rd(e, R_END) == 0xfffu && rd(e, R_SHARED) == C0_DISABLED,
	     DTV_HEVC_WHY_RESET_WORD);
	version = apb(e, D_VERSION);
	MUST(version == VERSION, DTV_HEVC_WHY_VERSION);
	why = bind(e);
	MUST(why == DTV_HEVC_WHY_NONE, why);
	/* Enable translation with an empty root table: nothing is reachable. */
	wr(e, R_MISC, MISC_C0 & ~SINGLE);
	wr(e, R_CAP, CAP);
	wr(e, R_ROOT, e->root_page);
	wr(e, R_START, 0u);
	wr(e, R_END, 0u);
	wr(e, R_ILLEGAL, SINGLE | e->illegal_page);
	e->ops->barrier(e->ctx);
	MUST(programmed(e) && !rd(e, R_CONTROL) && rd(e, R_SHARED) == C0_DISABLED,
	     DTV_HEVC_WHY_PROGRAMMED);
	MUST(translate(e, &why), why);
#undef MUST
	e->version = version;
	__atomic_store_n(&e->life, DTV_HEVC_RUNNING, __ATOMIC_RELEASE);
	e->ops->log(
	    e->ctx,
	    "dtv hevc: the decoder started: version 0x%x, clock %u Hz, %u C, throttled 0x%x\n",
	    version, e->clock_hz, h.temp_millic / 1000u, h.throttled);
	return DTV_HEVC_STARTED;
}

bool dtv_hevc_isolate(struct dtv_hevc_engine *e, struct dtv_hevc_space *s)
{
	enum dtv_hevc_why why = DTV_HEVC_WHY_NONE;

	if (!s->reachable) {
		return true;
	}
	if (life_now(e) != DTV_HEVC_RUNNING || e->current != s) {
		return false;
	}
	publish_root(e, NULL);
	if (!translate(e, &why)) {
		die(e, why == DTV_HEVC_WHY_NONE ? DTV_HEVC_WHY_ISOLATE : why);
		return false;
	}
	s->reachable = false;
	e->current = NULL;
	return true;
}

/* The firmware is asked at most once a second while jobs run. */
static bool fit(struct dtv_hevc_engine *e)
{
	uint64_t now = e->ops->usec(e->ctx);

	if (e->asked && now - e->asked < HEALTH_INTERVAL_US) {
		return true;
	}
	if (!healthy(e, NULL)) {
		return false;
	}
	e->asked = now;
	return true;
}

enum dtv_hevc_ran dtv_hevc_engine_run(struct dtv_hevc_engine *e, struct dtv_hevc_space *s,
				      const struct hfe_write one[HFE_PHASE1_WRITES],
				      const struct hfe_write two[HFE_PHASE2_WRITES],
				      uint32_t commands, struct dtv_hevc_took *t)
{
	enum dtv_hevc_why why = DTV_HEVC_WHY_NONE;
	uint64_t began;
	int step;

	t->entropy = 0u;
	t->rebuild = 0u;
	t->total = 0u;
	t->status = 0u;
	if (life_now(e) != DTV_HEVC_RUNNING) {
		return DTV_HEVC_RAN_DEAD;
	}
	/* Heat or throttling only refuse this job. */
	if (!fit(e)) {
		return DTV_HEVC_RAN_REFUSED;
	}
#define MUST(condition, reason)                                                                    \
	do {                                                                                       \
		if (!(condition)) {                                                                \
			die(e, (reason));                                                          \
			return DTV_HEVC_RAN_DEAD;                                                  \
		}                                                                                  \
	} while (0)
	MUST(peaceful(e), DTV_HEVC_WHY_PEACE);
	MUST(translating(e), DTV_HEVC_WHY_TRANSLATING);
	MUST(select(e, s, &why), why);
	MUST(apb(e, D_VERSION) == VERSION, DTV_HEVC_WHY_VERSION);
	step = phase(e, one, HFE_PHASE1_WRITES, 0x45u);
	MUST(step == PHASE_OK, step == PHASE_MISSING	? DTV_HEVC_WHY_PHASE1_MISSING
			       : step == PHASE_LEFTOVER ? DTV_HEVC_WHY_LEFTOVER
							: DTV_HEVC_WHY_PHASE1);
	began = e->line.began;
	t->entropy = micros(e->line.began, e->line.ended);
	t->status = e->line.status;
	MUST(e->line.count == commands && e->line.consumed <= commands, DTV_HEVC_WHY_COMMANDS);
	MUST(peaceful(e), DTV_HEVC_WHY_PEACE);
	MUST(translating(e), DTV_HEVC_WHY_TRANSLATING);
	MUST(clean(e), DTV_HEVC_WHY_FAULT1);
	/* The vendor driver treats this as a failed picture on a healthy decoder. */
	if (e->line.consumed != commands) {
		return DTV_HEVC_RAN_STREAM;
	}
	step = phase(e, two, HFE_PHASE2_WRITES, 0x54u);
	MUST(step == PHASE_OK, step == PHASE_MISSING	? DTV_HEVC_WHY_PHASE2_MISSING
			       : step == PHASE_LEFTOVER ? DTV_HEVC_WHY_LEFTOVER
							: DTV_HEVC_WHY_PHASE2);
	t->rebuild = micros(e->line.began, e->line.ended);
	t->total = micros(began, e->line.ended);
	MUST(peaceful(e), DTV_HEVC_WHY_PEACE);
	MUST(translating(e), DTV_HEVC_WHY_TRANSLATING);
	MUST(clean(e), DTV_HEVC_WHY_FAULT2);
#undef MUST
	return DTV_HEVC_RAN_DONE;
}
