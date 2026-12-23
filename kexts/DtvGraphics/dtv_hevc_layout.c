/*
 * dtv_hevc_layout.c:
 * the sizes of a picture's buffers in the SAND format the decoder writes (stripes of 128
 * samples at 8 bits, 96 at 10): the frame, the motion vectors, the two scratch buffers and
 * the largest bitstream.
 *
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2,
 * drivers/video/hevc_layout.c).  Only the include names changed: the code and its style are
 * Pectin's, and so are the rules it encodes, which Pectin's tests established on the same chip.
 *
 * SPDX-License-Identifier: MIT
 */
#include "dtv_hevcfe.h"

static uint32_t units_for(uint32_t n, uint32_t unit)
{
    return (n + unit - 1u) / unit;
}

enum hfe_status hfe_sizes(uint32_t width, uint32_t height, uint32_t depth,
                          struct hfe_sizes *s)
{
    const uint32_t page = 16384u;
    const uint32_t stripe_bytes = 128u;

    if (!s)
        return HFE_E_ARGUMENT;
    if (depth != 8u && depth != 10u)
        return HFE_E_BIT_DEPTH;
    if (width < 16u || width > HFE_MAX_SIDE ||
        height < 16u || height > HFE_MAX_SIDE ||
        width * height > HFE_MAX_LUMA)
        return HFE_E_SIZE;

    /* Each stripe stores all its luma rows before its chroma rows. */
    const uint32_t stripe_samples = depth == 8u ? 128u : 96u;
    const uint32_t columns = units_for(width, stripe_samples);
    const uint32_t padded_width = columns * stripe_samples;
    const uint32_t rows = units_for(height, 16u) * 16u;
    const uint32_t lines = rows + rows / 2u;
    const uint32_t pitch = lines * stripe_bytes;
    const uint32_t motion_pitch = units_for(padded_width, 64u) * 64u;

    /* Both scratch budgets are exact before page rounding since each
       stripe contains a multiple of eight samples per row. */
    const uint32_t samples = padded_width * rows;
    const uint32_t prediction = samples * 3u / 8u;
    const uint32_t coefficients = samples * 3u / 2u;

    /* Reserve 12 bits per sample for the first 2^20 samples, then four
       or five bits for each additional sample. At up to 9 * 2^20 padded
       samples the average is still at least 9/16 or 45/64 byte each. */
    const uint32_t first = 1u << 20;
    uint32_t bitstream = coefficients;
    if (samples > first)
        bitstream = first * 3u / 2u +
                    (samples - first) / 8u * (depth == 8u ? 4u : 5u);

    *s = (struct hfe_sizes){
        .columns = columns,
        .column_height = lines,
        .luma_pitch = pitch,
        .chroma_offset = rows * stripe_bytes,
        .output = columns * pitch,
        .motion_pitch = motion_pitch,
        .motion = motion_pitch * 4u * units_for(height, 64u),
        .prediction = units_for(prediction, page) * page,
        .coefficients = units_for(coefficients, page) * page,
        .fifo = 8192u * sizeof(uint64_t),
        .bitstream = units_for(bitstream, page) * page,
    };
    return HFE_OK;
}
