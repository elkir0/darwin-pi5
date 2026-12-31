#ifndef DARWINTV_MMU_H
#define DARWINTV_MMU_H

#include <stdint.h>

struct fdt;
struct fdt_region;

/*
 * Static EL1 identity-map translation tables for the loader.
 *
 * 4 KiB granule, 40-bit VA space (T0SZ = 24, TTBR0 only, EPD1 = 1), IPS read
 * from ID_AA64MMFR0_EL1.PARange. Level 0 selects 512 GiB halves; Level 1 uses
 * 1 GiB blocks where uniform; Level 2 uses 2 MiB blocks where a GiB is split;
 * Level 3 (4 KiB pages) is used only for 2 MiB blocks that hold an MMIO page,
 * the loader's executable code, a non-2-MiB bank edge, or a firmware-reserved
 * range that shares its 2 MiB block with the loader, FDT, initrd, or log.
 */

#define MMU_VA_BITS 40u
#define MMU_VA_LIMIT (UINT64_C(1) << MMU_VA_BITS)
#define MMU_PAGE_SIZE UINT64_C(0x1000)
#define MMU_BLOCK_2M UINT64_C(0x200000)
#define MMU_BLOCK_1G UINT64_C(0x40000000)
#define MMU_MAX_TABLES 64u
#define MMU_MAX_DEVICES 8
#define MMU_MAX_RESERVED 32

/* MAIR_EL1 attribute indices: Attr0 = Device-nGnRnE, Attr1 = Normal WB WA. */
#define MMU_MAIR_IDX_DEVICE 0u
#define MMU_MAIR_IDX_NORMAL 1u
#define MMU_MAIR_VALUE (UINT64_C(0x00) | (UINT64_C(0xFF) << 8))

/* Stage 1 descriptor bits (4 KiB granule). */
#define MMU_DESC_VALID (UINT64_C(1) << 0)
#define MMU_DESC_BLOCK (UINT64_C(1) << 0)
#define MMU_DESC_TABLE (UINT64_C(3) << 0)
#define MMU_ADDR_MASK UINT64_C(0x0000FFFFFFFFF000)

#define MMU_ATTR_IDX(idx) ((uint64_t)(idx) << 2)
#define MMU_ATTR_SH_NONE (UINT64_C(0) << 8)
#define MMU_ATTR_SH_IS (UINT64_C(3) << 8)
#define MMU_ATTR_AF (UINT64_C(1) << 10)
#define MMU_ATTR_PXN (UINT64_C(1) << 53)
#define MMU_ATTR_UXN (UINT64_C(1) << 54)

#define MMU_LEAF_DEVICE                                                                            \
	(MMU_ATTR_IDX(MMU_MAIR_IDX_DEVICE) | MMU_ATTR_SH_NONE | MMU_ATTR_AF | MMU_ATTR_PXN |       \
	 MMU_ATTR_UXN)
#define MMU_LEAF_NORMAL_RW                                                                         \
	(MMU_ATTR_IDX(MMU_MAIR_IDX_NORMAL) | MMU_ATTR_SH_IS | MMU_ATTR_AF | MMU_ATTR_PXN |         \
	 MMU_ATTR_UXN)
#define MMU_LEAF_NORMAL_RWX                                                                        \
	(MMU_ATTR_IDX(MMU_MAIR_IDX_NORMAL) | MMU_ATTR_SH_IS | MMU_ATTR_AF | MMU_ATTR_UXN)

struct mmu_region {
	uint64_t start;
	uint64_t size;
};

struct mmu_config {
	uint64_t loader_start;
	uint64_t loader_text_end;
	uint64_t loader_end;
	uint64_t uart_base;
	struct mmu_region devices[MMU_MAX_DEVICES];
	int device_count;
	struct mmu_region fallback_ram;
	struct mmu_region fdt_region;
	struct mmu_region initrd_region;
	struct mmu_region log_region;
};

struct mmu_tables {
	uint64_t tables[MMU_MAX_TABLES][512] __attribute__((aligned(4096)));
	uint64_t base_pa;
	uint32_t used;
};

/*
 * Computes TCR_EL1 for a 40-bit VA space (T0SZ = 24, 4 KiB granule, TTBR0
 * only) with IPS taken from ID_AA64MMFR0_EL1.PARange.
 */
uint64_t mmu_tcr_value(uint64_t mmfr0);

/*
 * Collects firmware-reserved ranges that must not be mapped Normal cacheable:
 * /reserved-memory children with reg (skipping linux,cma-like nodes that have
 * "reusable" and lack "no-map") plus /memreserve/ entries.
 */
int mmu_collect_reserved(const struct fdt *fdt, struct mmu_region *out, int max);

/*
 * Builds static identity-map tables into *t using base_pa as the physical
 * address of t->tables[0]. Returns 1 on success, 0 if the table pool ran out.
 */
int mmu_build_tables(struct mmu_tables *t, uint64_t base_pa, const struct fdt *fdt,
		     const struct mmu_config *cfg);

/*
 * Walks the tables built in *t for virtual address va. Returns 1 if mapped
 * (writing the leaf descriptor to *desc and level 1/2/3 to *level) or 0 if
 * unmapped.
 */
int mmu_walk(const struct mmu_tables *t, uint64_t va, uint64_t *desc, int *level);

/*
 * Builds the board's translation tables, cleans+invalidates the ranges written
 * before caches were on, and enables EL1 MMU, D-cache and I-cache.
 * Returns 1 if enabled, 0 if table building failed (loader continues uncached).
 */
int mmu_enable(const struct fdt *fdt, uint64_t dtb, const struct fdt_region *initrd);

/*
 * Records a range written by the loader (e.g. an unpacked payload) so that
 * mmu_disable() cleans+invalidates it to PoC before handing off to XNU.
 */
void mmu_record_dirty(uint64_t start, uint64_t size);

/*
 * Cleans and invalidates to PoC a range of RAM that was written by somebody
 * else (the firmware, the kernel of the start before) and is about to be read
 * with the caches on: as mmu_enable() does for the tree and the payload. A
 * line another master left dirty reaches memory, a stale clean line of this
 * core is dropped. Pages mapped Device are left alone. Nothing when the MMU
 * is off.
 */
void mmu_invalidate(uint64_t start, uint64_t size);

/*
 * Cleans and invalidates all kernel-visible and loader-written ranges to PoC,
 * disables MMU/caches, restores SCTLR/TCR/MAIR/TTBR0, invalidates I-cache and
 * EL1 TLBs, and jumps to entry_pa with x0 = args_pa.
 */
void mmu_disable(uint64_t args_pa, uint64_t entry_pa, const struct mmu_region *clean_ranges,
		 int clean_count) __attribute__((noreturn));

#endif /* DARWINTV_MMU_H */
