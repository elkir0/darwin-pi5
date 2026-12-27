/*
 * dtv_timings.c: progressive HDMI/DVI timings from an untrusted EDID.
 *
 * See dtv_timings.h for the contract.  Plain C11 with no libc calls, no allocation, no floating
 * point, no global mutable state, no VLA and no recursion.  The EDID comes from an external sink:
 * every block length, offset, checksum and timing component is checked before use.
 *
 * SPDX-License-Identifier: MIT
 */

#include "dtv_timings.h"

#define DTV_TIMINGS_BLOCK_BYTES 128u
#define DTV_TIMINGS_MAX_BLOCKS 8u
#define DTV_TIMINGS_POOL_MAX 64u
#define DTV_TIMINGS_DEDUP_MHZ 300u

/* One row of the static CTA-861 or VESA DMT timing tables. */
struct dtv_timing_row {
	uint32_t id;
	uint32_t clock;
	uint16_t width, h_front, h_sync, h_back;
	uint16_t height, v_front, v_sync, v_back;
	bool h_positive, v_positive;
	uint8_t vic;
	uint16_t nominal_hz;
};

/*
 * CTA-861 progressive timings (non-interlaced, non-pixel-repeated).  VICs 68-78 are all 64:27
 * anamorphic (non-square pixels) and are omitted.  Table IDs are the VIC numbers themselves
 * (1..255), disjoint from DMT IDs (0x1000+) and hashed custom IDs (0x10000+).
 */
static const struct dtv_timing_row kCtaTable[] = {
    {1u, 25175000u, 640u, 16u, 96u, 48u, 480u, 10u, 2u, 33u, false, false, 1u, 60u},
    {2u, 27000000u, 720u, 16u, 62u, 60u, 480u, 9u, 6u, 30u, false, false, 2u, 60u},
    {3u, 27000000u, 720u, 16u, 62u, 60u, 480u, 9u, 6u, 30u, false, false, 3u, 60u},
    {4u, 74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 4u, 60u},
    {16u, 148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, 60u},
    {17u, 27000000u, 720u, 12u, 64u, 68u, 576u, 5u, 5u, 39u, false, false, 17u, 50u},
    {18u, 27000000u, 720u, 12u, 64u, 68u, 576u, 5u, 5u, 39u, false, false, 18u, 50u},
    {19u, 74250000u, 1280u, 440u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 19u, 50u},
    {31u, 148500000u, 1920u, 528u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 31u, 50u},
    {32u, 74250000u, 1920u, 638u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 32u, 24u},
    {33u, 74250000u, 1920u, 528u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 33u, 25u},
    {34u, 74250000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 34u, 30u},
    {60u, 59400000u, 1280u, 1760u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 60u, 24u},
    {61u, 74250000u, 1280u, 2420u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 61u, 25u},
    {62u, 74250000u, 1280u, 1760u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 62u, 30u},
    {63u, 297000000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 63u, 120u},
    {64u, 297000000u, 1920u, 528u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 64u, 100u},
    {90u, 198000000u, 2560u, 248u, 44u, 148u, 1080u, 4u, 5u, 11u, true, true, 90u, 60u},
    {91u, 371250000u, 2560u, 218u, 44u, 148u, 1080u, 4u, 5u, 161u, true, true, 91u, 100u},
    {92u, 495000000u, 2560u, 548u, 44u, 148u, 1080u, 4u, 5u, 161u, true, true, 92u, 120u},
    {93u, 297000000u, 3840u, 1276u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 93u, 24u},
    {94u, 297000000u, 3840u, 1056u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 94u, 25u},
    {95u, 297000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 95u, 30u},
    {96u, 594000000u, 3840u, 1056u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 96u, 50u},
    {97u, 594000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 97u, 60u},
    {98u, 297000000u, 4096u, 1020u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 98u, 24u},
    {99u, 297000000u, 4096u, 968u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 99u, 25u},
    {100u, 297000000u, 4096u, 88u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 100u, 30u},
    {101u, 594000000u, 4096u, 968u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 101u, 50u},
    {102u, 594000000u, 4096u, 88u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 102u, 60u},
};

/*
 * VESA DMT progressive timings for established and standard descriptors.  IDs are 0x1000 + the
 * VESA DMT ID.  Modes identical to CTA-861 (640x480@60 VIC 1, 1280x720@60 VIC 4, 1920x1080@60
 * VIC 16) resolve through kCtaTable so the same signal always carries the same ID.
 */
static const struct dtv_timing_row kDmtTable[] = {
    {0x1006u, 31500000u, 640u, 16u, 64u, 120u, 480u, 1u, 3u, 16u, false, false, 0u, 75u},
    {0x1009u, 40000000u, 800u, 40u, 128u, 88u, 600u, 1u, 4u, 23u, true, true, 0u, 60u},
    {0x100bu, 49500000u, 800u, 16u, 80u, 160u, 600u, 1u, 3u, 21u, true, true, 0u, 75u},
    {0x1010u, 65000000u, 1024u, 24u, 136u, 160u, 768u, 3u, 6u, 29u, false, false, 0u, 60u},
    {0x1012u, 78750000u, 1024u, 16u, 96u, 176u, 768u, 1u, 3u, 28u, true, true, 0u, 75u},
    {0x101cu, 83500000u, 1280u, 72u, 128u, 200u, 800u, 3u, 6u, 22u, false, true, 0u, 60u},
    {0x101bu, 71000000u, 1280u, 48u, 32u, 80u, 800u, 3u, 6u, 14u, true, false, 0u, 60u},
    {0x1020u, 108000000u, 1280u, 96u, 112u, 312u, 960u, 1u, 3u, 36u, true, true, 0u, 60u},
    {0x1023u, 108000000u, 1280u, 48u, 112u, 248u, 1024u, 1u, 3u, 38u, true, true, 0u, 60u},
    {0x1024u, 135000000u, 1280u, 16u, 144u, 248u, 1024u, 1u, 3u, 38u, true, true, 0u, 75u},
    {0x1027u, 85500000u, 1360u, 64u, 112u, 256u, 768u, 3u, 6u, 18u, true, true, 0u, 60u},
    {0x102fu, 106500000u, 1440u, 80u, 152u, 232u, 900u, 3u, 6u, 25u, false, true, 0u, 60u},
    {0x1053u, 108000000u, 1600u, 24u, 80u, 96u, 900u, 1u, 3u, 96u, true, true, 0u, 60u},
    {0x1033u, 162000000u, 1600u, 64u, 192u, 304u, 1200u, 1u, 3u, 46u, true, true, 0u, 60u},
    {0x103au, 146250000u, 1680u, 104u, 176u, 280u, 1050u, 3u, 6u, 30u, false, true, 0u, 60u},
    {0x1044u, 154000000u, 1920u, 48u, 32u, 80u, 1200u, 3u, 6u, 26u, true, false, 0u, 60u},
};

/* Established timing bits in base block bytes 35-36 that map to a supported progressive mode. */
static const struct {
	uint8_t byte;
	uint8_t mask;
	uint32_t table_id;
} kEstablishedMap[] = {
    {35u, 0x20u, 1u},	   /* 640x480@60 (CTA VIC 1 / DMT 0x04) */
    {35u, 0x04u, 0x1006u}, /* 640x480@75 */
    {35u, 0x01u, 0x1009u}, /* 800x600@60 */
    {36u, 0x40u, 0x100bu}, /* 800x600@75 */
    {36u, 0x08u, 0x1010u}, /* 1024x768@60 */
    {36u, 0x02u, 0x1012u}, /* 1024x768@75 */
    {36u, 0x01u, 0x1024u}, /* 1280x1024@75 */
};

/* ---- Small helpers (no libc) ---------------------------------------------------------------- */

static void zero_bytes(void *ptr, size_t n)
{
	uint8_t *p = (uint8_t *)ptr;
	size_t i;

	for (i = 0u; i < n; ++i) {
		p[i] = 0u;
	}
}

static uint16_t rd16_le(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t abs_diff_u32(uint32_t a, uint32_t b)
{
	return (a > b) ? (a - b) : (b - a);
}

static bool checksum_ok(const uint8_t *buf, size_t n)
{
	uint8_t sum = 0u;
	size_t i;

	for (i = 0u; i < n; ++i) {
		sum = (uint8_t)(sum + buf[i]);
	}
	return sum == 0u;
}

static bool base_header_ok(const uint8_t *b)
{
	static const uint8_t kHeader[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};
	uint32_t i;

	for (i = 0u; i < 8u; ++i) {
		if (b[i] != kHeader[i]) {
			return false;
		}
	}
	return true;
}

/* ---- Timing arithmetic, validation and table lookup ----------------------------------------- */

static uint32_t compute_millihertz(uint32_t clock, uint16_t width, uint16_t h_front,
				   uint16_t h_sync, uint16_t h_back, uint16_t height,
				   uint16_t v_front, uint16_t v_sync, uint16_t v_back)
{
	uint64_t h_total = (uint64_t)width + h_front + h_sync + h_back;
	uint64_t v_total = (uint64_t)height + v_front + v_sync + v_back;
	uint64_t total_px = h_total * v_total;

	if (total_px == 0u) {
		return 0u;
	}
	return (uint32_t)(((uint64_t)clock * 1000u + (total_px / 2u)) / total_px);
}

/* FNV-1a 32-bit folded to 16 bits, offset to 0x10000..0x1ffff so it never clashes with tables. */
static uint32_t hash_timing_id(const struct dtv_timing *t)
{
	uint32_t h = 2166136261u;
	uint32_t words[6];
	uint32_t i, b;

	words[0] = t->clock;
	words[1] = ((uint32_t)t->width << 16) | t->height;
	words[2] = ((uint32_t)t->h_front << 16) | t->h_sync;
	words[3] = ((uint32_t)t->h_back << 16) | t->v_front;
	words[4] = ((uint32_t)t->v_sync << 16) | t->v_back;
	words[5] = (t->h_positive ? 1u : 0u) | (t->v_positive ? 2u : 0u);
	for (i = 0u; i < 6u; ++i) {
		for (b = 0u; b < 4u; ++b) {
			h ^= (words[i] >> (b * 8u)) & 0xffu;
			h *= 16777619u;
		}
	}
	return 0x10000u + ((h ^ (h >> 16)) & 0xffffu);
}

static bool row_matches_signal(const struct dtv_timing_row *r, const struct dtv_timing *t)
{
	return r->clock == t->clock && r->width == t->width && r->h_front == t->h_front &&
	       r->h_sync == t->h_sync && r->h_back == t->h_back && r->height == t->height &&
	       r->v_front == t->v_front && r->v_sync == t->v_sync && r->v_back == t->v_back &&
	       r->h_positive == t->h_positive && r->v_positive == t->v_positive;
}

static const struct dtv_timing_row *find_row_by_signal(const struct dtv_timing *t)
{
	size_t i;

	for (i = 0u; i < sizeof(kCtaTable) / sizeof(kCtaTable[0]); ++i) {
		if (row_matches_signal(&kCtaTable[i], t)) {
			return &kCtaTable[i];
		}
	}
	for (i = 0u; i < sizeof(kDmtTable) / sizeof(kDmtTable[0]); ++i) {
		if (row_matches_signal(&kDmtTable[i], t)) {
			return &kDmtTable[i];
		}
	}
	return NULL;
}

static const struct dtv_timing_row *find_cta_by_vic(uint8_t vic)
{
	size_t i;

	for (i = 0u; i < sizeof(kCtaTable) / sizeof(kCtaTable[0]); ++i) {
		if (kCtaTable[i].vic == vic) {
			return &kCtaTable[i];
		}
	}
	return NULL;
}

static const struct dtv_timing_row *find_row_by_id(uint32_t id)
{
	size_t i;

	for (i = 0u; i < sizeof(kCtaTable) / sizeof(kCtaTable[0]); ++i) {
		if (kCtaTable[i].id == id) {
			return &kCtaTable[i];
		}
	}
	for (i = 0u; i < sizeof(kDmtTable) / sizeof(kDmtTable[0]); ++i) {
		if (kDmtTable[i].id == id) {
			return &kDmtTable[i];
		}
	}
	return NULL;
}

static const struct dtv_timing_row *find_standard_row(uint32_t w, uint32_t h, uint32_t hz)
{
	size_t i;

	/* Map modes shared with CTA-861 to the CTA row so they keep the CTA ID and VIC. */
	if (hz == 60u) {
		if (w == 640u && h == 480u) {
			return find_cta_by_vic(1u);
		}
		if (w == 1280u && h == 720u) {
			return find_cta_by_vic(4u);
		}
		if (w == 1920u && h == 1080u) {
			return find_cta_by_vic(16u);
		}
	}
	for (i = 0u; i < sizeof(kDmtTable) / sizeof(kDmtTable[0]); ++i) {
		if (kDmtTable[i].width == w && kDmtTable[i].height == h &&
		    kDmtTable[i].nominal_hz == hz) {
			return &kDmtTable[i];
		}
	}
	return NULL;
}

static void timing_from_row(const struct dtv_timing_row *r, struct dtv_timing *out)
{
	zero_bytes(out, sizeof(*out));
	out->id = r->id;
	out->clock = r->clock;
	out->width = r->width;
	out->h_front = r->h_front;
	out->h_sync = r->h_sync;
	out->h_back = r->h_back;
	out->height = r->height;
	out->v_front = r->v_front;
	out->v_sync = r->v_sync;
	out->v_back = r->v_back;
	out->h_positive = r->h_positive;
	out->v_positive = r->v_positive;
	out->vic = r->vic;
	out->scrambled = r->clock > DTV_TIMING_TMDS_PLAIN;
	out->millihertz = compute_millihertz(r->clock, r->width, r->h_front, r->h_sync, r->h_back,
					     r->height, r->v_front, r->v_sync, r->v_back);
}

static bool timing_in_bounds(const struct dtv_timing *t, const struct dtv_timings_sink *sink,
			     bool check_sink)
{
	if (t->width < DTV_TIMING_WIDTH_MIN || t->width > DTV_TIMING_WIDTH_MAX) {
		return false;
	}
	if (t->height < DTV_TIMING_HEIGHT_MIN || t->height > DTV_TIMING_HEIGHT_MAX) {
		return false;
	}
	if (t->clock < DTV_TIMING_CLOCK_MIN || t->clock > DTV_TIMING_CLOCK_MAX) {
		return false;
	}
	if (t->h_front == 0u || t->h_sync == 0u || t->h_back == 0u || t->v_front == 0u ||
	    t->v_sync == 0u || t->v_back == 0u) {
		return false;
	}
	if (t->millihertz == 0u) {
		return false;
	}
	if (check_sink) {
		if (sink->tmds_max != 0u && t->clock > sink->tmds_max) {
			return false;
		}
		if (t->clock > DTV_TIMING_TMDS_PLAIN && !sink->scdc) {
			return false;
		}
	}
	return true;
}

static bool is_vga_640x480_60(const struct dtv_timing *t)
{
	return t->width == 640u && t->height == 480u &&
	       abs_diff_u32(t->millihertz, 60000u) <= DTV_TIMINGS_DEDUP_MHZ;
}

/* ---- Candidate pool, ordering and deduplication --------------------------------------------- */

struct dtv_cand {
	struct dtv_timing timing;
	bool detailed;
	uint8_t pref_rank; /* 3: first base DTD (EDID>=1.3), 2: first DTD, 1: first native VIC */
};

struct dtv_pool {
	struct dtv_cand items[DTV_TIMINGS_POOL_MAX];
	uint32_t count;
	bool have_base_pref;
	bool have_dtd_pref;
	bool have_vic_pref;
};

static bool timing_before(const struct dtv_timing *a, const struct dtv_timing *b)
{
	uint64_t area_a = (uint64_t)a->width * (uint64_t)a->height;
	uint64_t area_b = (uint64_t)b->width * (uint64_t)b->height;

	if (a->preferred != b->preferred) {
		return a->preferred;
	}
	if (area_a != area_b) {
		return area_a > area_b;
	}
	if (a->millihertz != b->millihertz) {
		return a->millihertz > b->millihertz;
	}
	if (a->width != b->width) {
		return a->width > b->width;
	}
	if (a->clock != b->clock) {
		return a->clock > b->clock;
	}
	return a->id < b->id;
}

/*
 * Add a validated candidate into the pool, deduplicating against existing entries of the same
 * dimensions within 0.3 Hz: detailed timings displace non-detailed ones, otherwise the first
 * entry stays.  Preference ranks are tracked separately so the single winner is chosen after
 * all blocks are read.
 */
static void pool_add(struct dtv_pool *pool, const struct dtv_timing *t, bool detailed,
		     uint8_t pref_rank)
{
	uint32_t i;

	for (i = 0u; i < pool->count; ++i) {
		struct dtv_cand *e = &pool->items[i];

		if (e->timing.width == t->width && e->timing.height == t->height &&
		    abs_diff_u32(e->timing.millihertz, t->millihertz) <= DTV_TIMINGS_DEDUP_MHZ) {
			if (detailed && !e->detailed) {
				uint32_t k;

				/* If another detailed entry already covers t, merge into it. */
				for (k = 0u; k < pool->count; ++k) {
					if (k != i && pool->items[k].detailed &&
					    pool->items[k].timing.width == t->width &&
					    pool->items[k].timing.height == t->height &&
					    abs_diff_u32(pool->items[k].timing.millihertz,
							 t->millihertz) <= DTV_TIMINGS_DEDUP_MHZ) {
						if (pref_rank > pool->items[k].pref_rank) {
							pool->items[k].pref_rank = pref_rank;
						}
						return;
					}
				}
				e->timing = *t;
				e->detailed = true;
				/* Drop any other non-detailed entry now within 0.3 Hz of t. */
				for (k = 0u; k < pool->count;) {
					if (k != i && !pool->items[k].detailed &&
					    pool->items[k].timing.width == t->width &&
					    pool->items[k].timing.height == t->height &&
					    abs_diff_u32(pool->items[k].timing.millihertz,
							 t->millihertz) <= DTV_TIMINGS_DEDUP_MHZ) {
						if (pool->items[k].pref_rank > e->pref_rank) {
							e->pref_rank = pool->items[k].pref_rank;
						}
						pool->items[k] = pool->items[--pool->count];
						if (i == pool->count) {
							i = k;
							e = &pool->items[i];
						}
						continue;
					}
					++k;
				}
			}
			if (pref_rank > e->pref_rank) {
				e->pref_rank = pref_rank;
			}
			return;
		}
	}
	if (pool->count < DTV_TIMINGS_POOL_MAX) {
		struct dtv_cand *e = &pool->items[pool->count++];

		e->timing = *t;
		e->detailed = detailed;
		e->pref_rank = pref_rank;
		return;
	}
	/* Pool is full: replace the lowest-ranked non-preferred entry if the new one beats it. */
	{
		uint32_t worst = DTV_TIMINGS_POOL_MAX;

		for (i = 0u; i < pool->count; ++i) {
			if (pool->items[i].pref_rank != 0u) {
				continue;
			}
			if (worst == DTV_TIMINGS_POOL_MAX ||
			    timing_before(&pool->items[worst].timing, &pool->items[i].timing)) {
				worst = i;
			}
		}
		if (worst < DTV_TIMINGS_POOL_MAX &&
		    (pref_rank != 0u || timing_before(t, &pool->items[worst].timing))) {
			pool->items[worst].timing = *t;
			pool->items[worst].detailed = detailed;
			pool->items[worst].pref_rank = pref_rank;
		}
	}
}

static void add_detailed(struct dtv_pool *pool, const struct dtv_timings_sink *sink,
			 const struct dtv_timing *raw, bool from_base, bool edid_13_plus)
{
	struct dtv_timing t = *raw;
	const struct dtv_timing_row *match;
	uint8_t rank = 0u;

	if (!timing_in_bounds(&t, sink, true)) {
		return;
	}
	match = find_row_by_signal(&t);
	if (match != NULL) {
		t.id = match->id;
		t.vic = match->vic;
	} else {
		t.id = hash_timing_id(&t);
		t.vic = 0u;
	}
	t.scrambled = t.clock > DTV_TIMING_TMDS_PLAIN;
	t.preferred = false;

	if (from_base && edid_13_plus && !pool->have_base_pref) {
		pool->have_base_pref = true;
		pool->have_dtd_pref = true;
		rank = 3u;
	} else if (!pool->have_dtd_pref) {
		pool->have_dtd_pref = true;
		rank = 2u;
	}
	pool_add(pool, &t, true, rank);
}

static void add_row(struct dtv_pool *pool, const struct dtv_timings_sink *sink,
		    const struct dtv_timing_row *row, bool native_vic)
{
	struct dtv_timing t;
	uint8_t rank = 0u;

	if (row == NULL) {
		return;
	}
	timing_from_row(row, &t);
	if (!timing_in_bounds(&t, sink, true)) {
		return;
	}
	if (native_vic && !pool->have_vic_pref) {
		pool->have_vic_pref = true;
		rank = 1u;
	}
	pool_add(pool, &t, false, rank);
}

/* ---- Descriptor parsers --------------------------------------------------------------------- */

/* Decode one 18-byte EDID detailed timing descriptor.  False for monitor descriptors or invalid. */
static bool decode_edid_dtd(const uint8_t *d, struct dtv_timing *out)
{
	uint32_t pclk_10khz = rd16_le(d);
	uint32_t h_active, h_blank, h_front, h_sync, h_back;
	uint32_t v_active, v_blank, v_front, v_sync, v_back;
	uint8_t flags = d[17];

	if (pclk_10khz == 0u) {
		return false;
	}
	/* Refuse interlaced, stereo (bits 6:5 != 0), non-separate digital sync, and borders. */
	if ((flags & 0x80u) != 0u || (flags & 0x60u) != 0u || (flags & 0x18u) != 0x18u) {
		return false;
	}
	if (d[15] != 0u || d[16] != 0u) {
		return false;
	}

	h_active = (uint32_t)d[2] | (((uint32_t)d[4] & 0xf0u) << 4);
	h_blank = (uint32_t)d[3] | (((uint32_t)d[4] & 0x0fu) << 8);
	v_active = (uint32_t)d[5] | (((uint32_t)d[7] & 0xf0u) << 4);
	v_blank = (uint32_t)d[6] | (((uint32_t)d[7] & 0x0fu) << 8);
	h_front = (uint32_t)d[8] | (((uint32_t)d[11] & 0xc0u) << 2);
	h_sync = (uint32_t)d[9] | (((uint32_t)d[11] & 0x30u) << 4);
	v_front = ((uint32_t)d[10] >> 4) | (((uint32_t)d[11] & 0x0cu) << 2);
	v_sync = ((uint32_t)d[10] & 0x0fu) | (((uint32_t)d[11] & 0x03u) << 4);

	if (h_front + h_sync >= h_blank || v_front + v_sync >= v_blank) {
		return false;
	}
	h_back = h_blank - h_front - h_sync;
	v_back = v_blank - v_front - v_sync;

	zero_bytes(out, sizeof(*out));
	out->clock = pclk_10khz * 10000u;
	out->width = (uint16_t)h_active;
	out->h_front = (uint16_t)h_front;
	out->h_sync = (uint16_t)h_sync;
	out->h_back = (uint16_t)h_back;
	out->height = (uint16_t)v_active;
	out->v_front = (uint16_t)v_front;
	out->v_sync = (uint16_t)v_sync;
	out->v_back = (uint16_t)v_back;
	out->h_positive = (flags & 0x02u) != 0u;
	out->v_positive = (flags & 0x04u) != 0u;
	out->millihertz = compute_millihertz(out->clock, out->width, out->h_front, out->h_sync,
					     out->h_back, out->height, out->v_front, out->v_sync,
					     out->v_back);
	return true;
}

/* Decode one 20-byte DisplayID Type I (10 kHz) or Type VII (1 kHz) detailed timing descriptor. */
static bool decode_displayid_timing(const uint8_t *p, uint32_t clk_unit_hz, struct dtv_timing *out)
{
	uint64_t pclk_raw =
	    (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16);
	uint64_t clock_hz = (pclk_raw + 1u) * (uint64_t)clk_unit_hz;
	uint8_t flags = p[3];
	uint32_t h_active, h_blank, h_front, h_sync, h_back;
	uint32_t v_active, v_blank, v_front, v_sync, v_back;

	/* Refuse interlaced (bit 4) and stereo (bits 6:5 != 0). */
	if ((flags & 0x10u) != 0u || (flags & 0x60u) != 0u) {
		return false;
	}
	if (clock_hz < DTV_TIMING_CLOCK_MIN || clock_hz > DTV_TIMING_CLOCK_MAX) {
		return false;
	}

	h_active = (uint32_t)rd16_le(p + 4) + 1u;
	h_blank = (uint32_t)rd16_le(p + 6) + 1u;
	h_front = ((uint32_t)rd16_le(p + 8) & 0x7fffu) + 1u;
	h_sync = (uint32_t)rd16_le(p + 10) + 1u;
	v_active = (uint32_t)rd16_le(p + 12) + 1u;
	v_blank = (uint32_t)rd16_le(p + 14) + 1u;
	v_front = ((uint32_t)rd16_le(p + 16) & 0x7fffu) + 1u;
	v_sync = (uint32_t)rd16_le(p + 18) + 1u;

	if (h_front + h_sync >= h_blank || v_front + v_sync >= v_blank) {
		return false;
	}
	h_back = h_blank - h_front - h_sync;
	v_back = v_blank - v_front - v_sync;
	if (h_active > 0xffffu || h_front > 0xffffu || h_sync > 0xffffu || h_back > 0xffffu ||
	    v_active > 0xffffu || v_front > 0xffffu || v_sync > 0xffffu || v_back > 0xffffu) {
		return false;
	}

	zero_bytes(out, sizeof(*out));
	out->clock = (uint32_t)clock_hz;
	out->width = (uint16_t)h_active;
	out->h_front = (uint16_t)h_front;
	out->h_sync = (uint16_t)h_sync;
	out->h_back = (uint16_t)h_back;
	out->height = (uint16_t)v_active;
	out->v_front = (uint16_t)v_front;
	out->v_sync = (uint16_t)v_sync;
	out->v_back = (uint16_t)v_back;
	out->h_positive = (p[9] & 0x80u) != 0u;
	out->v_positive = (p[17] & 0x80u) != 0u;
	out->millihertz = compute_millihertz(out->clock, out->width, out->h_front, out->h_sync,
					     out->h_back, out->height, out->v_front, out->v_sync,
					     out->v_back);
	return true;
}

/* ---- Extension parsers ---------------------------------------------------------------------- */

/* Pass 1 on a verified CTA-861 extension: read HDMI 1.4 and HDMI Forum vendor capabilities. */
static void scan_cta_sink(const uint8_t *blk, struct dtv_timings_sink *sink)
{
	uint32_t dtd_off = blk[2];
	uint32_t pos = 4u;

	if (blk[0] != 0x02u || blk[1] != 3u || dtd_off < 4u || dtd_off > 127u) {
		return;
	}
	while (pos < dtd_off) {
		uint8_t hdr = blk[pos++];
		uint32_t tag = (hdr >> 5) & 7u;
		uint32_t len = hdr & 0x1fu;
		const uint8_t *p;

		if (len > dtd_off - pos) {
			break;
		}
		p = blk + pos;
		if (tag == 3u) {
			if (len >= 5u && p[0] == 0x03u && p[1] == 0x0cu && p[2] == 0x00u) {
				/* HDMI 1.4 VSDB (OUI 00-0C-03): byte 7 is max TMDS in 5 MHz. */
				sink->hdmi = true;
				if (len >= 7u && p[6] != 0u) {
					uint32_t hz = (uint32_t)p[6] * 5000000u;

					if (hz > sink->tmds_max) {
						sink->tmds_max = hz;
					}
				}
			} else if (len >= 7u && p[0] == 0xd8u && p[1] == 0x5du && p[2] == 0xc4u &&
				   p[3] == 1u) {
				/* HDMI Forum VSDB (OUI C4-5D-D8, v1): max TMDS char rate & SCDC. */
				sink->hdmi = true;
				if (p[4] != 0u) {
					uint32_t hz = (uint32_t)p[4] * 5000000u;

					if (hz > sink->tmds_max) {
						sink->tmds_max = hz;
					}
				}
				if ((p[5] & 0x80u) != 0u) {
					sink->scdc = true;
				}
			}
		}
		pos += len;
	}
}

/* Pass 2 on a verified CTA-861 extension: VDB VICs (excluding 4:2:0-only tag 7/0x0e) and DTDs. */
static void parse_cta_timings(const uint8_t *blk, const struct dtv_timings_sink *sink,
			      struct dtv_pool *pool, bool edid_13_plus)
{
	uint32_t dtd_off = blk[2];
	uint32_t pos, off;

	if (blk[0] != 0x02u || dtd_off < 4u || dtd_off > 127u) {
		return;
	}
	if (blk[1] == 3u) {
		pos = 4u;
		while (pos < dtd_off) {
			uint8_t hdr = blk[pos++];
			uint32_t tag = (hdr >> 5) & 7u;
			uint32_t len = hdr & 0x1fu;
			uint32_t i;

			if (len > dtd_off - pos) {
				break;
			}
			/* Tag 2: Video Data Block.  Tag 7 / ext 0x0e (4:2:0-only) is skipped. */
			if (tag == 2u) {
				for (i = 0u; i < len; ++i) {
					uint8_t svd = blk[pos + i];
					uint8_t vic;
					bool native = false;

					/* CTA-861: native bit rides only on SVDs 129..192. */
					if (svd >= 129u && svd <= 192u) {
						vic = (uint8_t)(svd & 0x7fu);
						native = true;
					} else {
						vic = svd;
					}
					if (vic == 0u) {
						continue;
					}
					add_row(pool, sink, find_cta_by_vic(vic), native);
				}
			}
			pos += len;
		}
	}
	if (blk[1] >= 1u) {
		for (off = dtd_off; off + 18u <= 127u; off += 18u) {
			struct dtv_timing t;

			if (decode_edid_dtd(blk + off, &t)) {
				add_detailed(pool, sink, &t, false, edid_13_plus);
			}
		}
	}
}

/*
 * Parse a verified DisplayID extension block (EDID tag 0x70).  The DisplayID section inside it
 * carries its own length (byte 2, at most 121) and its own 8-bit checksum over bytes 1..5+len.
 */
static void parse_displayid_timings(const uint8_t *blk, const struct dtv_timings_sink *sink,
				    struct dtv_pool *pool, bool edid_13_plus)
{
	uint8_t ver_major;
	uint32_t payload_len, end, at, timing_tag, clk_unit_hz;

	if (blk[0] != 0x70u) {
		return;
	}
	payload_len = blk[2];
	if (payload_len > 121u) {
		return;
	}
	if (!checksum_ok(blk + 1, (size_t)payload_len + 5u)) {
		return;
	}
	ver_major = blk[1] & 0xf0u;
	if (ver_major == 0x10u) {
		timing_tag = 0x03u; /* DisplayID 1.x Type I: 10 kHz pixel clock units */
		clk_unit_hz = 10000u;
	} else if (ver_major == 0x20u) {
		timing_tag = 0x22u; /* DisplayID 2.x Type VII: 1 kHz pixel clock units */
		clk_unit_hz = 1000u;
	} else {
		return;
	}

	end = 5u + payload_len;
	at = 5u;
	while (at + 3u <= end) {
		uint32_t tag = blk[at];
		uint32_t len = blk[at + 2u];
		const uint8_t *data = blk + at + 3u;
		uint32_t i;

		if (tag == 0u && len == 0u) {
			break;
		}
		if (len > end - (at + 3u)) {
			break;
		}
		if (tag == timing_tag) {
			for (i = 0u; i + 20u <= len; i += 20u) {
				struct dtv_timing t;

				if (decode_displayid_timing(data + i, clk_unit_hz, &t)) {
					add_detailed(pool, sink, &t, false, edid_13_plus);
				}
			}
		}
		at += 3u + len;
	}
}

/* ---- Finalization helpers ------------------------------------------------------------------- */

static void fill_fallback(struct dtv_timings *out)
{
	static const uint8_t kFallbackVics[3] = {16u, 4u, 1u};
	uint32_t i;

	zero_bytes(out, sizeof(*out));
	for (i = 0u; i < 3u; ++i) {
		timing_from_row(find_cta_by_vic(kFallbackVics[i]), &out->timing[i]);
	}
	out->count = 3u;
}

static bool id_used_before(const struct dtv_timings *out, uint32_t idx, uint32_t id)
{
	uint32_t j;

	for (j = 0u; j < idx; ++j) {
		if (out->timing[j].id == id) {
			return true;
		}
	}
	return false;
}

static bool id_used_other(const struct dtv_timings *out, uint32_t idx, uint32_t id)
{
	uint32_t j;

	for (j = 0u; j < out->count; ++j) {
		if (j != idx && out->timing[j].id == id) {
			return true;
		}
	}
	return false;
}

/* ---- Public API ----------------------------------------------------------------------------- */

bool dtv_timings_read(const uint8_t *edid, size_t bytes, struct dtv_timings *out)
{
	struct dtv_pool pool;
	bool ext_ok[DTV_TIMINGS_MAX_BLOCKS];
	uint32_t buf_blocks, ext_count, blocks, i;
	bool edid_13_plus;

	if (out == NULL) {
		return false;
	}
	if (edid == NULL || bytes < DTV_TIMINGS_BLOCK_BYTES || !base_header_ok(edid) ||
	    !checksum_ok(edid, DTV_TIMINGS_BLOCK_BYTES)) {
		fill_fallback(out);
		return false;
	}

	zero_bytes(out, sizeof(*out));
	zero_bytes(&pool, sizeof(pool));
	zero_bytes(ext_ok, sizeof(ext_ok));

	/* Physical panel size from base block bytes 21-22 (cm -> mm; one zero means aspect). */
	if (edid[21] != 0u && edid[22] != 0u) {
		out->sink.width_mm = (uint16_t)((uint32_t)edid[21] * 10u);
		out->sink.height_mm = (uint16_t)((uint32_t)edid[22] * 10u);
	}
	edid_13_plus = (edid[18] == 1u && edid[19] >= 3u) || edid[18] > 1u;

	buf_blocks = (uint32_t)(bytes / DTV_TIMINGS_BLOCK_BYTES);
	if (buf_blocks > DTV_TIMINGS_MAX_BLOCKS) {
		buf_blocks = DTV_TIMINGS_MAX_BLOCKS;
	}
	ext_count = edid[126];
	/* HF-EEODB (CTA extended tag 0x78) at start of block 1 can override extension count. */
	if (ext_count >= 1u && buf_blocks >= 2u) {
		const uint8_t *b1 = edid + DTV_TIMINGS_BLOCK_BYTES;

		if (checksum_ok(b1, DTV_TIMINGS_BLOCK_BYTES) && b1[0] == 0x02u && b1[1] == 3u &&
		    b1[2] >= 7u && (b1[4] >> 5) == 7u && (b1[4] & 0x1fu) >= 2u && b1[5] == 0x78u &&
		    b1[6] != 0u) {
			ext_count = b1[6];
		}
	}
	blocks = (1u + ext_count < buf_blocks) ? (1u + ext_count) : buf_blocks;
	if (blocks > DTV_TIMINGS_MAX_BLOCKS) {
		blocks = DTV_TIMINGS_MAX_BLOCKS;
	}

	/* Pass 1: verify extension checksums and collect HDMI/SCDC/TMDS sink limits first. */
	for (i = 1u; i < blocks; ++i) {
		const uint8_t *blk = edid + (size_t)i * DTV_TIMINGS_BLOCK_BYTES;

		ext_ok[i] = checksum_ok(blk, DTV_TIMINGS_BLOCK_BYTES);
		if (ext_ok[i]) {
			scan_cta_sink(blk, &out->sink);
		}
	}

	/* Pass 2a: base block's four 18-byte descriptor slots. */
	for (i = 0u; i < 4u; ++i) {
		struct dtv_timing t;

		if (decode_edid_dtd(edid + 54u + i * 18u, &t)) {
			add_detailed(&pool, &out->sink, &t, true, edid_13_plus);
		}
	}

	/* Pass 2b: verified extension blocks (CTA-861 and DisplayID). */
	for (i = 1u; i < blocks; ++i) {
		const uint8_t *blk = edid + (size_t)i * DTV_TIMINGS_BLOCK_BYTES;

		if (!ext_ok[i]) {
			continue;
		}
		if (blk[0] == 0x02u) {
			parse_cta_timings(blk, &out->sink, &pool, edid_13_plus);
		} else if (blk[0] == 0x70u) {
			parse_displayid_timings(blk, &out->sink, &pool, edid_13_plus);
		}
	}

	/* Pass 2c: base block established timings (bytes 35-36). */
	for (i = 0u; i < sizeof(kEstablishedMap) / sizeof(kEstablishedMap[0]); ++i) {
		if ((edid[kEstablishedMap[i].byte] & kEstablishedMap[i].mask) != 0u) {
			add_row(&pool, &out->sink, find_row_by_id(kEstablishedMap[i].table_id),
				false);
		}
	}

	/* Pass 2d: base block standard timings (bytes 38-53, eight 2-byte pairs). */
	for (i = 0u; i < 8u; ++i) {
		uint8_t b0 = edid[38u + i * 2u];
		uint8_t b1 = edid[39u + i * 2u];
		uint32_t w, h, hz, aspect;

		if ((b0 == 0x01u && b1 == 0x01u) || (b0 == 0x00u && b1 == 0x00u)) {
			continue;
		}
		w = ((uint32_t)b0 + 31u) * 8u;
		aspect = (b1 >> 6) & 3u;
		switch (aspect) {
		case 0u:
			h = edid_13_plus ? ((w * 10u) / 16u) : w;
			break;
		case 1u:
			h = (w * 3u) / 4u;
			break;
		case 2u:
			h = (w * 4u) / 5u;
			break;
		default:
			/* 1360 * 9 / 16 truncates to 765; EDID encodes 1360x768 as 16:9. */
			h = (w == 1360u) ? 768u : ((w * 9u) / 16u);
			break;
		}
		hz = (uint32_t)(b1 & 0x3fu) + 60u;
		add_row(&pool, &out->sink, find_standard_row(w, h, hz), false);
	}

	/* Promote the single winning preferred candidate (highest rank > 0). */
	{
		uint8_t best_rank = 0u;
		uint32_t best_idx = DTV_TIMINGS_POOL_MAX;

		for (i = 0u; i < pool.count; ++i) {
			if (pool.items[i].pref_rank > best_rank) {
				best_rank = pool.items[i].pref_rank;
				best_idx = i;
			}
		}
		if (best_idx < pool.count) {
			pool.items[best_idx].timing.preferred = true;
		}
	}

	/* 640x480 at 60 Hz is guaranteed on every sink: add CTA VIC 1 if absent. */
	{
		bool have_vga = false;

		for (i = 0u; i < pool.count; ++i) {
			if (is_vga_640x480_60(&pool.items[i].timing)) {
				have_vga = true;
				break;
			}
		}
		if (!have_vga) {
			struct dtv_timing vga;

			timing_from_row(find_cta_by_vic(1u), &vga);
			pool_add(&pool, &vga, false, 0u);
		}
	}

	/* Insertion sort: preferred first, then area descending, then rate descending. */
	for (i = 1u; i < pool.count; ++i) {
		struct dtv_cand key = pool.items[i];
		uint32_t j = i;

		while (j > 0u && timing_before(&key.timing, &pool.items[j - 1u].timing)) {
			pool.items[j] = pool.items[j - 1u];
			--j;
		}
		pool.items[j] = key;
	}

	out->count = (pool.count < DTV_TIMINGS_MAX) ? pool.count : DTV_TIMINGS_MAX;
	for (i = 0u; i < out->count; ++i) {
		out->timing[i] = pool.items[i].timing;
	}

	/* Guarantee 640x480@60 is in the final list (even when > 32 modes or pool was full). */
	{
		bool kept_vga = false;

		for (i = 0u; i < out->count; ++i) {
			if (is_vga_640x480_60(&out->timing[i])) {
				kept_vga = true;
				break;
			}
		}
		if (!kept_vga) {
			struct dtv_timing vga;
			bool found_in_pool = false;
			uint32_t j;

			for (i = DTV_TIMINGS_MAX; i < pool.count; ++i) {
				if (is_vga_640x480_60(&pool.items[i].timing)) {
					vga = pool.items[i].timing;
					found_in_pool = true;
					break;
				}
			}
			if (!found_in_pool) {
				timing_from_row(find_cta_by_vic(1u), &vga);
			}
			if (out->count < DTV_TIMINGS_MAX) {
				j = out->count++;
			} else {
				j = DTV_TIMINGS_MAX - 1u;
			}
			out->timing[j] = vga;
			/* Re-establish sorted order if a slower 640x480 mode preceded it. */
			while (j > 0u && timing_before(&out->timing[j], &out->timing[j - 1u])) {
				struct dtv_timing tmp = out->timing[j - 1u];

				out->timing[j - 1u] = out->timing[j];
				out->timing[j] = tmp;
				--j;
			}
		}
	}

	/* Resolve any hash ID collision deterministically without disturbing canonical IDs. */
	for (i = 0u; i < out->count; ++i) {
		if (out->timing[i].id == 0u || id_used_before(out, i, out->timing[i].id)) {
			uint32_t cand = out->timing[i].id;

			if (cand < 0x10000u) {
				cand = 0x10000u;
			}
			while (cand == 0u || id_used_other(out, i, cand)) {
				cand = (cand == 0xffffffffu) ? 0x10000u : (cand + 1u);
			}
			out->timing[i].id = cand;
		}
	}

	return true;
}

const struct dtv_timing *dtv_timings_find(const struct dtv_timings *list, uint32_t id)
{
	uint32_t n, i;

	if (list == NULL || id == 0u) {
		return NULL;
	}
	n = (list->count < DTV_TIMINGS_MAX) ? list->count : DTV_TIMINGS_MAX;
	for (i = 0u; i < n; ++i) {
		if (list->timing[i].id == id) {
			return &list->timing[i];
		}
	}
	return NULL;
}

const struct dtv_timing *dtv_timings_best(const struct dtv_timings *list, uint32_t max_clock,
					  uint32_t max_bytes)
{
	uint32_t n, i;

	if (list == NULL) {
		return NULL;
	}
	n = (list->count < DTV_TIMINGS_MAX) ? list->count : DTV_TIMINGS_MAX;
	for (i = 0u; i < n; ++i) {
		const struct dtv_timing *t = &list->timing[i];
		uint64_t picture_bytes = (uint64_t)t->width * (uint64_t)t->height * 4u;

		if (t->clock <= max_clock && picture_bytes <= (uint64_t)max_bytes) {
			return t;
		}
	}
	return NULL;
}
