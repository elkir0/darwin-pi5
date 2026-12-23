/*
 * DtvHdmiRange.h: the levels each HDMI port sends, brought to what its display takes
 * (dtvhdmirange=1), defined in DtvHdmiRange.cpp.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_HDMI_RANGE_H
#define DTV_HDMI_RANGE_H

/* Once, before the first frame of ours.  Neither sleeps nor waits; one line of log a port. */
void dtvHdmiRangeStart(void);

#endif /* DTV_HDMI_RANGE_H */
