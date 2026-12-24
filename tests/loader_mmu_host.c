/*
 * Host driver for the loader's MMU table builder (bootloader/src/mmu.c) and
 * unpack address selector (bootloader/src/payload.c).
 *
 * Compiles bootloader/src/mmu.c and bootloader/src/fdt.c unchanged under
 * -fsanitize=address,undefined, builds static EL1 translation tables for an
 * FDT (or no FDT), and dumps every mapped range plus TCR_EL1 values.
 *
 *   loader_mmu_host build <dtb_or_dash> <board> <load_addr> <text_end>
 *       <loader_end> <dtb_addr> <initrd_start> <initrd_size>
 *   loader_mmu_host tcr <mmfr0_hex>
 *   loader_mmu_host unpack-addr <dtb_or_dash> <dtb_addr> <fallback_start>
 *       <fallback_size> <container_addr> <container_size> <raw_size>
 *       <loader_start> <loader_end> <kernel_phys> <kernel_top>
 */

#include "boot.h"
#include "fdt.h"
#include "mmu.h"
#include "payload.h"
#include "pl011.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Stubs required by fdt.c and payload.c on the host. */
void pl011_putc(uintptr_t base, char c)
{
	(void)base;
	(void)c;
}

void pl011_puts(uintptr_t base, const char *s)
{
	(void)base;
	(void)s;
}

void pl011_put_hex(uintptr_t base, uintptr_t value)
{
	(void)base;
	(void)value;
}

void pl011_put_hex32(uintptr_t base, uint32_t value)
{
	(void)base;
	(void)value;
}

void copy_block(uint8_t *dst, const uint8_t *src, uint64_t length)
{
	if (length != 0u) {
		memmove(dst, src, (size_t)length);
	}
}

void zero_block(uint8_t *dst, uint64_t length)
{
	if (length != 0u) {
		memset(dst, 0, (size_t)length);
	}
}

static uint64_t parse_u64(const char *text)
{
	return strtoull(text, 0, 0);
}

static uint8_t *load_file(const char *path, uint32_t *out_size)
{
	FILE *f;
	long len;
	uint8_t *buf;

	if (strcmp(path, "-") == 0) {
		*out_size = 0;
		return 0;
	}
	f = fopen(path, "rb");
	if (f == 0 || fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 ||
	    (unsigned long)len > FDT_MAX_SIZE || fseek(f, 0, SEEK_SET) != 0) {
		if (f != 0) {
			fclose(f);
		}
		return 0;
	}
	buf = malloc(len > 0 ? (size_t)len : 1u);
	if (buf == 0) {
		fclose(f);
		return 0;
	}
	if (len > 0 && fread(buf, 1, (size_t)len, f) != (size_t)len) {
		free(buf);
		fclose(f);
		return 0;
	}
	fclose(f);
	*out_size = (uint32_t)len;
	return buf;
}

static const char *classify_desc(uint64_t desc)
{
	uint64_t idx = (desc >> 2) & 7u;
	uint64_t sh = (desc >> 8) & 3u;
	int af = ((desc >> 10) & 1u) != 0u;
	int pxn = ((desc >> 53) & 1u) != 0u;
	int uxn = ((desc >> 54) & 1u) != 0u;

	if (!af || !uxn) {
		return "BAD_ATTR";
	}
	if (idx == MMU_MAIR_IDX_DEVICE) {
		return (pxn && sh == 0u) ? "DEVICE_XN" : "BAD_DEVICE";
	}
	if (idx == MMU_MAIR_IDX_NORMAL) {
		if (sh != 3u) {
			return "BAD_SH";
		}
		return pxn ? "NORMAL_RW" : "NORMAL_RWX";
	}
	return "BAD_IDX";
}

/* Exhaustively walks the built tables and prints every mapped leaf range. */
static void dump_tables(const struct mmu_tables *t)
{
	uint64_t base_pa = t->base_pa;
	uint64_t l0_i;

	for (l0_i = 0; l0_i < 2u; l0_i++) {
		uint64_t e0 = t->tables[0][l0_i];
		const uint64_t *l1;
		uint64_t l1_i;

		if ((e0 & 3u) != MMU_DESC_TABLE) {
			continue;
		}
		l1 = t->tables[((e0 & MMU_ADDR_MASK) - base_pa) / MMU_PAGE_SIZE];
		for (l1_i = 0; l1_i < 512u; l1_i++) {
			uint64_t va1 = (l0_i << 39) | (l1_i << 30);
			uint64_t e1 = l1[l1_i];
			const uint64_t *l2;
			uint64_t l2_i;

			if ((e1 & MMU_DESC_VALID) == 0u) {
				continue;
			}
			if ((e1 & 3u) == MMU_DESC_BLOCK) {
				if ((e1 & MMU_ADDR_MASK) != va1) {
					printf("ERROR non-identity L1 va=0x%llx desc=0x%llx\n",
					       (unsigned long long)va1, (unsigned long long)e1);
				}
				printf("MAP 0x%012llx 0x%012llx L1 %s\n", (unsigned long long)va1,
				       (unsigned long long)(va1 + MMU_BLOCK_1G), classify_desc(e1));
				continue;
			}
			l2 = t->tables[((e1 & MMU_ADDR_MASK) - base_pa) / MMU_PAGE_SIZE];
			for (l2_i = 0; l2_i < 512u; l2_i++) {
				uint64_t va2 = va1 | (l2_i << 21);
				uint64_t e2 = l2[l2_i];
				const uint64_t *l3;
				uint64_t l3_i;

				if ((e2 & MMU_DESC_VALID) == 0u) {
					continue;
				}
				if ((e2 & 3u) == MMU_DESC_BLOCK) {
					if ((e2 & MMU_ADDR_MASK) != va2) {
						printf("ERROR non-identity L2 va=0x%llx\n",
						       (unsigned long long)va2);
					}
					printf("MAP 0x%012llx 0x%012llx L2 %s\n",
					       (unsigned long long)va2,
					       (unsigned long long)(va2 + MMU_BLOCK_2M),
					       classify_desc(e2));
					continue;
				}
				l3 = t->tables[((e2 & MMU_ADDR_MASK) - base_pa) / MMU_PAGE_SIZE];
				for (l3_i = 0; l3_i < 512u; l3_i++) {
					uint64_t va3 = va2 | (l3_i << 12);
					uint64_t e3 = l3[l3_i];

					if ((e3 & 3u) != MMU_DESC_TABLE) {
						continue;
					}
					if ((e3 & MMU_ADDR_MASK) != va3) {
						printf("ERROR non-identity L3 va=0x%llx\n",
						       (unsigned long long)va3);
					}
					printf("MAP 0x%012llx 0x%012llx L3 %s\n",
					       (unsigned long long)va3,
					       (unsigned long long)(va3 + MMU_PAGE_SIZE),
					       classify_desc(e3));
				}
			}
		}
	}
}

static int cmd_build(char **argv)
{
	static struct mmu_tables tables;
	struct fdt fdt;
	struct fdt_region log;
	struct mmu_config cfg;
	const char *why = 0;
	uint32_t dtb_size = 0;
	uint8_t *blob = load_file(argv[0], &dtb_size);
	int fdt_ok = blob != 0 && fdt_open(&fdt, blob, dtb_size);
	const char *board = argv[1];

	memset(&cfg, 0, sizeof(cfg));
	cfg.loader_start = parse_u64(argv[2]);
	cfg.loader_text_end = parse_u64(argv[3]);
	cfg.loader_end = parse_u64(argv[4]);

	if (strcmp(board, "pi5") == 0) {
		cfg.uart_base = UINT64_C(0x107d001000);
		cfg.devices[0].start = UINT64_C(0x107d208000);
		cfg.devices[0].size = MMU_PAGE_SIZE;
		cfg.devices[1].start = UINT64_C(0x107c280000);
		cfg.devices[1].size = MMU_PAGE_SIZE;
		cfg.devices[2].start = UINT64_C(0x107c003000);
		cfg.devices[2].size = MMU_PAGE_SIZE;
		cfg.device_count = 3;
		cfg.fallback_ram.start = cfg.loader_start;
		cfg.fallback_ram.size = UINT64_C(0x10000000) - cfg.loader_start;
	} else if (strcmp(board, "qemu-raspi4b") == 0) {
		cfg.uart_base = UINT64_C(0xfe201000);
		cfg.fallback_ram.start = cfg.loader_start;
		cfg.fallback_ram.size = UINT64_C(0x10000000) - cfg.loader_start;
	} else {
		cfg.uart_base = UINT64_C(0x09000000);
		cfg.fallback_ram.start = cfg.loader_start;
		cfg.fallback_ram.size = UINT64_C(0x50000000) - cfg.loader_start;
	}

	if (fdt_ok) {
		cfg.fdt_region.start = parse_u64(argv[5]);
		cfg.fdt_region.size = fdt.size;
		if (fdt_bootloader_log(&fdt, &log, &why)) {
			cfg.log_region.start = log.start;
			cfg.log_region.size = log.size;
		}
	}
	cfg.initrd_region.start = parse_u64(argv[6]);
	cfg.initrd_region.size = parse_u64(argv[7]);

	if (!mmu_build_tables(&tables, UINT64_C(0x00240000), fdt_ok ? &fdt : 0, &cfg)) {
		printf("BUILD_FAILED\n");
		free(blob);
		return 1;
	}
	printf("TABLES %u\n", tables.used);
	dump_tables(&tables);
	free(blob);
	return 0;
}

static int cmd_unpack_addr(char **argv)
{
	struct fdt fdt;
	struct fdt_region fallback;
	uint32_t dtb_size = 0;
	uint8_t *blob = load_file(argv[0], &dtb_size);
	int fdt_ok = blob != 0 && fdt_open(&fdt, blob, dtb_size);
	uint64_t addr;

	fallback.start = parse_u64(argv[2]);
	fallback.size = parse_u64(argv[3]);
	addr = payload_choose_unpack_addr(parse_u64(argv[4]), parse_u64(argv[5]),
					  parse_u64(argv[6]), fdt_ok ? &fdt : 0, parse_u64(argv[1]),
					  &fallback, parse_u64(argv[7]), parse_u64(argv[8]),
					  parse_u64(argv[9]), parse_u64(argv[10]));
	printf("0x%016llx\n", (unsigned long long)addr);
	free(blob);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 10 && strcmp(argv[1], "build") == 0) {
		return cmd_build(argv + 2);
	}
	if (argc == 3 && strcmp(argv[1], "tcr") == 0) {
		printf("0x%016llx\n", (unsigned long long)mmu_tcr_value(parse_u64(argv[2])));
		return 0;
	}
	if (argc == 13 && strcmp(argv[1], "unpack-addr") == 0) {
		return cmd_unpack_addr(argv + 2);
	}
	return 2;
}
