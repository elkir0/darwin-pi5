/*
 * dtv_screen.c: what the second screen does next.  See dtv_screen.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "dtv_screen.h"
#include "dtv_kms.h"
#include "dtv_modes.h"

void dtv_screen_init(struct dtv_screen *s, bool bench)
{
	__builtin_memset(s, 0, sizeof(*s));
	s->bench = bench;
	s->awake = true;
}

void dtv_screen_reading(struct dtv_screen *s, bool connected)
{
	if (s->agree == 0u || s->reading != connected) {
		s->reading = connected;
		s->agree = 1u;
	} else if (s->agree < DTV_SCREEN_AGREE) {
		s->agree++;
	}
	if (s->agree >= DTV_SCREEN_AGREE) {
		if (!s->settled || s->plugged != connected) {
			s->reads = 0u; /* another monitor, or none: its own tries */
		}
		s->plugged = connected;
		s->settled = true;
	}
	s->hold = false;
}

enum dtv_screen_source dtv_screen_wanted(const struct dtv_screen *s)
{
	if (!s->settled) {
		return DTV_SCREEN_NOTHING;
	}
	if (s->plugged) {
		return DTV_SCREEN_MONITOR;
	}
	return s->bench ? DTV_SCREEN_BENCH : DTV_SCREEN_NOTHING;
}

enum dtv_screen_step dtv_screen_next(const struct dtv_screen *s)
{
	enum dtv_screen_source wanted = dtv_screen_wanted(s);

	if (s->ending) {
		return s->ended ? DTV_SCREEN_WAIT : DTV_SCREEN_END;
	}
	if (s->dead) {
		return s->told ? DTV_SCREEN_GONE : DTV_SCREEN_WAIT;
	}
	if (s->source != DTV_SCREEN_NOTHING && s->source != wanted) {
		return DTV_SCREEN_GONE;
	}
	if (s->source == DTV_SCREEN_NOTHING) {
		return wanted == DTV_SCREEN_NOTHING || s->hold ? DTV_SCREEN_WAIT : DTV_SCREEN_READ;
	}
	if (s->failed) {
		return s->told ? DTV_SCREEN_GONE : DTV_SCREEN_WAIT; /* (and it is dark) */
	}
	if (!s->awake) {
		if (s->lit != 0u) {
			return DTV_SCREEN_DARK;
		}
		/* A monitor that came while the displays sleep: macOS may wake it. */
		return s->told ? DTV_SCREEN_WAIT : DTV_SCREEN_TELL;
	}
	if (s->lit != s->target) {
		return s->hold ? DTV_SCREEN_WAIT : DTV_SCREEN_LIGHT;
	}
	return s->told && s->known == s->lit ? DTV_SCREEN_WAIT : DTV_SCREEN_TELL;
}

static void answer(struct dtv_screen *s, bool granted)
{
	if (s->asking && !s->answered) {
		s->answered = true;
		s->granted = granted;
	}
}

void dtv_screen_done(struct dtv_screen *s, enum dtv_screen_step step)
{
	switch (step) {
	case DTV_SCREEN_END:
		s->ended = true;
		s->lit = 0u;
		answer(s, false);
		break;
	case DTV_SCREEN_GONE:
		s->told = false;
		s->known = 0u;
		s->lit = 0u;
		answer(s, false);
		if (s->source != dtv_screen_wanted(s)) {
			s->source = DTV_SCREEN_NOTHING;
			s->failed = false;
			s->good = 0u;
			s->count = 0u;
		}
		break;
	case DTV_SCREEN_DARK:
		s->lit = 0u;
		break;
	default:
		break;
	}
}

bool dtv_screen_read_done(struct dtv_screen *s, bool ok, const struct dtv_timings *offer,
			  uint32_t first)
{
	uint32_t i;

	if (!ok && ++s->reads < DTV_SCREEN_READS) {
		s->hold = true;
		return false;
	}
	s->source = dtv_screen_wanted(s);
	s->count = 0u;
	s->target = 0u;
	for (i = 0u; i < offer->count && i < DTV_TIMINGS_MAX; i++) {
		s->offer[s->count].id = offer->timing[i].id;
		s->offer[s->count].clock = offer->timing[i].clock;
		s->count++;
		if (offer->timing[i].id == first) {
			s->target = first;
		}
	}
	if (s->target == 0u && s->count != 0u) {
		s->target = s->offer[0].id;
	}
	s->good = 0u;
	s->misses = 0u;
	s->losses = 0u;
	s->failed = s->target == 0u;
	return true;
}

/* The first of the list with a smaller clock than id's, 0: none. */
static uint32_t lesser(const struct dtv_screen *s, uint32_t id)
{
	uint32_t clock = 0u, i;

	for (i = 0u; i < s->count; i++) {
		if (s->offer[i].id == id) {
			clock = s->offer[i].clock;
		}
	}
	for (i = 0u; i < s->count; i++) {
		if (s->offer[i].clock < clock) {
			return s->offer[i].id;
		}
	}
	return 0u;
}

enum dtv_screen_lit dtv_screen_lit_of(int kms_code)
{
	switch (kms_code) {
	case DTV_KMS_OK:
		return DTV_SCREEN_LIT;
	case DTV_KMS_EINVAL:
		return DTV_SCREEN_REFUSED;
	case DTV_KMS_EIO:
		return DTV_SCREEN_FAILED;
	case DTV_KMS_ENXIO:
		return DTV_SCREEN_AWAY;
	default:
		return DTV_SCREEN_NEVER;
	}
}

void dtv_screen_light_done(struct dtv_screen *s, uint32_t id, enum dtv_screen_lit how)
{
	bool wanted = s->asking && !s->answered && s->asked == id;

	if (how == DTV_SCREEN_LIT) {
		s->lit = id;
		s->good = id;
		s->misses = 0u;
		if (wanted) {
			s->known = id;
			answer(s, true);
		}
		return;
	}
	s->lit = 0u;
	if (how == DTV_SCREEN_NEVER) {
		dtv_screen_give_up(s);
		return;
	}
	if (wanted) {
		answer(s, false);
	}
	if (s->target != id) {
		return; /* another one was asked for meanwhile */
	}
	if (how == DTV_SCREEN_AWAY) {
		s->hold = true;
		s->target = s->good != 0u ? s->good : id;
		s->known = 0u; /* as after dtv_screen_lost */
		return;
	}
	/* (A refusal costs nothing, and the clocks only go down: it needs no count.) */
	if (how == DTV_SCREEN_FAILED && ++s->misses >= DTV_SCREEN_MISSES) {
		s->failed = true;
		return;
	}
	if (s->good != 0u && s->good != id) {
		s->target = s->good;
	} else {
		s->target = lesser(s, id);
	}
	s->good = 0u; /* it had its chance */
	s->failed = s->target == 0u;
}

void dtv_screen_give_up(struct dtv_screen *s)
{
	s->dead = true;
	s->lit = 0u; /* (who asked is answered as macOS is told) */
}

bool dtv_screen_keeps(const struct dtv_screen *s)
{
	return !s->ending && !s->dead && !s->failed && s->awake &&
	       s->source != DTV_SCREEN_NOTHING && s->source == dtv_screen_wanted(s) &&
	       s->lit != s->target;
}

void dtv_screen_told(struct dtv_screen *s, uint32_t id)
{
	s->told = true;
	s->known = id;
}

void dtv_screen_lost(struct dtv_screen *s)
{
	s->lit = 0u;
	s->known = 0u; /* told again once it is lit: macOS draws, and the picture was lost */
	s->failed = ++s->losses > DTV_SCREEN_LOSSES;
}

void dtv_screen_power(struct dtv_screen *s, bool on)
{
	if (on == s->awake) {
		return;
	}
	s->awake = on;
	if (!on) {
		/* What was asked for is lit at the wake. */
		if (s->asking && !s->answered) {
			s->known = s->asked;
			answer(s, true);
		}
		return;
	}
	s->misses = 0u;
	s->losses = 0u;
	if (s->failed && s->count != 0u) {
		s->failed = false;
		s->good = 0u;
		s->target = s->offer[0].id;
	}
}

void dtv_screen_end(struct dtv_screen *s)
{
	s->ending = true;
}

enum dtv_screen_ask dtv_screen_ask(struct dtv_screen *s, uint32_t id)
{
	uint32_t i;

	if (s->ending || s->dead || s->failed || !s->told || s->source != dtv_screen_wanted(s)) {
		return DTV_SCREEN_ASK_REFUSED;
	}
	for (i = 0u; i < s->count && s->offer[i].id != id; i++) {
	}
	if (id == 0u || i == s->count) {
		return DTV_SCREEN_ASK_REFUSED;
	}
	if (s->asking) {
		return DTV_SCREEN_ASK_BUSY;
	}
	s->target = id;
	if (!s->awake || s->lit == id) {
		s->known = id;
		return DTV_SCREEN_ASK_DONE;
	}
	s->misses = 0u;
	s->asking = true;
	s->answered = false;
	s->granted = false;
	s->asked = id;
	return DTV_SCREEN_ASK_WAIT;
}

bool dtv_screen_answer(struct dtv_screen *s, bool *granted)
{
	if (!s->asking || !s->answered) {
		return false;
	}
	*granted = s->granted;
	s->asking = false;
	return true;
}

void dtv_screen_ask_over(struct dtv_screen *s)
{
	s->asking = false;
}

void dtv_screen_offer(struct dtv_timings *out, const struct dtv_timings *all, uint32_t width,
		      uint32_t height)
{
	uint32_t i;

	__builtin_memset(out, 0, sizeof(*out));
	out->sink = all->sink;
	for (i = 0u; i < all->count && i < DTV_TIMINGS_MAX; i++) {
		if (all->timing[i].width <= width && all->timing[i].height <= height) {
			out->timing[out->count++] = all->timing[i];
		}
	}
}

bool dtv_screen_fit(struct dtv_screen_picture *out, uint64_t surface_w, uint64_t surface_h,
		    uint32_t rect_w, uint32_t rect_h, uint32_t signal_w, uint32_t signal_h)
{
	uint64_t width = 0u, height = 0u;
	bool whole;

	if (signal_w == 0u || signal_h == 0u) {
		return false;
	}
	dtv_modes_picture(surface_w, surface_h, rect_w, rect_h, &width, &height);
	if (width == 0u || height == 0u) {
		return false;
	}
	/* (one pixel of rounding) */
	whole = rect_w == 0u || rect_h == 0u || rect_w >= signal_w - 1u || rect_h >= signal_h - 1u;
	out->copy_w = width < signal_w ? (uint32_t)width : signal_w;
	out->copy_h = height < signal_h ? (uint32_t)height : signal_h;
	out->scan_w = signal_w;
	out->scan_h = signal_h;
	if (whole && dtv_modes_fits(out->copy_w, out->copy_h, signal_w, signal_h)) {
		out->scan_w = out->copy_w;
		out->scan_h = out->copy_h;
	}
	return true;
}

uint32_t dtv_screen_period_us(uint32_t millihertz)
{
	if (millihertz < 10000u || millihertz > 1000000u) {
		return 16667u;
	}
	return (1000000000u + millihertz / 2u) / millihertz;
}

uint32_t dtv_screen_dpi(uint32_t width, uint32_t width_mm)
{
	uint32_t dpi = 0u;

	if (width_mm != 0u) {
		dpi = (uint32_t)((uint64_t)width * 254u / ((uint64_t)width_mm * 10u));
	}
	return dpi >= 48u && dpi <= 320u ? dpi : 96u;
}

void dtv_screen_av_words(const struct dtv_timing *t, uint32_t words[DTV_SCREEN_AV_WORDS])
{
	const uint32_t rate = (uint32_t)((((uint64_t)t->millihertz << 16) + 500u) / 1000u);
	const uint32_t line = (uint32_t)t->width + t->h_front + t->h_sync + t->h_back;
	const uint32_t frame = (uint32_t)t->height + t->v_front + t->v_sync + t->v_back;

	__builtin_memset(words, 0, DTV_SCREEN_AV_WORDS * sizeof(words[0]));
	words[1] = line;
	words[2] = t->width;
	words[3] = t->h_sync;
	words[4] = t->h_back;
	words[5] = t->h_front;
	words[6] = (uint32_t)((uint64_t)frame * rate / 1000u);
	words[7] = t->h_positive ? 1u : 0u;
	words[9] = frame;
	words[10] = t->height;
	words[11] = t->v_sync;
	words[12] = t->v_back;
	words[13] = t->v_front;
	words[14] = rate;
	words[15] = t->v_positive ? 1u : 0u;
	words[17] = t->clock;
}
