/*
 * Reports the state the bootloader handed control in, checks it the way XNU's
 * start.s does, then parks. Under QEMU:
 *
 *   make testpayload
 *   make qemu BOARD=qemu-virt-dtb \
 *       QEMU_EXTRA="-initrd build/test-payload-qemu-virt-dtb.bin"
 *
 * With `make testpayload VARIANT=probe` the build adds a read-only probe of
 * the GIC and, on the Pi 5, of the other blocks the firmware leaves behind
 * (probe.c); with `VARIANT=gpu` or `VARIANT=gpu-power` on the Pi 5 it adds the
 * V3D 7.1 GPU probe (gpuprobe.c). Each runs after the checks, before the last
 * line.
 */

#include "adt.h"
#include "board.h"
#include "boot_args.h"
#include "pl011.h"
#ifdef PROBE
#include "probe.h"
#endif
#ifdef PROBE_GPU
#include "gpuprobe.h"
#endif

#include <stdint.h>

/* Where the linker script put the entry point (scripts/mktestpayload.sh). A
 * runtime address of it would be PC-relative, so it comes from the build. */
#ifndef LINK_BASE
#error "LINK_BASE, the link address of the stub, must be defined"
#endif

/* Saved by stub.S: x0-x3, the stack and link register at entry, and the
 * address the entry point really ran at. */
struct entry_state {
	uint64_t x0;
	uint64_t x1;
	uint64_t x2;
	uint64_t x3;
	uint64_t sp;
	uint64_t lr;
	uint64_t entry_pa;
};

void stub_main(const struct entry_state *state);

static void line(const char *label, uint64_t value)
{
	pl011_puts(PL011_BASE, label);
	pl011_put_hex(PL011_BASE, (uintptr_t)value);
	pl011_puts(PL011_BASE, "\n");
}

static uint64_t le64(const uint8_t *p)
{
	return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
	       ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
	       ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

void stub_main(const struct entry_state *state)
{
	uint64_t current_el;
	uint64_t sctlr;
	uint64_t cpacr;
	uint64_t cntfrq;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(current_el));
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	/* What the loader left: FPEN, bits [21:20], is 0b11 (0x300000). */
	__asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));

	pl011_puts(PL011_BASE, "\nDarwinTV test payload\n");
	line("el:      ", current_el >> 2);
	line("cpacr:   ", cpacr);
	line("x0:      ", state->x0);
	line("x1:      ", state->x1);
	line("x2:      ", state->x2);
	line("x3:      ", state->x3);
	line("sp:      ", state->sp);
	line("lr:      ", state->lr);
	line("entry:   ", (uintptr_t)(void *)stub_main);
	line("sctlr:   ", sctlr);
	line("cntfrq:  ", cntfrq);

	const struct boot_args *args = (const struct boot_args *)(uintptr_t)state->x0;
	if (args->Revision != 2 || args->Version != 2) {
		pl011_puts(PL011_BASE, "x0 is not a boot_args (Revision 2 / Version 2)\n");
	} else {
		/* The loader hands the tree over at the kernel address XNU maps it at,
		 * VA = phys + virtBase - physBase. The MMU is still off here, so it is
		 * read back through the physical address, the way XNU's start.s does
		 * for the boot args themselves. */
		uint8_t *adt =
		    (uint8_t *)(uintptr_t)(args->deviceTreeP - args->virtBase + args->physBase);
		uint64_t value = 0;
		uint64_t mapped;
		int len = 0;

		line("virtBase: ", args->virtBase);
		line("physBase: ", args->physBase);
		line("memSize:  ", args->memSize);
		line("topOfData:", args->topOfKernelData);
		line("adt:      ", args->deviceTreeP);
		line("adtLen:   ", args->deviceTreeLength);
		line("memActual:", args->memSizeActual);
		pl011_puts(PL011_BASE, "cmdline:  ");
		pl011_puts(PL011_BASE, args->CommandLine);
		pl011_puts(PL011_BASE, "\n");

		/* XNU (start.s) maps its whole image as VA = virtBase + (PA - physBase)
		 * once it has moved both bases to the header. For the entry point that
		 * must give back this code's own link address, or the kernel would run
		 * shifted. */
		mapped = args->virtBase + (state->entry_pa - args->physBase);
		line("entryPa: ", state->entry_pa);
		line("mapped:  ", mapped);
		line("linked:  ", LINK_BASE);
		if (mapped == LINK_BASE) {
			pl011_puts(PL011_BASE, "xnu layout: ok\n");
		} else {
			pl011_puts(PL011_BASE, "xnu layout: WRONG by ");
			pl011_put_hex(PL011_BASE, (uintptr_t)(mapped - LINK_BASE));
			pl011_puts(PL011_BASE, "\n");
		}

		uint8_t *p = adt_prop(adt, "/chosen", "dram-base", &len);
		if (p != 0 && len == 8) {
			line("dramBase: ", le64(p));
		}
		p = adt_prop(adt, "/chosen", "dram-size", &len);
		if (p != 0 && len == 8) {
			line("dramSize: ", le64(p));
		}
		p = adt_prop(adt, "/cpus/cpu0", "timebase-frequency", &len);
		if (p != 0 && len == 4) {
			value = (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
				((uint64_t)p[3] << 24);
			line("timebase: ", value);
		}
	}

#ifdef PROBE
	/* Read-only: the state in which the firmware left the next drivers' blocks. */
	probe_run();
#endif
#ifdef PROBE_GPU
	/* GPU (V3D 7.1) power, mailbox clock and identification probe (Q56). */
	gpuprobe_run();
#endif

	pl011_puts(PL011_BASE, "payload done\n");
}
