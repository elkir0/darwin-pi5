/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, tests/hevc/contexts.c);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: emit.c is that of tools/video/hevc/lib; nothing else. Its output must still have
 * the SHA-256 Pectin's Makefile pins (tests/test_hevc_user.py).
 */
// Exercise the private context writer without a decoder or a stream.
#include <stdio.h>
#include "../../tools/video/hevc/lib/emit.c"

int main(void) {
    for (unsigned type = SLICE_B; type <= SLICE_I; ++type) {
        for (unsigned swap = 0; swap < 2; ++swap) {
            for (int qp = -128; qp <= 127; ++qp) {
                uint64_t commands[40];
                struct hfe_fifo fifo = {commands, 40, 0};
                struct hfe_slice h = {.type = type, .cabac_init = swap, .qp = qp};
                contexts(&fifo, &h);
                if (fifo.count != 40 || fwrite(commands, sizeof commands, 1, stdout) != 1)
                    return 1;
            }
        }
    }
    return 0;
}
