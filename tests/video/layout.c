/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, tests/hevc/layout.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: the front end's header is that of tools/video/hevc/lib; nothing else. The
 * program runs only inside the sandbox that refuses WindowServer (guard.h).
 */
#include "guard.h"
// Exercise all SAND stripe and row transitions in both pixel formats.
#include "../../tools/video/hevc/lib/hevcfe.h"
#include <assert.h>

static void check(uint32_t w, uint32_t h, uint32_t depth) {
    struct hfe_sizes z;
    enum hfe_status status = hfe_sizes(w, h, depth, &z);
    if (w * h > HFE_MAX_LUMA) {
        assert(status == HFE_E_SIZE);
        return;
    }
    assert(status == HFE_OK);
    uint32_t stripe = depth == 8 ? 128 : 96;
    assert(z.columns * stripe >= w && (z.columns - 1) * stripe < w);
    uint32_t lines = z.chroma_offset / 128;
    assert(lines % 16 == 0 && lines >= h && lines < h + 16);
    assert(z.chroma_offset == lines * 128);
    assert(z.column_height * 2 == lines * 3);
    assert(z.luma_pitch == z.column_height * 128);
    assert(z.output == z.columns * z.luma_pitch);
    assert(z.motion_pitch % 64 == 0 && z.motion_pitch >= z.columns * stripe);
    assert(z.motion_pitch < z.columns * stripe + 64);
    assert(z.motion == z.motion_pitch * 4 * ((h + 63) / 64));
    assert(z.fifo == 65536);
    uint32_t samples = z.columns * stripe * lines;
    assert(z.prediction % 16384 == 0 && z.prediction * 8 >= samples * 3);
    assert(z.coefficients % 16384 == 0 && z.coefficients * 2 >= samples * 3);
    assert(z.bitstream % 16384 == 0 && z.bitstream <= 16 * 1024 * 1024);
    assert(z.bitstream * 64 >= samples * (depth == 8 ? 36 : 45));
    if (samples <= 1u << 20) assert(z.bitstream * 2 >= samples * 3);
    if (h > 16) {
        struct hfe_sizes prev;
        assert(hfe_sizes(w, h - 1, depth, &prev) == HFE_OK);
        assert(z.bitstream >= prev.bitstream);
        assert(z.prediction >= prev.prediction && z.coefficients >= prev.coefficients);
    }
}

int main(void) {
    struct hfe_sizes z;

    if (!windowserver_refused())
        return 4;
    assert(hfe_sizes(16, 16, 8, NULL) == HFE_E_ARGUMENT);
    assert(hfe_sizes(16, 16, 9, &z) == HFE_E_BIT_DEPTH);
    assert(hfe_sizes(15, 16, 8, &z) == HFE_E_SIZE);
    assert(hfe_sizes(16, 0, 10, &z) == HFE_E_SIZE);
    assert(hfe_sizes(UINT32_MAX, UINT32_MAX, 8, &z) == HFE_E_SIZE);
    assert(hfe_sizes(16, 4097, 10, &z) == HFE_E_SIZE);
    for (unsigned d = 8; d <= 10; d += 2)
        for (unsigned w = 16; w <= HFE_MAX_SIDE; w++)
            for (unsigned h = 16; h <= HFE_MAX_SIDE; h += 16) {
                check(w, h, d);
                if (h < HFE_MAX_SIDE) check(w, h + 1, d);
            }
}
