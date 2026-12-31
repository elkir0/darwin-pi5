/*
 * Host driver for the loader's NVRAM code (bootloader/src/nvram.c), with the device tree
 * reader (fdt.c) and the ADT walker (adt.c) it works with, compiled unchanged; the four UART
 * functions are replaced by stubs that write to stdout.  tests/test_loader_nvram.py builds
 * this with the host compiler and drives it with a ramdisk region written for each case.
 *
 * The driver's core (kexts/DtvGraphics/dtv_nvram.c) is linked in as well, in its own
 * translation unit: the loader and the driver must read a bank the same way, and the driver
 * says for each input whether they do.
 *
 *   loader_nvram_host REGION PAYLOAD_BYTES PADDING [--lz4] [--adt ADT]
 *
 * REGION is the ramdisk as the firmware would hand it over: a payload, PADDING bytes (0
 * to 3, or more), then the file of 32 KiB when there is one.  PAYLOAD_BYTES is how many of
 * its first bytes are the payload (of a DTVPLZ41 container: its whole size, as
 * main.c knows it from the header).  With --adt the banks are copied into that tree, as
 * the loader does before the kernel starts, and the properties are printed.  What is
 * printed:
 *
 *   has-file 0|1       whether the region ends with nvram.bin
 *   root-before ...    what fdt_initrd_root() finds behind the payload as the region is: a
 *                      "root" is what the loader would hand the kernel behind the payload
 *   load N             nvram_load(): 0 none, 1 loaded, 2 a file with no whole bank
 *   region SIZE        the region after the loader took the file off it
 *   trimmed SIZE       the region after the firmware's padding is off it too (nvram_trim,
 *                      once the payload's size is known)
 *   root-after ...     what fdt_initrd_root() finds behind the payload then
 *   bank I STATE GEN   for each of the two banks of the loader's copy
 *   current N          the bank the kernel starts from
 *   line: ...          the line the loader prints
 *   same-as-driver ... whether the driver's core reads the file the same way
 *   adt-written 0|1    whether nvram_adt() wrote the three properties
 *   prop NAME ...      each of them, after
 *   kept ...           whether the banks are still whole once the region is overwritten
 */

#include "adt.h"
#include "fdt.h"
#include "nvram.h"
#include "pl011.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_nvram.h"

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
		putchar(*s++);
	}
}

void pl011_put_hex(uintptr_t base, uintptr_t value)
{
	unsigned int shift;

	pl011_puts(base, "0x");
	for (shift = 60u; shift != 0u; shift -= 4u) {
		pl011_putc(base, "0123456789abcdef"[(value >> shift) & 0xfu]);
	}
	pl011_putc(base, "0123456789abcdef"[value & 0xfu]);
}

void pl011_put_hex32(uintptr_t base, uint32_t value)
{
	unsigned int i;

	pl011_puts(base, "0x");
	for (i = 0u; i < 8u; i++) {
		pl011_putc(base, "0123456789abcdef"[(value >> (28u - i * 4u)) & 0xfu]);
	}
}

static uint8_t *read_file(const char *path, size_t *length)
{
	FILE *file = fopen(path, "rb");
	uint8_t *blob;
	long size;

	if (file == 0 || fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
	    fseek(file, 0, SEEK_SET) != 0) {
		return 0;
	}
	blob = malloc(size != 0 ? (size_t)size : 1u);
	if (blob == 0 || fread(blob, 1, (size_t)size, file) != (size_t)size) {
		free(blob);
		fclose(file);
		return 0;
	}
	fclose(file);
	*length = (size_t)size;
	return blob;
}

static void print_root(const char *label, int found, const struct fdt_region *root)
{
	printf("%s ", label);
	if (found) {
		printf("0x%llx+0x%llx\n", (unsigned long long)root->start, (unsigned long long)root->size);
	} else {
		printf("none\n");
	}
}

static void print_prop(const uint8_t *adt, const char *name, size_t shown)
{
	int len = 0;
	const uint8_t *value = adt_prop((uint8_t *)adt, "/chosen", name, &len);
	size_t i;

	printf("prop %s len=%d ", name, len);
	if (value == 0) {
		printf("absent\n");
		return;
	}
	for (i = 0u; i < shown && i < (size_t)len; i++) {
		printf("%02x", value[i]);
	}
	printf("%s\n", (size_t)len > shown ? "..." : "");
}

/* What the two implementations say of a file, compared one answer at a time. */
static int same_reading(const uint8_t *file, const struct nvram_file *loader)
{
	uint8_t core_proxy[DTV_NVRAM_BANK_BYTES], core_banks[DTV_NVRAM_FILE_BYTES];
	uint32_t core_current = 99u;
	uint32_t i;
	int same = 1;
	int core_newest = dtv_nvram_newest(file);
	int loader_newest = nvram_newest(file);

	for (i = 0u; i < NVRAM_BANKS; i++) {
		int a = (int)dtv_nvram_bank_state(file + i * DTV_NVRAM_BANK_BYTES);
		int b = nvram_bank_state(file + i * NVRAM_BANK_BYTES);

		if (a != b || dtv_nvram_generation(file + i * DTV_NVRAM_BANK_BYTES) !=
				  nvram_generation(file + i * NVRAM_BANK_BYTES)) {
			same = 0;
		}
	}
	if (core_newest != loader_newest) {
		same = 0;
	}
	if (core_newest >= 0) {
		if (dtv_nvram_select(file, core_proxy, core_banks, &core_current) != DTV_NVRAM_OK ||
		    core_current != loader->current ||
		    memcmp(core_banks, loader->banks, DTV_NVRAM_FILE_BYTES) != 0 ||
		    memcmp(core_proxy, loader->banks + loader->current * NVRAM_BANK_BYTES,
			   DTV_NVRAM_BANK_BYTES) != 0) {
			same = 0;
		}
	} else if (loader->banks[0] != 0u || loader->banks[NVRAM_BANK_BYTES] != 0u) {
		same = 0;
	}
	return same;
}

int main(int argc, char **argv)
{
	struct fdt_region root;
	struct nvram_file *loader;
	uint8_t *region, *adt = 0;
	size_t length = 0u, adt_length = 0u;
	uint64_t start, size, payload_bytes;
	unsigned long padding;
	int lz4 = 0;
	const char *adt_path = 0;

	if (argc < 4) {
		return 2;
	}
	{
		int i;

		for (i = 4; i < argc; i++) {
			if (strcmp(argv[i], "--lz4") == 0) {
				lz4 = 1;
			} else if (strcmp(argv[i], "--adt") == 0 && i + 1 < argc) {
				adt_path = argv[++i];
			} else {
				return 2;
			}
		}
	}
	region = read_file(argv[1], &length);
	payload_bytes = strtoull(argv[2], 0, 0);
	padding = strtoul(argv[3], 0, 0);
	if (region == 0 || payload_bytes > length || padding > length - payload_bytes) {
		return 2;
	}
	if (adt_path != 0) {
		adt = read_file(adt_path, &adt_length);
		if (adt == 0) {
			return 2;
		}
	}
	/* The loader keeps its own copy: one of its own, as in the image, never inside the
	 * region. */
	loader = calloc(1u, sizeof(*loader));

	start = (uint64_t)(uintptr_t)region;
	size = (uint64_t)length;

	printf("has-file %d\n", nvram_region_has_file(start, size));
	/* A file is looked for at the very end of the region and nowhere else: the same
	 * bytes one sector, one cluster, or 32 KiB before the end are not seen. */
	if (length > NVRAM_FILE_BYTES) {
		printf("has-file-earlier %d %d\n", nvram_region_has_file(start, size - 512u),
		       nvram_region_has_file(start, size - NVRAM_FILE_BYTES));
	}
	print_root("root-before", fdt_initrd_root(&(struct fdt_region){start, size}, payload_bytes, &root),
		   &root);
	{
		int state = nvram_load(start, &size, loader);

		printf("load %d\n", state);
		printf("region 0x%llx\n", (unsigned long long)size);
		/* The decision of main.c, both paths, from the region as it is left once the
		 * payload's size is known and its padding is off: a root behind the payload is
		 * handed to the kernel (plain), and refused behind a compressed one. */
		(void)nvram_trim(&size, payload_bytes);
		printf("trimmed 0x%llx\n", (unsigned long long)size);
		print_root("root-after", fdt_initrd_root(&(struct fdt_region){start, size}, payload_bytes, &root),
			   &root);
		/* The line itself, as the UART would carry it, behind a mark the test finds. */
		fputs("line: ", stdout);
		nvram_report(0, state, loader);
	}
	{
		uint32_t i;

		for (i = 0u; i < NVRAM_BANKS; i++) {
			printf("bank %u %d %u\n", i, nvram_bank_state(loader->banks + i * NVRAM_BANK_BYTES),
			       nvram_generation(loader->banks + i * NVRAM_BANK_BYTES));
		}
		printf("current %u\n", loader->current);
	}
	if (length >= NVRAM_FILE_BYTES && nvram_region_has_file(start, (uint64_t)length)) {
		printf("same-as-driver %d\n", same_reading(region + length - NVRAM_FILE_BYTES, loader));
	}
	(void)lz4;
	if (adt != 0) {
		printf("adt-written %d\n", nvram_adt(adt, loader));
		print_prop(adt, "nvram-proxy-data", 16u);
		print_prop(adt, "nvram-current-bank", 4u);
		print_prop(adt, "dtv-nvram-banks", 16u);
		print_prop(adt, "nvram-bank-size", 4u);
		print_prop(adt, "nvram-bank-count", 4u);
		print_prop(adt, "nvram-total-size", 4u);
	}
	/* The banks the loader kept do not depend on the region any more: overwrite it all,
	 * as the unpack or the copy of the kernel would, and read them again. */
	{
		uint32_t generation = nvram_generation(loader->banks + loader->current * NVRAM_BANK_BYTES);

		memset(region, 0xa5, length);
		printf("kept %u %d\n", generation,
		       nvram_generation(loader->banks + loader->current * NVRAM_BANK_BYTES) == generation &&
			   nvram_bank_state(loader->banks + loader->current * NVRAM_BANK_BYTES) ==
			       NVRAM_BANK_VALID);
	}
	(void)padding;
	free(region);
	free(adt);
	free(loader);
	return 0;
}
