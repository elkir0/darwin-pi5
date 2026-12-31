/*
 * The panic log of the kernel, kept across the restart that follows it: the
 * core of what the loader does with it (paniclog.h has the contract).
 *
 * After Pectin, kernel/image.py (keep_panic_log) of commit ddc8073 (MIT,
 * Copyright (c) 2026 pectin contributors), which moves the log out of /pram
 * to RAM macOS never uses before the kernel starts, and clears the magic of
 * the first copy. The RAM, the checks and the naming of the node are ours.
 *
 * The log is in DRAM when the loader reads it, because the kernel put it
 * there: XNU writes the region through the write-combined mapping of
 * ml_io_map_wcomb, and the panic path ends with paniclog_flush(), whose last
 * act is PE_sync_panic_buffers(), a clean of the whole region to the point of
 * coherency and a wait (osfmk/arm/model_dep.c, pexpert/arm/pe_init.c). The
 * watchdog restarts the board 15 s after the panic (DtvHardwareReset).
 *
 * SPDX-License-Identifier: MIT
 */

#include "paniclog.h"

#include "adt.h"
#include "board.h"
#include "boot.h"
#include "fdt.h"
#include "pl011.h"

#include <stdint.h>

/* The name the packed tree gives the node, and the one XNU looks up. */
#define PANICLOG_NODE "PRAM"
#define PANICLOG_XNU_NAME "pram"
/* The property the copy is named in. */
#define PANICLOG_RECORD_PROP "dtv-panic-log"
/* /chosen/reserved-ranges: FDT_MAX_WITHHELD pairs of u64, (start, length). */
#define PANICLOG_RESERVED_RANGES_SIZE (FDT_MAX_WITHHELD * 16u)

/* The end of a range: one of absurd size ends at the top instead of
 * wrapping onto its own start. */
static uint64_t range_end(uint64_t start, uint64_t size)
{
	return size > UINT64_MAX - start ? UINT64_MAX : start + size;
}

/* Whether two ranges share a byte. */
static int overlaps(uint64_t start, uint64_t size, uint64_t other, uint64_t other_size)
{
	return size != 0u && other_size != 0u && start < range_end(other, other_size) &&
	       other < range_end(start, size);
}

/* Puts the pair in the ranges, sorted by start: 1 when it is in, 0 when the
 * ranges are full and nothing was written. */
static int add_range(struct fdt_withheld *withheld, uint64_t start, uint64_t size)
{
	uint32_t i;

	if (withheld->count < 0 || withheld->count >= FDT_MAX_WITHHELD) {
		return 0;
	}
	for (i = (uint32_t)withheld->count; i > 0 && withheld->ranges[i - 1].start > start; i--) {
		withheld->ranges[i] = withheld->ranges[i - 1];
	}
	withheld->ranges[i].start = start;
	withheld->ranges[i].size = size;
	withheld->count++;
	return 1;
}

/* The range the kernel must withhold: the two MiB, cut at the end of its
 * window, and nothing when the window ends below them. */
static uint64_t withheld_size(uint64_t ram_end)
{
	if (ram_end <= PANICLOG_BASE) {
		return 0u;
	}
	if (ram_end < (uint64_t)PANICLOG_BASE + PANICLOG_REGION_SIZE) {
		return ram_end - PANICLOG_BASE;
	}
	return PANICLOG_REGION_SIZE;
}

void paniclog_prepare(const struct fdt *fdt, const struct paniclog_boot *boot,
		      const struct fdt_withheld *withheld, struct fdt_withheld *out_withheld,
		      struct paniclog *out)
{
	struct fdt_region log;
	const char *why = "";
	uint64_t pair;

	out->status = PANICLOG_OFF;
	out->refusal = "";
	out->withheld = 0;
	if (out_withheld != withheld) {
		fdt_withheld_copy(out_withheld, withheld);
	}

	/* Nothing of this start may stand in the two MiB: the loader with its
	 * tables and its stack, the kernel's image with its ADT and boot_args, the
	 * payload, the tree, the root image, the ramdisk of the firmware and the
	 * picture. */
	if (overlaps(boot->loader_start, boot->loader_end - boot->loader_start, PANICLOG_BASE,
		     PANICLOG_REGION_SIZE)) {
		out->refusal = "the loader is in the RAM of it";
		return;
	}
	if (boot->image_end > boot->base && overlaps(boot->base, boot->image_end - boot->base,
						     PANICLOG_BASE, PANICLOG_REGION_SIZE)) {
		out->refusal = "the kernel's image is in the RAM of it";
		return;
	}
	if (overlaps(boot->payload_start, boot->payload_size, PANICLOG_BASE,
		     PANICLOG_REGION_SIZE) ||
	    overlaps(boot->dtb, boot->dtb_size, PANICLOG_BASE, PANICLOG_REGION_SIZE) ||
	    overlaps(boot->root.start, boot->root.size, PANICLOG_BASE, PANICLOG_REGION_SIZE)) {
		out->refusal = "something of this start is in the RAM of it";
		return;
	}
	if (overlaps(boot->ramdisk.start, boot->ramdisk.size, PANICLOG_BASE,
		     PANICLOG_REGION_SIZE)) {
		out->refusal = "the ramdisk of the firmware is in the RAM of it";
		return;
	}
	if (boot->fb != 0 && boot->fb->status == FDT_FB_OK &&
	    overlaps(boot->fb->base, (uint64_t)boot->fb->height * boot->fb->stride, PANICLOG_BASE,
		     PANICLOG_REGION_SIZE)) {
		out->refusal = "the framebuffer is in the RAM of it";
		return;
	}
	if (fdt_bootloader_log(fdt, &log, &why) &&
	    overlaps(log.start, log.size, PANICLOG_BASE, PANICLOG_REGION_SIZE)) {
		out->refusal = "the log of the firmware's bootloader is in the RAM of it";
		return;
	}
	if (!fdt_paniclog_ram(fdt, PANICLOG_BASE, PANICLOG_REGION_SIZE, &why)) {
		out->refusal = why;
		return;
	}
	pair = withheld_size(boot->ram_end);
	/* A withheld range that starts this close above the image would be among
	 * XNU's first allocations, which come up from image_end in one piece
	 * (fdt.h, FDT_WITHHELD_CLEARANCE). */
	if (pair != 0u && PANICLOG_BASE < boot->image_end + FDT_WITHHELD_CLEARANCE) {
		out->refusal = "the RAM of it is within the clearance of the kernel's image";
		return;
	}
	if (pair == 0u) {
		/* The window of the kernel ends below: it never hands these pages out. */
		out->status = PANICLOG_READY;
		return;
	}
	/* The kernel withholds the pairs of /chosen/reserved-ranges, which the
	 * handoff writes from these ranges whatever became of the window: widened
	 * or left as today's, it publishes them (bootloader/src/boot.c). So a
	 * free pair is all the RAM needs; the payload carries the property, or
	 * the caller would not be here. */
	if (add_range(out_withheld, PANICLOG_BASE, pair) == 0) {
		out->refusal = "no free pair in /chosen/reserved-ranges";
		return;
	}
	out->withheld = 1;
	out->status = PANICLOG_READY;
	out->refusal = "";
}

int paniclog_keep(uint8_t *from, uint8_t *to)
{
	uint32_t magic = 0;
	unsigned int i;

	if (from == 0 || to == 0) {
		return 0;
	}
	for (i = 0; i < sizeof(magic); i++) {
		magic |= (uint32_t)from[i] << (8u * i);
	}
	if (magic != PANICLOG_MAGIC) {
		return 0;
	}
	copy_block(to, from, PANICLOG_SIZE);
	/* The kernel's MiB is left without its magic, so that a start without a
	 * panic keeps nothing. The kernel clears the rest at its own start. */
	for (i = 0; i < sizeof(magic); i++) {
		from[i] = 0u;
	}
	return 1;
}

int paniclog_adt_has(const uint8_t *adt, const char **refusal)
{
	const uint8_t *name;
	unsigned int i;
	int len = 0;

	*refusal = "the payload carries no /chosen/dtv-panic-log";
	if (!adt_has_prop(adt, "/chosen", PANICLOG_RECORD_PROP, (int)PANICLOG_RECORD_SIZE)) {
		return 0;
	}
	*refusal = "the payload carries no /PRAM/reg of 16 bytes";
	if (!adt_has_prop(adt, "/" PANICLOG_NODE, "reg", (int)PANICLOG_RECORD_SIZE)) {
		return 0;
	}
	*refusal = "the payload carries no /chosen/reserved-ranges of eight pairs";
	if (!adt_has_prop(adt, "/chosen", "reserved-ranges", (int)PANICLOG_RESERVED_RANGES_SIZE)) {
		return 0;
	}
	*refusal = "the payload's /PRAM is not named as the loader renames it";
	name = adt_prop_const(adt, "/" PANICLOG_NODE, "name", &len);
	if (name == 0 || len != (int)sizeof(PANICLOG_NODE)) {
		return 0;
	}
	for (i = 0; i < sizeof(PANICLOG_NODE) && name[i] == (uint8_t)PANICLOG_NODE[i]; i++) {
		;
	}
	if (i != sizeof(PANICLOG_NODE)) {
		return 0;
	}
	*refusal = "";
	return 1;
}

int paniclog_name_copy(uint8_t *adt, uint64_t base)
{
	/* Both words are found before either is written: the property names a
	 * copy whole, or not at all. */
	if (!adt_has_prop(adt, "/chosen", PANICLOG_RECORD_PROP, (int)PANICLOG_RECORD_SIZE)) {
		return 0;
	}
	(void)adt_put_u64_at(adt, "/chosen", PANICLOG_RECORD_PROP, 0, base);
	(void)adt_put_u64_at(adt, "/chosen", PANICLOG_RECORD_PROP, 1, PANICLOG_SIZE);
	return 1;
}

int paniclog_enable(uint8_t *adt)
{
	/* The same for reg: XNU would map a half-written address. */
	if (!adt_has_prop(adt, "/" PANICLOG_NODE, "reg", (int)PANICLOG_RECORD_SIZE)) {
		return 0;
	}
	(void)adt_put_u64_at(adt, "/" PANICLOG_NODE, "reg", 0, PANICLOG_BASE);
	(void)adt_put_u64_at(adt, "/" PANICLOG_NODE, "reg", 1, PANICLOG_SIZE);
	/* The node is named for XNU last: until then it finds no pram, and the
	 * zero the tree was packed with is never mapped. */
	return adt_put_name(adt, "/" PANICLOG_NODE, PANICLOG_XNU_NAME);
}

void paniclog_report(const struct paniclog *paniclog)
{
	if (paniclog->status == PANICLOG_KEPT) {
		pl011_puts(PL011_BASE, "paniclog: log of the start before kept ");
		pl011_put_hex(PL011_BASE, PANICLOG_COPY);
		pl011_puts(PL011_BASE, "+");
		pl011_put_hex(PL011_BASE, PANICLOG_SIZE);
		pl011_puts(PL011_BASE, "\n");
	}
	if (paniclog->status == PANICLOG_KEPT || paniclog->status == PANICLOG_READY) {
		/* The kernel writes its log there from this start on. */
		pl011_puts(PL011_BASE, "paniclog: RAM kept ");
		pl011_put_hex(PL011_BASE, PANICLOG_BASE);
		pl011_puts(PL011_BASE, "+");
		pl011_put_hex(PL011_BASE, PANICLOG_REGION_SIZE);
		pl011_puts(PL011_BASE, paniclog->withheld != 0 ? ", withheld from the kernel\n"
							       : ", above the kernel's window\n");
	} else if (paniclog->status == PANICLOG_OFF) {
		pl011_puts(PL011_BASE, "paniclog: off: ");
		pl011_puts(PL011_BASE, paniclog->refusal);
		pl011_puts(PL011_BASE, "\n");
	}
}
