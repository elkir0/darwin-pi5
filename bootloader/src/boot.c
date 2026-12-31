/*
 * M2: hand off to the XNU in the payload.
 *
 * Physical layout after the copy:
 *
 *   phys_base                  the 16 KiB page below the kernel image
 *   phys_base + 16 KiB         the Mach-O header (the first bytes of __TEXT),
 *                              then the other segments, contiguously
 *   end of the last segment    the ADT, copied from the payload and patched
 *   after the ADT              boot_args
 *
 * boot_args names the page below the image, not the header: XNU's start.s
 * takes the address its header really is at, subtracts physBase, and adds the
 * difference to virtBase and physBase alike. So the rule is linear: a segment
 * at vmaddr V lands at phys_base + 16 KiB + (V - virt_base), where virt_base is
 * the header's own link address, and virtBase = virt_base - 16 KiB. The same
 * layout as the loader of the xnu-on-pi port.
 *
 * deviceTreeP is the one field that is not physical.  XNU keeps that pointer
 * as it is given and still dereferences it after arm_vm_init() has replaced
 * the identity map with its own tables, which map the tree at
 * phys + virtBase - physBase: so it is handed over at that kernel address.
 *
 * The loader stays below phys_base. Everything is checked before anything is
 * written; the kernel image must not reach into the payload it is copied from.
 *
 * The window the kernel is given (boot_args.memSize) is the /memory bank it is
 * loaded in, cut at the first region the firmware reserved above it
 * (fdt_ram_limit). A payload whose ADT carries /chosen/reserved-ranges asks
 * for more (Q37): its kernel withholds the RAM it must not use, so the window
 * goes to the top of the highest bank and the property names what is no RAM
 * or the firmware's inside it. The image, the ADT and boot_args stay where the
 * first rule put them, below the first reservation.
 *
 * A root image that the firmware loaded behind the payload, in the ramdisk
 * /chosen/linux,initrd-start names, is not copied: its range goes to
 * /chosen/memory-map/RAMDisk of the ADT, and XNU mounts it from there as a
 * memory device (rd=md0). A payload alone ends with its own size; the root
 * begins at the first 16 KiB boundary past it (fdt_initrd_root). XNU keeps
 * nothing out of its free memory for /chosen/memory-map: iBoot does that on a
 * device of Apple's, and the firmware of these boards does not reserve its
 * ramdisk. So the root is withheld like the RAM that is no RAM, in
 * /chosen/reserved-ranges: the payload has to carry the property (Q37).
 *
 * The panic log of the kernel is kept the same way (paniclog.h): two MiB at
 * PANICLOG_BASE are RAM the kernel withholds, the loader copies the log there
 * before the kernel starts, and a payload whose ADT carries the property
 * dtv-panic-log is told where. A start that cannot keep them goes on without.
 */

#include "boot.h"
#include "adt.h"
#include "board.h"
#include "boot_args.h"
#include "counter.h"
#include "entropy.h"
#include "fdt.h"
#include "mmu.h"
#include "nvram.h"
#include "paniclog.h"
#include "payload.h"
#include "pl011.h"

#include <stdint.h>

/* XNU's image starts one 16 KiB page above the base it is given (makedefs:
 * "Offset image base by page to have iBoot load kernel TEXT correctly"). */
#define KERNEL_HEADER_OFFSET 0x4000u
#define PAGE_16K 0x4000u
/* Largest block XNU maps its image with: an L2 block at 16 KiB pages. */
#define L2_BLOCK_32M 0x02000000u
#define BOOT_ARGS_REVISION 2u
#define BOOT_ARGS_VERSION 2u
#define RANDOM_SEED_SIZE 256u
/* /chosen/reserved-ranges: FDT_MAX_WITHHELD pairs of u64, (start, length). */
#define RESERVED_RANGES_SIZE (FDT_MAX_WITHHELD * 16u)

extern char __loader_start[];
extern char __stack_top[];

static void report(const char *label, uint64_t value)
{
	pl011_puts(PL011_BASE, label);
	pl011_put_hex(PL011_BASE, (uintptr_t)value);
	pl011_puts(PL011_BASE, "\n");
}

static void fail(const char *message) __attribute__((noreturn));
static void fail(const char *message)
{
	pl011_puts(PL011_BASE, "\nload error: ");
	pl011_puts(PL011_BASE, message);
	pl011_puts(PL011_BASE, "\n");
	for (;;) {
		__asm__ volatile("wfe");
	}
}

static void put_u64_dec(uint64_t value)
{
	char digits[20];
	int n = 0;

	do {
		digits[n++] = (char)('0' + value % 10u);
		value /= 10u;
	} while (value != 0u);
	while (n > 0) {
		pl011_putc(PL011_BASE, digits[--n]);
	}
}

void print_duration_ms(const char *label, uint64_t ticks, uint64_t freq)
{
	uint64_t ms = 0u;

	if (freq != 0u) {
		ms = (ticks / freq) * 1000u + ((ticks % freq) * 1000u) / freq;
	}
	pl011_puts(PL011_BASE, label);
	put_u64_dec(ms);
	pl011_puts(PL011_BASE, " ms\n");
}

static void copy_forward_64(uint8_t *dst, const uint8_t *src, uint64_t length)
{
	while (length > 0u && ((uintptr_t)dst & 7u) != 0u) {
		*dst++ = *src++;
		length--;
	}
#if defined(__aarch64__)
	while (length >= 64u) {
		uint64_t r0, r1, r2, r3, r4, r5, r6, r7;

		__asm__ volatile("ldp %0, %1, [%8, #0]\n\t"
				 "ldp %2, %3, [%8, #16]\n\t"
				 "ldp %4, %5, [%8, #32]\n\t"
				 "ldp %6, %7, [%8, #48]\n\t"
				 "stp %0, %1, [%9, #0]\n\t"
				 "stp %2, %3, [%9, #16]\n\t"
				 "stp %4, %5, [%9, #32]\n\t"
				 "stp %6, %7, [%9, #48]"
				 : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3), "=&r"(r4), "=&r"(r5),
				   "=&r"(r6), "=&r"(r7)
				 : "r"(src), "r"(dst)
				 : "memory");
		src += 64u;
		dst += 64u;
		length -= 64u;
	}
#endif
	while (length >= 8u) {
		*(uint64_t *)dst = *(const uint64_t *)src;
		src += 8u;
		dst += 8u;
		length -= 8u;
	}
	while (length-- > 0u) {
		*dst++ = *src++;
	}
}

static void copy_backward_64(uint8_t *dst, const uint8_t *src, uint64_t length)
{
	dst += length;
	src += length;

	while (length > 0u && ((uintptr_t)dst & 7u) != 0u) {
		*--dst = *--src;
		length--;
	}
#if defined(__aarch64__)
	while (length >= 64u) {
		uint64_t r0, r1, r2, r3, r4, r5, r6, r7;

		src -= 64u;
		dst -= 64u;
		__asm__ volatile("ldp %0, %1, [%8, #0]\n\t"
				 "ldp %2, %3, [%8, #16]\n\t"
				 "ldp %4, %5, [%8, #32]\n\t"
				 "ldp %6, %7, [%8, #48]\n\t"
				 "stp %0, %1, [%9, #0]\n\t"
				 "stp %2, %3, [%9, #16]\n\t"
				 "stp %4, %5, [%9, #32]\n\t"
				 "stp %6, %7, [%9, #48]"
				 : "=&r"(r0), "=&r"(r1), "=&r"(r2), "=&r"(r3), "=&r"(r4), "=&r"(r5),
				   "=&r"(r6), "=&r"(r7)
				 : "r"(src), "r"(dst)
				 : "memory");
		length -= 64u;
	}
#endif
	while (length >= 8u) {
		src -= 8u;
		dst -= 8u;
		*(uint64_t *)dst = *(const uint64_t *)src;
		length -= 8u;
	}
	while (length-- > 0u) {
		*--dst = *--src;
	}
}

void copy_block(uint8_t *dst, const uint8_t *src, uint64_t length)
{
	uint64_t i;

	if (dst == src || length == 0u) {
		return;
	}
	if (dst < src || (uintptr_t)dst - (uintptr_t)src >= length) {
		/* Non-overlapping or dst < src: forward copy is safe. */
		if ((((uintptr_t)dst ^ (uintptr_t)src) & 7u) == 0u && length >= 8u) {
			copy_forward_64(dst, src, length);
			return;
		}
		for (i = 0; i < length; i++) {
			dst[i] = src[i];
		}
		return;
	}
	/* Overlapping with dst > src: copy backward. */
	if ((((uintptr_t)dst ^ (uintptr_t)src) & 7u) == 0u &&
	    (uintptr_t)dst - (uintptr_t)src >= 64u && length >= 64u) {
		copy_backward_64(dst, src, length);
		return;
	}
	for (i = length; i > 0u; i--) {
		dst[i - 1u] = src[i - 1u];
	}
}

void zero_block(uint8_t *dst, uint64_t length)
{
	while (length > 0u && ((uintptr_t)dst & 7u) != 0u) {
		*dst++ = 0u;
		length--;
	}
#if defined(__aarch64__)
	while (length >= 64u) {
		__asm__ volatile("stp xzr, xzr, [%0, #0]\n\t"
				 "stp xzr, xzr, [%0, #16]\n\t"
				 "stp xzr, xzr, [%0, #32]\n\t"
				 "stp xzr, xzr, [%0, #48]"
				 :
				 : "r"(dst)
				 : "memory");
		dst += 64u;
		length -= 64u;
	}
#endif
	while (length >= 8u) {
		*(uint64_t *)dst = 0u;
		dst += 8u;
		length -= 8u;
	}
	while (length-- > 0u) {
		*dst++ = 0u;
	}
}

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
	return (value + alignment - 1u) & ~(alignment - 1u);
}

static uint64_t virtual_counter(void)
{
	uint64_t value;

	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
	return value;
}

/* Nothing here is a proper entropy source: the goal is a seed that differs
 * from boot to boot and from board to board, mixed into XNU's early random. The
 * board's generator is mixed in after it (entropy.c). */
static void random_seed(uint8_t *seed, uint64_t dtb)
{
	uint64_t state = virtual_counter() ^ ((uint64_t)(uintptr_t)seed << 17) ^ (dtb >> 3) ^
			 0x9e3779b97f4a7c15ull;
	uint32_t i;
	uint32_t step;

	for (i = 0; i < RANDOM_SEED_SIZE; i++) {
		for (step = 0; step < 64; step++) {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			state += virtual_counter();
		}
		seed[i] = (uint8_t)state;
	}
}

void boot_handoff(const struct fdt *fdt, uint64_t dtb, const struct payload_info *info,
		  const struct fdt_region *initrd) __attribute__((noreturn));

void boot_handoff(const struct fdt *fdt, uint64_t dtb, const struct payload_info *info,
		  const struct fdt_region *initrd)
{
	const struct payload_header *header = info->header;
	const uint8_t *payload = info->adt - header->adt_offset;
	uint64_t phys_base = header->phys_base;
	uint64_t ram_end;
	uint64_t kernel_end;
	uint64_t mem_size;
	uint64_t adt_pa;
	uint64_t args_pa;
	uint64_t entry_pa;
	uint64_t cntfrq;
	uint64_t orig_cntfrq;
	uint64_t copy_start;
	uint64_t copy_end;
	uint64_t top_of_kernel_data;
	uint8_t *adt;
	struct boot_args *args;
	struct fdt_withheld withheld;
	struct fdt_framebuffer fb;
	struct fdt_region root;
	struct mmu_region clean_ranges[2];
	int clean_count = 0;
	int have_root;
	int len;
	uint32_t i;
	struct paniclog paniclog;
	struct fdt_withheld kept;
	int kept_by_paniclog = 0;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
	orig_cntfrq = cntfrq;

	/* 1. Addresses: check every destination before writing anything. */
	if (header->virt_base > header->entry_va ||
	    header->virt_base + header->mem_size < header->virt_base ||
	    phys_base + header->mem_size < phys_base ||
	    (uint64_t)(uintptr_t)payload + header->total_size < (uint64_t)(uintptr_t)payload ||
	    (header->entry_va - header->virt_base) > header->mem_size) {
		fail("payload addresses do not fit");
	}
	/* XNU maps its image from the block that holds the base, in both spaces.
	 * The base must sit at the same place in a block on each side, or the
	 * first blocks do not line up. */
	if (((phys_base ^ (header->virt_base - KERNEL_HEADER_OFFSET)) & (L2_BLOCK_32M - 1u)) != 0) {
		fail("kernel base is not aligned like its link address");
	}
	/* The RAM the kernel may use ends where the firmware's first reservation
	 * above the image starts (fdt_ram_limit); nothing of ours goes past it. */
	ram_end = fdt_ram_limit(fdt, phys_base, header->mem_size);
	kernel_end = phys_base + KERNEL_HEADER_OFFSET;
	for (i = 0; i < header->nsegs; i++) {
		const struct payload_segment *seg = &info->segments[i];
		uint64_t offset = seg->vmaddr - header->virt_base;
		uint64_t seg_end = phys_base + KERNEL_HEADER_OFFSET + offset + seg->vmsize;

		if (seg->vmaddr < header->virt_base || seg_end < seg->vmsize || seg_end > ram_end ||
		    seg->file_size > seg->vmsize) {
			fail("segment does not fit in RAM");
		}
		if (seg_end > kernel_end) {
			kernel_end = seg_end;
		}
	}
	adt_pa = align_up(kernel_end, PAGE_16K);
	args_pa = align_up(adt_pa + header->adt_size, PAGE_16K);
	if (args_pa + sizeof(struct boot_args) > ram_end) {
		fail("no room for the ADT and boot_args");
	}
	if (args_pa + sizeof(struct boot_args) > (uint64_t)(uintptr_t)payload) {
		fail("kernel image would overwrite the payload");
	}
	top_of_kernel_data = align_up(args_pa + sizeof(struct boot_args), PAGE_16K);

	/* The RAM above the bank of the kernel (Q37), for a payload whose ADT
	 * carries the property: its kernel withholds what the firmware kept, where
	 * an older one would be handed the hole between two banks. The checks
	 * above were made against the window of today; the wider one begins where
	 * it ends, so they hold for it too. A tree that puts a withheld range
	 * within reach of the kernel's first allocations is refused (fdt_withheld). */
	withheld.status = FDT_WITHHELD_NONE;
	withheld.count = 0;
	if (adt_has_prop(info->adt, "/chosen", "reserved-ranges", RESERVED_RANGES_SIZE)) {
		fdt_withheld(fdt, phys_base, header->mem_size, top_of_kernel_data, &withheld);
		if (withheld.status == FDT_WITHHELD_WIDENED) {
			ram_end = withheld.end;
		}
	}
	/* The image of a root that the firmware loaded behind the payload, in the
	 * ramdisk it declares: it stays where it is, and the kernel mounts it from
	 * there. It has to be RAM, inside the window of the kernel. */
	have_root = initrd != 0 && fdt_initrd_root(initrd, header->total_size, &root);
	if (have_root) {
		uint64_t root_end;

		if (root.start > ram_end || root.size > ram_end - root.start) {
			fail("root image is outside the RAM of the kernel");
		}
		for (i = 0; i < (uint32_t)withheld.count; i++) {
			const struct fdt_region *kept = &withheld.ranges[i];

			if (root.start < kept->start + kept->size &&
			    kept->start < root.start + root.size) {
				fail("root image covers RAM the kernel withholds");
			}
		}
		if (!adt_has_prop(info->adt, "/chosen", "reserved-ranges", RESERVED_RANGES_SIZE)) {
			fail("a root behind the payload asks for /chosen/reserved-ranges in the "
			     "ADT");
		}
		if (withheld.count >= FDT_MAX_WITHHELD) {
			fail("no range left in /chosen/reserved-ranges for the root image");
		}
		/* Whole pages, and the ranges stay sorted by start. */
		root_end = align_up(root.start + root.size, PAGE_16K);
		for (i = (uint32_t)withheld.count;
		     i > 0 && withheld.ranges[i - 1].start > root.start; i--) {
			withheld.ranges[i] = withheld.ranges[i - 1];
		}
		withheld.ranges[i].start = root.start;
		withheld.ranges[i].size = root_end - root.start;
		withheld.count++;
	}
	mem_size = ram_end - phys_base;
	/* The framebuffer the bootloader set, read before anything is copied: the
	 * kernel's console will draw in it if the tree says where it is. */
	fdt_framebuffer(fdt, ram_end, &withheld, &fb);

	/* 1b. The panic log (paniclog.h): for a payload whose ADT carries the
	 * property the copy is named in, the two MiB are kept when this start has
	 * nothing in them, and withheld from the kernel when its window reaches
	 * them. The pair is taken after the root's, which a start cannot do
	 * without; none left, and there is no panic log. Nothing here stops a
	 * start: an older payload carries neither property, and then one line. */
	paniclog.status = PANICLOG_OFF;
	paniclog.refusal = "";
	if (paniclog_adt_has(info->adt, &paniclog.refusal) != 0) {
		struct paniclog_boot boot;

		boot.loader_start = (uint64_t)(uintptr_t)__loader_start;
		boot.loader_end = (uint64_t)(uintptr_t)__stack_top;
		boot.base = phys_base;
		boot.image_end = top_of_kernel_data;
		boot.ram_end = ram_end;
		boot.payload_start = (uint64_t)(uintptr_t)payload;
		boot.payload_size = header->total_size;
		boot.dtb = dtb;
		boot.dtb_size = fdt != 0 ? fdt->size : 0u;
		boot.root.start = have_root ? root.start : 0u;
		boot.root.size = have_root ? root.size : 0u;
		boot.fb = &fb;
		/* The ramdisk of the firmware, when it declared one: the payload's
		 * container, and a root behind an uncompressed payload. */
		boot.ramdisk.start = initrd != 0 ? initrd->start : 0u;
		boot.ramdisk.size = initrd != 0 ? initrd->size : 0u;
		paniclog_prepare(fdt, &boot, &withheld, &kept, &paniclog);
		if (paniclog.status == PANICLOG_READY) {
			fdt_withheld_copy(&withheld, &kept);
			kept_by_paniclog = 1;
		}
	}

	/* 2. The segments, then zero what the file does not provide.
	 * Measured before counter_start() changes the Pi 5 counter prescaler. */
	copy_start = virtual_counter();
	for (i = 0; i < header->nsegs; i++) {
		const struct payload_segment *seg = &info->segments[i];
		uint8_t *dst = (uint8_t *)(uintptr_t)(phys_base + KERNEL_HEADER_OFFSET +
						      (seg->vmaddr - header->virt_base));

		copy_block(dst, payload + seg->file_offset, seg->file_size);
		zero_block(dst + seg->file_size, seg->vmsize - seg->file_size);
	}

	/* 3. The ADT, with what only the running board knows. */
	adt = (uint8_t *)(uintptr_t)adt_pa;
	copy_block(adt, info->adt, header->adt_size);
	copy_end = virtual_counter();
	print_duration_ms("copy:    ", copy_end - copy_start, orig_cntfrq);
	cntfrq = counter_start(cntfrq, (const char *)adt_prop(adt, "/chosen", "boot-args", &len));
	pl011_puts(PL011_BASE, "counter: ");
	pl011_put_hex(PL011_BASE, cntfrq);
	pl011_puts(PL011_BASE, "\n");
	{
		/* The revision of the board, which only the firmware's tree knows: its
		 * /model ends with it ("Raspberry Pi 5 Model B Rev 1.1"), and the loader
		 * writes it into the "Rev 1.x" of /product's product-name and
		 * product-description, in place. An older payload carries no such
		 * properties: that is not an error, and nothing is printed. */
		int model_len = 0;
		const uint8_t *model = fdt_model(fdt, &model_len);

		if (model != 0 && adt_product_revision(adt, (const char *)model, model_len) != 0) {
			uint8_t *name = adt_prop(adt, "/product", "product-name", &len);

			pl011_puts(PL011_BASE, "product: ");
			pl011_puts(PL011_BASE, (const char *)name);
			pl011_puts(PL011_BASE, "\n");
		}
	}
	if (adt_put_u64(adt, "/chosen", "dram-base", phys_base) == 0 ||
	    adt_put_u64(adt, "/chosen", "dram-size", mem_size) == 0 ||
	    adt_put_u32(adt, "/cpus/cpu0", "timebase-frequency", (uint32_t)cntfrq) == 0) {
		fail("ADT lacks a property to patch");
	}
	{
		uint8_t *seed = adt_prop(adt, "/chosen", "random-seed", &len);

		if (seed == 0 || len != (int)RANDOM_SEED_SIZE) {
			fail("ADT random-seed is not 256 bytes");
		}
		random_seed(seed, dtb);
		pl011_puts(PL011_BASE, "random:  ");
		pl011_puts(PL011_BASE, entropy_name(entropy_mix_board(seed, RANDOM_SEED_SIZE)));
		pl011_puts(PL011_BASE, "\n");
	}
	{
		/* Empty, so that the kernel withholds nothing, unless the window was
		 * widened: then one pair (start, length) per range, the rest zero. */
		uint8_t *ranges = adt_prop(adt, "/chosen", "reserved-ranges", &len);

		if (ranges != 0 && len >= (int)RESERVED_RANGES_SIZE) {
			zero_block(ranges, (uint64_t)len);
			for (i = 0; i < (uint32_t)withheld.count; i++) {
				if (adt_put_u64_at(adt, "/chosen", "reserved-ranges", 2u * i,
						   withheld.ranges[i].start) == 0 ||
				    adt_put_u64_at(adt, "/chosen", "reserved-ranges", 2u * i + 1u,
						   withheld.ranges[i].size) == 0) {
					fail("ADT reserved-ranges is too short");
				}
			}
		}
	}

	/* The NVRAM of macOS as it was kept on the disk (nvram.c): the banks the loader took
	 * off the ramdisk of the firmware go into the three properties of /chosen, in place,
	 * before the kernel reads them.  Without a file, or with a tree that has not the
	 * property of the driver, the tree keeps the empty bank it was packed with. */
	(void)nvram_adt(adt, &nvram);

	/* 3b. The panic log: the copy, then the kernel is told of it. What is
	 * read is what the kernel of the start before wrote. XNU maps the panic
	 * region write-combined (ml_io_map_wcomb), which for DRAM is
	 * CACHE_ATTRINDX_WRITECOMB: no cache, buffered writes
	 * (osfmk/arm64/proc_reg.h; wimg_to_pte of osfmk/arm/pmap/pmap.c). So
	 * the log never sat in a data cache, and the kernel cleaned the region
	 * to PoC and waited before anything restarted the board
	 * (PE_sync_panic_buffers). No core has mapped these pages as cacheable
	 * since: the kernel of the start before gave them to nobody
	 * (patches/0039), and this loader touches them only here. A line a
	 * core may have fetched on speculation is clean, and holds that same
	 * memory: mmu_invalidate drops it all the same, before the first byte
	 * is read. The copy is written through the cache, as everything else
	 * here, and cleaned to PoC before the kernel starts (mmu_record_dirty,
	 * then mmu_disable). */
	if (kept_by_paniclog) {
		mmu_invalidate((uint64_t)PANICLOG_BASE, PANICLOG_REGION_SIZE);
		if (paniclog_keep((uint8_t *)(uintptr_t)PANICLOG_BASE,
				  (uint8_t *)(uintptr_t)PANICLOG_COPY) != 0 &&
		    paniclog_name_copy(adt, PANICLOG_COPY) != 0) {
			paniclog.status = PANICLOG_KEPT;
		}
		mmu_record_dirty((uint64_t)PANICLOG_BASE, PANICLOG_REGION_SIZE);
		paniclog_enable(adt);
	}
	if (have_root &&
	    (adt_put_u64_at(adt, "/chosen/memory-map", "RAMDisk", 0, root.start) == 0 ||
	     adt_put_u64_at(adt, "/chosen/memory-map", "RAMDisk", 1, root.size) == 0)) {
		fail("ADT lacks /chosen/memory-map/RAMDisk of 16 bytes");
	}

	/* 4. boot_args, right behind the ADT. */
	if (info->cmdline_size == 0 || info->cmdline_size > BOOT_LINE_LENGTH ||
	    info->cmdline[info->cmdline_size - 1] != '\0') {
		fail("payload command line is invalid");
	}
	args = (struct boot_args *)(uintptr_t)args_pa;
	zero_block((uint8_t *)args, sizeof(struct boot_args));
	args->Revision = BOOT_ARGS_REVISION;
	args->Version = BOOT_ARGS_VERSION;
	/* The page below the header: start.s adds (header - physBase) to both. */
	args->virtBase = header->virt_base - KERNEL_HEADER_OFFSET;
	args->physBase = phys_base;
	args->memSize = mem_size;
	args->topOfKernelData = top_of_kernel_data;
	/* The kernel address of the tree (see the top of this file).  XNU moves both
	 * bases to the header before it maps anything, which leaves this sum unchanged. */
	args->deviceTreeP = adt_pa + args->virtBase - args->physBase;
	args->deviceTreeLength = (uint32_t)header->adt_size;
	for (i = 0; i < info->cmdline_size; i++) {
		args->CommandLine[i] = info->cmdline[i];
	}
	args->memSizeActual = mem_size;
	/* The framebuffer of the bootloader, when the loader knows where it is. Its
	 * address is physical: bit 0 tells XNU so, whatever the state of its VM
	 * when it reads the field (initialize_screen, video_console.c), and XNU
	 * maps the memory itself. No display: that selects the console of text
	 * over the progress display. XNU sends its console to the screen only when
	 * the boot line's serial= does not ask for the serial port. */
	if (fb.status == FDT_FB_OK) {
		args->Video.v_baseAddr = fb.base | 1u;
		args->Video.v_rowBytes = fb.stride;
		args->Video.v_width = fb.width;
		args->Video.v_height = fb.height;
		args->Video.v_depth = fb.depth;
	}

	entry_pa = phys_base + KERNEL_HEADER_OFFSET + (header->entry_va - header->virt_base);
	report("kernel:  ", phys_base);
	report("entry:   ", entry_pa);
	report("mem:     ", mem_size);
	report("ram end: ", ram_end);
	fdt_withheld_report(&withheld);
	fdt_framebuffer_report(&fb);
	paniclog_report(&paniclog);
	report("adt:     ", adt_pa);
	report("args:    ", args_pa);
	if (have_root) {
		report("root:    ", root.start);
		report("root end:", root.start + root.size);
	}

	/* 4b. Floating point and SIMD on, before the kernel enables them itself.
	 * XNU's start.s enables them with one write to CPACR_EL1 and no context
	 * synchronization event after it, and the architecture guarantees such a
	 * change only after one (ARM ARM DDI 0487, "Context synchronization").
	 * QEMU applies the write at once; the Cortex-A76 of the bench trapped the
	 * kernel's first SIMD instruction (HIL_JOURNAL.md, E8). FPEN, bits [21:20],
	 * to 0b11: no trap at EL0 or EL1. The kernel writes the same value. */
	__asm__ volatile("msr cpacr_el1, %0\n"
			 "isb"
			 :
			 : "r"(UINT64_C(0x300000))
			 : "memory");

	/* 5. Clean everything XNU reads to PoC, turn off MMU and caches, restore
	 * EL1 translation registers, and jump with x0 = physical boot_args. */
	clean_ranges[clean_count].start = phys_base;
	clean_ranges[clean_count].size = top_of_kernel_data - phys_base;
	clean_count++;
	if (have_root) {
		clean_ranges[clean_count].start = root.start;
		clean_ranges[clean_count].size = root.size;
		clean_count++;
	}
	mmu_disable(args_pa, entry_pa, clean_ranges, clean_count);
}
