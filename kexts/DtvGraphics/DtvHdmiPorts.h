/*
 * DtvHdmiPorts.h: what the drivers of the two HDMI ports have to agree on when the second screen is on
 * (dtvscreen2=1|2): DtvScreen.cpp, which defines it, and DtvHdmiAudio.cpp.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_HDMI_PORTS_H
#define DTV_HDMI_PORTS_H

/*
 * The port that shows the console's frame, the first screen's: 0 or 1; -1 when it is not known, and
 * always without dtvscreen2.  Reads registers, writes none; found once, before the second port is
 * lit, and kept.
 */
int dtvHdmiConsolePort(void);

/*
 * The register that gates and resets the clocks of both ports (DVP_CLK, 0x10_7c700000) is read, changed
 * and written by each driver: one at a time.  Taken around a whole start or stop.  May sleep.
 */
void dtvHdmiClocksTake(void);
void dtvHdmiClocksGive(void);

#endif /* DTV_HDMI_PORTS_H */
