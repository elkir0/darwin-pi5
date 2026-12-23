/*
 * dtv_hevc_check.c:
 * the kernel's check of a command FIFO that came from user space: every bitstream read
 * inside the bitstream window, every register a known one in the known order, every
 * coordinate inside the picture, progress strictly forward, and the last command a wait for
 * the last CTB.  It shares no code with the parser and trusts nothing but the kernel's
 * private copy of the commands.
 *
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2,
 * drivers/video/hevc_check.c).  Only the include names changed: the code and its style are
 * Pectin's, and so are the rules it encodes, which Pectin's tests established on the same chip.
 *
 * SPDX-License-Identifier: MIT
 */
#include "dtv_hevc_check.h"

struct cursor { const uint64_t *e; uint32_t at, end; };
static bool is(const struct cursor *c, uint32_t reg) {
    return c->at < c->end && (uint32_t)c->e[c->at] == reg;
}
static bool get(struct cursor *c, uint32_t reg, uint32_t *value) {
    if (!is(c, reg)) return false;
    *value = c->e[c->at++] >> 32;
    return true;
}
#define GET(reg, v) if (!get(&c, reg, &v)) return false
#define KEEP(x) if (!(x)) return false

bool hfe_check_fifo(const struct hfe_picture *p, const struct hfe_buffers *b, const uint64_t *fifo) {
    KEEP(p && b && fifo && p->commands && p->commands <= b->fifo.size / 8);
    KEEP(p->log2_ctb >= 4 && p->log2_ctb <= 6 && p->width >= 16 && p->height >= 16 &&
         p->width <= HFE_MAX_SIDE && p->height <= HFE_MAX_SIDE && (p->depth == 8 || p->depth == 10));
    uint32_t size = 1u << p->log2_ctb, cols = (p->width + size - 1) >> p->log2_ctb;
    uint32_t rows = (p->height + size - 1) >> p->log2_ctb, v, w, x, y;
    KEEP(rows == p->ctb_rows && (p->config2 >> 10 & 7) == p->log2_ctb && (p->config2 & 15) == p->depth);
    struct cursor c = {fifo, 0, p->commands};
    uint32_t sps0 = 0, sps1 = 0, pps = 0, segment = 0;
    bool wavefront = false;
    for (;; segment++) {
        KEEP(segment < HFE_MAX_SEGMENTS);
        uint32_t base, count;
        GET(0x40, base); GET(0x44, count);
        GET(0x48, v); GET(0x48, w);
        KEEP((v & ~63u) == 128 && (w & ~63u) == 64 && (v & 63) == (w & 63) && count);
        uint64_t from = ((uint64_t)base << 6) + (w & 63);
        KEEP(from >= b->bitstream.iova && count <= b->bitstream.size &&
             from - b->bitstream.iova <= b->bitstream.size - count);
        bool fresh = is(&c, 0x1000);
        for (uint32_t i = 0; fresh && i < 156; i += 4) {
            GET(0x1000 + i, v);
            for (unsigned k = 0; k < 4; k++) KEEP((v >> 8 * k & 255) <= (i + k < 154 ? 125u : 0u));
        }
        if (fresh) { GET(0x68, v); KEEP(v == 0x14500); }
        else if (is(&c, 0x68)) { KEEP(segment); GET(0x68, v); KEEP(v == 0x14014); }
        else KEEP(segment);
        GET(0x60, v);
        uint32_t messages = v & 255;
        KEEP(v >> 8 == segment && messages >= 3 && messages <= 2 * HFE_MAX_ACTIVE * 8 + 3);
        uint32_t kind = 0;
        for (uint32_t i = 0; i < messages; i++) { GET(0x4000 + 4 * i, v); KEEP(v < 65536); if (!i) kind = v; }
        uint32_t refs0 = kind >> 2 & 15, refs1 = kind >> 6 & 15, merge = kind >> 11 & 7;
        KEEP(kind & 3);
        KEEP((kind & 3) == 1 ? !refs0 && !refs1 && !merge && messages == 3 :
             p->ref_count && refs0 && merge && merge <= 5 && ((kind & 3) == 3) == !!refs1 &&
             (messages == 3 + 2 * (refs0 + refs1) || messages == 3 + 8 * (refs0 + refs1)));
        uint32_t s0, s1, pp;
        GET(0x00, s0); GET(0x04, s1); GET(0x08, pp);
        if (!segment) {
            uint32_t min_cb = s0 & 15, min_tb = s0 >> 8 & 15, max_tb = s0 >> 12 & 15;
            KEEP((s0 >> 4 & 15) == p->log2_ctb && min_cb >= 3 && min_cb <= p->log2_ctb && min_tb >= 2 &&
                 min_tb < min_cb && max_tb >= min_tb && max_tb <= 5 && max_tb <= p->log2_ctb);
            KEEP((s0 >> 16 & 15) == p->depth && (s0 >> 20 & 15) == p->depth);
            KEEP((s0 >> 24 & 15) <= p->log2_ctb - min_tb && s0 >> 28 <= p->log2_ctb - min_tb);
            KEEP(!(p->width & ((1u << min_cb) - 1)) && !(p->height & ((1u << min_cb) - 1)));
            KEEP(!(s1 >> 22) && (s1 >> 16 & 3) == 1 && (s1 & 15) && (s1 & 15) <= p->depth &&
                 (s1 >> 4 & 15) && (s1 >> 4 & 15) <= p->depth && (s1 >> 8 & 15) >= 3 &&
                 (s1 >> 8 & 15) <= (s1 >> 12 & 15) && (s1 >> 12 & 15) <= 5);
            sps0 = s0; sps1 = s1; pps = pp;
        }
        KEEP(s0 == sps0 && s1 == sps1 && !(pp >> 25) && (pp & 0x010000ff) == (pps & 0x010000ff));
        KEEP((pp & 15) >= (s0 & 15) && (pp & 15) <= p->log2_ctb);
        if (!segment && (s1 >> 20 & 1))
            for (uint32_t i = 0; i < 4064; i += 4) {
                GET(0x2000 + i, v);
                KEEP(v & 255 && v >> 8 & 255 && v >> 16 & 255 && v >> 24);
            }
        GET(0x18, v);
        KEEP((v & 0xffff) < cols && v >> 16 < rows);
        // Regions of this segment, until the wait for its last CTB.
        bool first = true, synced = false, ended = false;
        uint32_t px = 0, py = 0;    // where decoding stands
        while (!ended) {
            uint32_t start, end, shape, mode, position;
            GET(0x10, start); GET(0x14, end);
            uint32_t x0 = start & 0xffff, y0 = start >> 16, x1 = end & 0xffff, y1 = end >> 16;
            KEEP(x0 <= x1 && x1 < cols && y0 <= y1 && y1 < rows);
            if (first && is(&c, 0x64)) { GET(0x64, v); KEEP(v == end); }
            GET(0x0c, shape);
            uint32_t right = p->width - (x1 << p->log2_ctb), bottom = p->height - (y1 << p->log2_ctb);
            KEEP((shape >> 17 & 127) == (right < size ? right : size) && shape >> 24 == (bottom < size ? bottom : size));
            KEEP((shape & 15) == merge && (shape >> 4 & 15) == refs0 && (shape >> 8 & 15) == refs1 &&
                 (shape >> 12 & 3) == 3 - (kind & 3));
            if (is(&c, 0x30)) { GET(0x30, v); KEEP(v <= 51 + 6u * (p->depth - 8)); }
            else KEEP(first && segment);
            GET(0x1c, mode); GET(0x34, position);
            uint32_t edge = (uint32_t)(x1 + 1 == cols) << 17 | (uint32_t)(y1 + 1 == rows) << 18;
            KEEP(mode == (edge | 0xffff) || mode == (edge | 1));
            bool rowwise = !(mode >> 1 & 1);
            if (!segment && first) wavefront = rowwise;
            KEEP(rowwise == wavefront);
            x = position & 0xffff; y = position >> 16;
            KEEP(x >= x0 && x <= x1 && y >= y0 && y <= y1 && (!wavefront || (y == y1 && !x0 && x1 + 1 == cols)));
            KEEP(first || (x == x0 && (wavefront ? y == py + 1 : y == y0)));
            if (first && !segment) KEEP(!x && !y);
            first = false; synced = false; px = x; py = y;
            for (;;) {
                GET(0x38, v);
                uint32_t code = v & 31;
                x = v >> 5 & 0x1fff; y = v >> 18;
                KEEP(x >= x0 && x <= x1 && y >= y0 && y <= y1 && (y > py || (y == py && x >= px)));
                if (code == 5) {    // wavefront: save after the second CTB, go on
                    KEEP(wavefront && !synced && x == 1 && cols > 2);
                    GET(0x68, w); KEEP(w == 0x14500);
                    GET(0x1c, w); KEEP(w == (3u << 16 | (edge & 1u << 18)));
                    GET(0x34, w); KEEP(w == (2 | y << 16));
                    synced = true; px = 2;
                    continue;
                }
                KEEP(code == 1 || (code == 2 && x == x1 && y == y1 && !(x + 1 == cols && y + 1 == rows)));
                ended = code == 1;
                if (!ended) { GET(0x68, w); KEEP(w == 0x14014 || (w == 0x14500 && wavefront && cols == 2)); }
                break;
            }
            px = x; py = y;
        }
        if (c.at == c.end) return px + 1 == cols && py + 1 == rows;
        if (is(&c, 0x68)) { GET(0x68, v); KEEP(v == 0x14500 && wavefront && px == 1); }
    }
}
