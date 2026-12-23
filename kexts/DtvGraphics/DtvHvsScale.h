/*
 * DtvHvsScale.h: the HVS as DtvMobileFramebuffer uses it (dtvfbmodes=1), defined in DtvHvs.cpp.
 *
 * It maps the HVS's registers itself on its first call: neither the DtvHvs service nor its boot
 * argument dtvhvs= is needed, but dtvhvs=2 (the flip test) refuses a ring.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_HVS_SCALE_H
#define DTV_HVS_SCALE_H

#include "dtv_hvs.h"

/*
 * Show the width x height top-left of the console's frame (at the physical address `frame`,
 * `pitch` bytes a row) on the whole output, and keep it so; 0 x 0 for the firmware's own list
 * (dtv_hvs_scale() in dtv_hvs.h has the rules).  Sleeps, at most 100 ms for each of the two arms
 * it may do.  Refused while dtvhvs=2 proves its flip.  The caller serializes the calls.
 */
enum dtv_hvs_scale_result dtvHvsScale(struct dtv_hvs_scale *out, uint64_t frame, uint32_t pitch,
				      uint32_t width, uint32_t height);

/*
 * The same, placed in an explicit destination rectangle `dst` on the output (dtvunderscan=1;
 * dtv_hvs_scale_rect() in dtv_hvs.h has the rules).  Takes the same lock as dtvHvsScale().
 */
enum dtv_hvs_scale_result dtvHvsScaleRect(struct dtv_hvs_scale *out, uint64_t frame, uint32_t pitch,
					  uint32_t width, uint32_t height,
					  const struct dtv_hvs_place *dst);

/*
 * A ring of screen buffers (dtv_hvs_ring_set() in dtv_hvs.h has the rules): the lists of `count`
 * buffers, at the physical addresses `address` (2 to 3, each 4096-byte aligned), are written
 * once, each showing a buffer whole where the console's frame is shown.  NULL, or the reason
 * nothing was written.  Takes the same lock as dtvHvsScale(), and may sleep.
 */
const char *dtvHvsRingSet(uint64_t frame, uint32_t pitch, const uint64_t *address, uint32_t count);

/*
 * The ring, between two frames: a buffer the HVS neither runs nor has armed (-1: none), the one
 * it runs (-1: the firmware's list, or a scaled one, runs), and the arm of one, which the HVS
 * takes at the start of its next frame.  None takes the lock, sleeps or logs: the caller
 * serializes them with dtvHvsScale() and dtvHvsRingSet().
 */
int dtvHvsRingFree(void);    /* -1: none */
int dtvHvsRingRunning(void); /* -1: none of the ring's */
bool dtvHvsRingArm(uint32_t index);

/* The firmware's own list armed again: no lock, no sleep, no log. */
void dtvHvsRingHome(void);

#endif /* DTV_HVS_SCALE_H */
