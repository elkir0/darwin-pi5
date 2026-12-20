/*
 * dtv_nvme_platform.h: what the kernel gives our kext for an NVMe controller, on both
 * machines (iokit/Kernel/arm/DtvNVMePCI.cpp over dtv_nvme_pci.c, exported by
 * config/Private.arm64.darwintv.exports on the macOS route).  Unlike DtvPlatform.h, whose
 * functions answer ENODEV on QEMU, this one works on QEMU `virt` and on the Pi 5 alike:
 * the kernel half walks the generic ECAM host of the ADT under QEMU, and brings the
 * external PCIe 1 up from reset on the Pi.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_NVME_PLATFORM_H
#define DTV_NVME_PLATFORM_H

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

struct dtv_platform_nvme {
	uint64_t regs_phys;  /* CPU physical address of the controller's registers (BAR0) */
	uint64_t regs_size;  /* bytes of BAR0 */
	uint64_t dma_offset; /* what a bus master adds to a CPU physical address of RAM */
};

/*
 * Find the first NVMe controller (PCI class 0x010802) and fill `out`.  0 on success,
 * ENODEV when there is none (or the machine has no PCIe host this knows), ETIMEDOUT when
 * the Pi's PCIe 1 link did not train (an empty connector), EINVAL/ENOSPC on a BAR this
 * cannot be driven with.  Blocking, at most 1 s: call it from a thread, never from
 * start().  The result is cached in the kernel: the bus is brought up once.
 *
 * With `regs_phys`/`regs_size` the kext maps the controller's registers; for its DMA
 * memory it gives the controller the bus address (CPU physical address) + dma_offset --
 * 0 under QEMU (no IOMMU), 0x10_00000000 on the Pi (the 64 GiB inbound window).
 */
int dtv_platform_nvme(struct dtv_platform_nvme *out);

/*
 * Cut the bus mastering of the controller dtv_platform_nvme() found: it can reach no memory any more.
 * For one that does not stop when it is disabled, before its buffers go back to their owners.
 */
void dtv_platform_nvme_off(void);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_NVME_PLATFORM_H */
