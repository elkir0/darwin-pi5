/*
 * DtvHvsScale.h: the HVS as DtvMobileFramebuffer uses it (dtvfbmodes=1), defined in DtvHvs.cpp.
 *
 * It maps the HVS's registers itself on its first call: neither the DtvHvs service nor its boot
 * argument dtvhvs= is needed.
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

#endif /* DTV_HVS_SCALE_H */
