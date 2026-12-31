/*
 * Host driver for the loader's device tree reader (bootloader/src/fdt.c).
 *
 * The reader is compiled unchanged; only the four UART functions it prints
 * with are replaced by stubs that write to stdout, in the format of pl011.c.
 * tests/test_loader_fdt.py builds this with the host compiler and drives it
 * with synthetic flattened device trees: no hardware, QEMU, dtc or bench.
 *
 *   loader_fdt_host <tree.dtb> report
 *   loader_fdt_host <tree.dtb> model                     the root's model (fdt_model)
 *   loader_fdt_host <tree.dtb> limit <base> <window>     hexadecimal, as 0x...
 *   loader_fdt_host <tree.dtb> cells <path> <property>   effective cells, or 99
 *   loader_fdt_host <tree.dtb> initrd
 *   loader_fdt_host <tree.dtb> initrd-props                   what /chosen says (fdt_initrd_report)
 *   loader_fdt_host <tree.dtb> initrd-root <payload size>   hexadecimal, as 0x...
 *   loader_fdt_host <tree.dtb> withheld <base> <window> <image-end>
 *   loader_fdt_host <tree.dtb> withheld-unreadable <base> <window> <image-end>
 *   loader_fdt_host <tree.dtb> log
 *   loader_fdt_host <log> fb-log
 *   loader_fdt_host <tree.dtb> framebuffer <log> <ram-end> [<base> <window> <image-end>]
 *   loader_fdt_host <tree.dtb> fb-tree <ram-end> [<base> <window> <image-end>]
 *   loader_fdt_host - fb-placed <base> <width> <height> <stride> <ram-end> [<start> <size>...]
 *   loader_fdt_host <tree.dtb> paniclog-ram
 *
 * log reads /chosen/log (fdt_bootloader_log); fb-log reads the framebuffer in
 * a log (fdt_fb_from_log) and prints what the loader would print; framebuffer
 * is fdt_framebuffer on a tree, with the log read from its file; fb-tree is
 * the framebuffer a node "simple-framebuffer" of the tree describes
 * (fdt_fb_from_tree), placed as the loader places it; fb-placed is
 * fdt_framebuffer_placed alone. Each prints its result (-1 refused, 0 none,
 * 1 handed over) and the "fb:" line.
 *
 * paniclog-ram is fdt_paniclog_ram on the two MiB the loader keeps for the panic
 * log: "paniclog ram: 1", or "paniclog ram: 0: <why>".
 *
 * withheld computes the window of the upper bank and the ranges the kernel
 * withholds (fdt_withheld), prints the end and the status, then the lines
 * the loader prints. withheld-unreadable hands the reader a struct fdt with
 * the blob at address 0 and nothing to read there: the host cannot map page
 * zero, so this is as close as a test comes to a tree at that address.
 *
 * The tree is read into a buffer of exactly its size, so a sanitizer build
 * reports any read past the blob.
 */

#include "fdt.h"
#include "pl011.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* What `cells` prints when no node declares the property. */
#define NO_CELLS 99u

static int string_is(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static uint64_t hex(const char *text)
{
	return strtoull(text, 0, 16);
}

static uint8_t *load(const char *path, uint32_t *size)
{
	FILE *file = fopen(path, "rb");
	uint8_t *blob;
	long length;

	if (file == 0 || fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0 ||
	    (unsigned long)length > FDT_MAX_SIZE || fseek(file, 0, SEEK_SET) != 0) {
		return 0;
	}
	blob = malloc(length != 0 ? (size_t)length : 1u);
	if (blob == 0) {
		return 0;
	}
	if (fread(blob, 1, (size_t)length, file) != (size_t)length) {
		free(blob);
		return 0;
	}
	fclose(file);
	*size = (uint32_t)length;
	return blob;
}

static void put_number(uint32_t value)
{
	char digits[10];
	int n = 0;

	do {
		digits[n++] = (char)('0' + value % 10u);
		value /= 10u;
	} while (value != 0);
	while (n > 0) {
		pl011_putc(0, digits[--n]);
	}
}

/* The UART of pl011.c, on stdout. */
void pl011_putc(uintptr_t base, char c)
{
	(void)base;
	putchar(c);
}

void pl011_puts(uintptr_t base, const char *s)
{
	(void)base;
	while (*s != '\0') {
		if (*s == '\n') {
			putchar('\r');
		}
		putchar(*s++);
	}
}

void pl011_put_hex(uintptr_t base, uintptr_t value)
{
	unsigned int i;

	pl011_puts(base, "0x");
	for (i = 0; i < sizeof(uintptr_t) * 2; i++) {
		unsigned int shift = (unsigned int)(sizeof(uintptr_t) * 8 - 4 - i * 4);

		pl011_putc(base, "0123456789abcdef"[(value >> shift) & 0xfu]);
	}
}

void pl011_put_hex32(uintptr_t base, uint32_t value)
{
	unsigned int i;

	pl011_puts(base, "0x");
	for (i = 0; i < 8; i++) {
		pl011_putc(base, "0123456789abcdef"[(value >> (28u - i * 4u)) & 0xfu]);
	}
}

/* The root's model, as fdt_model gives it: the text and its length, the NUL
 * included; "absent" when the tree has no root or no such property. */
static void report_model(struct fdt *fdt, int ok)
{
	char text[129];
	const uint8_t *model;
	int len = 0;
	int i;

	model = ok ? fdt_model(fdt, &len) : 0;
	if (model == 0) {
		pl011_puts(0, "model: absent\n");
		return;
	}
	for (i = 0; i < len && i < (int)sizeof(text) - 1; i++) {
		text[i] = (char)model[i];
	}
	text[i] = '\0';
	pl011_puts(0, "model: ");
	pl011_puts(0, text);
	pl011_puts(0, "\nmodel len: ");
	put_number((uint32_t)len);
	pl011_putc(0, '\n');
}

static void report_limit(const struct fdt *fdt, const char *base, const char *window)
{
	uint64_t limit = fdt_ram_limit(fdt, hex(base), hex(window));

	pl011_puts(0, "ram limit: ");
	pl011_put_hex(0, (uintptr_t)limit);
	pl011_puts(0, "\n");
}

/* The address and the size the tree gives to the log, or why it cannot. */
static void report_log(struct fdt *fdt)
{
	struct fdt_region log;
	const char *why = "";

	if (fdt_bootloader_log(fdt, &log, &why)) {
		pl011_puts(0, "log: ");
		pl011_put_hex(0, (uintptr_t)log.start);
		pl011_puts(0, "+");
		pl011_put_hex(0, (uintptr_t)log.size);
		pl011_puts(0, "\n");
	} else {
		pl011_puts(0, "log: none: ");
		pl011_puts(0, why);
		pl011_puts(0, "\n");
	}
}

static void report_framebuffer(const struct fdt_framebuffer *fb, int result)
{
	pl011_puts(0, "fb result: ");
	if (result < 0) {
		pl011_putc(0, '-');
		result = -result;
	}
	put_number((uint32_t)result);
	pl011_putc(0, '\n');
	fdt_framebuffer_report(fb);
}

/* The framebuffer the tree hands over and the line the loader prints, once
 * fdt_fb_from_tree read its node (or found none): placed as the loader
 * places it. withheld is what fdt_withheld named, or none. */
static void report_framebuffer_of_node(struct fdt *fdt, const struct fdt_withheld *withheld,
				       uint64_t ram_end)
{
	struct fdt_framebuffer fb;

	if (fdt_fb_from_tree(fdt, &fb) > 0) {
		fb.status = fdt_framebuffer_placed(&fb, ram_end, withheld) != 0 ? FDT_FB_OK
										: FDT_FB_REFUSED;
	} else if (fb.in_tree) {
		fb.status = FDT_FB_REFUSED;
	}
	report_framebuffer(&fb, fb.status == FDT_FB_OK ? 1 : fb.status == FDT_FB_NONE ? 0 : -1);
}

/* fdt_framebuffer on a tree, step by step as the loader runs it, with the
 * log read from its file where the tree says it is: the log of the file
 * when the tree names one and it states a framebuffer; else the node
 * "simple-framebuffer" of the tree; else what the log says. The last three
 * arguments widen the window (fdt_withheld). args: <log> <ram-end>
 * [<base> <window> <image-end>] */
static void report_framebuffer_of_tree(struct fdt *fdt, char **args)
{
	struct fdt_withheld withheld = {0, {{0, 0}}, 0, FDT_WITHHELD_NONE};
	struct fdt_framebuffer fb;
	struct fdt_region log;
	const char *why = "";
	const char *refusal = "";
	uint32_t log_size = 0;
	uint64_t ram_end = hex(args[1]);
	uint8_t *text;

	if (args[2] != 0) {
		fdt_withheld(fdt, hex(args[2]), hex(args[3]), hex(args[4]), &withheld);
	}
	fb.status = FDT_FB_NONE;
	fb.refusal = "the tree has no /chosen/log";
	fb.base = 0;
	fb.width = fb.height = fb.stride = fb.depth = 0;
	fb.statement[0] = 0;
	fb.in_tree = 0;
	if (fdt_bootloader_log(fdt, &log, &why)) {
		text = load(args[0], &log_size);
		if (text == 0) {
			pl011_puts(0, "no log\n");
			return;
		}
		fdt_framebuffer_in(text, log_size, ram_end, &withheld, &fb);
		free(text);
		if (fb.status != FDT_FB_NONE) {
			report_framebuffer(&fb, fb.status == FDT_FB_OK ? 1 : -1);
			return;
		}
		refusal = fb.refusal;
	}
	if (fdt_fb_from_tree(fdt, &fb) > 0) {
		fb.status = fdt_framebuffer_placed(&fb, ram_end, &withheld) != 0 ? FDT_FB_OK
										 : FDT_FB_REFUSED;
	} else if (fb.in_tree) {
		fb.status = FDT_FB_REFUSED;
	} else if (refusal[0] != '\0' && fb.status == FDT_FB_NONE) {
		fb.refusal = refusal; /* a log and no node: what the log says stands */
	}
	report_framebuffer(&fb, fb.status == FDT_FB_OK ? 1 : fb.status == FDT_FB_NONE ? 0 : -1);
}

/* fb-tree: the node "simple-framebuffer" of the tree alone. args: <ram-end>
 * [<base> <window> <image-end>] */
static void report_framebuffer_of_node_of_tree(struct fdt *fdt, char **args)
{
	struct fdt_withheld withheld = {0, {{0, 0}}, 0, FDT_WITHHELD_NONE};

	if (args[1] != 0) {
		fdt_withheld(fdt, hex(args[1]), hex(args[2]), hex(args[3]), &withheld);
	}
	report_framebuffer_of_node(fdt, &withheld, hex(args[0]));
}

/* fdt_framebuffer_placed alone. args: <base> <width> <height> <stride>
 * <ram-end> [<start> <size>...] */
static void report_placed(char **args)
{
	struct fdt_withheld withheld = {0, {{0, 0}}, 0, FDT_WITHHELD_WIDENED};
	struct fdt_framebuffer fb;
	int i;

	fb.base = hex(args[0]);
	fb.width = (uint32_t)hex(args[1]);
	fb.height = (uint32_t)hex(args[2]);
	fb.stride = (uint32_t)hex(args[3]);
	fb.depth = 0;
	fb.refusal = "";
	fb.statement[0] = 0;
	fb.at = 0;
	fb.status = FDT_FB_OK;
	for (i = 0; i < FDT_MAX_WITHHELD && args[5 + 2 * i] != 0 && args[6 + 2 * i] != 0; i++) {
		withheld.ranges[i].start = hex(args[5 + 2 * i]);
		withheld.ranges[i].size = hex(args[6 + 2 * i]);
		withheld.count++;
	}
	fb.status =
	    fdt_framebuffer_placed(&fb, hex(args[4]), &withheld) != 0 ? FDT_FB_OK : FDT_FB_REFUSED;
	report_framebuffer(&fb, fb.status == FDT_FB_OK ? 1 : 0);
}

static void report_withheld(const struct fdt *fdt, char **args)
{
	struct fdt_withheld withheld;

	fdt_withheld(fdt, hex(args[0]), hex(args[1]), hex(args[2]), &withheld);
	pl011_puts(0, "withheld end: ");
	pl011_put_hex(0, (uintptr_t)withheld.end);
	pl011_puts(0, "\nwithheld status: ");
	put_number((uint32_t)withheld.status);
	pl011_putc(0, '\n');
	fdt_withheld_report(&withheld);
}

/* Whether the two MiB of the panic log are RAM the firmware reserved nothing of. */
static void report_paniclog_ram(const struct fdt *fdt)
{
	const char *refusal = "";

	if (fdt_paniclog_ram(fdt, 0x7FE00000u, 0x200000u, &refusal)) {
		pl011_puts(0, "paniclog ram: 1\n");
	} else {
		pl011_puts(0, "paniclog ram: 0: ");
		pl011_puts(0, refusal);
		pl011_puts(0, "\n");
	}
}

int main(int argc, char **argv)
{
	struct fdt_region region;
	struct fdt fdt;
	struct fdt unreadable = {0, 0, 0, 0};
	struct fdt_framebuffer fb;
	struct fdt_region root;
	uint32_t size = 0;
	uint8_t *blob;
	int ok;

	if (argc < 3) {
		return 2;
	}
	blob = load(argv[1], &size);
	ok = blob != 0 && fdt_open(&fdt, blob, size);

	if (argc == 3 && string_is(argv[2], "report")) {
		if (ok) {
			fdt_report(&fdt);
		} else {
			pl011_puts(0, "no tree\n");
		}
	} else if (argc == 3 && string_is(argv[2], "model")) {
		report_model(&fdt, ok);
	} else if (argc == 5 && string_is(argv[2], "limit")) {
		report_limit(ok ? &fdt : 0, argv[3], argv[4]);
	} else if (argc == 5 && string_is(argv[2], "cells")) {
		uint32_t cells =
		    ok ? fdt_cells(&fdt, fdt_path(&fdt, argv[3]), argv[4], NO_CELLS) : NO_CELLS;

		pl011_puts(0, "cells: ");
		put_number(cells);
		pl011_puts(0, "\n");
	} else if (argc == 3 && string_is(argv[2], "initrd")) {
		if (ok && fdt_initrd(&fdt, &region)) {
			pl011_puts(0, "initrd: ");
			pl011_put_hex(0, (uintptr_t)region.start);
			pl011_puts(0, "+");
			pl011_put_hex(0, (uintptr_t)region.size);
			pl011_puts(0, "\n");
		} else {
			pl011_puts(0, "initrd: none\n");
		}
	} else if (argc == 3 && string_is(argv[2], "initrd-props")) {
		fdt_initrd_report(ok ? &fdt : &unreadable);
	} else if (argc == 4 && string_is(argv[2], "initrd-root")) {
		/* What the loader hands to the kernel when the payload has that many
		 * bytes: the root behind it in the region, or none. */
		if (ok && fdt_initrd(&fdt, &region) &&
		    fdt_initrd_root(&region, hex(argv[3]), &root)) {
			pl011_puts(0, "root: ");
			pl011_put_hex(0, (uintptr_t)root.start);
			pl011_puts(0, "+");
			pl011_put_hex(0, (uintptr_t)root.size);
			pl011_puts(0, "\n");
		} else {
			pl011_puts(0, "root: none\n");
		}
	} else if (argc == 6 && string_is(argv[2], "withheld")) {
		report_withheld(ok ? &fdt : 0, argv + 3);
	} else if (argc == 6 && string_is(argv[2], "withheld-unreadable")) {
		report_withheld(&unreadable, argv + 3);
	} else if (ok && argc == 3 && string_is(argv[2], "log")) {
		report_log(&fdt);
	} else if (argc == 3 && string_is(argv[2], "fb-log") && blob != 0) {
		int result = fdt_fb_from_log(blob, size, &fb);

		report_framebuffer(&fb, result);
	} else if (ok && (argc == 5 || argc == 8) && string_is(argv[2], "framebuffer")) {
		report_framebuffer_of_tree(&fdt, argv + 3);
	} else if ((argc == 4 || argc == 7) && string_is(argv[2], "fb-tree")) {
		if (ok) {
			report_framebuffer_of_node_of_tree(&fdt, argv + 3);
		} else {
			pl011_puts(0, "no tree\n");
		}
	} else if (argc >= 8 && string_is(argv[2], "fb-placed")) {
		report_placed(argv + 3);
	} else if (argc == 3 && string_is(argv[2], "paniclog-ram")) {
		report_paniclog_ram(ok ? &fdt : 0);
	} else {
		return 2;
	}
	free(blob);
	return 0;
}
