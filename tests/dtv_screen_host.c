/*
 * Host tests for kexts/DtvGraphics/dtv_screen.c, the decisions of the second screen.
 *
 * A model of the shell runs the steps the core gives, over a port whose monitor is plugged, pulled,
 * mute or refuses signals, and a macOS that asks for modes and sleeps: scenarios first, then a
 * random walk that checks what must hold after every step.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dtv_kms.h"
#include "dtv_screen.h"

static unsigned int checks, failures;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			if (failures < 40u) {                                                      \
				printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);             \
			}                                                                          \
		}                                                                                  \
	} while (0)

/* ---- The shell, the port and macOS ------------------------------------------------------------ */

struct bench {
	struct dtv_screen s;
	struct dtv_timings list;
	bool plugged, mute;	/* the monitor; one that gives no EDID */
	uint32_t refuse;	/* bit i: the signal i of the list does not start */
	int code;		/* what dtv_kms_start answers then, 0: EIO */
	bool stuck;		/* the port does not go dark: its pictures are read for ever */
	uint32_t lit;		/* the signal that runs, 0: dark */
	bool there;		/* what macOS was told last */
	uint32_t mode;		/* and the mode it believes in */
	uint32_t lights, tells, gones, reads, darks;
};

/* Ids 101, 102...: clocks from 600 MHz down, as a list in its order. */
static void make_list(struct dtv_timings *l, uint32_t count)
{
	uint32_t i;

	memset(l, 0, sizeof(*l));
	l->count = count;
	for (i = 0; i < count; i++) {
		l->timing[i].id = 101u + i;
		l->timing[i].clock = 600000000u - i * 50000000u;
		l->timing[i].width = (uint16_t)(3840u - i * 320u);
		l->timing[i].height = (uint16_t)(2160u - i * 180u);
		l->timing[i].millihertz = 60000u;
	}
}

static void start(struct bench *b, bool ghost, bool plugged, uint32_t count)
{
	memset(b, 0, sizeof(*b));
	make_list(&b->list, count);
	dtv_screen_init(&b->s, ghost);
	b->plugged = plugged;
}

/* One step as DtvScreen::step() does it; false when there is none. */
static bool step(struct bench *b)
{
	enum dtv_screen_step what = dtv_screen_next(&b->s);
	uint32_t id = what == DTV_SCREEN_LIGHT || b->s.lit == 0u ? b->s.target : b->s.lit;
	int code = b->code != 0 ? b->code : DTV_KMS_EIO;
	bool ok;

	switch (what) {
	case DTV_SCREEN_WAIT:
		return false;
	case DTV_SCREEN_READ:
		b->reads++;
		CHECK(b->lit == 0u && !b->there);
		ok = dtv_screen_wanted(&b->s) != DTV_SCREEN_MONITOR || !b->mute;
		(void)dtv_screen_read_done(&b->s, ok, &b->list,
					   b->list.count != 0u ? b->list.timing[0].id : 0u);
		break;
	case DTV_SCREEN_LIGHT:
		b->lights++;
		CHECK(id >= 101u && id < 101u + b->list.count);
		CHECK(b->s.awake && !b->s.ending && !b->s.dead);
		if (b->stuck && b->lit != 0u) {
			dtv_screen_give_up(&b->s); /* DtvScreen::dark() */
			break;
		}
		ok = ((b->refuse >> (id - 101u)) & 1u) == 0u;
		b->lit = ok ? id : 0u;
		if (ok && b->s.asking && b->s.asked == id) {
			b->mode = id;
		}
		dtv_screen_light_done(&b->s, id, dtv_screen_lit_of(ok ? DTV_KMS_OK : code));
		break;
	case DTV_SCREEN_TELL:
		b->tells++;
		CHECK(id != 0u);
		dtv_screen_told(&b->s, id);
		b->there = true;
		b->mode = id;
		break;
	case DTV_SCREEN_GONE:
		b->gones++;
		b->there = false;
		if (b->stuck && b->lit != 0u) {
			dtv_screen_give_up(&b->s);
		}
		b->lit = b->stuck ? b->lit : 0u;
		dtv_screen_done(&b->s, what);
		break;
	case DTV_SCREEN_DARK:
		b->darks++;
		CHECK(b->lit != 0u);
		if (b->stuck) {
			dtv_screen_give_up(&b->s);
		}
		b->lit = b->stuck ? b->lit : 0u;
		dtv_screen_done(&b->s, what);
		break;
	case DTV_SCREEN_END:
		b->lit = 0u;
		dtv_screen_done(&b->s, what);
		break;
	}
	return true;
}

static uint32_t run(struct bench *b)
{
	uint32_t n = 0u;

	while (n < 100u && step(b)) {
		n++;
	}
	CHECK(n < 100u); /* it comes to rest */
	return n;
}

/* A second goes by. */
static void poll(struct bench *b)
{
	dtv_screen_reading(&b->s, b->plugged);
	(void)run(b);
}

/* ---- Scenarios -------------------------------------------------------------------------------- */

static void test_boot_with_a_monitor(void)
{
	struct bench b;

	start(&b, false, true, 5u);
	CHECK(run(&b) == 0u); /* nothing before a reading */
	poll(&b);
	CHECK(b.reads == 0u); /* one reading is not enough */
	poll(&b);
	CHECK(b.reads == 1u && b.lights == 1u && b.tells == 1u && b.gones == 0u);
	CHECK(b.lit == 101u && b.there && b.mode == 101u);
	poll(&b);
	CHECK(b.reads == 1u && b.lights == 1u && b.tells == 1u);
}

static void test_no_monitor(void)
{
	struct bench b;
	uint32_t i;

	start(&b, false, false, 5u);
	for (i = 0u; i < 5u; i++) {
		poll(&b);
	}
	CHECK(b.reads == 0u && b.lights == 0u && b.tells == 0u && !b.there);
	CHECK(dtv_screen_ask(&b.s, 101u) == DTV_SCREEN_ASK_REFUSED);

	/* Plugged later. */
	b.plugged = true;
	poll(&b);
	CHECK(!b.there);
	poll(&b);
	CHECK(b.there && b.lit == 101u);
}

static void test_unplug_and_blip(void)
{
	struct bench b;

	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);
	/* One bad reading does nothing. */
	b.plugged = false;
	poll(&b);
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(b.there && b.lit == 101u && b.gones == 0u && b.lights == 1u);
	/* Two do: macOS is told, and the port goes dark. */
	b.plugged = false;
	poll(&b);
	CHECK(b.there);
	poll(&b);
	CHECK(!b.there && b.lit == 0u && b.gones == 1u);
	poll(&b);
	CHECK(b.gones == 1u);
	/* And back, with another list. */
	b.plugged = true;
	make_list(&b.list, 2u);
	poll(&b);
	poll(&b);
	CHECK(b.there && b.lit == 101u && b.reads == 2u && b.s.count == 2u);
}

static void test_bench(void)
{
	struct bench b;

	start(&b, true, false, 3u);
	poll(&b);
	CHECK(!b.there); /* not before it is known that nothing is there */
	poll(&b);
	CHECK(b.there && b.lit == 101u && b.s.source == DTV_SCREEN_BENCH);
	/* A real one comes: the other goes first. */
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(b.gones == 1u && b.there && b.s.source == DTV_SCREEN_MONITOR && b.reads == 2u);
	b.plugged = false;
	poll(&b);
	poll(&b);
	CHECK(b.gones == 2u && b.there && b.lit == 101u && b.s.source == DTV_SCREEN_BENCH);
}

static void test_mute_monitor(void)
{
	struct bench b;

	start(&b, false, true, 3u);
	b.mute = true;
	poll(&b);
	poll(&b);
	CHECK(b.reads == 1u && !b.there);
	CHECK(run(&b) == 0u); /* once a reading, not in a loop */
	poll(&b);
	CHECK(b.reads == 2u && !b.there);
	poll(&b);
	CHECK(b.reads == DTV_SCREEN_READS && b.there && b.lit == 101u); /* the list without one */

	/* One that answers at the second try. */
	start(&b, false, true, 3u);
	b.mute = true;
	poll(&b);
	poll(&b);
	b.mute = false;
	poll(&b);
	CHECK(b.reads == 2u && b.there);

	/* Pulled before it answered: the next one has its own tries. */
	start(&b, false, true, 3u);
	b.mute = true;
	poll(&b);
	poll(&b);
	poll(&b);
	b.plugged = false;
	poll(&b);
	poll(&b);
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(b.s.reads == 1u && !b.there);
}

static void test_a_mode_is_asked_for(void)
{
	struct bench b;
	bool granted = false;

	/* Not before macOS was told of the display. */
	start(&b, false, true, 5u);
	dtv_screen_reading(&b.s, true);
	dtv_screen_reading(&b.s, true);
	CHECK(step(&b) && b.reads == 1u && !b.there);
	CHECK(dtv_screen_ask(&b.s, 102u) == DTV_SCREEN_ASK_REFUSED);
	(void)run(&b);
	CHECK(dtv_screen_ask(&b.s, 101u) == DTV_SCREEN_ASK_DONE);
	CHECK(dtv_screen_ask(&b.s, 0u) == DTV_SCREEN_ASK_REFUSED);
	CHECK(dtv_screen_ask(&b.s, 999u) == DTV_SCREEN_ASK_REFUSED);
	CHECK(dtv_screen_ask(&b.s, 104u) == DTV_SCREEN_ASK_WAIT);
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_BUSY);
	CHECK(!dtv_screen_answer(&b.s, &granted));
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && granted);
	CHECK(!dtv_screen_answer(&b.s, &granted));
	CHECK(b.lit == 104u && b.mode == 104u);
	CHECK(b.tells == 1u && b.gones == 0u); /* macOS asked: it is not told again */

	/* One that does not start: no, and the one before is back. */
	b.refuse = 1u << 1;
	CHECK(dtv_screen_ask(&b.s, 102u) == DTV_SCREEN_ASK_WAIT);
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && !granted);
	CHECK(b.lit == 104u && b.mode == 104u && b.tells == 1u && b.gones == 0u);

	/* The one before does not either: a lesser one, and macOS is told. */
	b.refuse = (1u << 1) | (1u << 3);
	CHECK(dtv_screen_ask(&b.s, 102u) == DTV_SCREEN_ASK_WAIT);
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && !granted);
	CHECK(b.lit == 105u && b.mode == 105u && b.tells == 2u && b.there);

	/* Nobody waits any more: another may ask. */
	CHECK(dtv_screen_ask(&b.s, 101u) == DTV_SCREEN_ASK_WAIT);
	dtv_screen_ask_over(&b.s);
	(void)run(&b);
	CHECK(b.lit == 101u && b.mode == 101u);

	/* One is given up by who asked, another asked for while it is still being lit. */
	CHECK(dtv_screen_ask(&b.s, 102u) == DTV_SCREEN_ASK_WAIT);
	CHECK(dtv_screen_next(&b.s) == DTV_SCREEN_LIGHT && b.s.target == 102u);
	dtv_screen_ask_over(&b.s);
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_WAIT);
	dtv_screen_light_done(&b.s, 102u, DTV_SCREEN_FAILED);
	CHECK(!dtv_screen_answer(&b.s, &granted));
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && granted && b.lit == 103u && b.mode == 103u);
	CHECK(dtv_screen_ask(&b.s, 105u) == DTV_SCREEN_ASK_WAIT);

	/* The monitor goes while one is asked for: an answer all the same. */
	b.plugged = false;
	dtv_screen_reading(&b.s, false);
	dtv_screen_reading(&b.s, false);
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && !granted && !b.there && b.lit == 0u);
}

static void test_no_signal_goes(void)
{
	struct bench b;

	start(&b, false, true, 8u);
	b.refuse = 0xffu;
	poll(&b);
	poll(&b);
	CHECK(b.lights == DTV_SCREEN_MISSES && !b.there && b.lit == 0u && b.s.failed);
	poll(&b);
	CHECK(b.lights == DTV_SCREEN_MISSES); /* given up */
	/* A lesser one goes. */
	start(&b, false, true, 8u);
	b.refuse = 0x3u;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 3u && b.there && b.lit == 103u && b.mode == 103u);
	/* The one before had its chance: each is tried once. */
	start(&b, false, true, 8u);
	poll(&b);
	poll(&b);
	CHECK(dtv_screen_ask(&b.s, 104u) == DTV_SCREEN_ASK_WAIT);
	(void)run(&b);
	dtv_screen_ask_over(&b.s);
	b.refuse = (1u << 1) | (1u << 3) | (1u << 4);
	CHECK(dtv_screen_ask(&b.s, 102u) == DTV_SCREEN_ASK_WAIT);
	(void)run(&b);
	CHECK(b.lit == 106u && b.mode == 106u && b.there);
	/* A list of one, that does not go; and an empty one. */
	start(&b, false, true, 1u);
	b.refuse = 1u;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 1u && !b.there && b.s.failed);
	start(&b, false, true, 0u);
	poll(&b);
	poll(&b);
	CHECK(b.lights == 0u && !b.there && b.s.failed);
	dtv_screen_power(&b.s, false);
	dtv_screen_power(&b.s, true);
	CHECK(run(&b) == 0u && b.s.failed);
	/* A replug tries again, and so does a wake. */
	start(&b, false, true, 8u);
	b.refuse = 0xffu;
	poll(&b);
	poll(&b);
	b.refuse = 0u;
	dtv_screen_power(&b.s, false);
	(void)run(&b);
	dtv_screen_power(&b.s, true);
	(void)run(&b);
	CHECK(b.there && b.lit == 101u);
}

static void test_how_a_start_ends(void)
{
	struct bench b;
	bool granted = true;

	CHECK(dtv_screen_lit_of(DTV_KMS_OK) == DTV_SCREEN_LIT);
	CHECK(dtv_screen_lit_of(DTV_KMS_EINVAL) == DTV_SCREEN_REFUSED);
	CHECK(dtv_screen_lit_of(DTV_KMS_EIO) == DTV_SCREEN_FAILED);
	CHECK(dtv_screen_lit_of(DTV_KMS_ENXIO) == DTV_SCREEN_AWAY);
	CHECK(dtv_screen_lit_of(DTV_KMS_ENOTSUP) == DTV_SCREEN_NEVER);
	CHECK(dtv_screen_lit_of(DTV_KMS_ETIMEDOUT) == DTV_SCREEN_NEVER);
	CHECK(dtv_screen_lit_of(DTV_KMS_EBUSY) == DTV_SCREEN_NEVER);
	CHECK(dtv_screen_lit_of(-1) == DTV_SCREEN_NEVER);

	/* Refused ones are passed over, however many they are. */
	start(&b, false, true, 8u);
	b.refuse = 0x7fu;
	b.code = DTV_KMS_EINVAL;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 8u && b.there && b.lit == 108u);
	start(&b, false, true, 8u);
	b.refuse = 0xffu;
	b.code = DTV_KMS_EINVAL;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 8u && !b.there && b.s.failed && !b.s.dead);

	/* No room beside the first screen: once, and never again in this boot. */
	start(&b, false, true, 8u);
	b.refuse = 0xffu;
	b.code = DTV_KMS_ENOTSUP;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 1u && !b.there && b.s.dead);
	b.refuse = 0u;
	dtv_screen_power(&b.s, false);
	dtv_screen_power(&b.s, true);
	b.plugged = false;
	poll(&b);
	poll(&b);
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 1u && !b.there && b.lit == 0u);
	CHECK(!dtv_screen_keeps(&b.s));

	/* The monitor went between a reading and the start: no signal is to blame. */
	start(&b, false, true, 8u);
	b.refuse = 0xffu;
	b.code = DTV_KMS_ENXIO;
	poll(&b);
	poll(&b);
	CHECK(b.lights == 1u && !b.s.failed && b.s.target == 101u);
	CHECK(dtv_screen_keeps(&b.s));
	CHECK(run(&b) == 0u); /* once a reading */
	b.refuse = 0u;
	poll(&b);
	CHECK(b.lights == 2u && b.lit == 101u && b.there);
	/* The same while a mode is asked for: no, and the one before comes back. */
	b.refuse = 1u << 2;
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_WAIT);
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && !granted && b.lit == 0u);
	poll(&b);
	CHECK(b.lit == 101u && b.mode == 101u && b.there && b.tells == 2u);

	/* Between the giving up and the word to macOS. */
	dtv_screen_give_up(&b.s);
	CHECK(b.s.lit == 0u && b.s.told);
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_REFUSED);
	CHECK(dtv_screen_next(&b.s) == DTV_SCREEN_GONE);
	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);

	/* The port does not go dark: whatever was the reason to stop it, macOS loses the display and
	 * nothing is lit again. */
	b.stuck = true;
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_WAIT);
	(void)run(&b);
	CHECK(dtv_screen_answer(&b.s, &granted) && !granted);
	CHECK(!b.there && b.s.dead && b.s.lit == 0u);
	CHECK(dtv_screen_ask(&b.s, 101u) == DTV_SCREEN_ASK_REFUSED);
	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);
	b.stuck = true;
	dtv_screen_power(&b.s, false);
	(void)run(&b);
	dtv_screen_power(&b.s, true);
	(void)run(&b);
	CHECK(!b.there && b.s.dead && b.lights == 1u);
	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);
	b.stuck = true;
	b.plugged = false;
	poll(&b);
	poll(&b);
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(!b.there && b.s.dead && b.lights == 1u);
}

/* A frame that comes while the port is dark. */
static void test_what_is_kept(void)
{
	struct bench b;

	start(&b, false, true, 5u);
	CHECK(!dtv_screen_keeps(&b.s)); /* nothing there */
	poll(&b);
	poll(&b);
	CHECK(!dtv_screen_keeps(&b.s)); /* lit */
	dtv_screen_power(&b.s, false);
	CHECK(!dtv_screen_keeps(&b.s));
	(void)run(&b);
	CHECK(!dtv_screen_keeps(&b.s)); /* asleep */
	dtv_screen_power(&b.s, true);
	CHECK(dtv_screen_keeps(&b.s)); /* the wake: the signal is on its way */
	(void)run(&b);
	CHECK(!dtv_screen_keeps(&b.s));
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_WAIT);
	CHECK(dtv_screen_keeps(&b.s));
	dtv_screen_end(&b.s);
	CHECK(!dtv_screen_keeps(&b.s));
	start(&b, false, true, 5u);
	b.refuse = 0xffu;
	poll(&b);
	poll(&b);
	CHECK(b.s.failed && !dtv_screen_keeps(&b.s)); /* none will come */
}

static void test_sleep(void)
{
	struct bench b;
	bool granted = false;

	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);
	dtv_screen_power(&b.s, false);
	dtv_screen_power(&b.s, false);
	(void)run(&b);
	CHECK(b.lit == 0u && b.there && b.darks == 1u); /* dark, and macOS keeps it */
	poll(&b);
	CHECK(b.lit == 0u && b.darks == 1u);
	/* A mode asked for meanwhile is lit at the wake. */
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_DONE);
	CHECK(run(&b) == 0u);
	dtv_screen_power(&b.s, true);
	(void)run(&b);
	CHECK(b.lit == 103u && b.tells == 1u && b.gones == 0u);
	/* Asleep before the mode was lit: yes, and it comes with the wake. */
	CHECK(dtv_screen_ask(&b.s, 102u) == DTV_SCREEN_ASK_WAIT);
	dtv_screen_power(&b.s, false);
	CHECK(dtv_screen_answer(&b.s, &granted) && granted);
	(void)run(&b);
	dtv_screen_power(&b.s, true);
	(void)run(&b);
	CHECK(b.lit == 102u && b.tells == 1u);
	/* Pulled asleep, plugged asleep: macOS is told of both, nothing is lit. */
	dtv_screen_power(&b.s, false);
	(void)run(&b);
	b.plugged = false;
	poll(&b);
	poll(&b);
	CHECK(!b.there);
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(b.there && b.lit == 0u && b.mode == 101u);
	dtv_screen_power(&b.s, true);
	(void)run(&b);
	CHECK(b.lit == 101u);
}

static void test_a_signal_dies(void)
{
	struct bench b;
	uint32_t i;

	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);
	for (i = 0u; i < DTV_SCREEN_LOSSES; i++) {
		b.lit = 0u;
		dtv_screen_lost(&b.s);
		(void)run(&b);
		CHECK(b.lit == 101u && b.there);
		CHECK(b.tells == 2u + i); /* for macOS to draw it again */
	}
	b.lit = 0u;
	dtv_screen_lost(&b.s);
	(void)run(&b);
	CHECK(b.lit == 0u && !b.there && b.s.failed); /* enough */
	b.plugged = false;
	poll(&b);
	poll(&b);
	b.plugged = true;
	poll(&b);
	poll(&b);
	CHECK(b.lit == 101u && b.there);
}

static void test_the_end(void)
{
	struct bench b;
	bool granted = true;

	start(&b, false, true, 5u);
	poll(&b);
	poll(&b);
	CHECK(dtv_screen_ask(&b.s, 103u) == DTV_SCREEN_ASK_WAIT);
	dtv_screen_end(&b.s);
	(void)run(&b);
	CHECK(b.lit == 0u && b.s.lit == 0u && b.s.ended);
	CHECK(dtv_screen_answer(&b.s, &granted) && !granted);
	CHECK(dtv_screen_ask(&b.s, 101u) == DTV_SCREEN_ASK_REFUSED);
	dtv_screen_power(&b.s, false);
	dtv_screen_power(&b.s, true);
	poll(&b);
	poll(&b);
	CHECK(b.lit == 0u);
	/* Before anything was there. */
	start(&b, false, false, 5u);
	dtv_screen_end(&b.s);
	(void)run(&b);
	CHECK(b.s.ended && b.lights == 0u);
}

/* ---- The random walk ---------------------------------------------------------------------------- */

static uint32_t seed = 12345u;

static uint32_t rnd(uint32_t below)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return seed % below;
}

static void test_walk(void)
{
	struct bench b;
	uint32_t round, i, asked = 0u;
	bool granted, waiting = false;

	for (round = 0u; round < 400u; round++) {
		start(&b, rnd(2u) != 0u, rnd(2u) != 0u, 1u + rnd(8u));
		waiting = false;
		for (i = 0u; i < 500u; i++) {
			switch (rnd(12u)) {
			case 0u:
				b.plugged = !b.plugged;
				break;
			case 1u:
				b.mute = rnd(4u) == 0u;
				break;
			case 2u:
				b.refuse = rnd(3u) == 0u ? rnd(256u) : 0u;
				b.code = rnd(2u) != 0u ? DTV_KMS_EINVAL : DTV_KMS_EIO;
				if (rnd(4u) == 0u) {
					b.code = rnd(8u) != 0u ? DTV_KMS_ENXIO : DTV_KMS_ENOTSUP;
				}
				break;
			case 3u:
				dtv_screen_power(&b.s, rnd(3u) != 0u);
				break;
			case 4u:
			case 5u:
				if (!waiting) {
					asked = 100u + rnd(10u);
					switch (dtv_screen_ask(&b.s, asked)) {
					case DTV_SCREEN_ASK_WAIT:
						waiting = true;
						break;
					case DTV_SCREEN_ASK_DONE:
						b.mode = asked;
						break;
					default:
						break;
					}
				}
				break;
			case 6u:
				if (b.lit != 0u && rnd(4u) == 0u) {
					b.lit = 0u;
					dtv_screen_lost(&b.s);
				}
				break;
			default:
				dtv_screen_reading(&b.s, b.plugged);
				break;
			}
			/* A few steps only, so that the words above fall between two of them. */
			if (rnd(3u) != 0u) {
				(void)step(&b);
			} else {
				(void)run(&b);
				/* At rest, all is as it was said last. */
				CHECK(b.lit == b.s.lit && b.there == b.s.told);
				if (b.s.dead) {
					CHECK(!b.there && b.lit == 0u);
				} else if (b.s.hold) {
					CHECK(b.lit == 0u);
				} else if (b.s.source != DTV_SCREEN_NOTHING && b.s.awake &&
					   !b.s.failed) {
					CHECK(b.there && b.lit != 0u && b.lit == b.s.target);
					CHECK(b.s.known == b.lit);
				}
				if (b.s.settled && !b.s.plugged && !b.s.bench) {
					CHECK(!b.there && b.lit == 0u);
				}
				if (!b.s.awake || b.s.failed) {
					CHECK(b.lit == 0u);
				}
				/* No one waits for ever: until the next reading at most. */
				CHECK(!waiting || b.s.answered || b.s.hold);
				if (waiting && !b.s.answered) {
					poll(&b);
					CHECK(b.s.answered);
				}
				CHECK(!dtv_screen_keeps(&b.s) || b.s.hold); /* nor a frame */
			}
			if (waiting && dtv_screen_answer(&b.s, &granted)) {
				waiting = false;
				if (granted) {
					b.mode = asked;
				}
			}
		}
	}
}

/* ---- The arithmetic ------------------------------------------------------------------------------- */

static bool fits(uint64_t sw, uint64_t sh, uint32_t rw, uint32_t rh, uint32_t w, uint32_t h,
		 uint32_t scan_w, uint32_t scan_h, uint32_t copy_w, uint32_t copy_h)
{
	struct dtv_screen_picture p = {0u, 0u, 0u, 0u};

	return dtv_screen_fit(&p, sw, sh, rw, rh, w, h) && p.scan_w == scan_w &&
	       p.scan_h == scan_h && p.copy_w == copy_w && p.copy_h == copy_h;
}

static void test_fit(void)
{
	struct dtv_screen_picture p;

	/* The signal's own size. */
	CHECK(fits(1920, 1080, 1920, 1080, 1920, 1080, 1920, 1080, 1920, 1080));
	CHECK(fits(1920, 1080, 0, 0, 1920, 1080, 1920, 1080, 1920, 1080));
	/* A size that macOS scales, with bars or without. */
	CHECK(fits(1600, 900, 1920, 1080, 1920, 1080, 1600, 900, 1600, 900));
	CHECK(fits(1024, 768, 1440, 1080, 1920, 1080, 1024, 768, 1024, 768));
	CHECK(fits(1920, 800, 1920, 800, 1920, 1080, 1920, 800, 1920, 800));
	CHECK(fits(1366, 768, 1919, 1079, 1920, 1080, 1366, 768, 1366, 768));
	CHECK(fits(1600, 667, 1919, 800, 1920, 1080, 1600, 667, 1600, 667));
	CHECK(fits(768, 768, 1079, 1079, 1920, 1080, 768, 768, 768, 768));
	/* The corner of a surface, and a late frame of a smaller signal: as they are. */
	CHECK(fits(1920, 1080, 1280, 800, 1920, 1080, 1920, 1080, 1280, 800));
	CHECK(fits(1280, 720, 1280, 720, 1920, 1080, 1920, 1080, 1280, 720));
	/* The corner that a smaller signal shows whole. */
	CHECK(fits(1920, 1080, 1280, 800, 1280, 800, 1280, 800, 1280, 800));
	/* Larger: cut. */
	CHECK(fits(3840, 2160, 3840, 2160, 1920, 1080, 1920, 1080, 1920, 1080));
	CHECK(fits(1920, 1200, 1920, 1200, 1920, 1080, 1920, 1080, 1920, 1080));
	/* Too small for a desktop: never a reason to light the signal again. */
	CHECK(fits(320, 200, 1920, 1080, 1920, 1080, 1920, 1080, 320, 200));
	/* Empty. */
	CHECK(!dtv_screen_fit(&p, 0, 1080, 0, 0, 1920, 1080));
	CHECK(!dtv_screen_fit(&p, 1920, 1080, 0, 0, 0, 0));
}

static void test_offer(void)
{
	struct dtv_timings all, some;

	make_list(&all, 8u);
	all.sink.hdmi = true;
	all.sink.width_mm = 600u;
	dtv_screen_offer(&some, &all, 3840u, 2160u);
	CHECK(some.count == 8u && some.sink.hdmi && some.sink.width_mm == 600u);
	dtv_screen_offer(&some, &all, 3200u, 2160u);
	CHECK(some.count == 6u && some.timing[0].id == 103u && some.timing[5].id == 108u);
	dtv_screen_offer(&some, &all, 3840u, 1080u);
	CHECK(some.count == 2u && some.timing[0].id == 107u);
	dtv_screen_offer(&some, &all, 100u, 100u);
	CHECK(some.count == 0u);
	all.count = 1000u; /* never read past the table */
	dtv_screen_offer(&some, &all, 3840u, 2160u);
	CHECK(some.count <= DTV_TIMINGS_MAX);
}

static void test_numbers(void)
{
	/* CTA-861 VIC 16, 1920x1080 at 60 Hz: 148.5 MHz, 2200 x 1125. */
	struct dtv_timing t = {
	    16u, 148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, true, false,
	    60000u};
	uint32_t w[DTV_SCREEN_AV_WORDS];

	dtv_screen_av_words(&t, w);
	CHECK(w[0] == 0u && w[1] == 2200u && w[2] == 1920u && w[3] == 44u && w[4] == 148u);
	CHECK(w[5] == 88u && w[6] == (uint32_t)(67.5 * 65536) && w[7] == 1u && w[8] == 0u);
	CHECK(w[9] == 1125u && w[10] == 1080u && w[11] == 5u && w[12] == 36u && w[13] == 4u);
	CHECK(w[14] == 60u << 16 && w[15] == 1u && w[16] == 0u && w[17] == 148500000u);
	CHECK(w[18] == 0u && w[19] == 0u);
	t.h_positive = false;
	t.millihertz = 59940u;
	dtv_screen_av_words(&t, w);
	CHECK(w[7] == 0u && w[14] == 3928228u); /* 59.94 x 65536 */

	CHECK(dtv_screen_period_us(60000u) == 16667u);
	CHECK(dtv_screen_period_us(59940u) == 16683u);
	CHECK(dtv_screen_period_us(144000u) == 6944u);
	CHECK(dtv_screen_period_us(24000u) == 41667u);
	CHECK(dtv_screen_period_us(0u) == 16667u && dtv_screen_period_us(0xffffffffu) == 16667u);

	CHECK(dtv_screen_dpi(1920u, 600u) == 81u);
	CHECK(dtv_screen_dpi(3840u, 600u) == 162u);
	CHECK(dtv_screen_dpi(1920u, 0u) == 96u);
	CHECK(dtv_screen_dpi(1920u, 5000u) == 96u && dtv_screen_dpi(4096u, 10u) == 96u);
}

int main(void)
{
	test_boot_with_a_monitor();
	test_no_monitor();
	test_unplug_and_blip();
	test_bench();
	test_mute_monitor();
	test_a_mode_is_asked_for();
	test_no_signal_goes();
	test_how_a_start_ends();
	test_what_is_kept();
	test_sleep();
	test_a_signal_dies();
	test_the_end();
	test_walk();
	test_fit();
	test_offer();
	test_numbers();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u;
}
