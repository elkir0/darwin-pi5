/*
 * EL1 identity-map translation tables and cache maintenance for the loader.
 *
 * Memory policy:
 *   - RAM (from FDT /memory banks, or the board's fallback window when no FDT
 *     is present) is Normal Inner/Outer Write-Back Write-Allocate, Inner
 *     Shareable. Only the loader's own executable text [__loader_start,
 *     __text_end) is executable (PXN = 0, UXN = 1); every other RAM page and
 *     block is execute-never (PXN = 1, UXN = 1).
 *   - Device MMIO pages (PL011 UART on every board; on Pi 5 also RNG200,
 *     the local prescaler and the 1 MHz system timer used by counter.c and
 *     entropy.c) are mapped Device-nGnRnE, execute-never. The loader never
 *     reads or writes the framebuffer pixels (it only parses metadata from
 *     /chosen/log or simple-framebuffer), so the framebuffer is not mapped.
 *   - Firmware-reserved ranges (/reserved-memory excluding reusable CMA pools
 *     that lack no-map, plus /memreserve/ entries) must not be speculatively
 *     fetched as Normal cacheable memory. Where a 2 MiB block containing a
 *     reserved range does not overlap the loader image, FDT, initrd, or
 *     /chosen/log, the entire 2 MiB block is left UNMAPPED (invalid descriptor
 *     0): unmapped memory cannot be speculatively fetched and any accidental
 *     access faults immediately through fault_report. Where a 2 MiB block
 *     shares space between a reserved range and something the loader needs
 *     (for example atf@0 at 0x0..0x80000 sharing [0x0, 0x200000) with a
 *     loader linked at 0x80000), that 2 MiB block is split into 4 KiB pages
 *     so the reserved pages stay unmapped while the loader's pages stay
 *     Normal. If the firmware placed the FDT, initrd, or /chosen/log itself
 *     inside a reserved range or outside /memory (as the Pi 5 bootloader
 *     places /chosen/log in the bank hole at 0x3ff23000), those exact 4 KiB
 *     pages are mapped Device-nGnRnE execute-never so the loader can read
 *     them without mapping reserved memory Normal cacheable.
 *   - Everything else in the 40-bit VA space is left unmapped.
 */

#include "mmu.h"

#include "board.h"
#include "fdt.h"
#include "payload.h"

#include <stdint.h>

#if defined(BOARD_RASPBERRY_PI_5)
#define PI5_RNG200_PAGE UINT64_C(0x107d208000)
#define PI5_PRESCALER_PAGE UINT64_C(0x107c280000)
#define PI5_SYSTIMER_PAGE UINT64_C(0x107c003000)
#endif

static uint64_t align_down(uint64_t value, uint64_t align)
{
	return value & ~(align - 1u);
}

static uint64_t align_up(uint64_t value, uint64_t align)
{
	if (value > UINT64_MAX - (align - 1u)) {
		return UINT64_MAX & ~(align - 1u);
	}
	return (value + align - 1u) & ~(align - 1u);
}

static int clip_to_va(uint64_t start, uint64_t size, uint64_t *out_start, uint64_t *out_end)
{
	uint64_t end;

	if (size == 0u || start >= MMU_VA_LIMIT) {
		return 0;
	}
	end = size > MMU_VA_LIMIT - start ? MMU_VA_LIMIT : start + size;
	if (end <= start) {
		return 0;
	}
	*out_start = start;
	*out_end = end;
	return 1;
}

static int ranges_overlap(uint64_t a_start, uint64_t a_end, uint64_t b_start, uint64_t b_end)
{
	return a_start < b_end && b_start < a_end;
}

static int region_overlaps(const struct mmu_region *r, uint64_t start, uint64_t end)
{
	uint64_t r_start;
	uint64_t r_end;

	if (r == 0 || !clip_to_va(r->start, r->size, &r_start, &r_end)) {
		return 0;
	}
	return ranges_overlap(r_start, r_end, start, end);
}

static void zero_table(uint64_t *table)
{
	uint32_t i;

	for (i = 0; i < 512u; i++) {
		table[i] = 0u;
	}
}

static int alloc_table(struct mmu_tables *t)
{
	uint32_t idx;

	if (t->used >= MMU_MAX_TABLES) {
		return -1;
	}
	idx = t->used++;
	zero_table(t->tables[idx]);
	return (int)idx;
}

static uint64_t table_pa(const struct mmu_tables *t, int idx)
{
	return t->base_pa + (uint64_t)idx * MMU_PAGE_SIZE;
}

static uint64_t *table_ptr(struct mmu_tables *t, uint64_t pa)
{
	uint64_t idx = (pa - t->base_pa) / MMU_PAGE_SIZE;

	return t->tables[idx];
}

static const uint64_t *table_ptr_const(const struct mmu_tables *t, uint64_t pa)
{
	uint64_t idx = (pa - t->base_pa) / MMU_PAGE_SIZE;

	return t->tables[idx];
}

/*
 * Ensures *entry is a Table descriptor and returns a pointer to its child
 * table. If *entry currently holds a Block descriptor of size block_size
 * (1 GiB at L1, 2 MiB at L2), it is split into 512 equivalent child entries.
 */
static uint64_t *ensure_child(struct mmu_tables *t, uint64_t *entry, uint64_t parent_va,
			      uint64_t block_size)
{
	uint64_t desc = *entry;
	int idx;
	uint64_t *child;

	if ((desc & 3u) == MMU_DESC_TABLE) {
		return table_ptr(t, desc & MMU_ADDR_MASK);
	}
	idx = alloc_table(t);
	if (idx < 0) {
		return 0;
	}
	child = t->tables[idx];
	if ((desc & 3u) == MMU_DESC_BLOCK) {
		uint64_t child_size = block_size / 512u;
		uint64_t child_type = child_size == MMU_PAGE_SIZE ? MMU_DESC_TABLE : MMU_DESC_BLOCK;
		uint64_t attrs = desc & ~MMU_ADDR_MASK & ~UINT64_C(3);
		uint32_t i;

		for (i = 0; i < 512u; i++) {
			child[i] = (parent_va + (uint64_t)i * child_size) | attrs | child_type;
		}
	}
	*entry = table_pa(t, idx) | MMU_DESC_TABLE;
	return child;
}

/*
 * Sets [start, end) (4 KiB-aligned, inside [0, MMU_VA_LIMIT)) to leaf_attrs,
 * or unmaps it when leaf_attrs == 0. Uses 1 GiB blocks at L1 and 2 MiB blocks
 * at L2 wherever alignment and existing finer-grained tables allow.
 */
static int set_range(struct mmu_tables *t, uint64_t start, uint64_t end, uint64_t leaf_attrs)
{
	uint64_t addr = start;

	while (addr < end) {
		uint64_t l0_idx = (addr >> 39) & 0x1FFu;
		uint64_t l1_idx = (addr >> 30) & 0x1FFu;
		uint64_t l2_idx = (addr >> 21) & 0x1FFu;
		uint64_t l3_idx = (addr >> 12) & 0x1FFu;
		uint64_t *l1;
		uint64_t *l2;
		uint64_t *l3;

		if (leaf_attrs == 0u && t->tables[0][l0_idx] == 0u) {
			uint64_t next = (addr & ~(UINT64_C(0x7FFFFFFFFF))) + (UINT64_C(1) << 39);

			addr = next < end ? next : end;
			continue;
		}
		l1 = ensure_child(t, &t->tables[0][l0_idx], addr & ~(UINT64_C(0x7FFFFFFFFF)),
				  UINT64_C(1) << 39);
		if (l1 == 0) {
			return 0;
		}

		if ((addr & (MMU_BLOCK_1G - 1u)) == 0u && end - addr >= MMU_BLOCK_1G) {
			if (leaf_attrs == 0u) {
				l1[l1_idx] = 0u;
				addr += MMU_BLOCK_1G;
				continue;
			}
			if ((l1[l1_idx] & 3u) != MMU_DESC_TABLE) {
				l1[l1_idx] = addr | leaf_attrs | MMU_DESC_BLOCK;
				addr += MMU_BLOCK_1G;
				continue;
			}
		}

		if (leaf_attrs == 0u && l1[l1_idx] == 0u) {
			uint64_t next = align_down(addr, MMU_BLOCK_1G) + MMU_BLOCK_1G;

			addr = next < end ? next : end;
			continue;
		}
		l2 = ensure_child(t, &l1[l1_idx], align_down(addr, MMU_BLOCK_1G), MMU_BLOCK_1G);
		if (l2 == 0) {
			return 0;
		}

		if ((addr & (MMU_BLOCK_2M - 1u)) == 0u && end - addr >= MMU_BLOCK_2M) {
			if (leaf_attrs == 0u) {
				l2[l2_idx] = 0u;
				addr += MMU_BLOCK_2M;
				continue;
			}
			if ((l2[l2_idx] & 3u) != MMU_DESC_TABLE) {
				l2[l2_idx] = addr | leaf_attrs | MMU_DESC_BLOCK;
				addr += MMU_BLOCK_2M;
				continue;
			}
		}

		if (leaf_attrs == 0u && l2[l2_idx] == 0u) {
			uint64_t next = align_down(addr, MMU_BLOCK_2M) + MMU_BLOCK_2M;

			addr = next < end ? next : end;
			continue;
		}
		l3 = ensure_child(t, &l2[l2_idx], align_down(addr, MMU_BLOCK_2M), MMU_BLOCK_2M);
		if (l3 == 0) {
			return 0;
		}

		l3[l3_idx] = leaf_attrs == 0u ? 0u : (addr | leaf_attrs | MMU_DESC_TABLE);
		addr += MMU_PAGE_SIZE;
	}
	return 1;
}

uint64_t mmu_tcr_value(uint64_t mmfr0)
{
	uint64_t parange = mmfr0 & 0xFu;
	/* Without FEAT_LPA2, 4 KiB granule supports up to 48-bit IPS (0b101). */
	uint64_t ips = parange > 5u ? 5u : parange;

	return (uint64_t)(64u - MMU_VA_BITS) | (UINT64_C(1) << 8) | (UINT64_C(1) << 10) |
	       (UINT64_C(3) << 12) | (UINT64_C(0) << 14) | (UINT64_C(1) << 23) | (ips << 32);
}

int mmu_collect_reserved(const struct fdt *fdt, struct mmu_region *out, int max)
{
	struct fdt_region tmp[FDT_MAX_BANKS];
	int total = 0;
	int node;
	int count;
	int i;

	if (fdt == 0 || max <= 0) {
		return 0;
	}
	node = fdt_path(fdt, "/reserved-memory");
	if (node >= 0) {
		uint32_t addr_cells = fdt_cells(fdt, node, "#address-cells", 2u);
		uint32_t size_cells = fdt_cells(fdt, node, "#size-cells", 1u);
		uint32_t cursor = 0u;
		int child;

		while (total < max && (child = fdt_children(fdt, node, &cursor)) >= 0) {
			struct fdt_prop prop;
			int is_reusable = fdt_prop(fdt, child, "reusable", &prop) != 0;
			int is_nomap = fdt_prop(fdt, child, "no-map", &prop) != 0;

			/*
			 * linux,cma-like pools declare "reusable" without "no-map":
			 * they are ordinary OS-accessible RAM that stays Normal WB.
			 * Everything else under /reserved-memory (atf@0, nvram,
			 * no-map regions, static framebuffers) is firmware-reserved.
			 */
			if (is_reusable && !is_nomap) {
				continue;
			}
			count = fdt_regions(fdt, child, "reg", tmp, FDT_MAX_BANKS, addr_cells,
					    size_cells);
			for (i = 0; i < count && total < max; i++) {
				if (tmp[i].size != 0u) {
					out[total].start = tmp[i].start;
					out[total].size = tmp[i].size;
					total++;
				}
			}
		}
	}

	count = fdt_reserved(fdt, tmp, FDT_MAX_BANKS);
	for (i = 0; i < count && total < max; i++) {
		if (tmp[i].size != 0u) {
			out[total].start = tmp[i].start;
			out[total].size = tmp[i].size;
			total++;
		}
	}
	return total;
}

static int block_has_required(const struct mmu_config *cfg, uint64_t b_start, uint64_t b_end)
{
	struct mmu_region loader = {cfg->loader_start, cfg->loader_end > cfg->loader_start
							   ? cfg->loader_end - cfg->loader_start
							   : 0u};

	return region_overlaps(&loader, b_start, b_end) ||
	       region_overlaps(&cfg->fdt_region, b_start, b_end) ||
	       region_overlaps(&cfg->initrd_region, b_start, b_end) ||
	       region_overlaps(&cfg->log_region, b_start, b_end);
}

/* Ensures every 4 KiB page of r is mapped; unmapped pages become Device XN. */
static int ensure_readable_device(struct mmu_tables *t, const struct mmu_region *r)
{
	uint64_t r_start;
	uint64_t r_end;
	uint64_t p;

	if (r == 0 || !clip_to_va(r->start, r->size, &r_start, &r_end)) {
		return 1;
	}
	r_start = align_down(r_start, MMU_PAGE_SIZE);
	r_end = align_up(r_end, MMU_PAGE_SIZE);
	if (r_end > MMU_VA_LIMIT) {
		r_end = MMU_VA_LIMIT;
	}
	for (p = r_start; p < r_end; p += MMU_PAGE_SIZE) {
		if (!mmu_walk(t, p, 0, 0)) {
			if (!set_range(t, p, p + MMU_PAGE_SIZE, MMU_LEAF_DEVICE)) {
				return 0;
			}
		}
	}
	return 1;
}

int mmu_build_tables(struct mmu_tables *t, uint64_t base_pa, const struct fdt *fdt,
		     const struct mmu_config *cfg)
{
	struct fdt_region banks[FDT_MAX_BANKS];
	struct mmu_region reserved[MMU_MAX_RESERVED];
	int nbanks = 0;
	int nreserved;
	int i;

	t->base_pa = base_pa;
	t->used = 0u;
	if (alloc_table(t) != 0) {
		return 0;
	}

	/* 1. Map RAM banks as Normal WB Inner-Shareable, execute-never. */
	if (fdt != 0) {
		nbanks = fdt_memory_banks(fdt, banks, FDT_MAX_BANKS);
	}
	if (nbanks == 0 && cfg->fallback_ram.size != 0u) {
		banks[0].start = cfg->fallback_ram.start;
		banks[0].size = cfg->fallback_ram.size;
		nbanks = 1;
	}
	for (i = 0; i < nbanks; i++) {
		uint64_t start;
		uint64_t end;

		if (!clip_to_va(banks[i].start, banks[i].size, &start, &end)) {
			continue;
		}
		start = align_up(start, MMU_PAGE_SIZE);
		end = align_down(end, MMU_PAGE_SIZE);
		if (start < end && !set_range(t, start, end, MMU_LEAF_NORMAL_RW)) {
			return 0;
		}
	}

	/* 2. Make the loader's own text executable (PXN = 0, UXN = 1). */
	if (cfg->loader_text_end > cfg->loader_start) {
		uint64_t start;
		uint64_t end;

		if (clip_to_va(cfg->loader_start, cfg->loader_text_end - cfg->loader_start, &start,
			       &end)) {
			start = align_down(start, MMU_PAGE_SIZE);
			end = align_up(end, MMU_PAGE_SIZE);
			if (end > MMU_VA_LIMIT) {
				end = MMU_VA_LIMIT;
			}
			if (!set_range(t, start, end, MMU_LEAF_NORMAL_RWX)) {
				return 0;
			}
		}
	}
	if (cfg->loader_end > cfg->loader_text_end) {
		uint64_t start;
		uint64_t end;

		if (clip_to_va(cfg->loader_text_end, cfg->loader_end - cfg->loader_text_end, &start,
			       &end)) {
			start = align_down(start, MMU_PAGE_SIZE);
			end = align_up(end, MMU_PAGE_SIZE);
			if (end > MMU_VA_LIMIT) {
				end = MMU_VA_LIMIT;
			}
			if (!set_range(t, start, end, MMU_LEAF_NORMAL_RW)) {
				return 0;
			}
		}
	}

	/* 3. Unmap firmware-reserved ranges to forbid speculative fetches. */
	nreserved = mmu_collect_reserved(fdt, reserved, MMU_MAX_RESERVED);
	for (i = 0; i < nreserved; i++) {
		uint64_t r_start;
		uint64_t r_end;
		uint64_t b;
		uint64_t b_end_all;

		if (!clip_to_va(reserved[i].start, reserved[i].size, &r_start, &r_end)) {
			continue;
		}
		b = align_down(r_start, MMU_BLOCK_2M);
		b_end_all = align_up(r_end, MMU_BLOCK_2M);
		if (b_end_all > MMU_VA_LIMIT) {
			b_end_all = MMU_VA_LIMIT;
		}
		for (; b < b_end_all; b += MMU_BLOCK_2M) {
			uint64_t b_end = b + MMU_BLOCK_2M;

			if (!block_has_required(cfg, b, b_end)) {
				if (!set_range(t, b, b_end, 0u)) {
					return 0;
				}
			} else {
				uint64_t u_start = align_down(r_start, MMU_PAGE_SIZE);
				uint64_t u_end = align_up(r_end, MMU_PAGE_SIZE);

				if (u_start < b) {
					u_start = b;
				}
				if (u_end > b_end) {
					u_end = b_end;
				}
				if (u_start < u_end && !set_range(t, u_start, u_end, 0u)) {
					return 0;
				}
			}
		}
	}

	/*
	 * 4. Keep FDT, initrd and /chosen/log readable even if they lie outside
	 * /memory (Pi 5 /chosen/log sits in the bank hole at 0x3ff23000) or
	 * inside a firmware reservation: map any unmapped pages Device-nGnRnE.
	 */
	if (!ensure_readable_device(t, &cfg->fdt_region) ||
	    !ensure_readable_device(t, &cfg->initrd_region) ||
	    !ensure_readable_device(t, &cfg->log_region)) {
		return 0;
	}

	/* 5. Map UART and board MMIO device pages as Device-nGnRnE, XN. */
	if (cfg->uart_base < MMU_VA_LIMIT) {
		uint64_t page = align_down(cfg->uart_base, MMU_PAGE_SIZE);

		if (!set_range(t, page, page + MMU_PAGE_SIZE, MMU_LEAF_DEVICE)) {
			return 0;
		}
	}
	for (i = 0; i < cfg->device_count && i < MMU_MAX_DEVICES; i++) {
		uint64_t start;
		uint64_t end;

		if (!clip_to_va(cfg->devices[i].start, cfg->devices[i].size, &start, &end)) {
			continue;
		}
		start = align_down(start, MMU_PAGE_SIZE);
		end = align_up(end, MMU_PAGE_SIZE);
		if (end > MMU_VA_LIMIT) {
			end = MMU_VA_LIMIT;
		}
		if (!set_range(t, start, end, MMU_LEAF_DEVICE)) {
			return 0;
		}
	}

	return 1;
}

int mmu_walk(const struct mmu_tables *t, uint64_t va, uint64_t *desc, int *level)
{
	uint64_t entry;
	const uint64_t *l1;
	const uint64_t *l2;
	const uint64_t *l3;

	if (va >= MMU_VA_LIMIT || t->used == 0u) {
		return 0;
	}
	entry = t->tables[0][(va >> 39) & 0x1FFu];
	if ((entry & 3u) != MMU_DESC_TABLE) {
		return 0;
	}
	l1 = table_ptr_const(t, entry & MMU_ADDR_MASK);
	entry = l1[(va >> 30) & 0x1FFu];
	if ((entry & MMU_DESC_VALID) == 0u) {
		return 0;
	}
	if ((entry & 3u) == MMU_DESC_BLOCK) {
		if (desc != 0) {
			*desc = entry;
		}
		if (level != 0) {
			*level = 1;
		}
		return 1;
	}
	l2 = table_ptr_const(t, entry & MMU_ADDR_MASK);
	entry = l2[(va >> 21) & 0x1FFu];
	if ((entry & MMU_DESC_VALID) == 0u) {
		return 0;
	}
	if ((entry & 3u) == MMU_DESC_BLOCK) {
		if (desc != 0) {
			*desc = entry;
		}
		if (level != 0) {
			*level = 2;
		}
		return 1;
	}
	l3 = table_ptr_const(t, entry & MMU_ADDR_MASK);
	entry = l3[(va >> 12) & 0x1FFu];
	if ((entry & 3u) != MMU_DESC_TABLE) {
		return 0;
	}
	if (desc != 0) {
		*desc = entry;
	}
	if (level != 0) {
		*level = 3;
	}
	return 1;
}

#if defined(__aarch64__) && __STDC_HOSTED__ == 0

extern char __loader_start[];
extern char __text_end[];
extern char __data_start[];
extern char __bss_end[];
extern char __stack_top[];

extern void mmu_handoff_asm(uint64_t args_pa, uint64_t entry_pa, uint64_t saved_tcr,
			    uint64_t saved_mair, uint64_t saved_ttbr0, uint64_t stack_start,
			    uint64_t stack_end, uint64_t dcache_line) __attribute__((noreturn));

static struct mmu_tables g_mmu_tables;
static uint64_t g_saved_tcr;
static uint64_t g_saved_mair;
static uint64_t g_saved_ttbr0;
static int g_mmu_enabled;
static struct mmu_region g_dirty_ranges[4];
static int g_dirty_count;

static uint64_t dcache_line_size(void)
{
	uint64_t ctr;

	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return UINT64_C(4) << ((ctr >> 16) & 0xFu);
}

static void dcache_civac_range(uint64_t start, uint64_t size)
{
	uint64_t line = dcache_line_size();
	uint64_t addr;
	uint64_t end;

	if (size == 0u) {
		return;
	}
	addr = start & ~(line - 1u);
	end = size > UINT64_MAX - start ? UINT64_MAX : start + size;
	for (; addr < end; addr += line) {
		__asm__ volatile("dc civac, %0" : : "r"(addr) : "memory");
		if (addr > UINT64_MAX - line) {
			break;
		}
	}
	__asm__ volatile("dsb sy" : : : "memory");
}

/*
 * Clips [start, start + size) against the Normal RAM regions actually mapped
 * in g_mmu_tables before performing cache maintenance on it.
 */
static void dcache_civac_mapped(uint64_t start, uint64_t size)
{
	uint64_t line = dcache_line_size();
	uint64_t end;
	uint64_t addr;

	if (size == 0u || start >= MMU_VA_LIMIT) {
		return;
	}
	end = size > MMU_VA_LIMIT - start ? MMU_VA_LIMIT : start + size;
	addr = align_down(start, MMU_PAGE_SIZE);
	while (addr < end) {
		uint64_t desc = 0u;
		int level = 0;
		uint64_t step = MMU_PAGE_SIZE;

		if (mmu_walk(&g_mmu_tables, addr, &desc, &level)) {
			uint64_t idx = (desc >> 2) & 7u;

			step =
			    level == 1 ? MMU_BLOCK_1G : (level == 2 ? MMU_BLOCK_2M : MMU_PAGE_SIZE);
			uint64_t chunk_end = align_down(addr, step) + step;

			if (chunk_end > end) {
				chunk_end = end;
			}
			if (idx == MMU_MAIR_IDX_NORMAL) {
				uint64_t c = (addr < start ? start : addr) & ~(line - 1u);

				for (; c < chunk_end; c += line) {
					__asm__ volatile("dc civac, %0" : : "r"(c) : "memory");
				}
			}
			addr = chunk_end;
		} else {
			addr += MMU_PAGE_SIZE;
		}
	}
	__asm__ volatile("dsb sy" : : : "memory");
}

void mmu_record_dirty(uint64_t start, uint64_t size)
{
	if (size == 0u ||
	    g_dirty_count >= (int)(sizeof(g_dirty_ranges) / sizeof(g_dirty_ranges[0]))) {
		return;
	}
	g_dirty_ranges[g_dirty_count].start = start;
	g_dirty_ranges[g_dirty_count].size = size;
	g_dirty_count++;
}

void mmu_invalidate(uint64_t start, uint64_t size)
{
	if (g_mmu_enabled) {
		dcache_civac_mapped(start, size);
	}
}

int mmu_enable(const struct fdt *fdt, uint64_t dtb, const struct fdt_region *initrd)
{
	struct mmu_config cfg;
	struct fdt_region log;
	const char *why = 0;
	uint64_t mmfr0;
	uint64_t tcr;
	uint64_t sctlr;
	uint64_t loader_start = (uint64_t)(uintptr_t)__loader_start;
	uint64_t loader_end = (uint64_t)(uintptr_t)__stack_top;
	uint64_t payload_start;
	uint64_t payload_clean_size;
	uint32_t i;

	for (i = 0; i < sizeof(cfg); i++) {
		((uint8_t *)&cfg)[i] = 0u;
	}
	cfg.loader_start = loader_start;
	cfg.loader_text_end = (uint64_t)(uintptr_t)__text_end;
	cfg.loader_end = loader_end;
	cfg.uart_base = (uint64_t)PL011_BASE;

#if defined(BOARD_RASPBERRY_PI_5)
	cfg.devices[0].start = PI5_RNG200_PAGE;
	cfg.devices[0].size = MMU_PAGE_SIZE;
	cfg.devices[1].start = PI5_PRESCALER_PAGE;
	cfg.devices[1].size = MMU_PAGE_SIZE;
	cfg.devices[2].start = PI5_SYSTIMER_PAGE;
	cfg.devices[2].size = MMU_PAGE_SIZE;
	cfg.device_count = 3;
#endif

	/*
	 * Fallback window when no FDT is available: starts at LOAD_ADDR (above
	 * ATF at 0x0..0x80000 on Pi/raspi4b) and spans through the payload and
	 * a full unpacked copy behind it.
	 */
	cfg.fallback_ram.start = (uint64_t)LOAD_ADDR;
	cfg.fallback_ram.size =
	    align_up((uint64_t)PAYLOAD_ADDR + 2u * (uint64_t)PAYLOAD_MAX_SIZE, MMU_BLOCK_2M) -
	    cfg.fallback_ram.start;

	if (fdt != 0) {
		cfg.fdt_region.start = dtb;
		cfg.fdt_region.size = fdt->size;
		if (fdt_bootloader_log(fdt, &log, &why)) {
			cfg.log_region.start = log.start;
			cfg.log_region.size = log.size;
		}
	}
	if (initrd != 0) {
		cfg.initrd_region.start = initrd->start;
		cfg.initrd_region.size = initrd->size;
	}

	/* Save entry EL1 translation registers before writing them. */
	__asm__ volatile("mrs %0, tcr_el1" : "=r"(g_saved_tcr));
	__asm__ volatile("mrs %0, mair_el1" : "=r"(g_saved_mair));
	__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(g_saved_ttbr0));

	if (!mmu_build_tables(&g_mmu_tables, (uint64_t)(uintptr_t)g_mmu_tables.tables, fdt, &cfg)) {
		g_mmu_enabled = 0;
		return 0;
	}

	/*
	 * Cache maintenance before turning on SCTLR_EL1.M/C/I (by VA only;
	 * set/way operations are never used because they are not broadcast):
	 *
	 * - Loader image (.data, .bss including page tables, stack): written
	 *   with caches off; dc civac discards any stale cache lines before
	 *   cached accesses begin.
	 * - FDT, /chosen/log (if Normal), and payload: written by the firmware
	 *   before jumping to the loader, either via CPU with its own caches
	 *   or by DMA (TFTP/SD). We use dc civac rather than dc ivac: if the
	 *   firmware wrote via CPU caches and left any dirty line uncleaned to
	 *   PoC, dc ivac would discard the firmware's data whereas dc civac
	 *   preserves it; if another master (DMA) wrote the buffer, the CPU
	 *   cache has no dirty lines for it and dc civac simply invalidates
	 *   any stale clean lines so cached reads see the freshly loaded RAM.
	 */
	dcache_civac_range(loader_start, loader_end - loader_start);
	if (fdt != 0) {
		dcache_civac_mapped(dtb, fdt->size);
		if (cfg.log_region.size != 0u) {
			dcache_civac_mapped(cfg.log_region.start, cfg.log_region.size);
		}
	}
	if (initrd != 0) {
		payload_start = initrd->start;
		payload_clean_size =
		    initrd->size > PAYLOAD_MAX_SIZE ? (uint64_t)PAYLOAD_MAX_SIZE : initrd->size;
	} else {
		payload_start = (uint64_t)PAYLOAD_ADDR;
		payload_clean_size = (uint64_t)PAYLOAD_MAX_SIZE;
	}
	dcache_civac_mapped(payload_start, payload_clean_size);

	__asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
	tcr = mmu_tcr_value(mmfr0);

	__asm__ volatile("msr mair_el1, %0\n\t"
			 "msr tcr_el1, %1\n\t"
			 "msr ttbr0_el1, %2\n\t"
			 "isb\n\t"
			 "tlbi vmalle1\n\t"
			 "ic iallu\n\t"
			 "dsb sy\n\t"
			 "isb"
			 :
			 : "r"(MMU_MAIR_VALUE), "r"(tcr),
			   "r"((uint64_t)(uintptr_t)g_mmu_tables.tables)
			 : "memory");

	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	sctlr |= (UINT64_C(1) << 0) | (UINT64_C(1) << 2) | (UINT64_C(1) << 12); /* M, C, I */
	__asm__ volatile("msr sctlr_el1, %0\n\t"
			 "isb"
			 :
			 : "r"(sctlr)
			 : "memory");

	g_mmu_enabled = 1;
	return 1;
}

void mmu_disable(uint64_t args_pa, uint64_t entry_pa, const struct mmu_region *clean_ranges,
		 int clean_count)
{
	uint64_t line = 0u;
	uint64_t saved_tcr;
	uint64_t saved_mair;
	uint64_t saved_ttbr0;
	int i;

	if (g_mmu_enabled) {
		/*
		 * Clean+invalidate to PoC everything the kernel reads (segments,
		 * ADT, boot_args, root image) and any temporary RAM written
		 * while caches were on (unpacked payload) so no dirty lines
		 * remain when XNU starts with caches off and later enables them.
		 */
		for (i = 0; i < clean_count; i++) {
			dcache_civac_mapped(clean_ranges[i].start, clean_ranges[i].size);
		}
		for (i = 0; i < g_dirty_count; i++) {
			dcache_civac_mapped(g_dirty_ranges[i].start, g_dirty_ranges[i].size);
		}
		line = dcache_line_size();
		saved_tcr = g_saved_tcr;
		saved_mair = g_saved_mair;
		saved_ttbr0 = g_saved_ttbr0;
	} else {
		__asm__ volatile("mrs %0, tcr_el1" : "=r"(saved_tcr));
		__asm__ volatile("mrs %0, mair_el1" : "=r"(saved_mair));
		__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(saved_ttbr0));
	}

	/*
	 * Hand off to the aligned no-stack, no-data assembly routine which
	 * finishes cleaning+invalidating loader data/bss/stack, turns off
	 * SCTLR_EL1.M/C/I (0x30d00800), restores TCR/MAIR/TTBR0, invalidates
	 * I-cache and EL1 TLBs, and jumps to entry_pa with x0 = args_pa.
	 */
	mmu_handoff_asm(args_pa, entry_pa, saved_tcr, saved_mair, saved_ttbr0,
			(uint64_t)(uintptr_t)__data_start, (uint64_t)(uintptr_t)__stack_top, line);
}

#endif /* __aarch64__ && __STDC_HOSTED__ == 0 */
