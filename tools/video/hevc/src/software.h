/*
 * Taken from Pectin (https://github.com/Cosmo/pectin, MIT, commit 83945a2, media/hevc/src/software.h);
 * SPDX-License-Identifier: MIT
 *
 * Changed here: nothing but this comment.
 */
// Apple's software decoder inside ours, for when the hardware cannot go on.
// One worker thread uses a session, samples in decode order.
#ifndef MH_SOFTWARE_H
#define MH_SOFTWARE_H
#include <CoreFoundation/CoreFoundation.h>
#include "kept.h"
struct mhs;
bool mhs_resolve(void);         // VideoToolbox must be in the process
bool mhs_making(void);          // true on a thread that is just creating one: our own factory must refuse then
// first: gives the parameter sets. attributes: of the pictures wanted, may be 0.
struct mhs *mhs_open(const struct kept *first, CFDictionaryRef attributes);
void mhs_give(struct mhs *s, struct kept *k, bool hidden, bool reset);      // returns at once
// Waits. The picture (a CVPixelBuffer to release) or 0, and VideoToolbox's status.
void *mhs_take(struct mhs *s, struct kept *k, int32_t *status);
void mhs_close(struct mhs *s);  // forgets pictures not taken
#endif
