/*
 * Host test suite for kexts/DtvGraphics/dtv_timings.c.
 *
 * Built and run by tests/test_dtv_timings.py under ASan and UBSan.  Includes dtv_timings.c
 * directly so static timing tables can be verified row by row alongside black-box EDID scenarios
 * and a 200,000-input fuzzer in exact-sized heap buffers.
 *
 * The last line printed is "N checks, F failed".
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_timings.c"

static unsigned int checks;
static unsigned int failures;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                     \
		}                                                                                  \
	} while (0)

/* ---- Small EDID builder --------------------------------------------------------------------- */

struct edid_buf {
	uint8_t data[DTV_TIMINGS_MAX_BLOCKS * DTV_TIMINGS_BLOCK_BYTES];
	size_t blocks;
};

static void wr16_le(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)(v >> 8);
}

static void fix_block_checksum(uint8_t *blk)
{
	uint8_t sum = 0u;
	uint32_t i;

	for (i = 0u; i < 127u; ++i) {
		sum = (uint8_t)(sum + blk[i]);
	}
	blk[127] = (uint8_t)(0u - sum);
}

static void fix_displayid_checksum(uint8_t *blk)
{
	uint32_t payload_len = blk[2];
	uint8_t sum = 0u;
	uint32_t i;

	for (i = 1u; i < 5u + payload_len; ++i) {
		sum = (uint8_t)(sum + blk[i]);
	}
	blk[5u + payload_len] = (uint8_t)(0u - sum);
}

static void edid_init_base(struct edid_buf *e, uint8_t ver, uint8_t rev, uint8_t w_cm, uint8_t h_cm)
{
	static const uint8_t kHdr[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};
	uint32_t i;

	memset(e, 0, sizeof(*e));
	e->blocks = 1u;
	memcpy(e->data, kHdr, 8u);
	e->data[18] = ver;
	e->data[19] = rev;
	e->data[21] = w_cm;
	e->data[22] = h_cm;
	e->data[24] = 0x02u; /* preferred timing mode in descriptor 1 */
	for (i = 0u; i < 8u; ++i) {
		e->data[38u + i * 2u] = 0x01u;
		e->data[39u + i * 2u] = 0x01u;
	}
}

static void put_standard_timing(uint8_t *base, uint32_t slot, uint16_t width, uint8_t aspect,
				uint8_t hz)
{
	base[38u + slot * 2u] = (uint8_t)((width / 8u) - 31u);
	base[39u + slot * 2u] = (uint8_t)(((aspect & 3u) << 6) | ((hz - 60u) & 0x3fu));
}

static void put_dtd(uint8_t *d, uint32_t clock_hz, uint16_t w, uint16_t h_fp, uint16_t h_sw,
		    uint16_t h_bp, uint16_t h, uint16_t v_fp, uint16_t v_sw, uint16_t v_bp,
		    bool h_pos, bool v_pos, uint8_t extra_flags)
{
	uint16_t h_blank = (uint16_t)(h_fp + h_sw + h_bp);
	uint16_t v_blank = (uint16_t)(v_fp + v_sw + v_bp);
	uint16_t pclk_10khz = (uint16_t)(clock_hz / 10000u);

	memset(d, 0, 18u);
	wr16_le(d, pclk_10khz);
	d[2] = (uint8_t)(w & 0xffu);
	d[3] = (uint8_t)(h_blank & 0xffu);
	d[4] = (uint8_t)(((w >> 8) << 4) | ((h_blank >> 8) & 0x0fu));
	d[5] = (uint8_t)(h & 0xffu);
	d[6] = (uint8_t)(v_blank & 0xffu);
	d[7] = (uint8_t)(((h >> 8) << 4) | ((v_blank >> 8) & 0x0fu));
	d[8] = (uint8_t)(h_fp & 0xffu);
	d[9] = (uint8_t)(h_sw & 0xffu);
	d[10] = (uint8_t)(((v_fp & 0x0fu) << 4) | (v_sw & 0x0fu));
	d[11] = (uint8_t)((((h_fp >> 8) & 3u) << 6) | (((h_sw >> 8) & 3u) << 4) |
			  (((v_fp >> 4) & 3u) << 2) | ((v_sw >> 4) & 3u));
	d[17] = (uint8_t)(0x18u | (h_pos ? 0x02u : 0x00u) | (v_pos ? 0x04u : 0x00u) | extra_flags);
}

static void put_displayid_desc(uint8_t *p, uint32_t clock_hz, uint32_t unit_hz, uint16_t w,
			       uint16_t h_fp, uint16_t h_sw, uint16_t h_bp, uint16_t h,
			       uint16_t v_fp, uint16_t v_sw, uint16_t v_bp, bool h_pos, bool v_pos,
			       uint8_t flags)
{
	uint32_t pclk_raw = (clock_hz / unit_hz) - 1u;
	uint16_t h_blank = (uint16_t)(h_fp + h_sw + h_bp);
	uint16_t v_blank = (uint16_t)(v_fp + v_sw + v_bp);

	memset(p, 0, 20u);
	p[0] = (uint8_t)(pclk_raw & 0xffu);
	p[1] = (uint8_t)((pclk_raw >> 8) & 0xffu);
	p[2] = (uint8_t)((pclk_raw >> 16) & 0xffu);
	p[3] = flags;
	wr16_le(p + 4, (uint16_t)(w - 1u));
	wr16_le(p + 6, (uint16_t)(h_blank - 1u));
	wr16_le(p + 8, (uint16_t)((h_fp - 1u) | (h_pos ? 0x8000u : 0u)));
	wr16_le(p + 10, (uint16_t)(h_sw - 1u));
	wr16_le(p + 12, (uint16_t)(h - 1u));
	wr16_le(p + 14, (uint16_t)(v_blank - 1u));
	wr16_le(p + 16, (uint16_t)((v_fp - 1u) | (v_pos ? 0x8000u : 0u)));
	wr16_le(p + 18, (uint16_t)(v_sw - 1u));
}

static uint8_t *edid_add_cta(struct edid_buf *e)
{
	uint8_t *blk = e->data + e->blocks * DTV_TIMINGS_BLOCK_BYTES;

	memset(blk, 0, DTV_TIMINGS_BLOCK_BYTES);
	blk[0] = 0x02u;
	blk[1] = 3u;
	blk[2] = 4u;
	e->blocks++;
	e->data[126] = (uint8_t)(e->blocks - 1u);
	return blk;
}

static void cta_add_block(uint8_t *cta, uint8_t tag, const uint8_t *payload, uint8_t len)
{
	uint8_t pos = cta[2];

	cta[pos] = (uint8_t)(((tag & 7u) << 5) | (len & 0x1fu));
	memcpy(cta + pos + 1u, payload, len);
	cta[2] = (uint8_t)(pos + 1u + len);
}

static void cta_add_hdmi14(uint8_t *cta, uint8_t max_tmds_5mhz)
{
	uint8_t p[7] = {0x03u, 0x0cu, 0x00u, 0x10u, 0x00u, 0x00u, max_tmds_5mhz};

	cta_add_block(cta, 3u, p, (max_tmds_5mhz != 0u) ? 7u : 5u);
}

static void cta_add_hf_vsdb(uint8_t *cta, uint8_t max_tmds_5mhz, bool scdc)
{
	uint8_t p[7] = {0xd8u, 0x5du, 0xc4u, 1u, max_tmds_5mhz, scdc ? 0x80u : 0x00u, 0x00u};

	cta_add_block(cta, 3u, p, 7u);
}

static uint8_t *edid_add_displayid(struct edid_buf *e, uint8_t ver_rev)
{
	uint8_t *blk = e->data + e->blocks * DTV_TIMINGS_BLOCK_BYTES;

	memset(blk, 0, DTV_TIMINGS_BLOCK_BYTES);
	blk[0] = 0x70u;
	blk[1] = ver_rev;
	blk[2] = 0u;
	e->blocks++;
	e->data[126] = (uint8_t)(e->blocks - 1u);
	return blk;
}

static void edid_finalize(struct edid_buf *e)
{
	size_t i;

	for (i = 0u; i < e->blocks; ++i) {
		uint8_t *blk = e->data + i * DTV_TIMINGS_BLOCK_BYTES;

		if (i > 0u && blk[0] == 0x70u) {
			fix_displayid_checksum(blk);
		}
		fix_block_checksum(blk);
	}
}

/* ---- Exact expectation checkers ------------------------------------------------------------- */

struct expect_summary {
	uint16_t width;
	uint16_t height;
	uint32_t millihertz;
	uint8_t vic;
	bool preferred;
	bool scrambled;
};

struct expect_full {
	uint32_t clock;
	uint16_t width, h_front, h_sync, h_back;
	uint16_t height, v_front, v_sync, v_back;
	bool h_positive, v_positive;
	uint8_t vic;
	bool preferred;
	bool scrambled;
	uint32_t millihertz;
};

static void check_list(const struct dtv_timings *got, const struct expect_summary *exp, size_t n)
{
	size_t i;

	CHECK(got->count == n);
	for (i = 0u; i < n && i < got->count; ++i) {
		const struct dtv_timing *t = &got->timing[i];

		CHECK(t->id != 0u);
		CHECK(t->width == exp[i].width);
		CHECK(t->height == exp[i].height);
		CHECK(t->millihertz == exp[i].millihertz);
		CHECK(t->vic == exp[i].vic);
		CHECK(t->preferred == exp[i].preferred);
		CHECK(t->scrambled == exp[i].scrambled);
	}
}

static void check_full(const struct dtv_timing *t, const struct expect_full *e)
{
	CHECK(t->id != 0u);
	CHECK(t->clock == e->clock);
	CHECK(t->width == e->width);
	CHECK(t->h_front == e->h_front);
	CHECK(t->h_sync == e->h_sync);
	CHECK(t->h_back == e->h_back);
	CHECK(t->height == e->height);
	CHECK(t->v_front == e->v_front);
	CHECK(t->v_sync == e->v_sync);
	CHECK(t->v_back == e->v_back);
	CHECK(t->h_positive == e->h_positive);
	CHECK(t->v_positive == e->v_positive);
	CHECK(t->vic == e->vic);
	CHECK(t->preferred == e->preferred);
	CHECK(t->scrambled == e->scrambled);
	CHECK(t->millihertz == e->millihertz);
}

/* ---- Table invariant verification ----------------------------------------------------------- */

static void check_table_row(const struct dtv_timing_row *r, bool expect_vic)
{
	uint64_t h_total = (uint64_t)r->width + r->h_front + r->h_sync + r->h_back;
	uint64_t v_total = (uint64_t)r->height + r->v_front + r->v_sync + r->v_back;
	uint64_t total_px = h_total * v_total;
	uint64_t lhs = (uint64_t)r->clock * 1000u;
	uint64_t rhs = (uint64_t)r->nominal_hz * 1000u * total_px;
	uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
	uint64_t max_diff = (uint64_t)r->nominal_hz * 6u * total_px; /* 0.6 % */

	CHECK(r->id != 0u);
	CHECK(r->width >= DTV_TIMING_WIDTH_MIN && r->width <= DTV_TIMING_WIDTH_MAX);
	CHECK(r->height >= DTV_TIMING_HEIGHT_MIN && r->height <= DTV_TIMING_HEIGHT_MAX);
	CHECK(r->clock >= DTV_TIMING_CLOCK_MIN && r->clock <= DTV_TIMING_CLOCK_MAX);
	CHECK(r->h_front > 0u && r->h_sync > 0u && r->h_back > 0u);
	CHECK(r->v_front > 0u && r->v_sync > 0u && r->v_back > 0u);
	CHECK(h_total > r->width && v_total > r->height);
	CHECK(r->nominal_hz > 0u);
	CHECK(diff <= max_diff);
	if (expect_vic) {
		CHECK(r->vic != 0u && r->id == r->vic);
	} else {
		CHECK(r->vic == 0u && r->id >= 0x1000u && r->id < 0x10000u);
	}
}

static void test_tables(void)
{
	const size_t n_cta = sizeof(kCtaTable) / sizeof(kCtaTable[0]);
	const size_t n_dmt = sizeof(kDmtTable) / sizeof(kDmtTable[0]);
	uint32_t seen[128];
	size_t seen_n = 0u;
	size_t i, j;

	CHECK(n_cta + n_dmt <= 128u);
	for (i = 0u; i < n_cta; ++i) {
		check_table_row(&kCtaTable[i], true);
		for (j = 0u; j < seen_n; ++j) {
			CHECK(seen[j] != kCtaTable[i].id);
		}
		seen[seen_n++] = kCtaTable[i].id;
	}
	for (i = 0u; i < n_dmt; ++i) {
		check_table_row(&kDmtTable[i], false);
		for (j = 0u; j < seen_n; ++j) {
			CHECK(seen[j] != kDmtTable[i].id);
		}
		seen[seen_n++] = kDmtTable[i].id;
	}
}

/* ---- Scenario 1: 1080p60 HDMI monitor ------------------------------------------------------- */

static void test_monitor_1080p60(void)
{
	struct edid_buf e;
	uint8_t *cta;
	static const uint8_t kVics[] = {128u + 16u, 31u, 4u, 19u, 1u};
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {1920u, 1080u, 60000u, 16u, true, false},  {1920u, 1080u, 50000u, 31u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},   {1280u, 720u, 50000u, 19u, false, false},
	    {1024u, 768u, 60004u, 0u, false, false},   {800u, 600u, 60317u, 0u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, true, false,
	     60000u},
	    {148500000u, 1920u, 528u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 31u, false, false,
	     50000u},
	    {74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 4u, false, false,
	     60000u},
	};

	edid_init_base(&e, 1u, 4u, 53u, 30u);
	e.data[35] = 0x21u; /* 640x480@60, 800x600@60 */
	e.data[36] = 0x08u; /* 1024x768@60 */
	put_standard_timing(e.data, 0u, 1280u, 3u, 60u);
	put_dtd(e.data + 54u, 148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true,
		0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hdmi14(cta, 33u); /* 165 MHz */
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.hdmi);
	CHECK(!out.sink.scdc);
	CHECK(out.sink.tmds_max == 165000000u);
	CHECK(out.sink.width_mm == 530u && out.sink.height_mm == 300u);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);
	CHECK(out.timing[0].id == 16u);
	CHECK(out.timing[2].id == 4u);
}

/* ---- Scenario 2: 4K60 HDMI 2.0 monitor with SCDC -------------------------------------------- */

static void test_monitor_4k60_hdmi20_scdc(void)
{
	struct edid_buf e;
	uint8_t *cta;
	static const uint8_t kVics[] = {97u, 96u, 95u, 94u, 93u, 16u, 4u};
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {3840u, 2160u, 60000u, 97u, true, true},   {3840u, 2160u, 50000u, 96u, false, true},
	    {3840u, 2160u, 30000u, 95u, false, false}, {3840u, 2160u, 25000u, 94u, false, false},
	    {3840u, 2160u, 24000u, 93u, false, false}, {1920u, 1080u, 60000u, 16u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},   {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {594000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 97u, true, true,
	     60000u},
	    {594000000u, 3840u, 1056u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 96u, false, true,
	     50000u},
	    {297000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 95u, false, false,
	     30000u},
	};

	edid_init_base(&e, 1u, 4u, 60u, 34u);
	put_dtd(e.data + 54u, 594000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true,
		0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hdmi14(cta, 60u);     /* 300 MHz legacy */
	cta_add_hf_vsdb(cta, 120u, true); /* 600 MHz + SCDC */
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.hdmi);
	CHECK(out.sink.scdc);
	CHECK(out.sink.tmds_max == 600000000u);
	CHECK(out.sink.width_mm == 600u && out.sink.height_mm == 340u);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);
}

/* ---- Scenarios 3 & 4: 2560x1440@144 in CTA DTD and in DisplayID Type I (and Type VII) ------- */

static void test_monitor_1440p144_cta_and_displayid(void)
{
	struct edid_buf e_cta, e_did1, e_did2;
	uint8_t *cta, *did;
	static const uint8_t kVics[] = {16u, 4u};
	struct dtv_timings out_cta, out_did1, out_did2;
	static const struct expect_summary kExp[] = {
	    {2560u, 1440u, 59951u, 0u, true, false},   {2560u, 1440u, 144011u, 0u, false, true},
	    {1920u, 1080u, 60000u, 16u, false, false}, {1280u, 720u, 60000u, 4u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {241500000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 33u, true, false, 0u, true, false,
	     59951u},
	    {586000000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 48u, true, false, 0u, false, true,
	     144011u},
	    {148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, false, false,
	     60000u},
	};

	/* Variant A: 2560x1440@144 in a CTA-861 detailed timing descriptor. */
	edid_init_base(&e_cta, 1u, 4u, 60u, 34u);
	put_dtd(e_cta.data + 54u, 241500000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 33u, true, false,
		0u);
	cta = edid_add_cta(&e_cta);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hf_vsdb(cta, 120u, true);
	put_dtd(cta + cta[2], 586000000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 48u, true, false,
		0u);
	edid_finalize(&e_cta);

	CHECK(dtv_timings_read(e_cta.data, e_cta.blocks * 128u, &out_cta));
	CHECK(out_cta.sink.hdmi && out_cta.sink.scdc && out_cta.sink.tmds_max == 600000000u);
	check_list(&out_cta, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out_cta.timing[0], &kFull[0]);
	check_full(&out_cta.timing[1], &kFull[1]);
	check_full(&out_cta.timing[2], &kFull[2]);

	/* Variant B: the exact same 2560x1440@144 in DisplayID 1.3 Type I (10 kHz clock). */
	edid_init_base(&e_did1, 1u, 4u, 60u, 34u);
	put_dtd(e_did1.data + 54u, 241500000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 33u, true,
		false, 0u);
	cta = edid_add_cta(&e_did1);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hf_vsdb(cta, 120u, true);
	did = edid_add_displayid(&e_did1, 0x12u);
	did[2] = 23u; /* 3-byte Type I header + 20-byte descriptor */
	did[5] = 0x03u;
	did[6] = 0x00u;
	did[7] = 20u;
	put_displayid_desc(did + 8u, 586000000u, 10000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 48u,
			   true, false, 0x80u);
	edid_finalize(&e_did1);

	CHECK(dtv_timings_read(e_did1.data, e_did1.blocks * 128u, &out_did1));
	check_list(&out_did1, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out_did1.timing[0], &kFull[0]);
	check_full(&out_did1.timing[1], &kFull[1]);
	check_full(&out_did1.timing[2], &kFull[2]);

	/* Variant C: the exact same 2560x1440@144 in DisplayID 2.0 Type VII (1 kHz clock). */
	edid_init_base(&e_did2, 1u, 4u, 60u, 34u);
	put_dtd(e_did2.data + 54u, 241500000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 33u, true,
		false, 0u);
	cta = edid_add_cta(&e_did2);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hf_vsdb(cta, 120u, true);
	did = edid_add_displayid(&e_did2, 0x20u);
	did[2] = 23u;
	did[5] = 0x22u;
	did[6] = 0x00u;
	did[7] = 20u;
	put_displayid_desc(did + 8u, 586000000u, 1000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 48u,
			   true, false, 0x80u);
	edid_finalize(&e_did2);

	CHECK(dtv_timings_read(e_did2.data, e_did2.blocks * 128u, &out_did2));
	check_list(&out_did2, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out_did2.timing[1], &kFull[1]);

	/* Same signal must get the exact same ID regardless of carrier/monitor. */
	CHECK(out_cta.timing[1].id == out_did1.timing[1].id);
	CHECK(out_cta.timing[1].id == out_did2.timing[1].id);
	CHECK(out_cta.timing[1].id >= 0x10000u);
	CHECK(out_cta.timing[0].id != out_cta.timing[1].id);
}

/* ---- Scenario 5: 2560x1080@120 ultrawide ---------------------------------------------------- */

static void test_monitor_ultrawide_2560x1080_120(void)
{
	struct edid_buf e;
	uint8_t *cta;
	static const uint8_t kVics[] = {91u, 90u, 16u};
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {2560u, 1080u, 119978u, 0u, true, true},   {2560u, 1080u, 100000u, 91u, false, true},
	    {2560u, 1080u, 60000u, 90u, false, false}, {1920u, 1080u, 60000u, 16u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {365500000u, 2560u, 48u, 32u, 80u, 1080u, 3u, 10u, 27u, true, false, 0u, true, true,
	     119978u},
	    {371250000u, 2560u, 218u, 44u, 148u, 1080u, 4u, 5u, 161u, true, true, 91u, false, true,
	     100000u},
	    {198000000u, 2560u, 248u, 44u, 148u, 1080u, 4u, 5u, 11u, true, true, 90u, false, false,
	     60000u},
	};

	edid_init_base(&e, 1u, 4u, 67u, 28u);
	put_dtd(e.data + 54u, 365500000u, 2560u, 48u, 32u, 80u, 1080u, 3u, 10u, 27u, true, false,
		0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hf_vsdb(cta, 120u, true);
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.hdmi && out.sink.scdc);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);
}

/* ---- Scenario 6: DVI monitor (established + standard DMT + unknown standard skipped) -------- */

static void test_monitor_dvi(void)
{
	struct edid_buf e;
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {1680u, 1050u, 59954u, 0u, true, false},  {1920u, 1200u, 59950u, 0u, false, false},
	    {1600u, 1200u, 60000u, 0u, false, false}, {1600u, 900u, 60000u, 0u, false, false},
	    {1280u, 1024u, 75025u, 0u, false, false}, {1280u, 1024u, 60020u, 0u, false, false},
	    {1440u, 900u, 59887u, 0u, false, false},  {1360u, 768u, 60015u, 0u, false, false},
	    {1280u, 800u, 59810u, 0u, false, false},  {1024u, 768u, 75029u, 0u, false, false},
	    {1024u, 768u, 60004u, 0u, false, false},  {800u, 600u, 75000u, 0u, false, false},
	    {800u, 600u, 60317u, 0u, false, false},   {640u, 480u, 75000u, 0u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {146250000u, 1680u, 104u, 176u, 280u, 1050u, 3u, 6u, 30u, false, true, 0u, true, false,
	     59954u},
	    {154000000u, 1920u, 48u, 32u, 80u, 1200u, 3u, 6u, 26u, true, false, 0u, false, false,
	     59950u},
	    {162000000u, 1600u, 64u, 192u, 304u, 1200u, 1u, 3u, 46u, true, true, 0u, false, false,
	     60000u},
	};

	edid_init_base(&e, 1u, 3u, 47u, 30u);
	e.data[35] = 0x25u; /* 640x480@60, 640x480@75, 800x600@60 */
	e.data[36] = 0x4bu; /* 800x600@75, 1024x768@60, 1024x768@75, 1280x1024@75 */
	put_standard_timing(e.data, 0u, 1920u, 0u, 60u); /* 1920x1200@60 RB */
	put_standard_timing(e.data, 1u, 1600u, 1u, 60u); /* 1600x1200@60 */
	put_standard_timing(e.data, 2u, 1600u, 3u, 60u); /* 1600x900@60 RB */
	put_standard_timing(e.data, 3u, 1440u, 0u, 60u); /* 1440x900@60 */
	put_standard_timing(e.data, 4u, 1360u, 3u, 60u); /* 1360x768@60 */
	put_standard_timing(e.data, 5u, 1280u, 2u, 60u); /* 1280x1024@60 */
	put_standard_timing(e.data, 6u, 1280u, 0u, 60u); /* 1280x800@60 */
	put_standard_timing(e.data, 7u, 1152u, 1u, 75u); /* unknown: must be skipped */
	put_dtd(e.data + 54u, 146250000u, 1680u, 104u, 176u, 280u, 1050u, 3u, 6u, 30u, false, true,
		0u);
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, 128u, &out));
	CHECK(!out.sink.hdmi);
	CHECK(!out.sink.scdc);
	CHECK(out.sink.tmds_max == 0u);
	CHECK(out.sink.width_mm == 470u && out.sink.height_mm == 300u);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);
	CHECK(out.timing[0].id == 0x103au);
}

/* ---- Scenario 7: 4K30-only HDMI 1.4 monitor ------------------------------------------------- */

static void test_monitor_4k30_hdmi14(void)
{
	struct edid_buf e;
	uint8_t *cta;
	static const uint8_t kVics[] = {95u, 94u, 93u, 16u, 4u};
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {3840u, 2160u, 30000u, 95u, true, false},  {3840u, 2160u, 25000u, 94u, false, false},
	    {3840u, 2160u, 24000u, 93u, false, false}, {1920u, 1080u, 60000u, 16u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},   {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {297000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 95u, true, false,
	     30000u},
	    {297000000u, 3840u, 1056u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 94u, false,
	     false, 25000u},
	    {297000000u, 3840u, 1276u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 93u, false,
	     false, 24000u},
	};

	edid_init_base(&e, 1u, 4u, 121u, 68u);
	put_dtd(e.data + 54u, 297000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true,
		0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hdmi14(cta, 60u); /* 300 MHz */
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.hdmi);
	CHECK(!out.sink.scdc);
	CHECK(out.sink.tmds_max == 300000000u);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);
}

/* ---- Scenario 8: 4K60 listed without SCDC (and tmds_max cap) refused ------------------------ */

static void test_monitor_4k60_without_scdc(void)
{
	struct edid_buf e;
	uint8_t *cta;
	static const uint8_t kVics[] = {97u, 96u, 95u, 16u, 4u};
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {1920u, 1080u, 60000u, 16u, true, false},
	    {3840u, 2160u, 30000u, 95u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, true, false,
	     60000u},
	    {297000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true, 95u, false, false,
	     30000u},
	    {74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 4u, false, false,
	     60000u},
	};

	edid_init_base(&e, 1u, 4u, 0u, 0u);
	/* Slot 0 is 4K60 (refused without SCDC); slot 1 is 1080p60 (becomes preferred). */
	put_dtd(e.data + 54u, 594000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true, true,
		0u);
	put_dtd(e.data + 72u, 148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true,
		0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hdmi14(cta, 68u); /* 340 MHz */
	cta_add_hf_vsdb(cta, 120u, false); /* 600 MHz rate claimed, but SCDC_Present = 0! */
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.hdmi);
	CHECK(!out.sink.scdc);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);

	/* Also verify tmds_max rejects 4K30 (297 MHz) when sink caps TMDS at 150 MHz. */
	edid_init_base(&e, 1u, 4u, 0u, 0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hdmi14(cta, 30u); /* 150 MHz */
	edid_finalize(&e);
	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.tmds_max == 150000000u);
	CHECK(out.count == 3u);
	CHECK(out.timing[0].width == 1920u && out.timing[1].width == 1280u &&
	      out.timing[2].width == 640u);
}

/* ---- Scenario 9: interlaced, stereo, pixel-repeated, Y420-only refused ---------------------- */

static void test_refused_modes(void)
{
	struct edid_buf e;
	uint8_t *cta, *did;
	/* VICs: 5 (1080i), 20 (1080i50), 6 (480i 2x), 14 (1440x480p 2x), 69 (64:27), 4 native. */
	static const uint8_t kVics[] = {5u, 20u, 6u, 14u, 69u, 128u + 4u};
	/* Extended tag 0x0e (YCbCr 4:2:0-only VDB) listing VIC 97. */
	static const uint8_t kY420[] = {0x0eu, 97u};
	struct dtv_timings out;
	static const struct expect_summary kExp[] = {
	    {1280u, 720u, 60000u, 4u, true, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[2] = {
	    {74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 4u, true, false,
	     60000u},
	    {25175000u, 640u, 16u, 96u, 48u, 480u, 10u, 2u, 33u, false, false, 1u, false, false,
	     59940u},
	};

	edid_init_base(&e, 1u, 4u, 0u, 0u);
	e.data[36] = 0x10u; /* 1024x768@87i (interlaced established): refused */
	/* Slot 0: interlaced 1080i DTD (bit 7 set). */
	put_dtd(e.data + 54u, 74250000u, 1920u, 88u, 44u, 148u, 540u, 2u, 5u, 15u, true, true,
		0x80u);
	/* Slot 1: stereo 1080p DTD (bit 5 set). */
	put_dtd(e.data + 72u, 148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true,
		0x20u);
	/* Slot 2: analog composite sync DTD (clear bits 4:3). */
	put_dtd(e.data + 90u, 148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true,
		0u);
	e.data[90u + 17u] = 0x00u;
	/* Slot 3: zero-clock monitor name descriptor (not a timing). */
	e.data[108u + 3u] = 0xfcu;

	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_block(cta, 7u, kY420, (uint8_t)sizeof(kY420));
	cta_add_hf_vsdb(cta, 120u, true); /* even with SCDC, Y420-only VIC 97 must be refused */

	/* DisplayID with interlaced + stereo descriptors: both refused. */
	did = edid_add_displayid(&e, 0x12u);
	did[2] = 43u;
	did[5] = 0x03u;
	did[6] = 0x00u;
	did[7] = 40u;
	put_displayid_desc(did + 8u, 148500000u, 10000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u,
			   true, true, 0x10u); /* interlaced */
	put_displayid_desc(did + 28u, 148500000u, 10000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u,
			   true, true, 0x20u); /* stereo */
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(out.sink.hdmi && out.sink.scdc);
	check_list(&out, kExp, sizeof(kExp) / sizeof(kExp[0]));
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
}

/* ---- Scenario 10: bad checksum in base block and in extensions ------------------------------ */

static void test_bad_checksums(void)
{
	struct edid_buf e;
	uint8_t *cta, *did;
	static const uint8_t kVics[] = {97u, 16u};
	struct dtv_timings out;
	static const struct expect_summary kFallback[] = {
	    {1920u, 1080u, 60000u, 16u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFbFull[3] = {
	    {148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, false, false,
	     60000u},
	    {74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 4u, false, false,
	     60000u},
	    {25175000u, 640u, 16u, 96u, 48u, 480u, 10u, 2u, 33u, false, false, 1u, false, false,
	     59940u},
	};
	static const struct expect_summary kBaseOnly[] = {
	    {1280u, 720u, 60000u, 4u, true, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};

	/* Bad base checksum: returns false and DVI fallback. */
	edid_init_base(&e, 1u, 4u, 50u, 30u);
	put_dtd(e.data + 54u, 74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 0u);
	edid_finalize(&e);
	e.data[127] ^= 0x01u;
	CHECK(!dtv_timings_read(e.data, 128u, &out));
	CHECK(!out.sink.hdmi && !out.sink.scdc && out.sink.tmds_max == 0u);
	CHECK(out.sink.width_mm == 0u && out.sink.height_mm == 0u);
	check_list(&out, kFallback, 3u);
	check_full(&out.timing[0], &kFbFull[0]);
	check_full(&out.timing[1], &kFbFull[1]);
	check_full(&out.timing[2], &kFbFull[2]);

	/* Bad base header: returns false and DVI fallback. */
	e.data[0] = 0x55u;
	fix_block_checksum(e.data);
	CHECK(!dtv_timings_read(e.data, 128u, &out));
	check_list(&out, kFallback, 3u);

	/* Bad CTA extension checksum: base block succeeds, extension skipped. */
	edid_init_base(&e, 1u, 4u, 50u, 30u);
	put_dtd(e.data + 54u, 74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 0u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hf_vsdb(cta, 120u, true);
	edid_finalize(&e);
	cta[127] ^= 0xffu;
	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	CHECK(!out.sink.hdmi && !out.sink.scdc);
	check_list(&out, kBaseOnly, 2u);

	/* Bad DisplayID section checksum (valid EDID block checksum): DisplayID skipped. */
	edid_init_base(&e, 1u, 4u, 50u, 30u);
	put_dtd(e.data + 54u, 74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 0u);
	did = edid_add_displayid(&e, 0x12u);
	did[2] = 23u;
	did[5] = 0x03u;
	did[7] = 20u;
	put_displayid_desc(did + 8u, 148500000u, 10000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u,
			   true, true, 0x00u);
	edid_finalize(&e);
	did[5u + 23u] ^= 0x01u; /* corrupt DisplayID section checksum */
	fix_block_checksum(did); /* keep outer EDID block checksum valid */
	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	check_list(&out, kBaseOnly, 2u);
}

/* ---- Scenario 11: more than 32 modes -------------------------------------------------------- */

static void test_more_than_32_modes(void)
{
	struct edid_buf e;
	uint8_t *cta;
	/* 28 distinct progressive CTA VICs + 9 DMT established/standard = 37 distinct modes. */
	static const uint8_t kVics[] = {
	    102u, 101u, 100u, 99u, 98u, 97u, 96u, 95u, 94u, 93u, 92u, 91u, 90u, 63u,
	    64u,  16u,	31u,  34u, 33u, 32u, 4u,  19u, 62u, 61u, 60u, 17u, 2u,	1u,
	};
	struct dtv_timings out;
	/* Top 31 modes sorted by area desc then rate desc, plus guaranteed 640x480@60 at [31]. */
	static const struct expect_summary kExp[32] = {
	    {4096u, 2160u, 60000u, 102u, false, true},
	    {4096u, 2160u, 50000u, 101u, false, true},
	    {4096u, 2160u, 30000u, 100u, false, false},
	    {4096u, 2160u, 25000u, 99u, false, false},
	    {4096u, 2160u, 24000u, 98u, false, false},
	    {3840u, 2160u, 60000u, 97u, false, true},
	    {3840u, 2160u, 50000u, 96u, false, true},
	    {3840u, 2160u, 30000u, 95u, false, false},
	    {3840u, 2160u, 25000u, 94u, false, false},
	    {3840u, 2160u, 24000u, 93u, false, false},
	    {2560u, 1080u, 120000u, 92u, false, true},
	    {2560u, 1080u, 100000u, 91u, false, true},
	    {2560u, 1080u, 60000u, 90u, false, false},
	    {1920u, 1200u, 59950u, 0u, false, false},
	    {1920u, 1080u, 120000u, 63u, false, false},
	    {1920u, 1080u, 100000u, 64u, false, false},
	    {1920u, 1080u, 60000u, 16u, false, false},
	    {1920u, 1080u, 50000u, 31u, false, false},
	    {1920u, 1080u, 30000u, 34u, false, false},
	    {1920u, 1080u, 25000u, 33u, false, false},
	    {1920u, 1080u, 24000u, 32u, false, false},
	    {1600u, 1200u, 60000u, 0u, false, false},
	    {1680u, 1050u, 59954u, 0u, false, false},
	    {1600u, 900u, 60000u, 0u, false, false},
	    {1280u, 1024u, 75025u, 0u, false, false},
	    {1280u, 1024u, 60020u, 0u, false, false},
	    {1440u, 900u, 59887u, 0u, false, false},
	    {1280u, 960u, 60000u, 0u, false, false},
	    {1360u, 768u, 60015u, 0u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},
	    {1280u, 720u, 50000u, 19u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFull[3] = {
	    {594000000u, 4096u, 88u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 102u, false, true,
	     60000u},
	    {594000000u, 4096u, 968u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 101u, false, true,
	     50000u},
	    {297000000u, 4096u, 88u, 88u, 128u, 2160u, 8u, 10u, 72u, true, true, 100u, false, false,
	     30000u},
	};

	edid_init_base(&e, 1u, 4u, 0u, 0u);
	e.data[36] = 0x09u; /* 1024x768@60, 1280x1024@75 */
	put_standard_timing(e.data, 0u, 1920u, 0u, 60u);
	put_standard_timing(e.data, 1u, 1600u, 1u, 60u);
	put_standard_timing(e.data, 2u, 1680u, 0u, 60u);
	put_standard_timing(e.data, 3u, 1600u, 3u, 60u);
	put_standard_timing(e.data, 4u, 1280u, 2u, 60u);
	put_standard_timing(e.data, 5u, 1440u, 0u, 60u);
	put_standard_timing(e.data, 6u, 1280u, 1u, 60u);
	put_standard_timing(e.data, 7u, 1360u, 3u, 60u);
	cta = edid_add_cta(&e);
	cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
	cta_add_hf_vsdb(cta, 120u, true);
	edid_finalize(&e);

	CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
	check_list(&out, kExp, 32u);
	check_full(&out.timing[0], &kFull[0]);
	check_full(&out.timing[1], &kFull[1]);
	check_full(&out.timing[2], &kFull[2]);
}

/* ---- Scenario 12: empty, truncated and NULL inputs ------------------------------------------ */

static void test_empty_and_null(void)
{
	uint8_t short_buf[127];
	struct dtv_timings out;
	static const struct expect_summary kFallback[] = {
	    {1920u, 1080u, 60000u, 16u, false, false},
	    {1280u, 720u, 60000u, 4u, false, false},
	    {640u, 480u, 59940u, 1u, false, false},
	};
	static const struct expect_full kFbFull[3] = {
	    {148500000u, 1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, true, true, 16u, false, false,
	     60000u},
	    {74250000u, 1280u, 110u, 40u, 220u, 720u, 5u, 5u, 20u, true, true, 4u, false, false,
	     60000u},
	    {25175000u, 640u, 16u, 96u, 48u, 480u, 10u, 2u, 33u, false, false, 1u, false, false,
	     59940u},
	};

	memset(short_buf, 0, sizeof(short_buf));
	CHECK(!dtv_timings_read(NULL, 0u, &out));
	CHECK(!out.sink.hdmi && !out.sink.scdc && out.sink.tmds_max == 0u);
	check_list(&out, kFallback, 3u);
	check_full(&out.timing[0], &kFbFull[0]);
	check_full(&out.timing[1], &kFbFull[1]);
	check_full(&out.timing[2], &kFbFull[2]);

	CHECK(!dtv_timings_read(short_buf, 0u, &out));
	check_list(&out, kFallback, 3u);

	CHECK(!dtv_timings_read(short_buf, 127u, &out));
	check_list(&out, kFallback, 3u);

	CHECK(!dtv_timings_read(short_buf, 127u, NULL));
}

/* ---- Scenario 13: preferred rules, dedup, find/best, HF-EEODB ------------------------------- */

static void test_preferred_dedup_find_best_eeodb(void)
{
	struct edid_buf e;
	uint8_t *cta, *did;
	struct dtv_timings out;
	const struct dtv_timing *found;

	/* DMT 1280x800@60 RB DTD matches kDmtTable entry 0x101b directly. */
	{
		edid_init_base(&e, 1u, 4u, 0u, 0u);
		put_dtd(e.data + 54u, 71000000u, 1280u, 48u, 32u, 80u, 800u, 3u, 6u, 14u, true,
			false, 0u);
		edid_finalize(&e);
		CHECK(dtv_timings_read(e.data, 128u, &out));
		CHECK(out.count == 2u);
		CHECK(out.timing[0].id == 0x101bu && out.timing[0].preferred);
	}

	/* Preferred fallback: no base DTD, CTA DTD beats native VIC. */
	{
		static const uint8_t kVics[] = {128u + 4u, 16u};

		edid_init_base(&e, 1u, 4u, 0u, 0u);
		cta = edid_add_cta(&e);
		cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
		cta_add_hdmi14(cta, 0u);
		/* Custom CVT-RB 1920x1080@60 DTD (138.5 MHz) must displace VIC 16 and win pref. */
		put_dtd(cta + cta[2], 138500000u, 1920u, 48u, 32u, 80u, 1080u, 3u, 5u, 23u, true,
			false, 0u);
		edid_finalize(&e);

		CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
		CHECK(out.count == 3u);
		CHECK(out.timing[0].width == 1920u && out.timing[0].height == 1080u);
		CHECK(out.timing[0].clock == 138500000u);
		CHECK(out.timing[0].vic == 0u);
		CHECK(out.timing[0].preferred);
		CHECK(!out.timing[1].preferred && out.timing[1].vic == 4u);
	}

	/* Preferred fallback: no DTD anywhere, no native VIC -> preferred is false on all. */
	{
		static const uint8_t kVics[] = {16u, 4u};

		edid_init_base(&e, 1u, 4u, 0u, 0u);
		cta = edid_add_cta(&e);
		cta_add_block(cta, 2u, kVics, (uint8_t)sizeof(kVics));
		cta_add_hdmi14(cta, 0u);
		edid_finalize(&e);

		CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
		CHECK(out.count == 3u);
		CHECK(!out.timing[0].preferred && !out.timing[1].preferred &&
		      !out.timing[2].preferred);
	}

	/* HF-EEODB: base[126] = 1, block 1 overrides extension count to 2, block 2 is DisplayID. */
	{
		static const uint8_t kEeodb[] = {0x78u, 2u};

		edid_init_base(&e, 1u, 4u, 0u, 0u);
		cta = edid_add_cta(&e);
		cta_add_block(cta, 7u, kEeodb, 2u);
		cta_add_hf_vsdb(cta, 120u, true);
		did = edid_add_displayid(&e, 0x12u);
		did[2] = 23u;
		did[5] = 0x03u;
		did[7] = 20u;
		put_displayid_desc(did + 8u, 586000000u, 10000u, 2560u, 48u, 32u, 80u, 1440u, 3u,
				   5u, 48u, true, false, 0x00u);
		e.data[126] = 1u; /* legacy count says 1, HF-EEODB overrides to 2 */
		edid_finalize(&e);

		CHECK(dtv_timings_read(e.data, e.blocks * 128u, &out));
		CHECK(out.count == 2u);
		CHECK(out.timing[0].width == 2560u && out.timing[0].height == 1440u &&
		      out.timing[0].millihertz == 144011u);

		/* dtv_timings_find and dtv_timings_best checks. */
		found = dtv_timings_find(&out, out.timing[0].id);
		CHECK(found == &out.timing[0]);
		CHECK(dtv_timings_find(&out, 0u) == NULL);
		CHECK(dtv_timings_find(&out, 0xdeadbeefu) == NULL);
		CHECK(dtv_timings_find(NULL, 1u) == NULL);

		/* Best with 600 MHz and 16 MiB picks 2560x1440@144 (14.7 MiB). */
		found = dtv_timings_best(&out, 600000000u, 16u * 1024u * 1024u);
		CHECK(found == &out.timing[0]);
		/* Best with 340 MHz skips 586 MHz mode and picks 640x480@60. */
		found = dtv_timings_best(&out, 340000000u, 16u * 1024u * 1024u);
		CHECK(found == &out.timing[1]);
		/* Best with 8 MiB skips 2560x1440 (14.7 MiB) and picks 640x480@60. */
		found = dtv_timings_best(&out, 600000000u, 8u * 1024u * 1024u);
		CHECK(found == &out.timing[1]);
		/* Too small for anything returns NULL. */
		CHECK(dtv_timings_best(&out, 10000000u, 16u * 1024u * 1024u) == NULL);
		CHECK(dtv_timings_best(&out, 600000000u, 1024u) == NULL);
		CHECK(dtv_timings_best(NULL, 600000000u, 16u * 1024u * 1024u) == NULL);
	}
}

/* ---- Fuzz loop: 200,000 EDIDs in exact-sized heap buffers under ASan+UBSan ------------------ */

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;

static uint64_t rng_next(void)
{
	uint64_t x = rng_state;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	rng_state = x;
	return x;
}

static bool verify_invariants(const struct dtv_timings *out)
{
	uint32_t i, j;
	bool seen_vga = false;
	uint32_t pref_count = 0u;

	if (out->count == 0u || out->count > DTV_TIMINGS_MAX) {
		return false;
	}
	for (i = 0u; i < out->count; ++i) {
		const struct dtv_timing *t = &out->timing[i];

		if (t->id == 0u) {
			return false;
		}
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
		    t->v_sync == 0u || t->v_back == 0u || t->millihertz == 0u) {
			return false;
		}
		if (t->scrambled != (t->clock > DTV_TIMING_TMDS_PLAIN)) {
			return false;
		}
		if (t->clock > DTV_TIMING_TMDS_PLAIN && !out->sink.scdc) {
			return false;
		}
		if (t->preferred) {
			pref_count++;
			if (i != 0u) {
				return false;
			}
		}
		if (is_vga_640x480_60(t)) {
			seen_vga = true;
		}
		if (i > 0u) {
			const struct dtv_timing *prev = &out->timing[i - 1u];
			uint64_t area_prev = (uint64_t)prev->width * prev->height;
			uint64_t area_cur = (uint64_t)t->width * t->height;

			if (!prev->preferred) {
				if (area_prev < area_cur) {
					return false;
				}
				if (area_prev == area_cur && prev->millihertz < t->millihertz) {
					return false;
				}
			}
		}
		for (j = 0u; j < i; ++j) {
			if (out->timing[j].id == t->id) {
				return false;
			}
			if (out->timing[j].width == t->width &&
			    out->timing[j].height == t->height &&
			    abs_diff_u32(out->timing[j].millihertz, t->millihertz) <=
				DTV_TIMINGS_DEDUP_MHZ) {
				return false;
			}
		}
	}
	return seen_vga && pref_count <= 1u;
}

static void build_fuzz_templates(struct edid_buf tpl[4])
{
	static const uint8_t kVics4k[] = {97u, 96u, 95u, 90u, 91u, 16u, 4u, 1u};
	uint8_t *cta, *did;

	/* Template 0: 4K60 HDMI 2.0 + DisplayID 1.3. */
	edid_init_base(&tpl[0], 1u, 4u, 60u, 34u);
	tpl[0].data[35] = 0x25u;
	tpl[0].data[36] = 0x4bu;
	put_dtd(tpl[0].data + 54u, 594000000u, 3840u, 176u, 88u, 296u, 2160u, 8u, 10u, 72u, true,
		true, 0u);
	cta = edid_add_cta(&tpl[0]);
	cta_add_block(cta, 2u, kVics4k, (uint8_t)sizeof(kVics4k));
	cta_add_hdmi14(cta, 60u);
	cta_add_hf_vsdb(cta, 120u, true);
	did = edid_add_displayid(&tpl[0], 0x12u);
	did[2] = 23u;
	did[5] = 0x03u;
	did[7] = 20u;
	put_displayid_desc(did + 8u, 586000000u, 10000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 48u,
			   true, false, 0x80u);
	edid_finalize(&tpl[0]);

	/* Template 1: DisplayID 2.0 Type VII. */
	edid_init_base(&tpl[1], 1u, 4u, 53u, 30u);
	cta = edid_add_cta(&tpl[1]);
	cta_add_hf_vsdb(cta, 120u, true);
	did = edid_add_displayid(&tpl[1], 0x20u);
	did[2] = 23u;
	did[5] = 0x22u;
	did[7] = 20u;
	put_displayid_desc(did + 8u, 241500000u, 1000u, 2560u, 48u, 32u, 80u, 1440u, 3u, 5u, 33u,
			   true, false, 0x00u);
	edid_finalize(&tpl[1]);

	/* Template 2: DVI single block. */
	edid_init_base(&tpl[2], 1u, 3u, 47u, 30u);
	tpl[2].data[35] = 0xffu;
	tpl[2].data[36] = 0xffu;
	put_standard_timing(tpl[2].data, 0u, 1920u, 0u, 60u);
	put_standard_timing(tpl[2].data, 1u, 1600u, 1u, 60u);
	put_standard_timing(tpl[2].data, 2u, 1360u, 3u, 60u);
	put_dtd(tpl[2].data + 54u, 146250000u, 1680u, 104u, 176u, 280u, 1050u, 3u, 6u, 30u, false,
		true, 0u);
	edid_finalize(&tpl[2]);

	/* Template 3: 4-block CTA + DisplayID with HF-EEODB. */
	{
		static const uint8_t kEeodb[] = {0x78u, 3u};

		edid_init_base(&tpl[3], 1u, 4u, 60u, 34u);
		cta = edid_add_cta(&tpl[3]);
		cta_add_block(cta, 7u, kEeodb, 2u);
		cta_add_block(cta, 2u, kVics4k, (uint8_t)sizeof(kVics4k));
		cta_add_hf_vsdb(cta, 120u, true);
		cta = edid_add_cta(&tpl[3]);
		put_dtd(cta + 4u, 365500000u, 2560u, 48u, 32u, 80u, 1080u, 3u, 10u, 27u, true,
			false, 0u);
		did = edid_add_displayid(&tpl[3], 0x13u);
		did[2] = 23u;
		did[5] = 0x03u;
		did[7] = 20u;
		put_displayid_desc(did + 8u, 586000000u, 10000u, 2560u, 48u, 32u, 80u, 1440u, 3u,
				   5u, 48u, true, false, 0x00u);
		tpl[3].data[126] = 1u;
		edid_finalize(&tpl[3]);
	}
}

static void test_fuzz_200k(void)
{
	static const uint8_t kHdr[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};
	static const size_t kRandLens[] = {0u, 1u, 63u, 127u, 128u, 129u, 256u, 384u, 512u, 1024u,
					   1152u};
	struct edid_buf tpl[4];
	uint32_t iter;
	uint32_t ok_count = 0u;
	uint32_t inv_failures = 0u;

	build_fuzz_templates(tpl);

	for (iter = 0u; iter < 200000u; ++iter) {
		size_t len;
		uint8_t *buf;
		struct dtv_timings out;

		if (iter < 100000u) {
			/* Pure random bytes, with header+checksum fixed on 3/4 of >=128B cases. */
			size_t i;

			len = kRandLens[rng_next() % (sizeof(kRandLens) / sizeof(kRandLens[0]))];
			buf = (len > 0u) ? (uint8_t *)malloc(len) : NULL;
			for (i = 0u; i + 8u <= len; i += 8u) {
				uint64_t r = rng_next();

				memcpy(buf + i, &r, 8u);
			}
			for (; i < len; ++i) {
				buf[i] = (uint8_t)rng_next();
			}
			if (len >= 128u && (iter & 3u) != 0u) {
				size_t b, nb = len / 128u;

				memcpy(buf, kHdr, 8u);
				if (nb > 1u) {
					buf[126] = (uint8_t)(nb - 1u);
				}
				for (b = 0u; b < nb; ++b) {
					uint8_t *blk = buf + b * 128u;

					if (b > 0u && (iter & 1u) == 0u) {
						blk[0] = (b & 1u) ? 0x02u : 0x70u;
						if (blk[0] == 0x70u && blk[2] <= 121u) {
							fix_displayid_checksum(blk);
						}
					}
					fix_block_checksum(blk);
				}
			}
		} else {
			/* Mutated valid EDIDs with random byte flips and fixed checksums. */
			const struct edid_buf *src = &tpl[iter & 3u];
			uint32_t flips = 1u + (uint32_t)(rng_next() & 7u);
			uint32_t f;
			size_t b;

			len = src->blocks * 128u;
			buf = (uint8_t *)malloc(len);
			memcpy(buf, src->data, len);
			for (f = 0u; f < flips; ++f) {
				size_t pos = (size_t)(rng_next() % len);

				if (pos < 8u && (iter & 7u) != 0u) {
					pos = 8u + (pos % (len - 8u));
				}
				buf[pos] = (uint8_t)rng_next();
			}
			for (b = 0u; b < src->blocks; ++b) {
				uint8_t *blk = buf + b * 128u;

				if (b > 0u && blk[0] == 0x70u && blk[2] <= 121u &&
				    (iter & 3u) != 0u) {
					fix_displayid_checksum(blk);
				}
				fix_block_checksum(blk);
			}
		}

		if (dtv_timings_read(buf, len, &out)) {
			ok_count++;
		}
		if (!verify_invariants(&out)) {
			inv_failures++;
		}
		free(buf);
	}

	CHECK(inv_failures == 0u);
	CHECK(ok_count > 100000u);
}

int main(void)
{
	test_tables();
	test_monitor_1080p60();
	test_monitor_4k60_hdmi20_scdc();
	test_monitor_1440p144_cta_and_displayid();
	test_monitor_ultrawide_2560x1080_120();
	test_monitor_dvi();
	test_monitor_4k30_hdmi14();
	test_monitor_4k60_without_scdc();
	test_refused_modes();
	test_bad_checksums();
	test_more_than_32_modes();
	test_empty_and_null();
	test_preferred_dedup_find_best_eeodb();
	test_fuzz_200k();

	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
