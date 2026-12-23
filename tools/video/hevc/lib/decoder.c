/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/lib/decoder.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
// Picture order count, reference picture sets, decoded picture buffer, output
// order and slice partition checks. H.265 clauses 8.1.3, 8.3 and C.5.2.
#include "internal.h"

const char *hfe_status_text(enum hfe_status s) {
    static const char *const text[] = {
#define HFE_X(name, words) #name ": " words,
        HFE_STATUS_LIST(HFE_X)
#undef HFE_X
    };
    return (unsigned)s < HFE_STATUS_COUNT ? text[s] : "unknown status";
}

enum hfe_status hfe_init(struct hfe_decoder *d, const struct hfe_config *c) {
    NEED(d && c && c->slots && c->slots <= HFE_MAX_SLOTS && c->max_level_idc <= 186, ARGUMENT);
    memset(d, 0, sizeof *d);
    d->config = *c;
    if (!d->config.max_level_idc) d->config.max_level_idc = 153;
    d->need_irap = d->sequence_start = 1;
    return HFE_OK;
}
const struct hfe_sps *hfe_active_sps(const struct hfe_decoder *d) {
    return d->active_generation ? &d->sps[d->active_sps] : 0;
}
bool hfe_starts_picture(const uint8_t *nal, size_t size) {
    return size > 2 && (nal[0] >> 1) < 32 && !(nal[0] & 1) && !(nal[1] >> 3) && nal[2] >> 7;
}

// Output queue. A slot can be in it only once, so it never overflows.
static bool next_wanted(const struct hfe_decoder *d, unsigned *slot) {
    bool found = false;
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++)
        if (d->dpb[i].wanted && (!found || d->dpb[i].poc < d->dpb[*slot].poc)) { *slot = i; found = true; }
    return found;
}
static void output_one(struct hfe_decoder *d, unsigned slot) {
    struct hfe_frame *f = &d->dpb[slot];
    struct hfe_output *o = &d->output[(d->output_head + d->output_count++) % HFE_MAX_SLOTS];
    const struct hfe_sps *s = &d->sps[d->active_sps];
    *o = (struct hfe_output){.serial = f->serial, .poc = f->poc, .slot = slot,
        .width = s->width, .height = s->height, .depth = s->depth_luma, .vui = s->vui};
    memcpy(o->crop, s->crop, sizeof o->crop);
    f->wanted = 0;
    f->held = 1;
}
static void output_all(struct hfe_decoder *d) {
    unsigned slot = 0;
    while (next_wanted(d, &slot)) output_one(d, slot);
}
static bool too_many_waiting(const struct hfe_decoder *d, const struct hfe_sps *s) {
    unsigned count = 0;
    bool late = false;
    uint64_t latency = (uint64_t)s->max_reorder + s->max_latency_plus1 - 1;
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++)
        if (d->dpb[i].wanted) {
            count++;
            if (s->max_latency_plus1 && d->dpb[i].latency >= latency) late = true;
        }
    return count > s->max_reorder || late;
}
bool hfe_next_output(struct hfe_decoder *d, struct hfe_output *o) {
    if (!d->output_count) return false;
    *o = d->output[d->output_head];
    d->output_head = (d->output_head + 1) % HFE_MAX_SLOTS;
    d->output_count--;
    return true;
}
static void recycle(struct hfe_frame *f) {
    if (!f->reference && !f->wanted && !f->held) *f = (struct hfe_frame){0};
}
enum hfe_status hfe_release(struct hfe_decoder *d, uint32_t slot) {
    NEED(slot < HFE_MAX_SLOTS && d->dpb[slot].held, ARGUMENT);
    for (unsigned i = 0; i < d->output_count; i++)  // still queued
        NEED(d->output[(d->output_head + i) % HFE_MAX_SLOTS].slot != slot, ARGUMENT);
    d->dpb[slot].held = 0;
    recycle(&d->dpb[slot]);
    return HFE_OK;
}
void hfe_resync(struct hfe_decoder *d) {
    d->busy = 0;
    d->need_irap = d->sequence_start = 1;
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++) {
        d->dpb[i].reference = 0;
        recycle(&d->dpb[i]);
    }
}
void hfe_flush(struct hfe_decoder *d) {
    output_all(d);
    hfe_resync(d);
}

static bool same_rps(const struct hfe_rps *a, const struct hfe_rps *b) {
    if (a->negative != b->negative || a->positive != b->positive || a->used != b->used) return false;
    return !memcmp(a->delta, b->delta, sizeof a->delta);
}

// 8.3.1 and 8.3.2. Lists the references in the order StCurrBefore,
// StCurrAfter, LtCurr, then the kept ones that this picture does not use.
// The hardware entry number is the position in this list.
static int find(const struct hfe_frame *dpb, int64_t poc, uint32_t mask) {
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++)
        if (dpb[i].reference && (mask == UINT32_MAX ? dpb[i].poc == poc :
                                 ((uint32_t)dpb[i].poc & mask) == poc)) return i;
    return -1;
}
static enum hfe_status references(struct hfe_decoder *d, const struct hfe_sps *s,
                                  const struct hfe_slice *h, const struct hfe_rps *rps,
                                  struct hfe_frame *dpb, struct hfe_picture *p) {
    int slots[5][16];
    unsigned count[5] = {0};
    uint32_t lsb = (1u << s->log2_poc_lsb) - 1;
    for (unsigned i = 0; i < h->lt_count; i++) {
        bool msb = h->lt_msb_present >> i & 1, used = h->lt_used >> i & 1;
        int64_t poc = h->lt_lsb[i];
        if (msb) poc += (int64_t)p->poc - (p->poc & lsb) - h->lt_cycle[i] * ((int64_t)lsb + 1);
        unsigned set = used ? 2 : 4;
        slots[set][count[set]++] = find(dpb, poc, msb ? UINT32_MAX : lsb);
    }
    // Marked before the short term search, and for good.
    for (unsigned set = 2; set < 5; set += 2)
        for (unsigned i = 0; i < count[set]; i++)
            if (slots[set][i] >= 0) dpb[slots[set][i]].reference = 2;
    for (unsigned i = 0; i < (unsigned)rps->negative + rps->positive; i++) {
        unsigned set = !(rps->used >> i & 1) ? 3 : i >= rps->negative;
        int k = -1;
        for (unsigned j = 0; j < HFE_MAX_SLOTS; j++)
            if (dpb[j].reference == 1 && dpb[j].poc == (int64_t)p->poc + rps->delta[i]) k = j;
        slots[set][count[set]++] = k;
    }
    uint32_t seen = 0;
    for (unsigned set = 0; set < 5; set++)
        for (unsigned i = 0; i < count[set]; i++) {
            int k = slots[set][i];
            NEED(k >= 0 || set >= 3, MISSING_REFERENCE);
            if (k < 0) continue;    // unused by this picture, may have been lost
            NEED(!(seen >> k & 1), SYNTAX);
            seen |= 1u << k;
            unsigned n = p->ref_count++;
            p->ref_slot[n] = k;
            p->ref_poc[n] = dpb[k].poc;
            if (set == 2 || set == 4) p->ref_long |= 1u << n;
        }
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++) if (!(seen >> i & 1)) dpb[i].reference = 0;
    for (unsigned i = 0; i < p->ref_count; i++)
        dpb[p->ref_slot[i]].reference = p->ref_long >> i & 1 ? 2 : 1;
    d->saved_before = count[0];
    d->saved_after = count[1];
    d->saved_lt = count[2];
    return HFE_OK;
}

static enum hfe_status start_picture(struct hfe_decoder *d, const struct hfe_slice *h,
                                     const struct hfe_rps *rps) {
    const struct hfe_pps *p = &d->pps[h->pps_id];
    const struct hfe_sps *s = &d->sps[p->sps_id];
    bool irap = h->nal_type >= 16 && h->nal_type <= 23;
    bool fresh = irap && (d->sequence_start || h->nal_type < NAL_CRA); // NoRaslOutputFlag
    NEED(fresh || !d->need_irap, NEED_IRAP);
    NEED(fresh || (d->active_sps == p->sps_id && d->active_generation == s->generation),
         PARAMETER_CHANGE);
    NEED(p->qp_delta_depth <= s->log2_ctb - s->log2_min_cb && p->log2_merge <= s->log2_ctb, SYNTAX);

    // 8.3.1
    int64_t poc = h->poc_lsb;
    if (!fresh) {
        int64_t range = 1ll << s->log2_poc_lsb, previous = d->prev_tid0_poc;
        int64_t low = previous & (range - 1), high = previous - low;
        if (poc < low && low - poc >= range / 2) high += range;
        else if (poc > low && poc - low > range / 2) high -= range;
        poc += high;
    }
    NEED(poc >= INT32_MIN && poc <= INT32_MAX, SYNTAX);

    // 6.5.1
    uint16_t col_bd[HFE_MAX_COLS + 1] = {0}, row_bd[HFE_MAX_ROWS + 1] = {0};
    for (unsigned i = 0; i < p->cols; i++)
        col_bd[i + 1] = p->uniform ? (i + 1) * s->ctb_cols / p->cols :
            i + 1 < p->cols ? col_bd[i] + p->col_width[i] : s->ctb_cols;
    for (unsigned i = 0; i < p->rows; i++)
        row_bd[i + 1] = p->uniform ? (i + 1) * s->ctb_rows / p->rows :
            i + 1 < p->rows ? row_bd[i] + p->row_height[i] : s->ctb_rows;
    for (unsigned i = 0; i < p->cols; i++) NEED(col_bd[i] < col_bd[i + 1], SYNTAX);
    for (unsigned i = 0; i < p->rows; i++) NEED(row_bd[i] < row_bd[i + 1], SYNTAX);

    // Work on a copy until nothing can fail any more.
    struct hfe_frame dpb[HFE_MAX_SLOTS];
    memcpy(dpb, d->dpb, sizeof dpb);
    struct hfe_picture pic = {.serial = d->serial + 1, .poc = (int32_t)poc, .irap = irap,
        .width = s->width, .height = s->height, .ctb_rows = s->ctb_rows, .depth = s->depth_luma,
        .log2_ctb = s->log2_ctb, .shown = h->output};
    if (fresh) for (unsigned i = 0; i < HFE_MAX_SLOTS; i++) dpb[i].reference = 0;
    TRY(references(d, s, h, rps, dpb, &pic));

    // C.5.2.2: what leaves the buffer before this picture enters it.
    bool first_ever = !d->serial;
    bool drop = fresh && !first_ever && (h->nal_type == NAL_CRA ? d->config.drop_prior_on_cra :
                                         h->no_prior_output);
    uint32_t out[HFE_MAX_SLOTS], outs = 0, full = 0;
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++) {
        if (drop) dpb[i].wanted = 0;
        full += dpb[i].reference || dpb[i].wanted;
    }
    for (;;) {
        unsigned waiting = 0, best = 0;
        bool late = false;
        uint64_t latency = (uint64_t)s->max_reorder + s->max_latency_plus1 - 1;
        for (unsigned i = 0; i < HFE_MAX_SLOTS; i++)
            if (dpb[i].wanted) {
                if (!waiting++ || dpb[i].poc < dpb[best].poc) best = i;
                if (s->max_latency_plus1 && dpb[i].latency >= latency) late = true;
            }
        if (!waiting || !(fresh || waiting > s->max_reorder || late || full >= s->max_dpb)) break;
        dpb[best].wanted = 0;
        dpb[best].held = 1;
        out[outs++] = best;
        if (!dpb[best].reference) full--;
    }
    unsigned slot = 0;
    while (slot < d->config.slots && (dpb[slot].reference || dpb[slot].wanted || dpb[slot].held)) slot++;
    if (slot == d->config.slots) {
        // Pictures that just became ready may be what the caller must show
        // and release. Hand them out, all else stays as it was.
        for (uint32_t i = 0; i < outs; i++) output_one(d, out[i]);
        return HFE_E_NO_SLOT;
    }

    // Commit.
    for (uint32_t i = 0; i < outs; i++) output_one(d, out[i]);
    memcpy(d->dpb, dpb, sizeof dpb);
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++) recycle(&d->dpb[i]);
    pic.slot = slot;
    pic.write_motion = s->temporal_mvp && ((h->nal_type & 1) || h->nal_type >= 16 ||
                                           h->temporal_id + 1 < s->max_sub_layers);
    // Unused hardware entries repeat the last reference, or the frame itself.
    for (unsigned i = pic.ref_count; i < HFE_MAX_REFS; i++)
        pic.ref_slot[i] = pic.ref_count ? pic.ref_slot[pic.ref_count - 1] : slot;
    pic.config2 = hfe_config2(s, p, h->temporal_mvp, pic.write_motion);
    d->picture = pic;
    memcpy(d->col_bd, col_bd, sizeof col_bd);
    memcpy(d->row_bd, row_bd, sizeof row_bd);
    d->serial++;
    d->busy = 1;
    d->has_col = 0;
    d->fifo_count = 0;
    if (fresh) {
        d->active_sps = p->sps_id;
        d->active_generation = s->generation;
    }
    if (irap) d->skip_rasl = fresh;
    d->need_irap = d->sequence_start = 0;
    bool sub_layer_unused = h->nal_type < 16 && !(h->nal_type & 1);
    if (!h->temporal_id && !sub_layer_unused &&
        !(h->nal_type >= NAL_RADL_N && h->nal_type <= NAL_RASL_R)) d->prev_tid0_poc = pic.poc;
    return HFE_OK;
}

// 8.3.4 with the entry numbers of references().
static void reference_lists(const struct hfe_decoder *d, struct hfe_slice *h) {
    unsigned before = d->saved_before, after = d->saved_after, lt = d->saved_lt;
    unsigned total = before + after + lt;
    for (unsigned l = 0; l < 2; l++)
        for (unsigned i = 0; i < h->refs[l]; i++) {
            unsigned k = h->modified[l] ? h->entry[l][i] : i % total;
            if (l && k < after) k += before;
            else if (l && k < before + after) k -= after;
            h->list[l][i] = k;
        }
}

static uint32_t to_tile_scan(const struct hfe_decoder *d, const struct hfe_sps *s,
                             uint32_t x, uint32_t y, unsigned *tile, uint32_t *tile_end,
                             uint32_t *tile_start) {
    unsigned c = 0, r = 0;
    while (x >= d->col_bd[c + 1]) c++;
    while (y >= d->row_bd[r + 1]) r++;
    uint32_t w = d->col_bd[c + 1] - d->col_bd[c], h = d->row_bd[r + 1] - d->row_bd[r];
    uint32_t start = (uint32_t)d->row_bd[r] * s->ctb_cols + (uint32_t)d->col_bd[c] * h;
    *tile = r * HFE_MAX_COLS + c;
    *tile_start = start;
    *tile_end = start + w * h;
    return start + (y - d->row_bd[r]) * w + (x - d->col_bd[c]);
}
static void from_tile_scan(const struct hfe_decoder *d, const struct hfe_sps *s,
                           const struct hfe_pps *p, uint32_t ts, uint32_t *x, uint32_t *y) {
    unsigned r = 0, c = 0;
    while (ts >= (uint32_t)d->row_bd[r + 1] * s->ctb_cols) r++;
    uint32_t h = d->row_bd[r + 1] - d->row_bd[r];
    ts -= (uint32_t)d->row_bd[r] * s->ctb_cols;
    while (c + 1 < p->cols && ts >= d->col_bd[c + 1] * h) c++;
    ts -= d->col_bd[c] * h;
    uint32_t w = d->col_bd[c + 1] - d->col_bd[c];
    *x = d->col_bd[c] + ts % w;
    *y = d->row_bd[r] + ts / w;
}

// 6.3.1 and 7.4.7.1: CTBs [from, to) in tile scan form a slice or segment.
static bool legal_run(const struct hfe_decoder *d, const struct hfe_sps *s, const struct hfe_pps *p,
                      uint32_t from, uint32_t to) {
    uint32_t x0, y0, x1, y1, s0, e0, s1, e1;
    unsigned t0, t1;
    from_tile_scan(d, s, p, from, &x0, &y0);
    from_tile_scan(d, s, p, to - 1, &x1, &y1);
    if (p->wavefront) return !x0 || y0 == y1;
    to_tile_scan(d, s, x0, y0, &t0, &e0, &s0);
    to_tile_scan(d, s, x1, y1, &t1, &e1, &s1);
    return t0 == t1 || (from == s0 && to == e1);
}

static enum hfe_status end_segment(struct hfe_decoder *d, struct hfe_fifo *f, uint32_t next_ts,
                                   bool slice_ends, bool picture_ends) {
    const struct hfe_pps *p = &d->pps[d->first_slice.pps_id];
    const struct hfe_sps *s = &d->sps[p->sps_id];
    NEED(next_ts > d->start_ts, PARTITION);
    NEED(legal_run(d, s, p, d->start_ts, next_ts), PARTITION);
    if (slice_ends) NEED(legal_run(d, s, p, d->slice_start_ts, next_ts), PARTITION);
    uint32_t x, y;
    from_tile_scan(d, s, p, next_ts - 1, &x, &y);
    hfe_emit_end(d, f, s, p, x, y, picture_ends);
    return HFE_OK;
}

static enum hfe_status slice(struct hfe_decoder *d, const uint8_t *nal, size_t size,
                             uint64_t iova, struct hfe_fifo *f) {
    unsigned type = nal[0] >> 1 & 63;
    bool first = size > 2 && nal[2] >> 7;
    if ((type == NAL_RASL_N || type == NAL_RASL_R) && d->skip_rasl && !d->sequence_start) {
        if (d->busy) return first ? HFE_E_STATE : HFE_E_SLICE_MISMATCH;
        return HFE_SKIPPED;     // 8.1.3: refers to pictures before the IRAP
    }
    NEED(first ? !d->busy : d->busy || d->need_irap, STATE);
    if (!first) NEED(d->busy, NEED_IRAP);
    NEED(f && f->entry && iova >= HFE_MIN_IOVA && iova < 1ull << 32 &&
         size <= (1ull << 32) - iova, ARGUMENT);
    struct hfe_slice *h = &d->next;
    struct hfe_rps *rps = &d->next_rps;
    *rps = d->first_rps;
    TRY(hfe_parse_slice(d, nal, size, first ? 0 : &d->slice, h, rps));
    if (first) {
        NEED(!f->count, ARGUMENT);
        TRY(start_picture(d, h, rps));
        d->first_slice = *h;
        d->first_rps = *rps;
    }
    const struct hfe_pps *p = &d->pps[h->pps_id];
    const struct hfe_sps *s = &d->sps[p->sps_id];
    const struct hfe_slice *z = &d->first_slice;
    if (!first) {
        NEED(h->nal_type == z->nal_type && h->temporal_id == z->temporal_id &&
             h->pps_id == z->pps_id && h->no_prior_output == z->no_prior_output, SLICE_MISMATCH);
        NEED(h->dependent || (h->poc_lsb == z->poc_lsb && same_rps(rps, &d->first_rps) &&
             h->output == z->output && h->temporal_mvp == z->temporal_mvp &&
             h->lt_count == z->lt_count && h->lt_used == z->lt_used &&
             h->lt_msb_present == z->lt_msb_present &&
             !memcmp(h->lt_lsb, z->lt_lsb, sizeof h->lt_lsb) &&
             !memcmp(h->lt_cycle, z->lt_cycle, sizeof h->lt_cycle)), SLICE_MISMATCH);
        NEED(d->fifo_count == f->count, ARGUMENT);
    }
    if (d->picture.segments == HFE_MAX_SEGMENTS) return HFE_E_SEGMENT_COUNT;
    if (!h->dependent) {
        reference_lists(d, h);
        if (h->temporal_mvp && h->type != SLICE_I) {
            unsigned r = h->list[!h->from_l0][h->collocated];
            NEED(!d->picture.has_collocated || d->picture.collocated == r, SLICE_MISMATCH);
            NEED(d->dpb[d->picture.ref_slot[r]].motion, NO_MOTION);
            d->picture.has_collocated = 1;
            d->picture.collocated = r;
        }
    }
    unsigned tile;
    uint32_t a, e, ts = to_tile_scan(d, s, h->address % s->ctb_cols, h->address / s->ctb_cols, &tile, &e, &a);
    if (!first) TRY(end_segment(d, f, ts, !h->dependent, false));
    if (!h->dependent) d->slice_start_ts = ts;
    d->start_ts = ts;
    hfe_emit_segment(d, f, s, p, h, iova);
    d->picture.segments++;
    d->slice = *h;
    NEED(f->count <= f->capacity, FIFO_FULL);
    d->fifo_count = f->count;
    return HFE_OK;
}

enum hfe_status hfe_finish(struct hfe_decoder *d, struct hfe_fifo *f, struct hfe_picture *out) {
    NEED(d && f && f->entry && out, ARGUMENT);
    NEED(d->busy, STATE);
    const struct hfe_pps *p = &d->pps[d->first_slice.pps_id];
    const struct hfe_sps *s = &d->sps[p->sps_id];
    enum hfe_status r = f->count != d->fifo_count ? HFE_E_ARGUMENT :
        end_segment(d, f, (uint32_t)s->ctb_cols * s->ctb_rows, true, true);
    if (!r && f->count > f->capacity) r = HFE_E_FIFO_FULL;
    if (r) { hfe_resync(d); return r; }
    d->picture.commands = f->count;
    // C.5.2.3
    for (unsigned i = 0; i < HFE_MAX_SLOTS; i++)
        if (d->dpb[i].wanted && d->picture.shown) d->dpb[i].latency++;
    d->dpb[d->picture.slot] = (struct hfe_frame){.used = 1, .reference = 1,
        .wanted = d->picture.shown, .motion = d->picture.write_motion,
        .poc = d->picture.poc, .serial = d->picture.serial};
    unsigned slot = 0;
    while (too_many_waiting(d, s) && next_wanted(d, &slot)) output_one(d, slot);
    d->busy = 0;
    *out = d->picture;
    return HFE_OK;
}

static enum hfe_status parameter_set(struct hfe_decoder *d, unsigned type, const uint8_t *nal, size_t size) {
    struct bits b;
    bits_open(&b, nal, size);
    hfe_u(&b, 16);
    NEED(!d->busy, STATE);
    if (type == NAL_VPS) {
        struct hfe_vps v;
        TRY(hfe_parse_vps(&b, &v));
        d->vps[v.id] = v;
    } else if (type == NAL_SPS) {
        struct hfe_sps *n = &d->new_sps;
        TRY(hfe_parse_sps(&b, n, d->config.max_level_idc));
        struct hfe_sps *old = &d->sps[n->id];
        n->generation = old->generation;
        if (memcmp(n, old, sizeof *n)) {
            // A sequence in progress keeps its SPS until the next IRAP. The
            // frames still waiting describe themselves with the old one.
            if (d->active_generation && d->active_sps == n->id) output_all(d);
            n->generation = ++d->generation;
            *old = *n;
        }
    } else {
        struct hfe_pps *n = &d->new_pps;
        TRY(hfe_parse_pps(&b, n));
        d->pps[n->id] = *n;
    }
    return HFE_OK;
}

enum hfe_status hfe_nal(struct hfe_decoder *d, const uint8_t *nal, size_t size,
                        uint64_t iova, struct hfe_fifo *fifo) {
    NEED(d && nal && d->config.slots, ARGUMENT);
    if (size < 2 || nal[0] >> 7 || !(nal[1] & 7)) {
        hfe_resync(d);  // it may have been a slice
        return HFE_E_SYNTAX;
    }
    unsigned type = nal[0] >> 1 & 63, layer = (nal[0] & 1) << 5 | nal[1] >> 3;
    if (layer) return HFE_SKIPPED;
    enum hfe_status r = HFE_SKIPPED;
    if (type <= NAL_RASL_R || (type >= NAL_BLA_W_LP && type <= NAL_CRA)) {
        r = slice(d, nal, size, iova, fifo);
        if (r > HFE_SKIPPED && r != HFE_E_NO_SLOT && r != HFE_E_STATE) hfe_resync(d);
    } else if (type >= NAL_VPS && type <= NAL_PPS) {
        r = parameter_set(d, type, nal, size);
    } else if (type == NAL_EOS || type == NAL_EOB) {
        NEED(!d->busy, STATE);
        d->sequence_start = d->need_irap = 1;
        r = HFE_OK;
    }
    return r;
}
