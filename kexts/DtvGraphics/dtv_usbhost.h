/*
 * dtv_usbhost.h: what the kernel gives our PCI host bridge of the board's xHCI controllers, when
 * the boot leaves them to Apple's USB stack (dtvusb=apple; iokit/Kernel/arm/DtvUSBHost.cpp,
 * exported by config/Private.arm64.darwintv.exports on the macOS route).  The kernel's service
 * DtvUSBHost is registered once they are ready, and DtvPCIBridge matches it.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_USBHOST_H
#define DTV_USBHOST_H

#include <stdint.h>

#if defined(__cplusplus)
class OSDictionary;

extern "C" {

/* The bus addresses the bridge may place BARs in.  0, or ENODEV while there is no controller. */
int dtv_usbhost_window(uint64_t *base, uint64_t *size);

/* Configuration space: reg up to 0xfff, width 1, 2 or 4.  A function that is not there reads ones.
 */
uint32_t dtv_usbhost_cfg_read(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t reg,
			      uint32_t width);
void dtv_usbhost_cfg_write(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t reg, uint32_t width,
			   uint32_t value);

/* The physical address behind a BAR of a function: 0, or ENODEV when the range is not in one. */
int dtv_usbhost_cpu(uint32_t dev, uint64_t bus_addr, uint64_t len, uint64_t *cpu);

/* Put the interrupt and the DMA window of a function in the properties of its nub.  0 or an errno.
 */
int dtv_usbhost_nub(uint32_t dev, OSDictionary *properties);

} /* extern "C" */
#endif

#endif /* DTV_USBHOST_H */
