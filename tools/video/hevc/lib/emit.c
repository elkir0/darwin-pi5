/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/lib/emit.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
// Register commands for the BCM2712 HEVC decoder, APB revision 0x202.
#include "internal.h"
#include "cabac.h"

enum {  // phase one, written by the hardware command FIFO
    SPS0 = 0x00, SPS1 = 0x04, PPS = 0x08, SLICE = 0x0c, REGION_START = 0x10, REGION_END = 0x14,
    SLICE_START = 0x18, MODE = 0x1c, QP = 0x30, POSITION = 0x34, WAIT = 0x38,
    BITS_BASE = 0x40, BITS_COUNT = 0x44, BITS_CONTROL = 0x48,
    PU_BASE = 0x50, PU_PITCH = 0x54, COEFF_BASE = 0x58, COEFF_PITCH = 0x5c,
    MESSAGES = 0x60, SLICE_REGION_END = 0x64, CONTEXT_COPY = 0x68, FIFO_BASE = 0x6c, FIFO_COUNT = 0x70,
    CONTEXT = 0x1000, SCALING = 0x2000, MESSAGE = 0x4000,
    // phase two, written by the CPU
    R2_PU = 0x8000, R2_COEFF = 0x8008, R2_ROWS = 0x8010, R2_CONFIG = 0x8014, R2_LUMA = 0x8018,
    R2_CHROMA = 0x8020, R2_SIZE = 0x802c, R2_MV = 0x8030, R2_MV_PITCH = 0x8034, R2_COL = 0x8038,
    R2_COL_PITCH = 0x803c, R2_POC = 0x8040, R2_REFERENCE = 0x9000
};
enum { CONTEXT_SAVE = 0x14500, CONTEXT_LOAD = 0x14014 };
enum { WAIT_SLICE_END = 1, WAIT_REGION_END = 2, WAIT_SYNC_POINT = 5 };

static void put(struct hfe_fifo *f, uint32_t reg, uint32_t value) {
    // Counting goes on past the end so that the caller sees the overflow.
    if (f->count < f->capacity) f->entry[f->count] = (uint64_t)value << 32 | reg;
    f->count++;
}
static int32_t clamp(int32_t v, int32_t low, int32_t high) {
    return v < low ? low : v > high ? high : v;
}

_Static_assert(sizeof(cabac_seed) == 154 * 3, "BCM2712 CABAC initialization size");

static void contexts(struct hfe_fifo *f, const struct hfe_slice *h) {
    // cabac_init_flag swaps the B and P models. Intra slices always use I.
    unsigned type = h->type == SLICE_I ? SLICE_I :
                    (h->type == SLICE_P) != h->cabac_init ? SLICE_P : SLICE_B;
    int32_t qp = clamp(h->qp, 0, 51);
    uint32_t word = 0;
    for (unsigned i = 0; i < 156; i++) {
        uint32_t state = 0;
        if (i < 154) {  // 9.3.2.2: state and most probable symbol
            uint8_t seed = cabac_seed[i][type];
            int32_t slope = (seed >> 4) * 5 - 45, offset = ((seed & 15) << 3) - 16;
            int32_t pre = clamp(((slope * qp) >> 4) + offset, 1, 126);
            state = pre <= 63 ? (63 - pre) << 1 : (pre - 64) << 1 | 1;
        }
        word |= state << 8 * (i & 3);
        if ((i & 3) == 3) { put(f, CONTEXT + i - 3, word); word = 0; }
    }
    put(f, CONTEXT_COPY, CONTEXT_SAVE);
}

static void scaling(struct hfe_fifo *f, const struct hfe_scaling *s) {
    uint8_t at4[16], at8[64];   // raster position to diagonal scan index, 6.5.3
    for (unsigned side = 4; side <= 8; side += 4) {
        unsigned i = 0;
        for (unsigned d = 0; d < 2 * side - 1; d++)
            for (unsigned x = 0; x <= d; x++)
                if (x < side && d - x < side) (side == 4 ? at4 : at8)[(d - x) * side + x] = i++;
    }
    uint32_t reg = SCALING;
    for (unsigned m = 0; m < 6; m++)
        for (unsigned i = 0; i < 16; i += 4, reg += 4) {
            uint32_t v = 0;
            for (unsigned k = 0; k < 4; k++) v |= (uint32_t)s->list4[m][at4[i + k]] << 8 * k;
            put(f, reg, v);
        }
    for (unsigned log2 = 3; log2 < 6; log2++)
        for (unsigned m = 0; m < (log2 == 5 ? 2u : 6u); m++) {
            const uint8_t *list = log2 == 3 ? s->list8[m] : log2 == 4 ? s->list16[m] : s->list32[m];
            for (unsigned y = 0; y < 1u << log2; y++)
                for (unsigned x = 0; x < 1u << log2; x += 4, reg += 4) {
                    uint32_t v = 0;
                    for (unsigned k = 0; k < 4; k++) {
                        unsigned shift = log2 - 3;
                        uint32_t c = list[at8[(y >> shift) * 8 + ((x + k) >> shift)]];
                        if (!x && !y && !k && shift) c = log2 == 4 ? s->dc16[m] : s->dc32[m];
                        v |= c << 8 * k;
                    }
                    put(f, reg, v);
                }
        }
}

static void messages(struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_pps *p,
                     const struct hfe_slice *h) {
    const struct hfe_picture *pic = &d->picture;
    uint32_t at = f->count, n = 0;
    put(f, MESSAGES, 0);
    #define SAY(v) put(f, MESSAGE + 4 * n++, (v) & 0xffff)
    bool inter = h->type != SLICE_I, past_only = inter;
    for (unsigned l = 0; l < 2; l++)
        for (unsigned i = 0; i < h->refs[l]; i++)
            if (pic->ref_poc[h->list[l][i]] > pic->poc) past_only = false;
    static const uint8_t kind[3] = {3, 2, 1};
    bool from_l0 = !h->temporal_mvp || h->type != SLICE_B || h->from_l0;
    SAY(kind[h->type] | h->refs[0] << 2 | h->refs[1] << 6 | past_only << 10 |
        h->max_merge << 11 | from_l0 << 14);
    bool weighted = h->type == SLICE_P ? p->weighted : h->type == SLICE_B && p->weighted_bi;
    for (unsigned l = 0; l < 2; l++)
        for (unsigned i = 0; i < h->refs[l]; i++) {
            unsigned r = h->list[l][i];
            SAY(r | (pic->ref_long >> r & 1) << 4 | (weighted ? 3 << 5 : 0));
            SAY((uint32_t)pic->ref_poc[r]);
            for (unsigned c = 0; weighted && c < 3; c++) {
                uint32_t denom = c ? h->denom_chroma : h->denom_luma;
                SAY(denom | ((uint32_t)(h->w[l][i].weight[c] + (1 << denom)) & 0x1ff) << 3);
                SAY((uint32_t)h->w[l][i].offset[c] & 0xff);
            }
        }
    // Across tiles only matters, and is only set, when the picture has tiles.
    SAY((uint32_t)(h->beta & 15) | (uint32_t)(h->tc & 15) << 4 | h->deblock_off << 8 |
        h->across_slices << 9 | p->across_tiles << 10);
    SAY((uint32_t)(h->cr_offset & 31) << 5 | (uint32_t)(h->cb_offset & 31));
    #undef SAY
    if (at < f->capacity)
        f->entry[at] = (uint64_t)(n | (d->picture.segments & 0xffffff) << 8) << 32 | MESSAGES;
}

static void parameters(struct hfe_fifo *f, const struct hfe_sps *s, const struct hfe_pps *p,
                       const struct hfe_slice *h) {
    put(f, SPS0, s->log2_min_cb | s->log2_ctb << 4 | s->log2_min_tb << 8 | s->log2_max_tb << 12 |
        s->depth_luma << 16 | s->depth_chroma << 20 | s->depth_intra << 24 |
        (uint32_t)s->depth_inter << 28);
    put(f, SPS1, s->pcm_depth_luma | s->pcm_depth_chroma << 4 | s->log2_min_pcm << 8 |
        s->log2_max_pcm << 12 | s->chroma_idc << 16 | s->amp << 18 | s->pcm << 19 |
        s->scaling_enabled << 20 | s->strong_intra << 21);
    put(f, PPS, (uint32_t)(s->log2_ctb - p->qp_delta_depth) | p->cu_qp_delta << 4 |
        p->transquant_bypass << 5 | p->transform_skip << 6 | p->sign_hiding << 7 |
        (uint32_t)((p->cb_offset + h->cb_offset) & 255) << 8 |
        (uint32_t)((p->cr_offset + h->cr_offset) & 255) << 16 | p->constrained_intra << 24);
}

// A region is a tile, or one CTB row with wavefront. The hardware is told
// where each one begins and ends, also when no slice starts there.
static void open_region(struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_sps *s,
                        bool wavefront, uint32_t x, uint32_t y, bool new_slice, bool reset_qp) {
    uint32_t x0 = d->col_bd[d->region_col], x1 = d->col_bd[d->region_col + 1] - 1u;
    uint32_t y0 = wavefront ? 0 : d->row_bd[d->region_row];
    uint32_t y1 = wavefront ? y : d->row_bd[d->region_row + 1] - 1u;
    bool right = x1 + 1 == s->ctb_cols, bottom = y1 + 1 == s->ctb_rows;
    uint32_t size = 1u << s->log2_ctb, w = s->width & (size - 1), h = s->height & (size - 1);
    put(f, REGION_START, x0 | y0 << 16);
    put(f, REGION_END, x1 | y1 << 16);
    if (new_slice) put(f, SLICE_REGION_END, x1 | y1 << 16);
    put(f, SLICE, d->slice_word | (right && w ? w : size) << 17 | (bottom && h ? h : size) << 24);
    if (reset_qp) {
        int32_t offset = 6 * (s->depth_luma - 8);
        put(f, QP, clamp(offset + d->region_qp, 0, offset + 51));
    }
    put(f, MODE, (wavefront ? 1 : 0xffff) | (uint32_t)right << 17 | (uint32_t)bottom << 18);
    put(f, POSITION, x | y << 16);
    d->region_x = x;
    d->region_y = y;
}

// Wavefront: after the second CTB of a row its contexts are saved for the row
// below. Nothing to do when the run does not go past that CTB.
static void sync_point(const struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_sps *s,
                       uint32_t last_x) {
    if (d->region_x >= 2 || last_x < 2) return;
    put(f, WAIT, WAIT_SYNC_POINT | 1 << 5 | d->region_y << 18);
    put(f, CONTEXT_COPY, CONTEXT_SAVE);
    put(f, MODE, 3 << 16 | (uint32_t)(d->region_y + 1 == s->ctb_rows) << 18);
    put(f, POSITION, 2 | d->region_y << 16);
}

// Finish all regions up to CTB (x, y), the last one of a slice segment.
void hfe_emit_end(struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_sps *s,
                  const struct hfe_pps *p, uint32_t x, uint32_t y, bool picture_end) {
    for (;;) {
        uint32_t x1 = d->col_bd[d->region_col + 1] - 1u;
        uint32_t y1 = p->wavefront ? d->region_y : d->row_bd[d->region_row + 1] - 1u;
        bool inside = p->wavefront ? y == d->region_y :
            x >= d->col_bd[d->region_col] && x <= x1 && y >= d->row_bd[d->region_row] && y <= y1;
        if (inside) break;
        if (p->wavefront) sync_point(d, f, s, x1);
        put(f, WAIT, WAIT_REGION_END | x1 << 5 | y1 << 18);
        // In a two CTB wide picture the row ends at the sync point itself.
        put(f, CONTEXT_COPY, p->wavefront && s->ctb_cols == 2 ? CONTEXT_SAVE : CONTEXT_LOAD);
        uint32_t next_y = d->region_y + 1;
        if (!p->wavefront) {
            if (++d->region_col == p->cols) { d->region_col = 0; d->region_row++; }
            next_y = d->row_bd[d->region_row];
        }
        open_region(d, f, s, p->wavefront, d->col_bd[d->region_col], next_y, false, true);
    }
    if (p->wavefront) sync_point(d, f, s, x);
    put(f, WAIT, WAIT_SLICE_END | x << 5 | y << 18);
    if (p->wavefront && !picture_end && x == 1) put(f, CONTEXT_COPY, CONTEXT_SAVE);
}

void hfe_emit_segment(struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_sps *s,
                      const struct hfe_pps *p, const struct hfe_slice *h, uint64_t iova) {
    uint32_t x = h->address % s->ctb_cols, y = h->address / s->ctb_cols;
    uint32_t col = 0, row = 0;
    if (!p->wavefront) {
        while (x >= d->col_bd[col + 1]) col++;
        while (y >= d->row_bd[row + 1]) row++;
    }
    bool region_start = !d->picture.segments || col != d->region_col || row != d->region_row;
    bool load = false;
    if (p->wavefront) {
        // Every row begins with the state saved above it, or the initial one
        // when the picture has no second column.
        region_start = !x;
        load = h->dependent && !x && s->ctb_cols > 1;
    }
    bool init = !h->dependent || (region_start && !load);

    uint64_t data = iova + h->data_offset;
    put(f, BITS_BASE, (uint32_t)(data >> 6));
    put(f, BITS_COUNT, h->data_bytes);
    put(f, BITS_CONTROL, (uint32_t)(data & 63) | 1 << 7);   // stop
    put(f, BITS_CONTROL, (uint32_t)(data & 63) | 1 << 6);   // drop emulation prevention bytes
    if (init) contexts(f, h);
    else if (load) put(f, CONTEXT_COPY, CONTEXT_LOAD);
    messages(d, f, p, h);
    parameters(f, s, p, h);
    if (!d->picture.segments && s->scaling_enabled)
        scaling(f, p->scaling_present ? &p->scaling : &s->scaling);
    if (!h->dependent) {
        d->slice_start_word = x | y << 16;
        d->slice_word = h->max_merge | h->refs[0] << 4 | h->refs[1] << 8 | h->type << 12 |
            h->sao_luma << 14 | h->sao_chroma << 15 | (uint32_t)h->mvd_l1_zero << 16;
        d->region_qp = h->qp;
    }
    put(f, SLICE_START, d->slice_start_word);
    d->region_col = col;
    d->region_row = row;
    open_region(d, f, s, p->wavefront, x, y, !h->dependent, init || load);
}

uint32_t hfe_config2(const struct hfe_sps *s, const struct hfe_pps *p, bool mvp, bool motion) {
    uint32_t merge = p->log2_merge < s->log2_ctb ? p->log2_merge : s->log2_ctb;
    return s->depth_luma | s->depth_chroma << 4 | (s->depth_luma > 8) << 8 |
        (s->depth_chroma > 8) << 9 | s->log2_ctb << 10 | p->constrained_intra << 13 |
        s->strong_intra << 14 | motion << 15 | merge << 16 | mvp << 19 | s->pcm_filter_off << 20 |
        (uint32_t)(p->cb_offset & 31) << 21 | (uint32_t)(p->cr_offset & 31) << 26;
}

static uint64_t up(uint64_t v, uint64_t n) { return (v + n - 1) / n * n; }

static bool good(const struct hfe_window *w, uint64_t need) {
    return !(w->iova & 63) && w->iova >= HFE_MIN_IOVA && w->size >= need && w->size &&
           w->iova < 1ull << 32 && w->size <= (1ull << 32) - w->iova;
}
static bool apart(const struct hfe_window *a, const struct hfe_window *b) {
    return a->iova + a->size <= b->iova || b->iova + b->size <= a->iova;
}

enum hfe_status hfe_registers(const struct hfe_picture *p, const struct hfe_buffers *b,
    struct hfe_write one[HFE_PHASE1_WRITES], struct hfe_write two[HFE_PHASE2_WRITES]) {
    NEED(p && b && one && two && p->slot < HFE_MAX_SLOTS && p->ref_count <= HFE_MAX_REFS &&
         p->commands && p->ctb_rows && (p->depth == 8 || p->depth == 10), ARGUMENT);
    uint32_t columns = (p->width + (p->depth == 8 ? 127u : 95u)) / (p->depth == 8 ? 128 : 96);
    uint64_t luma_tail = p->height * 128ull, chroma_tail = p->height * 64ull;
    NEED(!(b->luma_pitch & 63) && !(b->chroma_pitch & 63) && !(b->motion_pitch & 63), ADDRESS);
    NEED(b->luma_pitch >= luma_tail && b->chroma_pitch >= chroma_tail &&
         b->motion_pitch >= p->width, ADDRESS);
    uint64_t luma = (uint64_t)b->luma_pitch * (columns - 1) + luma_tail;
    uint64_t chroma = (uint64_t)b->chroma_pitch * (columns - 1) + chroma_tail;
    uint64_t motion = b->motion_pitch * (up(p->height, 64) / 16);
    NEED(good(&b->fifo, p->commands * 8ull) && good(&b->bitstream, 1) &&
         good(&b->prediction, 64ull * p->ctb_rows) && good(&b->coefficients, 64ull * p->ctb_rows),
         ADDRESS);
    uint32_t seen = 1u << p->slot;
    for (unsigned i = 0; i < HFE_MAX_REFS; i++) {
        NEED(p->ref_slot[i] < HFE_MAX_SLOTS, ARGUMENT);
        NEED(i >= p->ref_count || p->ref_slot[i] != p->slot, ARGUMENT);
        seen |= 1u << p->ref_slot[i];
    }
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++)
        if (seen >> i & 1) NEED(good(&b->slot[i].luma, luma) && good(&b->slot[i].chroma, chroma), ADDRESS);
    unsigned collocated = p->has_collocated ? p->ref_slot[p->collocated & 15] : 0;
    NEED(!p->has_collocated || p->collocated < p->ref_count, ARGUMENT);
    NEED(!p->write_motion || good(&b->slot[p->slot].motion, motion), ADDRESS);
    NEED(!p->has_collocated || good(&b->slot[collocated].motion, motion), ADDRESS);
    // Whatever the job writes must not touch anything else it uses. Luma and
    // chroma columns of one frame interleave, so compare whole spans and allow
    // only the two planes of the output frame to share one.
    const struct hfe_window *w[5] = {&b->prediction, &b->coefficients, &b->slot[p->slot].luma,
        &b->slot[p->slot].chroma, p->write_motion ? &b->slot[p->slot].motion : 0};
    for (unsigned i = 0; i < 5; i++) {
        if (!w[i]) continue;
        NEED(apart(w[i], &b->fifo) && apart(w[i], &b->bitstream), ADDRESS);
        for (unsigned k = 0; k < i; k++)
            if (!(i == 3 && k == 2)) NEED(apart(w[i], w[k]), ADDRESS);
        for (unsigned r = 0; r < HFE_MAX_SLOTS; r++)
            if (r != p->slot && seen >> r & 1)
                NEED(apart(w[i], &b->slot[r].luma) && apart(w[i], &b->slot[r].chroma), ADDRESS);
        if (p->has_collocated) NEED(apart(w[i], &b->slot[collocated].motion), ADDRESS);
    }

    unsigned n = 0;
    uint32_t pu_pitch = b->prediction.size / p->ctb_rows / 64;
    uint32_t coeff_pitch = b->coefficients.size / p->ctb_rows / 64;
    #define PUT1(r, v) one[n++] = (struct hfe_write){(r), (uint32_t)(v)}
    #define PUT2(r, v) two[n++] = (struct hfe_write){(r), (uint32_t)(v)}
    PUT1(PU_BASE, b->prediction.iova >> 6);
    PUT1(PU_PITCH, pu_pitch);
    PUT1(COEFF_BASE, b->coefficients.iova >> 6);
    PUT1(COEFF_PITCH, coeff_pitch);
    PUT1(FIFO_COUNT, p->commands);
    PUT1(FIFO_BASE, b->fifo.iova >> 6);     // starts phase one
    n = 0;
    PUT2(R2_PU, b->prediction.iova >> 6);
    PUT2(R2_PU + 4, pu_pitch);
    PUT2(R2_COEFF, b->coefficients.iova >> 6);
    PUT2(R2_COEFF + 4, coeff_pitch);
    PUT2(R2_LUMA, b->slot[p->slot].luma.iova >> 6);
    PUT2(R2_LUMA + 4, b->luma_pitch / 64);
    PUT2(R2_CHROMA, b->slot[p->slot].chroma.iova >> 6);
    PUT2(R2_CHROMA + 4, b->chroma_pitch / 64);
    for (unsigned i = 0; i < HFE_MAX_REFS; i++) {
        PUT2(R2_REFERENCE + 16 * i, b->slot[p->ref_slot[i]].luma.iova >> 6);
        PUT2(R2_REFERENCE + 16 * i + 4, b->luma_pitch / 64);
        PUT2(R2_REFERENCE + 16 * i + 8, b->slot[p->ref_slot[i]].chroma.iova >> 6);
        PUT2(R2_REFERENCE + 16 * i + 12, b->chroma_pitch / 64);
    }
    PUT2(R2_CONFIG, p->config2);
    PUT2(R2_SIZE, (uint32_t)p->height << 16 | p->width);
    PUT2(R2_POC, p->poc);
    PUT2(R2_COL_PITCH, b->motion_pitch / 64);
    PUT2(R2_COL, p->has_collocated ? b->slot[collocated].motion.iova >> 6 : 0);
    PUT2(R2_MV_PITCH, b->motion_pitch / 64);
    PUT2(R2_MV, p->write_motion ? b->slot[p->slot].motion.iova >> 6 : 0);
    PUT2(R2_ROWS, p->ctb_rows);             // starts phase two
    #undef PUT1
    #undef PUT2
    return HFE_OK;
}
