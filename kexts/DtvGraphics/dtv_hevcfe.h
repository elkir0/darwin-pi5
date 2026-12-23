/*
 * dtv_hevcfe.h:
 * the types of the HEVC front end of the BCM2712 decoder: headers, references, output order
 * and register commands, written from ITU-T H.265 and the register meanings.  The kernel's
 * checks use its structures hfe_picture, hfe_buffers, hfe_write and hfe_sizes, its status
 * codes and its constants.
 *
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2,
 * drivers/video/hevcfe.h).  Only the include names changed: the code and its style are
 * Pectin's, and so are the rules it encodes, which Pectin's tests established on the same chip.
 *
 * SPDX-License-Identifier: MIT
 */
// HEVC front end for the BCM2712 decoder: headers, references, output order
// and register commands. Written from ITU-T H.265 and the register meanings.
// No allocation, no writable globals, no I/O. One thread per decoder object.
#ifndef HEVCFE_H
#define HEVCFE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HFE_MAX_SLOTS 32        // frame buffers the caller may register
#define HFE_MAX_REFS 16         // hardware reference entries
#define HFE_MAX_ACTIVE 15       // num_ref_idx_active_minus1 is 0..14
#define HFE_MAX_COLS 20
#define HFE_MAX_ROWS 22
#define HFE_MAX_SEGMENTS 600    // slice segments per picture, level 6.2 limit
#define HFE_MAX_LUMA 8912896    // MaxLumaPs of level 5 to 5.2
#define HFE_MAX_SIDE 4096
#define HFE_PHASE1_WRITES 6
#define HFE_PHASE2_WRITES 80
#define HFE_MIN_IOVA 0x10000u   // lowest usable decoder address

#define HFE_STATUS_LIST(X) \
    X(OK, "accepted") \
    X(SKIPPED, "not decoded by rule: RASL after a random access point, other layer, or NAL without effect") \
    X(E_ARGUMENT, "caller error") \
    X(E_STATE, "call or NAL out of sequence") \
    X(E_SYNTAX, "truncated or malformed header, or value outside the standard") \
    X(E_NEED_IRAP, "waiting for a random access picture") \
    X(E_NO_PARAMETER_SET, "SPS or PPS not received") \
    X(E_PARAMETER_CHANGE, "SPS changed inside a coded video sequence") \
    X(E_PROFILE, "not Main, Main 10 or Main Still Picture") \
    X(E_LEVEL, "level above the configured limit") \
    X(E_CHROMA, "not 4:2:0") \
    X(E_BIT_DEPTH, "not 8/8 or 10/10 bit") \
    X(E_SIZE, "picture size outside the decoder range") \
    X(E_CTB_SIZE, "coding tree block smaller than 16") \
    X(E_EXTENSION, "range, 3D or screen content extension") \
    X(E_TILES_AND_WPP, "tiles together with wavefront") \
    X(E_TILE_COUNT, "more than 20x22 tiles") \
    X(E_PARTITION, "slice, tile or wavefront partition breaks the standard") \
    X(E_SEGMENT_COUNT, "more than 600 slice segments") \
    X(E_SLICE_MISMATCH, "slices of one picture disagree") \
    X(E_MISSING_REFERENCE, "a picture needed for prediction is absent") \
    X(E_NO_MOTION, "collocated picture has no stored motion vectors") \
    X(E_NO_SLOT, "no free frame slot: release one and send the NAL again") \
    X(E_FIFO_FULL, "command buffer too small") \
    X(E_ADDRESS, "buffer misaligned, out of range, too small or overlapping")
enum hfe_status {
#define HFE_X(name, text) HFE_##name,
    HFE_STATUS_LIST(HFE_X)
#undef HFE_X
    HFE_STATUS_COUNT
};

struct hfe_config {
    uint32_t slots;             // 1..HFE_MAX_SLOTS
    uint32_t max_level_idc;     // 30 times the level, 0 means 153 (5.1)
    bool drop_prior_on_cra;     // follow C.5.2.2 literally for CRA after EOS
};

struct hfe_rps {                // one short term reference picture set
    uint8_t negative, positive;
    uint16_t used;              // bit i belongs to delta[i]
    int32_t delta[16];          // negative ones first, nearest first
};
struct hfe_scaling {            // coefficients in scan order, as transmitted
    uint8_t list4[6][16], list8[6][64], list16[6][64], list32[2][64];
    uint8_t dc16[6], dc32[2];
};
struct hfe_vui {
    uint16_t sar_width, sar_height;
    uint8_t aspect_idc, video_format, full_range, primaries, transfer, matrix;
    uint8_t chroma_loc_top, chroma_loc_bottom, field_seq, has_timing;
    uint32_t tick, time_scale;
    uint32_t window[4];         // default display window, chroma units
};
struct hfe_vps {
    uint8_t valid, id, max_layers, max_sub_layers, level_idc;
    uint32_t tick, time_scale;
};
struct hfe_sps {
    uint8_t valid, id, vps_id, max_sub_layers, profile_idc, high_tier, level_idc;
    uint8_t chroma_idc, depth_luma, depth_chroma, log2_poc_lsb;
    uint8_t max_dpb, max_reorder;
    uint32_t max_latency_plus1;
    uint8_t log2_min_cb, log2_ctb, log2_min_tb, log2_max_tb, depth_inter, depth_intra;
    uint8_t scaling_enabled, amp, sao, pcm, pcm_depth_luma, pcm_depth_chroma;
    uint8_t log2_min_pcm, log2_max_pcm, pcm_filter_off;
    uint8_t long_term, lt_count, temporal_mvp, strong_intra, rps_count;
    uint16_t width, height, ctb_cols, ctb_rows;
    uint32_t crop[4];           // left, right, top, bottom in luma samples
    uint16_t lt_lsb[32];
    uint32_t lt_used;
    uint32_t generation;        // changes when the content changes
    struct hfe_vui vui;
    struct hfe_scaling scaling;
    struct hfe_rps rps[65];     // the last one is scratch for slice headers
};
struct hfe_pps {
    uint8_t valid, id, sps_id, dependent_slices, output_flag, extra_bits, sign_hiding;
    uint8_t cabac_init, refs0, refs1, constrained_intra, transform_skip;
    uint8_t cu_qp_delta, qp_delta_depth, slice_chroma_qp, weighted, weighted_bi;
    uint8_t transquant_bypass, tiles, wavefront, cols, rows, uniform;
    uint8_t across_tiles, across_slices, deblock_override, deblock_off;
    uint8_t scaling_present, lists_modification, log2_merge, header_extension;
    int8_t init_qp, cb_offset, cr_offset, beta, tc;
    uint16_t col_width[HFE_MAX_COLS], row_height[HFE_MAX_ROWS]; // explicit spacing
    struct hfe_scaling scaling;
};
struct hfe_weight { int16_t weight[3]; int16_t offset[3]; }; // delta weight, offset
struct hfe_slice {
    uint8_t nal_type, temporal_id, first, dependent, type, output, no_prior_output;
    uint8_t pps_id, rps_from_sps, rps_index, lt_count, temporal_mvp, sao_luma, sao_chroma;
    uint8_t refs[2], modified[2], list[2][HFE_MAX_ACTIVE]; // indices into the DPB entries
    uint8_t entry[2][HFE_MAX_ACTIVE];   // list_entry_lX
    uint8_t mvd_l1_zero, cabac_init, from_l0, collocated, max_merge;
    uint8_t denom_luma, denom_chroma;
    uint8_t deblock_off, across_slices;
    int8_t beta, tc, cb_offset, cr_offset, qp;
    uint16_t lt_lsb[16], lt_used, lt_msb_present;
    int64_t lt_cycle[16];
    uint32_t poc_lsb, address, entry_points;
    uint32_t data_offset, data_bytes;   // encoded bytes from the NAL header
    struct hfe_weight w[2][HFE_MAX_ACTIVE];
};

struct hfe_fifo { uint64_t *entry; uint32_t capacity, count; };
struct hfe_write { uint32_t reg, value; };

struct hfe_frame {              // one slot of the decoded picture buffer
    uint8_t used, reference;    // reference: 0 none, 1 short term, 2 long term
    uint8_t wanted, held, motion;
    uint32_t latency;
    int32_t poc;
    uint64_t serial;
};
// Everything phase one and two need besides addresses.
struct hfe_picture {
    uint64_t serial;
    int32_t poc;
    uint8_t slot, shown, irap, write_motion, has_collocated, collocated;
    uint8_t ref_count, ref_slot[HFE_MAX_REFS];
    int32_t ref_poc[HFE_MAX_REFS];
    uint32_t ref_long, segments, commands, config2;
    uint16_t width, height, ctb_rows;
    uint8_t depth, log2_ctb;
};
struct hfe_output {
    uint64_t serial; int32_t poc; uint8_t slot;
    uint32_t crop[4]; uint16_t width, height; uint8_t depth;
    struct hfe_vui vui;
};

struct hfe_sizes {              // bytes unless stated
    uint32_t columns, column_height, luma_pitch, chroma_offset, output;
    uint32_t motion_pitch, motion, prediction, coefficients, fifo, bitstream;
};
struct hfe_window { uint64_t iova; uint64_t size; };
struct hfe_buffers {
    struct hfe_window fifo, bitstream, prediction, coefficients;
    uint32_t luma_pitch, chroma_pitch, motion_pitch;    // SAND column strides
    struct { struct hfe_window luma, chroma, motion; } slot[HFE_MAX_SLOTS];
};

struct hfe_decoder {            // treat as opaque, sizeof is for the caller
    struct hfe_config config;
    uint32_t generation;
    struct hfe_vps vps[16];
    struct hfe_sps sps[16], new_sps;
    struct hfe_pps pps[64], new_pps;
    // sequence state
    uint8_t need_irap, sequence_start, skip_rasl, active_sps;
    uint32_t active_generation, prev_lsb_poc_valid;
    int32_t prev_tid0_poc;
    uint64_t serial;
    struct hfe_frame dpb[HFE_MAX_SLOTS];
    struct hfe_output output[HFE_MAX_SLOTS];
    uint32_t output_head, output_count;
    // picture being built
    uint8_t busy, mvp, rps_negative, has_col;
    uint8_t region_col, region_row, total_current, saved_before, saved_after, saved_lt;
    uint32_t start_ts, slice_start_ts, slice_start_word, region_x, region_y, slice_word;
    int32_t region_qp;
    uint32_t fifo_count;
    uint16_t col_bd[HFE_MAX_COLS + 1], row_bd[HFE_MAX_ROWS + 1];
    struct hfe_picture picture;
    struct hfe_slice slice, first_slice, next;
    struct hfe_rps first_rps, next_rps;
};

const char *hfe_status_text(enum hfe_status s);
enum hfe_status hfe_init(struct hfe_decoder *d, const struct hfe_config *c);
// Feed one NAL unit without start code or length. iova is the decoder address
// of its first byte, used for slices only. A slice appends to the FIFO.
// Any refusal during a picture drops that picture and waits for an IRAP,
// except E_NO_SLOT, which leaves the decoder unchanged.
enum hfe_status hfe_nal(struct hfe_decoder *d, const uint8_t *nal, size_t size,
                        uint64_t iova, struct hfe_fifo *fifo);
bool hfe_starts_picture(const uint8_t *nal, size_t size);
// After the last slice of a picture.
enum hfe_status hfe_finish(struct hfe_decoder *d, struct hfe_fifo *fifo, struct hfe_picture *p);
// Pictures in output order. The slot stays reserved until hfe_release. The
// hardware may still be writing it: wait for the job with this serial.
bool hfe_next_output(struct hfe_decoder *d, struct hfe_output *o);
enum hfe_status hfe_release(struct hfe_decoder *d, uint32_t slot);
void hfe_flush(struct hfe_decoder *d);      // end of stream: output everything
void hfe_resync(struct hfe_decoder *d);     // seek or hardware failure
const struct hfe_sps *hfe_active_sps(const struct hfe_decoder *d);

enum hfe_status hfe_sizes(uint32_t width, uint32_t height, uint32_t depth, struct hfe_sizes *s);
// Pure function of its inputs. The last write of each list starts the phase.
enum hfe_status hfe_registers(const struct hfe_picture *p, const struct hfe_buffers *b,
    struct hfe_write one[HFE_PHASE1_WRITES], struct hfe_write two[HFE_PHASE2_WRITES]);
#endif
