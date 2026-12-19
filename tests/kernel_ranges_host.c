/*
 * Host driver for the two ends of /chosen/reserved-ranges, the property through
 * which the loader tells the kernel which RAM it withholds (Q37, patches/0039).
 *
 * The writing end is the loader's own walker of the payload's device tree
 * (bootloader/src/adt.c), compiled unchanged: it does what the handoff does
 * (bootloader/src/boot.c). The reading end is the kernel's reader
 * (pmap_reserved_ranges_init) and its predicate (pmap_is_bad_ram), as they
 * stand in the patch that adds them to XNU: tests/test_loader_fdt.py copies
 * their text from the patch into kernel_ranges.inc before building this.
 * What they take from XNU is defined here with the values of this port: 16 KiB
 * pages (pexpert/pexpert/arm64/BCM2712.h), the types of osfmk/mach/vm_types.h
 * and osfmk/arm/pmap_public.h, and the two SecureDT functions of
 * pexpert/pexpert/device_tree.h, which read the same tree in memory through
 * the loader's walker.
 *
 *   kernel_ranges_host <tree.adt> <base> <end> [<start> <length> ...]
 *
 * The tree is the one the packer builds (tools/adt/adt.py); base..end is the
 * window the kernel manages; the pairs are the ranges the loader withholds:
 * all hexadecimal, as 0x... The handoff's test is made and the pairs are
 * written as it writes them; the kernel's reader then reads them back.
 * Prints:
 *
 *   adt:     has 1|0            whether the handoff widens the window
 *   adt:     wrote N            pairs written, fewer than given if one did not fit
 *   kernel:  range 0x<first>+0x<bytes>
 *   kernel:  N ranges, P pages withheld
 *   kernel:  D pages differ     pages withheld outside the pairs written, or in
 *                               them and not withheld
 *   tree:
 *   the tree, as it was left
 *
 * The tree is read into a buffer of exactly its size, so a sanitizer build
 * reports any read or write past it.
 */

#include "adt.h"
#include "fdt.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What the kernel's reader takes from XNU, with the values of this port. */
#define kError (-1)
#define kSuccess 1
#define PAGE_SHIFT 14
#define PAGE_SIZE (1 << PAGE_SHIFT)
#define PAGE_MASK (PAGE_SIZE - 1)
#define atop(x) ((pmap_paddr_t)(x) >> PAGE_SHIFT)
#define os_add_overflow(a, b, result) __builtin_add_overflow(a, b, result)

typedef void *DTEntry;
typedef uint64_t pmap_paddr_t;
typedef uint32_t ppnum_t;

static pmap_paddr_t gPhysBase;
static pmap_paddr_t avail_end;

/* The tree in memory, and the node the kernel looked up: the real functions
 * walk the flattened tree of boot_args (pexpert/gen/device_tree.c). */
static uint8_t *tree;
static const char *looked_up;

static int SecureDTLookupEntry(const DTEntry searchPoint, const char *pathName, DTEntry *foundEntry)
{
	static char path[256];

	(void)searchPoint;
	/* The separator that starts a path is optional here, as in the kernel;
	 * the walker wants it. */
	if (*pathName == '/') {
		looked_up = pathName;
	} else {
		snprintf(path, sizeof(path), "/%s", pathName);
		looked_up = path;
	}
	/* Every node has a "name" property: that tells whether the node is there. */
	if (!adt_has_prop(tree, looked_up, "name", 1)) {
		return kError;
	}
	*foundEntry = tree;
	return kSuccess;
}

static int SecureDTGetProperty(const DTEntry entry, const char *propertyName,
			       void const **propertyValue, unsigned int *propertySize)
{
	int length = 0;
	uint8_t *value = adt_prop((uint8_t *)entry, looked_up, propertyName, &length);

	if (value == 0) {
		return kError;
	}
	*propertyValue = value;
	*propertySize = (unsigned int)length;
	return kSuccess;
}

/* The kernel's reader and predicate, as the patch carries them. */
#include "kernel_ranges.inc"

static uint64_t hex(const char *text)
{
	return strtoull(text, 0, 16);
}

static uint8_t *load(const char *path, long *size)
{
	FILE *file = fopen(path, "rb");
	uint8_t *blob;

	if (file == 0 || fseek(file, 0, SEEK_END) != 0 || (*size = ftell(file)) <= 0 ||
	    fseek(file, 0, SEEK_SET) != 0) {
		return 0;
	}
	blob = malloc((size_t)*size);
	if (blob != 0 && fread(blob, 1, (size_t)*size, file) != (size_t)*size) {
		free(blob);
		blob = 0;
	}
	fclose(file);
	return blob;
}

int main(int argc, char **argv)
{
	struct fdt_region pairs[FDT_MAX_WITHHELD];
	unsigned long withheld = 0;
	unsigned long differ = 0;
	pmap_paddr_t page;
	long size;
	uint8_t *adt;
	int count;
	int wrote;
	int has;
	int i;

	if (argc < 4 || (argc - 4) % 2 != 0 || (argc - 4) / 2 > FDT_MAX_WITHHELD) {
		fprintf(stderr, "usage: %s <tree.adt> <base> <end> [<start> <length> ...]\n",
			argv[0]);
		return 2;
	}
	adt = load(argv[1], &size);
	if (adt == 0) {
		fprintf(stderr, "%s: cannot read %s\n", argv[0], argv[1]);
		return 2;
	}
	tree = adt;
	gPhysBase = hex(argv[2]);
	avail_end = hex(argv[3]);
	count = (argc - 4) / 2;
	for (i = 0; i < count; i++) {
		pairs[i].start = hex(argv[4 + 2 * i]);
		pairs[i].size = hex(argv[5 + 2 * i]);
	}

	/* The handoff (bootloader/src/boot.c): the property widens the window
	 * when it is there, whole; a widened window fills it. */
	has = adt_has_prop(adt, "/chosen", "reserved-ranges", FDT_MAX_WITHHELD * 16);
	printf("adt:     has %d\n", has);
	wrote = 0;
	if (has) {
		int len = 0;
		uint8_t *value = adt_prop(adt, "/chosen", "reserved-ranges", &len);

		if (value != 0) {
			memset(value, 0, (size_t)len);
			for (i = 0; i < count; i++) {
				if (adt_put_u64_at(adt, "/chosen", "reserved-ranges",
						   2u * (unsigned int)i, pairs[i].start) == 0 ||
				    adt_put_u64_at(adt, "/chosen", "reserved-ranges",
						   2u * (unsigned int)i + 1u, pairs[i].size) == 0) {
					break;
				}
				wrote++;
			}
		}
	}
	printf("adt:     wrote %d\n", wrote);

	/* initialize_ram_ranges reads the ranges once it has the pages managed. */
	pmap_reserved_ranges_init();
	for (i = 0; i < (int)pmap_reserved_range_count; i++) {
		ppnum_t first = pmap_reserved_ranges[i].first;
		unsigned long long pages = pmap_reserved_ranges[i].last - first + 1u;

		printf("kernel:  range 0x%016llx+0x%016llx\n",
		       (unsigned long long)first * PAGE_SIZE, pages * PAGE_SIZE);
	}
	/* Every page of the window: withheld exactly when it is in a pair written. */
	for (page = gPhysBase; page < avail_end; page += PAGE_SIZE) {
		ppnum_t ppn = (ppnum_t)atop(page);
		int expected = 0;
		bool bad = pmap_is_bad_ram(ppn);

		for (i = 0; i < wrote; i++) {
			if (page >= pairs[i].start && page < pairs[i].start + pairs[i].size) {
				expected = 1;
			}
		}
		withheld += bad;
		differ += bad != expected;
	}
	printf("kernel:  %u ranges, %lu pages withheld\n", pmap_reserved_range_count, withheld);
	printf("kernel:  %lu pages differ\n", differ);

	printf("tree:\n");
	fwrite(adt, 1, (size_t)size, stdout);
	free(adt);
	return ferror(stdout) ? 1 : 0;
}
