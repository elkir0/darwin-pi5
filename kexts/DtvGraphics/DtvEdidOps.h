/*
 * DtvEdidOps.h: the VideoCore mailbox operations of dtv_edid.c, defined in DtvEdid.cpp
 * and shared with DtvMobileFramebuffer.cpp (dtvfbident=1).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_EDID_OPS_H
#define DTV_EDID_OPS_H

#include "dtv_edid.h"

/*
 * The firmware property call (GET_EDID_BLOCK with GET_EDID_BLOCK_DISPLAY fallback) and IOLog
 * adapter for dtv_edid_read().  May be called with ctx == nullptr before DtvEdid starts.
 */
const struct dtv_edid_ops *dtvEdidOps(void);

#endif /* DTV_EDID_OPS_H */
