#include "board.h"
#include "boot.h"
#include "fdt.h"
#include "mmu.h"
#include "nvram.h"
#include "payload.h"
#include "pl011.h"

#include <stdint.h>

extern char __loader_start[];
extern char __stack_top[];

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

static uint64_t read_ticks(void)
{
	uint64_t value;

	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
	return value;
}

static void load_fail(const char *message) __attribute__((noreturn));
static void load_fail(const char *message)
{
	pl011_puts(PL011_BASE, "\nload error: ");
	pl011_puts(PL011_BASE, message);
	pl011_puts(PL011_BASE, "\n");
	for (;;) {
		__asm__ volatile("wfe");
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
	int nvram_state = NVRAM_NONE;
	const void *payload = (const void *)(uintptr_t)PAYLOAD_ADDR;
	uint64_t region_size = PAYLOAD_MAX_SIZE;
	uint64_t crc_ticks = 0u;
	uint64_t raw_crc_ticks = 0u;
	int have_initrd = 0;
	int unpacked_lz4 = 0;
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
	int uart_unset;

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

	uart_unset = pl011_init(PL011_BASE);

	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "DarwinTV loader\n");
	pl011_puts(PL011_BASE, "board:   " BOARD_NAME "\n");
	pl011_puts(PL011_BASE, "load:    ");
	pl011_put_hex(PL011_BASE, (uintptr_t)LOAD_ADDR);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "uart:    ");
	pl011_put_hex(PL011_BASE, (uintptr_t)PL011_BASE);
	pl011_puts(PL011_BASE, uart_unset ? " (set to 115200 here: the firmware had not)\n" : "\n");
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
			region_size = initrd.size;
			have_initrd = 1;
			pl011_puts(PL011_BASE, "initrd:  ");
			pl011_put_hex(PL011_BASE, (uintptr_t)initrd.start);
			pl011_puts(PL011_BASE, "+");
			pl011_put_hex(PL011_BASE, (uintptr_t)initrd.size);
			pl011_puts(PL011_BASE, "\n");
			/* The file that keeps the NVRAM of macOS, nvram.bin, is the last 32 KiB
			 * of the region when the firmware loaded it behind the payload
			 * (ramfsfile=payload.bin,nvram.bin).  It is taken off the region and
			 * copied into the loader's own memory here, before the MMU is turned on
			 * and before anything looks at what follows the payload: a region that
			 * ends with the file is otherwise one with a "root" behind the payload
			 * (fdt_initrd_root), and the LZ4 path unpacks over that ground.  The
			 * copy is what the banks are read from when the ADT is built (boot.c).
			 * Nothing of this moves the payload: the region only gets shorter. */
			nvram_state = nvram_load(initrd.start, &initrd.size, &nvram);
			if (nvram_state != NVRAM_NONE) {
				region_size = initrd.size;
			}
		} else {
			fdt_initrd_report(&fdt);
		}
	} else {
		pl011_puts(PL011_BASE, "fdt:     no flattened device tree at ");
		pl011_put_hex(PL011_BASE, (uintptr_t)dtb);
		pl011_puts(PL011_BASE, "\n");
	}
	/* One line whether or not the firmware loaded a ramdisk. */
	nvram_report(PL011_BASE, nvram_state, &nvram);

	/* Enable EL1 MMU and caches now that /memory and reservations are known. */
	if (mmu_enable(fdt_ok ? &fdt : 0, dtb, have_initrd ? &initrd : 0)) {
		pl011_puts(PL011_BASE, "mmu:     on\n");
	} else {
		pl011_puts(PL011_BASE, "mmu:     off (table pool exhausted)\n");
	}

	if (payload_is_lz4(payload, region_size)) {
		const struct payload_lz4_header *container =
		    (const struct payload_lz4_header *)payload;
		const char *err = "invalid compressed payload";
		struct fdt_region dummy_root;
		struct fdt_region fallback_bank;
		uint64_t kernel_phys = 0u;
		uint64_t kernel_top = 0u;
		uint64_t unpack_pa;
		uint64_t t0;
		uint64_t t1;

		if (!payload_lz4_validate(payload, region_size, PAYLOAD_MAX_SIZE, &err,
					  &crc_ticks)) {
			load_fail(err);
		}
		/* The file of the NVRAM is off the region: the padding of the firmware goes
		 * too, or what is left of a file that no bank tells any more: less than a root,
		 * it would pass for one here (nvram.c). */
		if (have_initrd) {
			(void)nvram_trim(&initrd.size, container->total_size);
		}
		if (have_initrd && fdt_initrd_root(&initrd, container->total_size, &dummy_root)) {
			load_fail("root image behind a compressed payload is not supported");
		}
		if (!payload_lz4_peek_kernel(payload, &kernel_phys, &kernel_top, &err)) {
			load_fail(err);
		}
		fallback_bank.start = (uint64_t)LOAD_ADDR;
		fallback_bank.size =
		    ((uint64_t)PAYLOAD_ADDR + 2u * (uint64_t)PAYLOAD_MAX_SIZE + MMU_BLOCK_2M - 1u) &
		    ~(MMU_BLOCK_2M - 1u);
		fallback_bank.size -= fallback_bank.start;

		unpack_pa = payload_choose_unpack_addr(
		    (uint64_t)(uintptr_t)payload, container->total_size, container->raw_size,
		    fdt_ok ? &fdt : 0, dtb, &fallback_bank, (uint64_t)(uintptr_t)__loader_start,
		    (uint64_t)(uintptr_t)__stack_top, kernel_phys, kernel_top);
		if (unpack_pa == 0u) {
			load_fail("no room to unpack compressed payload");
		}

		t0 = read_ticks();
		if (!payload_lz4_unpack(payload, (uint8_t *)(uintptr_t)unpack_pa,
					container->raw_size, &err)) {
			load_fail(err);
		}
		t1 = read_ticks();
		print_duration_ms("unpack:  ", t1 - t0, cntfrq);
		mmu_record_dirty(unpack_pa, container->raw_size);

		payload = (const void *)(uintptr_t)unpack_pa;
		have_initrd = 0;
		unpacked_lz4 = 1;
	}

	if (payload_validate_timed(payload, PAYLOAD_MAX_SIZE, &info, &raw_crc_ticks)) {
		print_duration_ms("crc:     ", crc_ticks + raw_crc_ticks, cntfrq);
		payload_print(&info);
		/* The file of the NVRAM is off the region; what is left between the payload
		 * and the end of it, less than a root, is the firmware's padding (nvram.c). */
		if (have_initrd) {
			(void)nvram_trim(&initrd.size, info.header->total_size);
		}
		boot_handoff(fdt_ok ? &fdt : 0, dtb, &info, have_initrd ? &initrd : 0);
	} else if (unpacked_lz4) {
		load_fail("unpacked payload is invalid");
	} else {
		pl011_puts(PL011_BASE, "no valid payload at ");
		pl011_put_hex(PL011_BASE, (uintptr_t)payload);
		pl011_puts(PL011_BASE, "\n");
	}

	for (;;) {
		__asm__ volatile("wfe");
	}
}
