/*
 * dtv_hevc_regs.c:
 * the two register lists of a picture (hfe_registers): what phase one writes through the
 * hardware command FIFO and what phase two writes from the processor, and the address rules
 * checked before: every window 64-byte aligned and in range, and whatever the job writes
 * apart from everything else the job reads.
 *
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2,
 * drivers/video/hevc_regs.c).  Only the include names changed: the code and its style are
 * Pectin's, and so are the rules it encodes, which Pectin's tests established on the same chip.
 *
 * SPDX-License-Identifier: MIT
 */
// Register fields extracted from media/hevc/lib/emit.c.
#include "dtv_hevcfe.h"
#define NEED(condition, code) do { if (!(condition)) return HFE_E_##code; } while (0)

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
