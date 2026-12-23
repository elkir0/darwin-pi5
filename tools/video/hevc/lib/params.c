/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/lib/params.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
// Parameter sets, H.265 clauses 7.3.2, 7.3.3, 7.3.4, 7.3.7 and Annex E.
#include "internal.h"

uint32_t hfe_u(struct bits *b, unsigned n) {
    uint32_t v = 0;
    while (n && !b->bad) {
        if (!b->left) {
            if (b->pos >= b->size) { b->bad = true; break; }
            uint32_t c = b->data[b->pos++];
            if (b->zeros == 2 && c <= 3) {
                // 000003 hides the next byte, 000000 to 000002 cannot occur.
                if (c != 3 || b->pos >= b->size || b->data[b->pos] > 3) { b->bad = true; break; }
                c = b->data[b->pos++];
                b->zeros = 0;
            }
            b->zeros = c ? 0 : b->zeros + 1;
            b->byte = c;
            b->left = 8;
        }
        unsigned k = n < b->left ? n : b->left;
        b->left -= k;
        n -= k;
        v = (v << k) | ((b->byte >> b->left) & ((1u << k) - 1));
    }
    return b->bad ? 0 : v;
}
uint32_t hfe_ue(struct bits *b, uint32_t max) {
    unsigned n = 0;
    while (!b->bad && !hfe_u(b, 1))
        if (++n > 31) b->bad = true;
    uint32_t v = b->bad ? 0 : ((1u << n) - 1) + hfe_u(b, n);
    if (v > max) b->bad = true;
    return b->bad ? 0 : v;
}
int32_t hfe_se(struct bits *b, int32_t min, int32_t max) {
    uint32_t u = hfe_ue(b, UINT32_MAX - 1);
    int64_t v = u & 1 ? (int64_t)(u / 2) + 1 : -(int64_t)(u / 2);
    if (v < min || v > max) b->bad = true;
    return b->bad ? 0 : (int32_t)v;
}
static bool flag(struct bits *b) { return hfe_u(b, 1); }
static void skip(struct bits *b, unsigned n) {
    while (n && !b->bad) { unsigned k = n < 32 ? n : 32; hfe_u(b, k); n -= k; }
}
#define ANY (UINT32_MAX - 1)

struct profile { uint8_t space, tier, idc, level; uint32_t compatible; };
static void profile_tier_level(struct bits *b, struct profile *p, unsigned sub_layers) {
    p->space = hfe_u(b, 2);
    p->tier = flag(b);
    p->idc = hfe_u(b, 5);
    p->compatible = hfe_u(b, 32);   // flag j is bit 31-j
    skip(b, 48);
    p->level = hfe_u(b, 8);
    uint32_t present = 0;
    if (sub_layers > 1) present = hfe_u(b, 16);
    for (unsigned i = 0; i + 1 < sub_layers; i++) {
        if (present >> (15 - 2 * i) & 1) skip(b, 88);
        if (present >> (14 - 2 * i) & 1) skip(b, 8);
    }
}

static void hrd(struct bits *b, bool common, unsigned sub_layers) {
    bool nal = false, vcl = false, sub_pic = false;
    if (common) {
        nal = flag(b); vcl = flag(b);
        if (nal || vcl) {
            sub_pic = flag(b);
            if (sub_pic) skip(b, 8 + 5 + 1 + 5);
            skip(b, 8);
            if (sub_pic) skip(b, 4);
            skip(b, 15);
        }
    }
    for (unsigned i = 0; i < sub_layers && !b->bad; i++) {
        bool low_delay = false, fixed = flag(b);
        uint32_t count = 1;
        if (!fixed) fixed = flag(b);
        if (fixed) hfe_ue(b, 2047);
        else low_delay = flag(b);
        if (!low_delay) count = hfe_ue(b, 31) + 1;
        for (unsigned k = 0; k < (unsigned)nal + vcl; k++)
            for (uint32_t j = 0; j < count && !b->bad; j++) {
                hfe_ue(b, ANY); hfe_ue(b, ANY);
                if (sub_pic) { hfe_ue(b, ANY); hfe_ue(b, ANY); }
                flag(b);
            }
    }
}

enum hfe_status hfe_parse_vps(struct bits *b, struct hfe_vps *v) {
    memset(v, 0, sizeof *v);
    v->id = hfe_u(b, 4);
    skip(b, 2);
    v->max_layers = hfe_u(b, 6) + 1;
    v->max_sub_layers = hfe_u(b, 3) + 1;
    skip(b, 1);
    uint32_t reserved = hfe_u(b, 16);
    GOOD(b);
    NEED(v->max_sub_layers <= 7 && reserved == 0xffff, SYNTAX);
    struct profile p;
    profile_tier_level(b, &p, v->max_sub_layers);
    v->level_idc = p.level;
    for (unsigned i = flag(b) ? 0 : v->max_sub_layers - 1u; i < v->max_sub_layers; i++) {
        uint32_t dpb = hfe_ue(b, 15);
        hfe_ue(b, dpb);
        hfe_ue(b, ANY);
    }
    uint32_t last_layer = hfe_u(b, 6), sets = hfe_ue(b, 1023);
    for (uint32_t i = 0; i < sets && !b->bad; i++) skip(b, last_layer + 1);
    if (flag(b)) {
        v->tick = hfe_u(b, 32);
        v->time_scale = hfe_u(b, 32);
        if (flag(b)) hfe_ue(b, ANY);
        uint32_t count = hfe_ue(b, 1024);
        for (uint32_t i = 0; i < count && !b->bad; i++) {
            hfe_ue(b, 1023);
            hrd(b, i ? flag(b) : true, v->max_sub_layers);
        }
    }
    flag(b);    // extension data has no effect on the base layer
    GOOD(b);
    v->valid = 1;
    return HFE_OK;
}

// Table 7-6, in up-right diagonal scan order.
static const uint8_t default8[2][64] = {
    {16,16,16,16,16,16,16,16,16,16,17,16,17,16,17,18,17,18,18,17,18,21,19,20,21,20,19,21,24,22,22,24,
     24,22,22,24,25,25,27,30,27,25,25,29,31,35,35,31,29,36,41,44,41,36,47,54,54,47,65,70,65,88,88,115},
    {16,16,16,16,16,16,16,16,16,16,17,17,17,17,17,18,18,18,18,18,18,20,20,20,20,20,20,20,24,24,24,24,
     24,24,24,24,25,25,25,25,25,25,25,28,28,28,28,28,28,33,33,33,33,33,41,41,41,41,54,54,54,71,71,91}};
static void default_list(uint8_t *list, unsigned size_id, unsigned matrix) {
    if (!size_id) memset(list, 16, 16);
    else memcpy(list, default8[matrix >= 3], 64);
}
static uint8_t *scaling_list(struct hfe_scaling *s, unsigned size_id, unsigned matrix) {
    return size_id == 0 ? s->list4[matrix] : size_id == 1 ? s->list8[matrix] :
           size_id == 2 ? s->list16[matrix] : s->list32[matrix / 3];
}
static uint8_t *scaling_dc(struct hfe_scaling *s, unsigned size_id, unsigned matrix) {
    return size_id == 2 ? &s->dc16[matrix] : &s->dc32[matrix / 3];
}
void hfe_default_scaling(struct hfe_scaling *s) {
    for (unsigned size_id = 0; size_id < 4; size_id++)
        for (unsigned m = 0; m < 6; m += size_id == 3 ? 3 : 1)
            default_list(scaling_list(s, size_id, m), size_id, m);
    memset(s->dc16, 16, sizeof s->dc16);
    memset(s->dc32, 16, sizeof s->dc32);
}
static enum hfe_status scaling_data(struct bits *b, struct hfe_scaling *s) {
    for (unsigned size_id = 0; size_id < 4; size_id++) {
        unsigned step = size_id == 3 ? 3 : 1, count = size_id ? 64 : 16;
        for (unsigned m = 0; m < 6; m += step) {
            uint8_t *list = scaling_list(s, size_id, m);
            if (!flag(b)) {
                uint32_t delta = hfe_ue(b, m / step) * step;
                GOOD(b);
                if (delta) memcpy(list, scaling_list(s, size_id, m - delta), count);
                else default_list(list, size_id, m);
                if (size_id > 1)
                    *scaling_dc(s, size_id, m) = delta ? *scaling_dc(s, size_id, m - delta) : 16;
                continue;
            }
            int32_t next = 8;
            if (size_id > 1) {
                next = hfe_se(b, -7, 247) + 8;
                *scaling_dc(s, size_id, m) = next;
            }
            for (unsigned i = 0; i < count; i++) {
                next = (next + hfe_se(b, -128, 127) + 256) & 255;
                NEED(next, SYNTAX);
                list[i] = next;
            }
            GOOD(b);
        }
    }
    return HFE_OK;
}

// 7.3.7 and 7.4.8. index == count means the set is in a slice header.
enum hfe_status hfe_parse_rps(struct bits *b, const struct hfe_rps *sets, unsigned index,
                              unsigned count, struct hfe_rps *out) {
    struct hfe_rps r = {0};
    if (index && flag(b)) {
        uint32_t back = index == count ? hfe_ue(b, index - 1) + 1 : 1;
        bool sign = flag(b);
        int32_t shift = hfe_ue(b, 32767) + 1;
        GOOD(b);
        if (sign) shift = -shift;
        const struct hfe_rps *ref = &sets[index - back];
        unsigned n = ref->negative + ref->positive;
        uint32_t used = 0, keep = 0;
        for (unsigned j = 0; j <= n; j++) {
            bool u = flag(b), k = u || flag(b);
            used |= (uint32_t)u << j;
            keep |= (uint32_t)k << j;
        }
        GOOD(b);
        // Entry j < n is ref->delta[j] + shift, entry n is shift alone. Walk
        // them from the nearest to the farthest on each side of zero.
        unsigned total = 0;
        for (unsigned side = 0; side < 2; side++) {
            for (unsigned step = 0; step <= n; step++) {
                unsigned j;
                if (!side)  // farthest positive .. nearest positive, shift, negatives
                    j = step < ref->positive ? n - 1 - step : step == ref->positive ? n :
                        step - ref->positive - 1;
                else        // farthest negative .. nearest negative, shift, positives
                    j = step < ref->negative ? ref->negative - 1u - step :
                        step == ref->negative ? n : step - 1;
                int32_t delta = (j == n ? 0 : ref->delta[j]) + shift;
                if (!(keep >> j & 1) || (side ? delta <= 0 : delta >= 0)) continue;
                NEED(total < 16, SYNTAX);
                r.delta[total] = delta;
                r.used |= (used >> j & 1) << total;
                total++;
                if (side) r.positive++; else r.negative++;
            }
        }
    } else {
        r.negative = hfe_ue(b, 16);
        r.positive = hfe_ue(b, 16u - r.negative);
        int32_t delta = 0;
        for (unsigned i = 0; i < (unsigned)r.negative + r.positive; i++) {
            if (i == r.negative) delta = 0;
            int32_t step = hfe_ue(b, 32767) + 1;
            delta += i < r.negative ? -step : step;
            r.delta[i] = delta;
            r.used |= flag(b) << i;
        }
        GOOD(b);
    }
    for (unsigned i = 0; i < (unsigned)r.negative + r.positive; i++)
        NEED(r.delta[i] >= -32768 && r.delta[i] <= 32767, SYNTAX);
    *out = r;
    return HFE_OK;
}

static void parse_vui(struct bits *b, struct hfe_vui *v, unsigned sub_layers) {
    if (flag(b)) {
        v->aspect_idc = hfe_u(b, 8);
        if (v->aspect_idc == 255) { v->sar_width = hfe_u(b, 16); v->sar_height = hfe_u(b, 16); }
    }
    if (flag(b)) flag(b);
    if (flag(b)) {
        v->video_format = hfe_u(b, 3);
        v->full_range = flag(b);
        if (flag(b)) {
            v->primaries = hfe_u(b, 8);
            v->transfer = hfe_u(b, 8);
            v->matrix = hfe_u(b, 8);
        }
    }
    if (flag(b)) { v->chroma_loc_top = hfe_ue(b, 5); v->chroma_loc_bottom = hfe_ue(b, 5); }
    flag(b);
    v->field_seq = flag(b);
    flag(b);
    if (flag(b)) for (unsigned i = 0; i < 4; i++) v->window[i] = hfe_ue(b, 65535);
    if (flag(b)) {
        v->has_timing = 1;
        v->tick = hfe_u(b, 32);
        v->time_scale = hfe_u(b, 32);
        if (flag(b)) hfe_ue(b, ANY);
        if (flag(b)) hrd(b, true, sub_layers);
    }
    if (flag(b)) {
        skip(b, 3);
        hfe_ue(b, 4095); hfe_ue(b, 16); hfe_ue(b, 16); hfe_ue(b, 15); hfe_ue(b, 15);
    }
}

enum hfe_status hfe_parse_sps(struct bits *b, struct hfe_sps *s, uint32_t max_level) {
    memset(s, 0, sizeof *s);
    s->vps_id = hfe_u(b, 4);
    s->max_sub_layers = hfe_u(b, 3) + 1;
    flag(b);
    NEED(s->max_sub_layers <= 7, SYNTAX);
    struct profile p;
    profile_tier_level(b, &p, s->max_sub_layers);
    s->id = hfe_ue(b, 15);
    s->chroma_idc = hfe_ue(b, 3);
    GOOD(b);
    s->profile_idc = p.idc;
    s->high_tier = p.tier;
    s->level_idc = p.level;
    NEED(s->chroma_idc == 1, CHROMA);
    NEED(!p.space && ((p.idc >= 1 && p.idc <= 3) || (p.compatible >> 28 & 7)), PROFILE);
    NEED(p.level <= max_level, LEVEL);
    uint32_t width = hfe_ue(b, ANY), height = hfe_ue(b, ANY);
    if (flag(b)) for (unsigned i = 0; i < 4; i++) s->crop[i] = 2 * hfe_ue(b, 32767);
    s->depth_luma = hfe_ue(b, 8) + 8;
    s->depth_chroma = hfe_ue(b, 8) + 8;
    GOOD(b);
    NEED(s->depth_luma == s->depth_chroma && (s->depth_luma == 8 || s->depth_luma == 10), BIT_DEPTH);
    NEED(width >= 16 && height >= 16 && width <= HFE_MAX_SIDE && height <= HFE_MAX_SIDE &&
         width * height <= HFE_MAX_LUMA, SIZE);
    NEED(s->crop[0] + s->crop[1] < width && s->crop[2] + s->crop[3] < height, SYNTAX);
    s->width = width;
    s->height = height;
    s->log2_poc_lsb = hfe_ue(b, 12) + 4;
    for (unsigned i = flag(b) ? 0 : s->max_sub_layers - 1u; i < s->max_sub_layers; i++) {
        uint32_t dpb = hfe_ue(b, 15), reorder = hfe_ue(b, dpb);
        // Highest sub-layer wins: every temporal layer is decoded.
        NEED(dpb + 1 >= s->max_dpb && reorder >= s->max_reorder, SYNTAX);
        s->max_dpb = dpb + 1;
        s->max_reorder = reorder;
        s->max_latency_plus1 = hfe_ue(b, ANY);
    }
    s->log2_min_cb = hfe_ue(b, 3) + 3;
    uint32_t ctb = s->log2_min_cb + hfe_ue(b, 3);
    s->log2_min_tb = hfe_ue(b, 3) + 2;
    uint32_t max_tb = s->log2_min_tb + hfe_ue(b, 3);
    GOOD(b);
    NEED(ctb <= 6 && s->log2_min_tb < s->log2_min_cb && max_tb <= 5 && max_tb <= ctb, SYNTAX);
    NEED(ctb >= 4, CTB_SIZE);
    NEED(!((width | height) & ((1u << s->log2_min_cb) - 1)), SYNTAX);
    s->log2_ctb = ctb;
    s->log2_max_tb = max_tb;
    s->ctb_cols = (width + (1u << ctb) - 1) >> ctb;
    s->ctb_rows = (height + (1u << ctb) - 1) >> ctb;
    s->depth_inter = hfe_ue(b, ctb - s->log2_min_tb);
    s->depth_intra = hfe_ue(b, ctb - s->log2_min_tb);
    s->scaling_enabled = flag(b);
    if (s->scaling_enabled) {
        hfe_default_scaling(&s->scaling);
        if (flag(b)) TRY(scaling_data(b, &s->scaling));
    }
    s->amp = flag(b);
    s->sao = flag(b);
    s->pcm = flag(b);
    // Without PCM the hardware word still holds the smallest legal values.
    s->pcm_depth_luma = s->pcm_depth_chroma = 1;
    s->log2_min_pcm = s->log2_max_pcm = 3;
    if (s->pcm) {
        s->pcm_depth_luma = hfe_u(b, 4) + 1;
        s->pcm_depth_chroma = hfe_u(b, 4) + 1;
        s->log2_min_pcm = hfe_ue(b, 2) + 3;
        s->log2_max_pcm = s->log2_min_pcm + hfe_ue(b, 2);
        s->pcm_filter_off = flag(b);
        unsigned low = s->log2_min_cb < 5 ? s->log2_min_cb : 5, high = ctb < 5 ? ctb : 5;
        NEED(s->pcm_depth_luma <= s->depth_luma && s->pcm_depth_chroma <= s->depth_chroma &&
             s->log2_min_pcm >= low && s->log2_max_pcm <= high, SYNTAX);
    }
    s->rps_count = hfe_ue(b, 64);
    GOOD(b);
    for (unsigned i = 0; i < s->rps_count; i++)
        TRY(hfe_parse_rps(b, s->rps, i, s->rps_count, &s->rps[i]));
    s->long_term = flag(b);
    if (s->long_term) {
        s->lt_count = hfe_ue(b, 32);
        for (unsigned i = 0; i < s->lt_count; i++) {
            s->lt_lsb[i] = hfe_u(b, s->log2_poc_lsb);
            s->lt_used |= (uint32_t)flag(b) << i;
        }
    }
    s->temporal_mvp = flag(b);
    s->strong_intra = flag(b);
    if (flag(b)) parse_vui(b, &s->vui, s->max_sub_layers);
    if (flag(b)) {
        // range, multilayer, 3D, screen content, then four ignorable bits
        uint32_t e = hfe_u(b, 8);
        NEED(!(e & 0xb0), EXTENSION);
        if (e & 0x40) flag(b);
    }
    GOOD(b);
    s->valid = 1;
    return HFE_OK;
}

enum hfe_status hfe_parse_pps(struct bits *b, struct hfe_pps *p) {
    memset(p, 0, sizeof *p);
    p->id = hfe_ue(b, 63);
    p->sps_id = hfe_ue(b, 15);
    p->dependent_slices = flag(b);
    p->output_flag = flag(b);
    p->extra_bits = hfe_u(b, 3);
    p->sign_hiding = flag(b);
    p->cabac_init = flag(b);
    p->refs0 = hfe_ue(b, 14) + 1;
    p->refs1 = hfe_ue(b, 14) + 1;
    p->init_qp = 26 + hfe_se(b, -38, 25);   // exact bound needs the SPS
    p->constrained_intra = flag(b);
    p->transform_skip = flag(b);
    p->cu_qp_delta = flag(b);
    if (p->cu_qp_delta) p->qp_delta_depth = hfe_ue(b, 3);
    p->cb_offset = hfe_se(b, -12, 12);
    p->cr_offset = hfe_se(b, -12, 12);
    p->slice_chroma_qp = flag(b);
    p->weighted = flag(b);
    p->weighted_bi = flag(b);
    p->transquant_bypass = flag(b);
    p->tiles = flag(b);
    p->wavefront = flag(b);
    p->cols = p->rows = p->uniform = 1;
    GOOD(b);
    NEED(!p->tiles || !p->wavefront, TILES_AND_WPP);
    if (p->tiles) {
        uint32_t cols = hfe_ue(b, 4095), rows = hfe_ue(b, 4095);
        GOOD(b);
        NEED(cols < HFE_MAX_COLS && rows < HFE_MAX_ROWS, TILE_COUNT);
        NEED(cols || rows, SYNTAX);
        p->cols = cols + 1;
        p->rows = rows + 1;
        p->uniform = flag(b);
        if (!p->uniform) {
            for (uint32_t i = 0; i < cols; i++) p->col_width[i] = hfe_ue(b, 255) + 1;
            for (uint32_t i = 0; i < rows; i++) p->row_height[i] = hfe_ue(b, 255) + 1;
        }
        p->across_tiles = flag(b);
    }
    p->across_slices = flag(b);
    if (flag(b)) {
        p->deblock_override = flag(b);
        p->deblock_off = flag(b);
        if (!p->deblock_off) { p->beta = hfe_se(b, -6, 6); p->tc = hfe_se(b, -6, 6); }
    }
    p->scaling_present = flag(b);
    if (p->scaling_present) TRY(scaling_data(b, &p->scaling));
    p->lists_modification = flag(b);
    p->log2_merge = hfe_ue(b, 4) + 2;
    p->header_extension = flag(b);
    if (flag(b)) NEED(!(hfe_u(b, 8) & 0xf0), EXTENSION);
    GOOD(b);
    p->valid = 1;
    return HFE_OK;
}
