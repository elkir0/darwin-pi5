/*
 * DtvPlatform.h: what the kernel gives our kext of the Raspberry Pi 5 (kernel patch 0178,
 * iokit/Kernel/arm/DtvPlatform.cpp, exported by config/Private.arm64.darwintv.exports on the
 * macOS route).  Our drivers of the board's devices (Ethernet, NVMe, Wi-Fi, fan, power button)
 * are written against this header and nothing else of the board; their host tests supply these
 * functions themselves.
 *
 * Every function answers 0 or an errno value unless it says otherwise.  None of them may be
 * called from a hard interrupt but the two that say so.  On a machine that is not the Pi 5 (QEMU)
 * they all answer ENODEV, and a driver that gets it gives up quietly.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_PLATFORM_H
#define DTV_PLATFORM_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* --- MMIO ----------------------------------------------------------------------------------- */

/*
 * Map `size` bytes of device registers at the CPU physical address `phys` (Device-nGnRE memory),
 * for good: there is no unmap.  NULL when it cannot be done.  Not to be used for RAM.
 */
volatile void *dtv_platform_map(uint64_t phys, uint32_t size);

/* --- RP1 (Ethernet, fan PWM, GPIO, ...), behind PCIe 2 ---------------------------------------- */

struct dtv_platform_rp1 {
	uint64_t regs_phys; /* CPU physical address of RP1's peripherals: BAR1 + the offsets of
			     * the RP1 datasheet (RP1 bus address 0x40000000 + offset) */
	uint64_t regs_size;
	uint64_t dma_offset; /* what an RP1 bus master adds to a CPU physical address of RAM */
	bool irq_ready;	     /* dtv_platform_rp1_irq() can be used */
};

/* ENODEV until the link to RP1 is up and RP1 was identified. */
int dtv_platform_rp1(struct dtv_platform_rp1 *out);

/*
 * Register the handler of RP1 interrupt `vec` (include/dt-bindings/mfd/rp1.h; 6 is Ethernet) and
 * enable it.  fn runs in hard-interrupt context: it may only touch registers, OSAtomic, and
 * wake a thread or an IOInterruptEventSource-like object.  For a level-triggered one, the
 * interrupt does not come again until dtv_platform_rp1_irq_rearm(vec), callable from anywhere.
 */
int dtv_platform_rp1_irq(uint32_t vec, bool level, void (*fn)(void *ctx, uint32_t vec), void *ctx);
void dtv_platform_rp1_irq_rearm(uint32_t vec); /* hard interrupt allowed */

/* --- Interrupts of BCM2712 itself -------------------------------------------------------------- */

/*
 * The same for a GIC-400 shared peripheral interrupt of BCM2712, by its SPI number (the second
 * cell of the DTS).  A level-triggered one is masked before fn runs and stays masked until
 * dtv_platform_spi_unmask(spi).
 */
int dtv_platform_spi_irq(uint32_t spi, bool level, void (*fn)(void *ctx, uint32_t spi), void *ctx);
void dtv_platform_spi_unmask(uint32_t spi); /* hard interrupt allowed */

/* --- The VideoCore firmware -------------------------------------------------------------------- */

/*
 * One property call (the mailbox's channel 8): `value` holds the request's `bytes` (a multiple of
 * 4, at most 1024) and receives the answer.  Serialized, blocking, at most half a second.  EIO
 * when the firmware refuses the tag, ETIMEDOUT when it does not answer.
 */
int dtv_platform_fw_property(uint32_t tag, void *value, uint32_t bytes);
/*
 * The same with the request's own size, `req_bytes` (at most `bytes`), for a tag whose answer is longer
 * than its question: GET_EDID_BLOCK (0x00030020) is refused (status 0x80000001) when the whole 136-byte
 * buffer is announced as the request, and takes a 4-byte one.
 */
int dtv_platform_fw_property_req(uint32_t tag, void *value, uint32_t bytes, uint32_t req_bytes);

/* --- A heartbeat from the timer's interrupt ------------------------------------------------------- */

/*
 * Calls fn(ctx) every `ms` milliseconds from a hard interrupt, on any core, until
 * dtv_platform_heartbeat_stop() or a panic (kernel patch 0261).  fn may touch registers and memory
 * that is always there; it takes no lock that a thread holds with interrupts on, waits for nothing
 * and logs nothing.  One user, once a boot: EBUSY for the next.  After the stop returns, fn is not
 * running and is not called again; the stop is for a thread, never for fn.
 */
int dtv_platform_heartbeat(uint32_t ms, void (*fn)(void *ctx), void *ctx);
void dtv_platform_heartbeat_stop(void);

/* --- What the payload carries -------------------------------------------------------------------- */

/*
 * A blob the boot payload carries for a driver (a Wi-Fi firmware, ...): the property
 * "dtv,blob-<name>" of /chosen in the device tree.  The bytes stay where they are for good.  ENOENT
 * when the payload has none.
 */
int dtv_platform_blob(const char *name, const void **bytes, uint32_t *size);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_PLATFORM_H */
