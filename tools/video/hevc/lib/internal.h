/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/lib/internal.h);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
#ifndef HEVCFE_INTERNAL_H
#define HEVCFE_INTERNAL_H
#include "hevcfe.h"
#include <string.h>

enum { SLICE_B = 0, SLICE_P = 1, SLICE_I = 2 };
enum {
    NAL_RADL_N = 6, NAL_RASL_N = 8, NAL_RASL_R = 9, NAL_BLA_W_LP = 16, NAL_BLA_N_LP = 18,
    NAL_IDR_W_RADL = 19, NAL_IDR_N_LP = 20, NAL_CRA = 21,
    NAL_VPS = 32, NAL_SPS, NAL_PPS, NAL_AUD, NAL_EOS, NAL_EOB
};

// Bit reader over an encoded NAL. It drops emulation prevention bytes but
// keeps the position in the encoded stream. Errors are sticky.
struct bits {
    const uint8_t *data;
    size_t size, pos;
    uint32_t zeros, left, byte;
    bool bad;
};
uint32_t hfe_u(struct bits *b, unsigned n);
uint32_t hfe_ue(struct bits *b, uint32_t max);
int32_t hfe_se(struct bits *b, int32_t min, int32_t max);
static inline void bits_open(struct bits *b, const uint8_t *data, size_t size) {
    *b = (struct bits){.data = data, .size = size};
}
static inline unsigned ceil_log2(uint32_t v) {  // v >= 1
    unsigned n = 0;
    while ((1ull << n) < v) n++;
    return n;
}

#define TRY(expression) do { enum hfe_status s_ = (expression); if (s_) return s_; } while (0)
#define NEED(condition, code) do { if (!(condition)) return HFE_E_##code; } while (0)
#define GOOD(b) NEED(!(b)->bad, SYNTAX)

enum hfe_status hfe_parse_vps(struct bits *b, struct hfe_vps *v);
enum hfe_status hfe_parse_sps(struct bits *b, struct hfe_sps *s, uint32_t max_level);
enum hfe_status hfe_parse_pps(struct bits *b, struct hfe_pps *p);
enum hfe_status hfe_parse_rps(struct bits *b, const struct hfe_rps *sets, unsigned index,
                              unsigned count, struct hfe_rps *out);
enum hfe_status hfe_parse_slice(const struct hfe_decoder *d, const uint8_t *nal, size_t size,
                                const struct hfe_slice *previous, struct hfe_slice *h,
                                struct hfe_rps *rps);
void hfe_default_scaling(struct hfe_scaling *s);

void hfe_emit_segment(struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_sps *s,
                      const struct hfe_pps *p, const struct hfe_slice *h, uint64_t iova);
void hfe_emit_end(struct hfe_decoder *d, struct hfe_fifo *f, const struct hfe_sps *s,
                  const struct hfe_pps *p, uint32_t x, uint32_t y, bool picture_end);
uint32_t hfe_config2(const struct hfe_sps *s, const struct hfe_pps *p, bool mvp, bool motion);
#endif
