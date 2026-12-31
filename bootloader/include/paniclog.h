#ifndef DARWINTV_PANICLOG_H
#define DARWINTV_PANICLOG_H

#include "fdt.h"

#include <stdint.h>

/*
 * The panic log of the kernel, kept across the restart that follows it.
 *
 * XNU writes its log where /pram's reg says, for embedded-panic-log-size
 * bytes (check_for_panic_log, pexpert/arm/pe_init.c), and clears it at its
 * next start. The watchdog of the board restarts it 15 s after a panic, so
 * nobody reads the text on the serial port in time: the loader copies it,
 * before the kernel starts, to RAM the kernel never uses, and the driver of
 * the kext shows the copy as a disk (kexts/DtvGraphics/DtvPanicLog.cpp) that
 * macOS's DumpPanic turns into a report.
 *
 * Two MiB of RAM at the same place at each start: the first is the kernel's
 * panic region, the second the copy. 0x7FE00000 is inside the upper bank of
 * every Raspberry Pi 5 of 2 GB and more (0x40000000 to 0x80000000 and above),
 * above the firmware, its files and the framebuffer (docs/boot-flow.md). The
 * loader is the one who enables it: the packed tree carries the node as
 * /PRAM, a name XNU does not look up, and the loader names it pram and fills
 * reg once it has kept the RAM (tools/adt/adt.py).
 */
#define PANICLOG_BASE 0x7FE00000u /* where the kernel writes */
#define PANICLOG_COPY 0x7FF00000u /* where the loader copies it */
#define PANICLOG_SIZE 0x00100000u /* each: 1 MiB, embedded-panic-log-size */
#define PANICLOG_REGION_SIZE 0x00200000u
/* embedded_panic_header's eph_magic: EMBEDDED_PANIC_MAGIC, "FUNK"
 * (osfmk/kern/debug.h). */
#define PANICLOG_MAGIC 0x46554e4bu
/* /chosen/dtv-panic-log: the address of the copy and its size, two u64. */
#define PANICLOG_RECORD_SIZE 16u

/* What became of the panic log in a start. */
#define PANICLOG_OFF 0	 /* refused: nothing is kept, the kernel is told nothing */
#define PANICLOG_READY 1 /* the RAM is kept: the kernel writes there and withholds it */
#define PANICLOG_KEPT 2	 /* the same, and a log was found and copied */

/*
 * Whether the ADT of a payload can be told all that the panic log needs:
 * /chosen/reserved-ranges of eight pairs and /chosen/dtv-panic-log of 16
 * bytes, /PRAM/reg of 16 bytes, and /PRAM named so that it can be renamed for
 * XNU (paniclog_enable). A tree without them is that of an older payload: 0,
 * and *refusal says which is missing. The tree is only read.
 */
int paniclog_adt_has(const uint8_t *adt, const char **refusal);

struct paniclog {
	int status;
	/* Why nothing is kept, when status is PANICLOG_OFF. */
	const char *refusal;
	/* A pair was taken in the withheld ranges for the two MiB, which the
	 * kernel will then withhold; 0 when its window ends below them. */
	int withheld;
};

/*
 * What this start has in RAM, and what must stay clear of the two MiB: the
 * loader itself with its tables of the MMU and its stack; the kernel's image,
 * its ADT and boot_args, up to image_end; the payload as it is read; the tree
 * of the firmware; and what the firmware loaded as a ramdisk, the payload and
 * the root image in it, which it writes at every start, before the loader
 * runs. The buffer a compressed payload is unpacked into is kept away from
 * the two MiB where its address is chosen (payload_choose_unpack_addr,
 * bootloader/src/payload.c), before any of this.
 */
struct paniclog_boot {
	uint64_t loader_start;
	uint64_t loader_end;
	uint64_t base;	    /* the kernel's: nothing of it goes below */
	uint64_t image_end; /* the end of boot_args */
	uint64_t ram_end;   /* the end of the window the kernel is given */
	uint64_t payload_start;
	uint64_t payload_size;
	uint64_t dtb;
	uint64_t dtb_size;
	struct fdt_region root;		  /* the root image: size 0 when there is none */
	const struct fdt_framebuffer *fb; /* 0 when the framebuffer is unknown */
	struct fdt_region ramdisk;	  /* the firmware's: size 0 when there is none */
};

/*
 * Whether the two MiB may be kept in this start, and the pair that withholds
 * them from the kernel: they must be RAM the firmware reserved nothing of
 * (fdt_paniclog_ram), clear of everything in boot, and inside the window the
 * kernel is given a pair must be free in withheld, which then holds one more,
 * sorted: the handoff writes these pairs into /chosen/reserved-ranges, which
 * the caller has made sure the payload carries. *out says what became of it:
 * with PANICLOG_READY out_withheld has
 * one pair more when the window of the kernel reaches the RAM; with
 * PANICLOG_OFF its refusal says why and out_withheld is as withheld. The
 * caller asks only for a payload whose ADT carries the property the copy is
 * named in. No output.
 */
void paniclog_prepare(const struct fdt *fdt, const struct paniclog_boot *boot,
		      const struct fdt_withheld *withheld, struct fdt_withheld *out_withheld,
		      struct paniclog *out);

/*
 * Copies the panic log to the second MiB when the first begins with the
 * magic, and clears the magic there, so that a start without a panic keeps
 * nothing twice. Returns 1 when a log was copied, else 0. from and to are the
 * two MiB; the caller has the caches on and invalidates from before reading
 * (mmu_invalidate) and has both cleaned to PoC afterwards (mmu_record_dirty).
 * No output.
 */
int paniclog_keep(uint8_t *from, uint8_t *to);

/*
 * Names the copy for the driver: its address and its size, PANICLOG_SIZE,
 * in /chosen/dtv-panic-log. Returns 1 when both were written, else 0.
 */
int paniclog_name_copy(uint8_t *adt, uint64_t base);

/*
 * Tells the kernel where to write its log: the two MiB in /PRAM/reg, then
 * the node named pram, which XNU looks up. Until the node is renamed XNU
 * finds no pram and maps nothing, which is what a payload sees under an
 * older loader. Returns 1 when all was written, else 0.
 */
int paniclog_enable(uint8_t *adt);

/* Prints one line of what became of the panic log in this start. */
void paniclog_report(const struct paniclog *paniclog);

#endif /* DARWINTV_PANICLOG_H */
