/*
 * Host driver for the loader's panic log (bootloader/src/paniclog.c).
 *
 * The core is compiled unchanged, with fdt.c, adt.c and boot.c that it uses;
 * only the four UART functions are replaced by stubs that write to stdout.
 * tests/test_loader_paniclog.py builds this with the host compiler and drives
 * it: no hardware, QEMU or bench.
 *
 * The two MiB are a file of 2 MiB, so what the loader reads and writes there
 * is seen byte for byte; the buffer is of exactly that size, so a sanitizer
 * build reports a read or a write past it.
 *
 *   loader_paniclog_host has <adt>
 *       Whether the ADT of a payload can be told the panic log
 *       (paniclog_adt_has); prints "has: 1" or "has: 0: <what is missing>".
 *   loader_paniclog_host ram <tree.dtb>
 *       Whether the two MiB are RAM the firmware reserved nothing of
 *       (fdt_paniclog_ram); "ram: 1", or "ram: 0: <why>".
 *   loader_paniclog_host plan <tree.dtb|-> <boot.txt>
 *       What paniclog_prepare decides for a start. boot.txt says what the
 *       start has, one "name value" a line, the values hexadecimal as 0x...:
 *       loader_start, loader_end, base, image_end, ram_end, payload_start,
 *       payload_size, dtb, dtb_size, root_start, root_size, fb_base, fb_bytes
 *       (a framebuffer of 0 bytes is none), then "withheld <status> <count>"
 *       and a "range <start> <size>" line per range the kernel already
 *       withholds. Prints the status, the refusal, and the ranges as the
 *       loader leaves them.
 *   loader_paniclog_host keep <ram.bin>
 *       paniclog_keep on the two MiB of the file: "kept: 1" or "kept: 0",
 *       then the file as it is left, after "ram:\n".
 *   loader_paniclog_host record <adt> [copy-address]
 *       paniclog_enable, and paniclog_name_copy with an address: "enable: N"
 *       and "named: N", then the tree as it is left, after "tree:\n".
 */

#include "adt.h"
#include "boot.h"
#include "fdt.h"
#include "paniclog.h"
#include "pl011.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t hex(const char *text)
{
	return strtoull(text, 0, 16);
}

static uint8_t *load(const char *path, uint32_t *size, uint32_t max)
{
	FILE *file = strcmp(path, "-") == 0 ? 0 : fopen(path, "rb");
	uint8_t *blob;
	long length;

	if (file == 0 || fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) < 0 ||
	    (unsigned long)length > max || fseek(file, 0, SEEK_SET) != 0) {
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

/* boot.c is not linked: copy_block (bootloader/src/boot.c) is a copy here. */
void copy_block(uint8_t *dst, const uint8_t *src, uint64_t length)
{
	if (dst != src) {
		memcpy(dst, src, (size_t)length);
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

static void print_withheld(const struct fdt_withheld *withheld)
{
	int i;

	printf("status: %d\ncount: %d\n", withheld->status, withheld->count);
	for (i = 0; i < withheld->count && i < FDT_MAX_WITHHELD; i++) {
		printf("range: 0x%016llx+0x%016llx\n", (unsigned long long)withheld->ranges[i].start,
		       (unsigned long long)withheld->ranges[i].size);
	}
	for (; i < FDT_MAX_WITHHELD; i++) {
		/* The pairs beyond the count, which the ADT is written from. */
		printf("beyond: 0x%016llx+0x%016llx\n",
		       (unsigned long long)withheld->ranges[i].start,
		       (unsigned long long)withheld->ranges[i].size);
	}
}

static int cmd_has(char **args)
{
	const char *refusal = "";
	uint8_t *adt;
	uint32_t size = 0;
	int has;

	adt = load(args[0], &size, PANICLOG_REGION_SIZE);
	if (adt == 0) {
		return 2;
	}
	has = paniclog_adt_has(adt, &refusal);
	printf("has: %d", has);
	if (has == 0) {
		printf(": %s", refusal);
	}
	printf("\n");
	free(adt);
	return 0;
}

static int cmd_ram(char **args)
{
	struct fdt fdt;
	const char *refusal = "";
	uint8_t *blob;
	uint32_t size = 0;
	int ok;
	int ram;

	blob = load(args[0], &size, FDT_MAX_SIZE);
	ok = blob != 0 && fdt_open(&fdt, blob, size);
	ram = fdt_paniclog_ram(ok ? &fdt : 0, PANICLOG_BASE, PANICLOG_REGION_SIZE, &refusal);
	printf("ram: %d", ram);
	if (ram == 0) {
		printf(": %s", refusal);
	}
	printf("\n");
	free(blob);
	return 0;
}

/* boot.txt as read: the facts of a start. */
struct boot_facts {
	struct paniclog_boot boot;
	struct fdt_withheld withheld;
	uint64_t fb_base;
	uint64_t fb_bytes;
};

/* The names boot.txt gives its numbers, and where each goes in struct
 * boot_facts. */
struct fact {
	const char *name;
	size_t offset;
};

/* Reads boot.txt into facts: one "name value" a line, the values hexadecimal
 * as 0x..., and a "range start size" line per range the kernel already
 * withholds, after "withheld status count". Returns 0 when a line is not
 * understood. */
static int read_facts(const char *path, struct boot_facts *facts)
{
	static const struct fact names[] = {
		{"loader_start", offsetof(struct boot_facts, boot.loader_start)},
		{"loader_end", offsetof(struct boot_facts, boot.loader_end)},
		{"base", offsetof(struct boot_facts, boot.base)},
		{"image_end", offsetof(struct boot_facts, boot.image_end)},
		{"ram_end", offsetof(struct boot_facts, boot.ram_end)},
		{"payload_start", offsetof(struct boot_facts, boot.payload_start)},
		{"payload_size", offsetof(struct boot_facts, boot.payload_size)},
		{"dtb", offsetof(struct boot_facts, boot.dtb)},
		{"dtb_size", offsetof(struct boot_facts, boot.dtb_size)},
		{"root_start", offsetof(struct boot_facts, boot.root.start)},
		{"root_size", offsetof(struct boot_facts, boot.root.size)},
		{"ramdisk_start", offsetof(struct boot_facts, boot.ramdisk.start)},
		{"ramdisk_size", offsetof(struct boot_facts, boot.ramdisk.size)},
		{"fb_base", offsetof(struct boot_facts, fb_base)},
		{"fb_bytes", offsetof(struct boot_facts, fb_bytes)},
	};
	char name[32];
	char first[80];
	char second[80];
	FILE *file = fopen(path, "r");
	int expected = 0;
	size_t n;

	memset(facts, 0, sizeof(*facts));
	if (file == 0) {
		return 0;
	}
	while (fscanf(file, "%31s %79s", name, first) == 2) {
		uint64_t number = hex(first);
		uint64_t *into = 0;

		if (strcmp(name, "withheld") == 0) {
			/* The status, and how many "range" lines follow: counted as they
			 * come, and the two must agree. */
			facts->withheld.status = (int)number;
			if (fscanf(file, "%79s", second) != 1) {
				break;
			}
			expected = (int)hex(second);
			continue;
		}
		if (strcmp(name, "range") == 0) {
			if (fscanf(file, "%79s", second) != 1 ||
			    facts->withheld.count >= FDT_MAX_WITHHELD) {
				break;
			}
			facts->withheld.ranges[facts->withheld.count].start = number;
			facts->withheld.ranges[facts->withheld.count].size = hex(second);
			facts->withheld.count++;
			continue;
		}
		for (n = 0; n < sizeof(names) / sizeof(names[0]) && into == 0; n++) {
			if (strcmp(names[n].name, name) == 0) {
				into = (uint64_t *)((uint8_t *)facts + names[n].offset);
			}
		}
		if (into == 0) {
			fclose(file);
			return 0;
		}
		*into = number;
	}
	fclose(file);
	return facts->withheld.count == expected;
}

static int cmd_plan(char **args)
{
	struct boot_facts facts;
	struct fdt_framebuffer fb;
	struct fdt_withheld kept;
	struct paniclog paniclog;
	struct fdt fdt;
	uint8_t *blob;
	uint32_t size = 0;
	int ok = 0;
	int i;

	if (!read_facts(args[1], &facts)) {
		fprintf(stderr, "%s: not the facts of a start\n", args[1]);
		return 2;
	}
	/* What lies beyond the count is never written to the ADT: poison it, so
	 * that a plan that reads it is seen. */
	for (i = facts.withheld.count; i < FDT_MAX_WITHHELD; i++) {
		facts.withheld.ranges[i].start = UINT64_MAX;
		facts.withheld.ranges[i].size = UINT64_MAX;
	}
	memset(&fb, 0, sizeof(fb));
	fb.base = facts.fb_base;
	fb.stride = facts.fb_bytes != 0u ? (uint32_t)facts.fb_bytes : 0u;
	fb.height = facts.fb_bytes != 0u ? 1u : 0u;
	fb.width = fb.stride / 4u;
	fb.depth = 32u;
	fb.status = fb.stride != 0u ? FDT_FB_OK : FDT_FB_NONE;
	fb.refusal = "";
	facts.boot.fb = &fb;
	blob = load(args[0], &size, FDT_MAX_SIZE);
	ok = blob != 0 && fdt_open(&fdt, blob, size);
	paniclog_prepare(ok ? &fdt : 0, &facts.boot, &facts.withheld, &kept, &paniclog);
	printf("paniclog: %d: %s\n", paniclog.status, paniclog.refusal);
	printf("pair: %d\n", paniclog.withheld);
	print_withheld(&kept);
	/* The line the loader prints after the ranges (boot.c). */
	paniclog_report(&paniclog);
	free(blob);
	return 0;
}

static int cmd_keep(char **args)
{
	uint8_t *ram;
	uint32_t size = 0;
	FILE *file;

	ram = load(args[0], &size, PANICLOG_REGION_SIZE);
	if (ram == 0 || size != PANICLOG_REGION_SIZE) {
		fprintf(stderr, "the RAM of the panic log is a file of 2 MiB\n");
		return 2;
	}
	printf("kept: %d\nram:\n", paniclog_keep(ram, ram + PANICLOG_COPY - PANICLOG_BASE));
	fwrite(ram, 1, PANICLOG_REGION_SIZE, stdout);
	file = fopen(args[0], "wb");
	if (file != 0) {
		fwrite(ram, 1, PANICLOG_REGION_SIZE, file);
		fclose(file);
	}
	free(ram);
	return 0;
}

static int cmd_record(char **args)
{
	uint8_t *adt;
	uint32_t size = 0;

	adt = load(args[0], &size, 0x7fffffffu);
	if (adt == 0) {
		return 2;
	}
	printf("enable: %d\n", paniclog_enable(adt));
	printf("named: %d\n", paniclog_name_copy(adt, PANICLOG_COPY));
	printf("tree:\n");
	fwrite(adt, 1, size, stdout);
	free(adt);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "has") == 0) {
		return cmd_has(argv + 2);
	}
	if (argc == 3 && strcmp(argv[1], "ram") == 0) {
		return cmd_ram(argv + 2);
	}
	if (argc == 4 && strcmp(argv[1], "plan") == 0) {
		return cmd_plan(argv + 2);
	}
	if (argc == 3 && strcmp(argv[1], "keep") == 0) {
		return cmd_keep(argv + 2);
	}
	if (argc == 3 && strcmp(argv[1], "record") == 0) {
		return cmd_record(argv + 2);
	}
	return 2;
}
