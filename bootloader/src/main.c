#include "board.h"
#include "boot.h"
#include "fdt.h"
#include "payload.h"
#include "pl011.h"

#include <stdint.h>

/* One counter per core of the entries of the secondary cores into the loader
 * (start.S): cores 1, 2 and 3 by number, a core of another number in the
 * first. Core 0 is the boot CPU and never counts. */
extern uint8_t secondary_entries[4];

/* A number below 1000, in decimal. */
static void put_count(uint32_t value)
{
	char digits[3];
	int n = 0;

	do {
		digits[n++] = (char)('0' + value % 10u);
		value /= 10u;
	} while (value != 0);
	while (n > 0) {
		pl011_putc(PL011_BASE, digits[--n]);
	}
}

void fault_report(uint64_t esr, uint64_t elr, uint64_t far, uint64_t spsr)
{
	pl011_puts(PL011_BASE, "\nFAULT\n");
	pl011_puts(PL011_BASE, "esr:  ");
	pl011_put_hex(PL011_BASE, esr);
	pl011_puts(PL011_BASE, "\nelr:  ");
	pl011_put_hex(PL011_BASE, elr);
	pl011_puts(PL011_BASE, "\nfar:  ");
	pl011_put_hex(PL011_BASE, far);
	pl011_puts(PL011_BASE, "\nspsr: ");
	pl011_put_hex(PL011_BASE, spsr);
	pl011_puts(PL011_BASE, "\n");

	for (;;) {
		__asm__ volatile("wfe");
	}
}

void loader_main(uint64_t dtb)
{
	struct payload_info info;
	struct fdt fdt;
	struct fdt_region initrd;
	const void *payload = (const void *)(uintptr_t)PAYLOAD_ADDR;
	int have_initrd = 0;
	int fdt_ok;
	uint64_t mpidr;
	uint64_t cntfrq;
	uint64_t ctr;
	uint64_t mmfr1;
	uint64_t isar0;
	uint64_t isar1;
	uint64_t pfr0;
	uint32_t secondaries;
	uint32_t core;

	/* MPIDR_EL1 as the kernel reads it at EL1: on the way down from EL2,
	 * start.S copies the value of the boot CPU into VMPIDR_EL2. Which field
	 * carries the core number on this SoC is read from it: the firmware tree
	 * of the Pi 5 says Aff1, bits [15:8]. */
	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
	/* Cache Type Register: the smallest I-cache and D-cache line of this core, as
	 * log2 of its size in 4-byte words, bits [19:16] and [3:0]. The kernel takes
	 * the line sizes from its board header; this is what the core says. */
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	/* AArch64 Memory Model Feature Register 1: PAN, Privileged Access Never, is
	 * bits [23:20] (0: not implemented; 1: PAN; 2: PAN and the S1E1R and S1E1W
	 * instructions). The kernel port declares PAN for its board rather than
	 * reading this; this is what the core says. Fields as in Linux
	 * arch/arm64/tools/sysreg. */
	__asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
	/* AArch64 Instruction Set Attribute Register 0: RNDR, the architected random
	 * number generator, is bits [63:60] (1: implemented); the LSE atomics are
	 * [23:20] (2: implemented) and CRC32 is [19:16] (1: implemented). The
	 * kernel's seed takes its numbers from the board's generator (entropy.c); this
	 * is what the core has. */
	__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
	/* AArch64 Instruction Set Attribute Register 1: the features that decide
	 * whether an instruction of ARMv8.3 is architectural on this core --
	 * JSCVT, FJCVTZS, bits [19:16] (1: implemented); LRCPC, LDAPUR and
	 * STLUR, bits [23:20] (1: RCpc, 2: RCpc plus the unscaled literals);
	 * FCMA, FCMLA and FCADD, bits [27:24] (1: implemented). The kernel
	 * publishes these to userland in the commpage (commpage.c, isar1);
	 * this is what the core says. */
	__asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
	/* AArch64 Processor Feature Register 0: the exception levels of this core,
	 * EL3 to EL0 in bits [15:12] to [3:0] (1: implemented), and its floating
	 * point and AdvSIMD in bits [19:16] and [23:20]. The loader dropped to EL1
	 * without asking it; this is what the core says. */
	__asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));

	pl011_init(PL011_BASE);

	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "DarwinTV loader\n");
	pl011_puts(PL011_BASE, "board:   " BOARD_NAME "\n");
	pl011_puts(PL011_BASE, "load:    ");
	pl011_put_hex(PL011_BASE, (uintptr_t)LOAD_ADDR);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "uart:    ");
	pl011_put_hex(PL011_BASE, (uintptr_t)PL011_BASE);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "dtb:     ");
	pl011_put_hex(PL011_BASE, (uintptr_t)dtb);
	pl011_puts(PL011_BASE, "\ncntfrq:  ");
	pl011_put_hex(PL011_BASE, cntfrq);
	pl011_puts(PL011_BASE, "\nctr:     ");
	pl011_put_hex(PL011_BASE, ctr);
	pl011_puts(PL011_BASE, "\nmmfr1:   ");
	pl011_put_hex(PL011_BASE, mmfr1);
	pl011_puts(PL011_BASE, "\nisar0:   ");
	pl011_put_hex(PL011_BASE, isar0);
	pl011_puts(PL011_BASE, "\nisar1:   ");
	pl011_put_hex(PL011_BASE, isar1);
	pl011_puts(PL011_BASE, "\npfr0:    ");
	pl011_put_hex(PL011_BASE, pfr0);
	pl011_puts(PL011_BASE, "\nmpidr:   ");
	pl011_put_hex(PL011_BASE, mpidr);

	/* The secondaries that entered the loader count themselves in start.S,
	 * then park: by core number, and "other" for a core whose number is none
	 * of 1 to 3. 0 is what the Pi 5 should show: its firmware is to hold the
	 * other cores until PSCI starts them. */
	secondaries = 0;
	for (core = 0; core < 4u; core++) {
		secondaries += secondary_entries[core];
	}
	pl011_puts(PL011_BASE, "\nsecondaries entered: ");
	put_count(secondaries);
	for (core = 1; core < 4u; core++) {
		if (secondary_entries[core] != 0) {
			pl011_puts(PL011_BASE, " cpu");
			put_count(core);
			pl011_putc(PL011_BASE, ' ');
			put_count(secondary_entries[core]);
		}
	}
	if (secondary_entries[0] != 0) {
		pl011_puts(PL011_BASE, " other ");
		put_count(secondary_entries[0]);
	}
	pl011_puts(PL011_BASE, "\n");

	/* The firmware fills /memory and /reserved-memory at boot: report what it says. */
	fdt_ok = fdt_open(&fdt, (const void *)(uintptr_t)dtb, FDT_MAX_SIZE);
	if (fdt_ok) {
		fdt_report(&fdt);
		if (fdt_initrd(&fdt, &initrd)) {
			/* The firmware loaded the payload as a ramdisk and said where: a
			 * root may follow it in the same region. */
			payload = (const void *)(uintptr_t)initrd.start;
			have_initrd = 1;
			pl011_puts(PL011_BASE, "initrd:  ");
			pl011_put_hex(PL011_BASE, (uintptr_t)initrd.start);
			pl011_puts(PL011_BASE, "+");
			pl011_put_hex(PL011_BASE, (uintptr_t)initrd.size);
			pl011_puts(PL011_BASE, "\n");
		} else {
			fdt_initrd_report(&fdt);
		}
	} else {
		pl011_puts(PL011_BASE, "fdt:     no flattened device tree at ");
		pl011_put_hex(PL011_BASE, (uintptr_t)dtb);
		pl011_puts(PL011_BASE, "\n");
	}

	if (payload_validate(payload, PAYLOAD_MAX_SIZE, &info)) {
		payload_print(&info);
		boot_handoff(fdt_ok ? &fdt : 0, dtb, &info, have_initrd ? &initrd : 0);
	} else {
		pl011_puts(PL011_BASE, "no valid payload at ");
		pl011_put_hex(PL011_BASE, (uintptr_t)payload);
		pl011_puts(PL011_BASE, "\n");
	}

	for (;;) {
		__asm__ volatile("wfe");
	}
}
