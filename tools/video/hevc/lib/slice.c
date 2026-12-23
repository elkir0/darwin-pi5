/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/lib/slice.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
// Slice segment header, H.265 clauses 7.3.6 and 7.4.7.
#include "internal.h"

static bool flag(struct bits *b) { return hfe_u(b, 1); }

static enum hfe_status weights(struct bits *b, struct hfe_slice *h) {
    h->denom_luma = hfe_ue(b, 7);
    int32_t chroma = h->denom_luma + hfe_se(b, -7, 7);
    GOOD(b);
    NEED(chroma >= 0 && chroma <= 7, SYNTAX);
    h->denom_chroma = chroma;
    unsigned sum = 0;
    for (unsigned l = 0; l < (h->type == SLICE_B ? 2u : 1u); l++) {
        uint32_t luma = 0, both = 0;
        // Reference and current picture always differ without layers or SCC.
        for (unsigned i = 0; i < h->refs[l]; i++) luma |= (uint32_t)flag(b) << i;
        for (unsigned i = 0; i < h->refs[l]; i++) both |= (uint32_t)flag(b) << i;
        for (unsigned i = 0; i < h->refs[l]; i++) {
            struct hfe_weight *w = &h->w[l][i];
            *w = (struct hfe_weight){0};
            if (luma >> i & 1) {
                w->weight[0] = hfe_se(b, -128, 127);
                w->offset[0] = hfe_se(b, -128, 127);
                sum++;
            }
            if (both >> i & 1) {
                sum += 2;
                for (unsigned c = 1; c < 3; c++) {
                    w->weight[c] = hfe_se(b, -128, 127);
                    int32_t full = (1 << chroma) + w->weight[c];
                    int32_t o = 128 + hfe_se(b, -512, 508) - ((128 * full) >> chroma); // (7-56)
                    w->offset[c] = o < -128 ? -128 : o > 127 ? 127 : o;
                }
            }
        }
    }
    GOOD(b);
    NEED(sum <= 24, SYNTAX);
    return HFE_OK;
}

static enum hfe_status long_term(struct bits *b, const struct hfe_sps *s, struct hfe_slice *h) {
    uint32_t from_sps = s->lt_count ? hfe_ue(b, s->lt_count) : 0;
    uint32_t total = from_sps + hfe_ue(b, 32);
    GOOD(b);
    NEED(total <= 16, SYNTAX);
    h->lt_count = total;
    for (uint32_t i = 0; i < total; i++) {
        bool used;
        if (i < from_sps) {
            uint32_t k = s->lt_count > 1 ? hfe_u(b, ceil_log2(s->lt_count)) : 0;
            NEED(k < s->lt_count, SYNTAX);
            h->lt_lsb[i] = s->lt_lsb[k];
            used = s->lt_used >> k & 1;
        } else {
            h->lt_lsb[i] = hfe_u(b, s->log2_poc_lsb);
            used = flag(b);
        }
        h->lt_used |= (uint32_t)used << i;
        bool msb = flag(b);
        h->lt_msb_present |= (uint32_t)msb << i;
        int64_t cycle = msb ? hfe_ue(b, UINT32_MAX - 1) : 0;
        if (i && i != from_sps) cycle += h->lt_cycle[i - 1];
        h->lt_cycle[i] = cycle;
    }
    GOOD(b);
    return HFE_OK;
}

// cabac_zero_words may follow the slice data. The decoder gets everything up
// to the byte with the stop bit.
static size_t trimmed(const uint8_t *p, size_t n) {
    for (;;) {
        while (n && !p[n - 1]) n--;
        if (n >= 3 && p[n - 1] == 3 && !p[n - 2] && !p[n - 3]) n--;
        else return n;
    }
}

enum hfe_status hfe_parse_slice(const struct hfe_decoder *d, const uint8_t *nal, size_t size,
                                const struct hfe_slice *previous, struct hfe_slice *h,
                                struct hfe_rps *rps) {
    struct bits bits, *b = &bits;
    bits_open(b, nal, size);
    uint32_t type = hfe_u(b, 16);
    uint8_t nal_type = type >> 9 & 63, temporal_id = (type & 7) - 1;
    bool irap = nal_type >= 16, idr = nal_type == NAL_IDR_W_RADL || nal_type == NAL_IDR_N_LP;
    bool first = flag(b), no_prior = irap && flag(b);
    uint32_t pps_id = hfe_ue(b, 63);
    GOOD(b);
    const struct hfe_pps *p = &d->pps[pps_id];
    NEED(p->valid, NO_PARAMETER_SET);
    const struct hfe_sps *s = &d->sps[p->sps_id];
    NEED(s->valid, NO_PARAMETER_SET);
    uint32_t area = (uint32_t)s->ctb_cols * s->ctb_rows, address = 0;
    bool dependent = false;
    if (!first) {
        if (p->dependent_slices) dependent = flag(b);
        address = hfe_u(b, ceil_log2(area));
        NEED(address && address < area, SYNTAX);
    }
    if (dependent) {
        NEED(previous, SYNTAX);
        *h = *previous;
    } else {
        memset(h, 0, sizeof *h);
    }
    h->nal_type = nal_type;
    h->temporal_id = temporal_id;
    h->first = first;
    h->no_prior_output = no_prior;
    h->pps_id = pps_id;
    h->dependent = dependent;
    h->address = address;
    if (!dependent) {
        hfe_u(b, p->extra_bits);
        h->type = hfe_ue(b, 2);
        NEED(!irap || h->type == SLICE_I || b->bad, SYNTAX);
        h->output = p->output_flag ? flag(b) : 1;
        memset(rps, 0, sizeof *rps);
        if (!idr) {
            h->poc_lsb = hfe_u(b, s->log2_poc_lsb);
            h->rps_from_sps = flag(b);
            if (h->rps_from_sps) {
                NEED(s->rps_count, SYNTAX);
                h->rps_index = s->rps_count > 1 ? hfe_u(b, ceil_log2(s->rps_count)) : 0;
                NEED(h->rps_index < s->rps_count, SYNTAX);
                *rps = s->rps[h->rps_index];
            } else {
                TRY(hfe_parse_rps(b, s->rps, s->rps_count, s->rps_count, rps));
            }
            if (s->long_term) TRY(long_term(b, s, h));
            NEED(rps->negative + rps->positive + h->lt_count <= 16, SYNTAX);
            if (s->temporal_mvp) h->temporal_mvp = flag(b);
        }
        if (s->sao) { h->sao_luma = flag(b); h->sao_chroma = flag(b); }
        h->from_l0 = 1;
        if (h->type != SLICE_I) {
            h->refs[0] = p->refs0;
            h->refs[1] = h->type == SLICE_B ? p->refs1 : 0;
            if (flag(b)) {
                h->refs[0] = hfe_ue(b, 14) + 1;
                if (h->type == SLICE_B) h->refs[1] = hfe_ue(b, 14) + 1;
            }
            unsigned total = __builtin_popcount(rps->used) + __builtin_popcount(h->lt_used);
            NEED(total, SYNTAX);
            if (p->lists_modification && total > 1) {
                for (unsigned l = 0; l < (h->type == SLICE_B ? 2u : 1u); l++) {
                    h->modified[l] = flag(b);
                    for (unsigned i = 0; h->modified[l] && i < h->refs[l]; i++) {
                        h->entry[l][i] = hfe_u(b, ceil_log2(total));
                        NEED(h->entry[l][i] < total, SYNTAX);
                    }
                }
            }
            if (h->type == SLICE_B) h->mvd_l1_zero = flag(b);
            if (p->cabac_init) h->cabac_init = flag(b);
            if (h->temporal_mvp) {
                if (h->type == SLICE_B) h->from_l0 = flag(b);
                if (h->refs[!h->from_l0] > 1) h->collocated = hfe_ue(b, h->refs[!h->from_l0] - 1u);
            }
            if ((p->weighted && h->type == SLICE_P) || (p->weighted_bi && h->type == SLICE_B))
                TRY(weights(b, h));
            h->max_merge = 5 - hfe_ue(b, 4);
        }
        int32_t qp = p->init_qp + hfe_se(b, -128, 127);
        GOOD(b);
        NEED(qp >= -6 * (s->depth_luma - 8) && qp <= 51 &&
             p->init_qp >= -6 * (s->depth_luma - 8), SYNTAX);
        h->qp = qp;
        if (p->slice_chroma_qp) {
            h->cb_offset = hfe_se(b, -12, 12);
            h->cr_offset = hfe_se(b, -12, 12);
            int32_t cb = h->cb_offset + p->cb_offset, cr = h->cr_offset + p->cr_offset;
            NEED(cb >= -12 && cb <= 12 && cr >= -12 && cr <= 12, SYNTAX);
        }
        h->deblock_off = p->deblock_off;
        h->beta = p->beta;
        h->tc = p->tc;
        if (p->deblock_override && flag(b)) {
            h->deblock_off = flag(b);
            if (!h->deblock_off) { h->beta = hfe_se(b, -6, 6); h->tc = hfe_se(b, -6, 6); }
        }
        h->across_slices = p->across_slices;
        if (p->across_slices && (h->sao_luma || h->sao_chroma || !h->deblock_off))
            h->across_slices = flag(b);
    }
    uint64_t entry_bytes = 0;
    h->entry_points = 0;
    if (p->tiles || p->wavefront) {
        h->entry_points = hfe_ue(b, p->tiles ? p->cols * p->rows - 1u : s->ctb_rows - 1u);
        if (h->entry_points) {
            unsigned n = hfe_ue(b, 31) + 1;
            for (uint32_t i = 0; i < h->entry_points && !b->bad; i++)
                entry_bytes += (uint64_t)hfe_u(b, n) + 1;
        }
    }
    if (p->header_extension) {
        uint32_t n = hfe_ue(b, 256);
        while (n-- && !b->bad) hfe_u(b, 8);
    }
    NEED(hfe_u(b, 1) == 1 && hfe_u(b, b->left) == 0, SYNTAX);
    GOOD(b);
    size_t end = trimmed(nal, size);
    NEED(end > b->pos && end - b->pos <= UINT32_MAX && entry_bytes < end - b->pos, SYNTAX);
    h->data_offset = b->pos;
    h->data_bytes = end - b->pos;
    return HFE_OK;
}
