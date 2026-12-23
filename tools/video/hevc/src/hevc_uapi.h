/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/src/hevc_uapi.h);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: the interface itself is the kernel's file, kexts/DtvGraphics/dtv_hevc_uapi.h, which
 * keeps Pectin's structures and has our selectors and buffers; this file only includes it, so that
 * the kernel and the decoder cannot disagree about a layout. Its include guard is the header's own.
 */
#include "../../../../kexts/DtvGraphics/dtv_hevc_uapi.h"
