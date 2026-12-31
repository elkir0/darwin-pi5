#include "payload.h"

#include "board.h"
#include "boot.h"
#include "boot_args.h"
#include "fdt.h"
#include "lz4.h"
#include "mmu.h"
#include "paniclog.h"
#include "pl011.h"

#include <stdint.h>

#define PAYLOAD_KERNEL_HEADER_OFFSET UINT64_C(0x4000)
#define PAYLOAD_PAGE_16K UINT64_C(0x4000)
#define PAYLOAD_PEEK_MAX (PAYLOAD_HEADER_SIZE + PAYLOAD_MAX_SEGMENTS * PAYLOAD_SEGMENT_SIZE)

static const uint32_t crc32_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u,
    0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

static uint64_t read_ticks(void)
{
#if defined(__aarch64__) && __STDC_HOSTED__ == 0
	uint64_t value;

	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
	return value;
#else
	return 0u;
#endif
}

static uint32_t crc32_update_sw(uint32_t crc, const uint8_t *data, uint64_t length)
{
	uint64_t i;

	for (i = 0; i < length; i++) {
		crc = (crc >> 4) ^ crc32_nibble[(crc ^ data[i]) & 0xFu];
		crc = (crc >> 4) ^ crc32_nibble[(crc ^ (data[i] >> 4)) & 0xFu];
	}
	return crc;
}

#if defined(__aarch64__) && __STDC_HOSTED__ == 0
static int cpu_has_crc32(void)
{
	uint64_t isar0;

	__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
	return ((isar0 >> 16) & 0xFu) >= 1u;
}

static inline uint32_t hw_crc32b(uint32_t crc, uint8_t byte)
{
	__asm__(".arch_extension crc\n\tcrc32b %w0, %w0, %w1" : "+r"(crc) : "r"((uint32_t)byte));
	return crc;
}

static inline uint32_t hw_crc32x(uint32_t crc, uint64_t word)
{
	__asm__(".arch_extension crc\n\tcrc32x %w0, %w0, %1" : "+r"(crc) : "r"(word));
	return crc;
}

static uint32_t crc32_update_hw(uint32_t crc, const uint8_t *data, uint64_t length)
{
	while (length > 0u && ((uintptr_t)data & 7u) != 0u) {
		crc = hw_crc32b(crc, *data++);
		length--;
	}
	while (length >= 32u) {
		const uint64_t *p = (const uint64_t *)data;

		crc = hw_crc32x(crc, p[0]);
		crc = hw_crc32x(crc, p[1]);
		crc = hw_crc32x(crc, p[2]);
		crc = hw_crc32x(crc, p[3]);
		data += 32u;
		length -= 32u;
	}
	while (length >= 8u) {
		crc = hw_crc32x(crc, *(const uint64_t *)data);
		data += 8u;
		length -= 8u;
	}
	while (length > 0u) {
		crc = hw_crc32b(crc, *data++);
		length--;
	}
	return crc;
}
#endif

uint32_t payload_crc32_update(uint32_t crc, const uint8_t *data, uint64_t length)
{
#if defined(__aarch64__) && __STDC_HOSTED__ == 0
	if (cpu_has_crc32()) {
		return crc32_update_hw(crc, data, length);
	}
#endif
	return crc32_update_sw(crc, data, length);
}

uint32_t payload_crc32_zeroed(const uint8_t *data, uint64_t length, uint64_t zero_offset)
{
	static const uint8_t zero_crc[4] = {0, 0, 0, 0};
	uint32_t crc = 0xFFFFFFFFu;

	crc = payload_crc32_update(crc, data, zero_offset);
	crc = payload_crc32_update(crc, zero_crc, sizeof(zero_crc));
	crc = payload_crc32_update(crc, data + zero_offset + 4u, length - (zero_offset + 4u));
	return crc ^ 0xFFFFFFFFu;
}

static int magic_matches(const char *bytes, const char *magic)
{
	uint32_t i;

	for (i = 0; i < 8u; i++) {
		if (bytes[i] != magic[i]) {
			return 0;
		}
	}
	return 1;
}

static uint64_t align_up_u64(uint64_t value, uint64_t align)
{
	if (value > UINT64_MAX - (align - 1u)) {
		return UINT64_MAX;
	}
	return (value + align - 1u) & ~(align - 1u);
}

static uint64_t align_down_u64(uint64_t value, uint64_t align)
{
	return value & ~(align - 1u);
}

int payload_validate_timed(const void *buffer, uint32_t max_size, struct payload_info *info,
			   uint64_t *crc_ticks)
{
	const struct payload_header *header = (const struct payload_header *)buffer;
	const uint8_t *bytes = (const uint8_t *)buffer;
	uint64_t table_end;
	uint64_t t0;
	uint64_t t1;
	uint32_t crc;
	uint32_t i;

	if (max_size < PAYLOAD_HEADER_SIZE) {
		return 0;
	}
	if (!magic_matches(header->magic, PAYLOAD_MAGIC) || header->version != PAYLOAD_VERSION ||
	    header->header_size < PAYLOAD_HEADER_SIZE || header->total_size > max_size ||
	    header->total_size < PAYLOAD_HEADER_SIZE || header->nsegs == 0 ||
	    header->nsegs > PAYLOAD_MAX_SEGMENTS) {
		return 0;
	}

	if (header->header_size > header->total_size ||
	    header->nsegs > (header->total_size - header->header_size) / PAYLOAD_SEGMENT_SIZE) {
		return 0;
	}
	table_end = header->header_size + (uint64_t)header->nsegs * PAYLOAD_SEGMENT_SIZE;
	if (table_end > header->total_size || header->adt_offset > header->total_size ||
	    header->adt_size > header->total_size - header->adt_offset ||
	    header->cmdline_offset > header->total_size ||
	    header->cmdline_size > header->total_size - header->cmdline_offset) {
		return 0;
	}

	/* The CRC field is at offset 92 in the DTVPLD01 header. */
	t0 = read_ticks();
	crc = payload_crc32_zeroed(bytes, header->total_size, 92u);
	t1 = read_ticks();
	if (crc_ticks != 0) {
		*crc_ticks = t1 - t0;
	}
	if (crc != header->crc32) {
		return 0;
	}

	for (i = 0; i < header->nsegs; i++) {
		const struct payload_segment *segment =
		    (const struct payload_segment *)(bytes + header->header_size +
						     (uint64_t)i * PAYLOAD_SEGMENT_SIZE);
		uint64_t offset;

		if (segment->file_offset > header->total_size ||
		    segment->file_size > header->total_size - segment->file_offset ||
		    segment->vmaddr < header->virt_base) {
			return 0;
		}
		offset = segment->vmaddr - header->virt_base;
		if (offset > header->mem_size || segment->vmsize > header->mem_size - offset) {
			return 0;
		}
	}

	if (info != 0) {
		info->header = header;
		info->segments = (const struct payload_segment *)(bytes + header->header_size);
		info->adt = bytes + header->adt_offset;
		info->cmdline = (const char *)(bytes + header->cmdline_offset);
		info->cmdline_size = (uint32_t)header->cmdline_size;
	}
	return 1;
}

int payload_validate(const void *buffer, uint32_t max_size, struct payload_info *info)
{
	return payload_validate_timed(buffer, max_size, info, 0);
}

int payload_is_lz4(const void *buffer, uint64_t max_size)
{
	const char *bytes = (const char *)buffer;

	return max_size >= 8u && magic_matches(bytes, PAYLOAD_LZ4_MAGIC);
}

int payload_lz4_validate(const void *buffer, uint64_t region_size, uint64_t max_raw_size,
			 const char **err, uint64_t *crc_ticks)
{
	const struct payload_lz4_header *header = (const struct payload_lz4_header *)buffer;
	const uint8_t *bytes = (const uint8_t *)buffer;
	const struct payload_lz4_block *blocks;
	uint64_t expected_blocks;
	uint64_t data_pos;
	uint64_t raw_sum = 0u;
	uint64_t t0;
	uint64_t t1;
	uint32_t crc;
	uint32_t i;

	if (region_size < PAYLOAD_LZ4_HEADER_SIZE) {
		if (err != 0) {
			*err = "compressed payload header is truncated";
		}
		return 0;
	}
	if (!magic_matches(header->magic, PAYLOAD_LZ4_MAGIC) ||
	    header->header_size != PAYLOAD_LZ4_HEADER_SIZE) {
		if (err != 0) {
			*err = "invalid compressed payload header";
		}
		return 0;
	}
	if (header->total_size < PAYLOAD_LZ4_HEADER_SIZE || header->total_size > region_size) {
		if (err != 0) {
			*err = "compressed payload extends past the loaded region";
		}
		return 0;
	}
	if (header->raw_size < PAYLOAD_HEADER_SIZE || header->raw_size > max_raw_size) {
		if (err != 0) {
			*err = "compressed payload raw size is outside the payload limit";
		}
		return 0;
	}
	if (header->block_size == 0u || header->nblocks == 0u) {
		if (err != 0) {
			*err = "compressed payload has invalid block geometry";
		}
		return 0;
	}
	expected_blocks = (header->raw_size - 1u) / (uint64_t)header->block_size + 1u;
	if (expected_blocks != (uint64_t)header->nblocks ||
	    (uint64_t)header->nblocks >
		(header->total_size - header->header_size) / PAYLOAD_LZ4_ENTRY_SIZE) {
		if (err != 0) {
			*err = "compressed payload block count does not match its size";
		}
		return 0;
	}

	blocks = (const struct payload_lz4_block *)(bytes + header->header_size);
	data_pos =
	    (uint64_t)header->header_size + (uint64_t)header->nblocks * PAYLOAD_LZ4_ENTRY_SIZE;
	for (i = 0; i < header->nblocks; i++) {
		uint32_t csize = blocks[i].comp_size;
		uint32_t rsize = blocks[i].raw_size;

		if (rsize == 0u || (i + 1u < header->nblocks && rsize != header->block_size) ||
		    (i + 1u == header->nblocks && rsize > header->block_size)) {
			if (err != 0) {
				*err = "compressed payload block raw size is invalid";
			}
			return 0;
		}
		if (csize == 0u || csize > rsize || csize > header->total_size - data_pos) {
			if (err != 0) {
				*err = "compressed payload block size is invalid";
			}
			return 0;
		}
		data_pos += csize;
		raw_sum += rsize;
	}
	if (data_pos != header->total_size || raw_sum != header->raw_size) {
		if (err != 0) {
			*err = "compressed payload block table does not match total size";
		}
		return 0;
	}

	t0 = read_ticks();
	crc = payload_crc32_zeroed(bytes, header->total_size, PAYLOAD_LZ4_CRC_OFFSET);
	t1 = read_ticks();
	if (crc_ticks != 0) {
		*crc_ticks = t1 - t0;
	}
	if (crc != header->crc32) {
		if (err != 0) {
			*err = "compressed payload CRC mismatch";
		}
		return 0;
	}
	return 1;
}

/*
 * Peeks the inner DTVPLD01 header and segment table from block 0 so the loader
 * knows the kernel destination [phys_base, top_of_kernel_data) before choosing
 * where to unpack the raw payload.
 */
int payload_lz4_peek_kernel(const void *buffer, uint64_t *out_phys_base,
			    uint64_t *out_top_of_kernel_data, const char **err)
{
	static uint8_t peek[PAYLOAD_PEEK_MAX];
	const struct payload_lz4_header *container = (const struct payload_lz4_header *)buffer;
	const uint8_t *bytes = (const uint8_t *)buffer;
	const struct payload_lz4_block *blocks =
	    (const struct payload_lz4_block *)(bytes + container->header_size);
	const uint8_t *block0 =
	    bytes + container->header_size + (uint64_t)container->nblocks * PAYLOAD_LZ4_ENTRY_SIZE;
	const struct payload_header *hdr;
	uint64_t need =
	    blocks[0].raw_size < PAYLOAD_PEEK_MAX ? blocks[0].raw_size : PAYLOAD_PEEK_MAX;
	uint64_t table_end;
	uint64_t kernel_end;
	uint64_t adt_pa;
	uint64_t args_pa;
	uint32_t i;

	if (need < PAYLOAD_HEADER_SIZE) {
		if (err != 0) {
			*err = "compressed payload block 0 is smaller than the payload header";
		}
		return 0;
	}
	if (blocks[0].comp_size == blocks[0].raw_size) {
		copy_block(peek, block0, need);
	} else {
		int64_t got = lz4_decompress_prefix(block0, blocks[0].comp_size, peek, sizeof(peek),
						    (size_t)need);

		if (got < (int64_t)need) {
			if (err != 0) {
				*err = "corrupt LZ4 data in block 0";
			}
			return 0;
		}
	}

	hdr = (const struct payload_header *)peek;
	if (!magic_matches(hdr->magic, PAYLOAD_MAGIC) || hdr->version != PAYLOAD_VERSION ||
	    hdr->header_size < PAYLOAD_HEADER_SIZE || hdr->nsegs == 0u ||
	    hdr->nsegs > PAYLOAD_MAX_SEGMENTS) {
		if (err != 0) {
			*err = "compressed container does not hold a valid DTVPLD01 header";
		}
		return 0;
	}
	table_end = (uint64_t)hdr->header_size + (uint64_t)hdr->nsegs * PAYLOAD_SEGMENT_SIZE;
	if (table_end > need || hdr->total_size != container->raw_size) {
		if (err != 0) {
			*err = "inner payload header and segment table do not fit in block 0";
		}
		return 0;
	}

	kernel_end = hdr->phys_base + PAYLOAD_KERNEL_HEADER_OFFSET;
	if (kernel_end < hdr->phys_base) {
		if (err != 0) {
			*err = "inner payload phys_base wraps";
		}
		return 0;
	}
	for (i = 0; i < hdr->nsegs; i++) {
		const struct payload_segment *seg =
		    (const struct payload_segment *)(peek + hdr->header_size +
						     (uint64_t)i * PAYLOAD_SEGMENT_SIZE);
		uint64_t off;
		uint64_t seg_end;

		if (seg->vmaddr < hdr->virt_base) {
			if (err != 0) {
				*err = "inner payload segment is below virt_base";
			}
			return 0;
		}
		off = seg->vmaddr - hdr->virt_base;
		if (off > UINT64_MAX - (hdr->phys_base + PAYLOAD_KERNEL_HEADER_OFFSET) ||
		    seg->vmsize >
			UINT64_MAX - (hdr->phys_base + PAYLOAD_KERNEL_HEADER_OFFSET + off)) {
			if (err != 0) {
				*err = "inner payload segment address wraps";
			}
			return 0;
		}
		seg_end = hdr->phys_base + PAYLOAD_KERNEL_HEADER_OFFSET + off + seg->vmsize;
		if (seg_end > kernel_end) {
			kernel_end = seg_end;
		}
	}

	adt_pa = align_up_u64(kernel_end, PAYLOAD_PAGE_16K);
	if (adt_pa == UINT64_MAX || hdr->adt_size > UINT64_MAX - adt_pa) {
		if (err != 0) {
			*err = "inner payload ADT address wraps";
		}
		return 0;
	}
	args_pa = align_up_u64(adt_pa + hdr->adt_size, PAYLOAD_PAGE_16K);
	if (args_pa == UINT64_MAX || sizeof(struct boot_args) > UINT64_MAX - args_pa) {
		if (err != 0) {
			*err = "inner payload boot_args address wraps";
		}
		return 0;
	}
	*out_phys_base = hdr->phys_base;
	*out_top_of_kernel_data =
	    align_up_u64(args_pa + sizeof(struct boot_args), PAYLOAD_PAGE_16K);
	return *out_top_of_kernel_data != UINT64_MAX;
}

uint64_t payload_choose_unpack_addr(uint64_t container_addr, uint64_t container_size,
				    uint64_t raw_size, const struct fdt *fdt, uint64_t dtb,
				    const struct fdt_region *fallback_bank, uint64_t loader_start,
				    uint64_t loader_end, uint64_t kernel_phys_base,
				    uint64_t kernel_top)
{
	struct fdt_region banks[FDT_MAX_BANKS];
	struct fdt_region obstacles[3 * FDT_MAX_BANKS + 8];
	struct fdt_region log;
	const char *why = 0;
	uint64_t container_end;
	uint64_t bank_start = 0u;
	uint64_t bank_end = 0u;
	uint64_t cand;
	int nbanks = 0;
	int nobs = 0;
	int found_bank = 0;
	int i;

	if (container_size == 0u || raw_size == 0u ||
	    container_size > UINT64_MAX - container_addr) {
		return 0u;
	}
	container_end = container_addr + container_size;

	if (fdt != 0) {
		nbanks = fdt_memory_banks(fdt, banks, FDT_MAX_BANKS);
	}
	if (nbanks == 0 && fallback_bank != 0 && fallback_bank->size != 0u) {
		banks[0] = *fallback_bank;
		nbanks = 1;
	}
	for (i = 0; i < nbanks; i++) {
		uint64_t b_start = banks[i].start;
		uint64_t b_end =
		    banks[i].size > UINT64_MAX - b_start ? UINT64_MAX : b_start + banks[i].size;

		if (container_addr >= b_start && container_end <= b_end) {
			bank_start = b_start;
			bank_end = b_end;
			found_bank = 1;
			break;
		}
	}
	if (!found_bank) {
		return 0u;
	}
	if (bank_end > MMU_VA_LIMIT) {
		bank_end = MMU_VA_LIMIT;
	}

	/* Collect every range the unpacked payload must avoid. */
	/* The RAM of the panic log (paniclog.h), whether or not this start keeps
	 * one: a log written there by the start before must reach the loader's copy
	 * whole (bootloader/src/paniclog.c). */
	obstacles[nobs].start = PANICLOG_BASE;
	obstacles[nobs].size = PANICLOG_REGION_SIZE;
	nobs++;
	if (loader_end > loader_start) {
		obstacles[nobs].start = loader_start;
		obstacles[nobs].size = loader_end - loader_start;
		nobs++;
	}
	if (kernel_top > kernel_phys_base) {
		obstacles[nobs].start = kernel_phys_base;
		obstacles[nobs].size = kernel_top - kernel_phys_base;
		nobs++;
	}
	if (fdt != 0 && fdt->size != 0u) {
		obstacles[nobs].start = dtb;
		obstacles[nobs].size = fdt->size;
		nobs++;
		if (fdt_bootloader_log(fdt, &log, &why)) {
			obstacles[nobs] = log;
			nobs++;
		}
	}
	if (fdt != 0) {
		struct fdt_region tmp[FDT_MAX_BANKS];
		struct mmu_region res[MMU_MAX_RESERVED];
		int count;

		/*
		 * Non-CMA firmware reservations have their entire 2 MiB block
		 * unmapped in the MMU (unless shared with loader/FDT/initrd),
		 * so expand them out to 2 MiB boundaries here too.
		 */
		count = mmu_collect_reserved(fdt, res, MMU_MAX_RESERVED);
		for (i = 0; i < count && nobs < (int)(sizeof(obstacles) / sizeof(obstacles[0]));
		     i++) {
			uint64_t r_start = align_down_u64(res[i].start, MMU_BLOCK_2M);
			uint64_t r_end =
			    res[i].size > UINT64_MAX - res[i].start
				? UINT64_MAX
				: align_up_u64(res[i].start + res[i].size, MMU_BLOCK_2M);

			if (r_end > r_start) {
				obstacles[nobs].start = r_start;
				obstacles[nobs].size = r_end - r_start;
				nobs++;
			}
		}
		/* Also avoid any other /reserved-memory region (e.g. CMA with reg). */
		count = fdt_reserved_regions(fdt, tmp, FDT_MAX_BANKS);
		for (i = 0; i < count && nobs < (int)(sizeof(obstacles) / sizeof(obstacles[0]));
		     i++) {
			if (tmp[i].size != 0u) {
				obstacles[nobs] = tmp[i];
				nobs++;
			}
		}
	}

	cand = align_up_u64(container_end, MMU_BLOCK_2M);
	/* boot_handoff requires the raw payload to sit at or above boot_args. */
	if (kernel_top > cand) {
		cand = align_up_u64(kernel_top, MMU_BLOCK_2M);
	}

	for (;;) {
		int bumped = 0;

		if (cand == UINT64_MAX || cand < bank_start || raw_size > bank_end - cand) {
			return 0u;
		}
		for (i = 0; i < nobs; i++) {
			uint64_t o_start = obstacles[i].start;
			uint64_t o_end = obstacles[i].size > UINT64_MAX - o_start
					     ? UINT64_MAX
					     : o_start + obstacles[i].size;

			if (cand < o_end && o_start < cand + raw_size) {
				uint64_t next = align_up_u64(o_end, MMU_BLOCK_2M);

				if (next <= cand) {
					return 0u;
				}
				cand = next;
				bumped = 1;
				break;
			}
		}
		if (!bumped) {
			return cand;
		}
	}
}

int payload_lz4_unpack(const void *buffer, uint8_t *dst, uint64_t dst_size, const char **err)
{
	const struct payload_lz4_header *header = (const struct payload_lz4_header *)buffer;
	const uint8_t *bytes = (const uint8_t *)buffer;
	const struct payload_lz4_block *blocks =
	    (const struct payload_lz4_block *)(bytes + header->header_size);
	const uint8_t *in_ptr =
	    bytes + header->header_size + (uint64_t)header->nblocks * PAYLOAD_LZ4_ENTRY_SIZE;
	uint8_t *out_ptr = dst;
	uint64_t out_left = dst_size;
	uint32_t i;

	if (dst_size < header->raw_size) {
		if (err != 0) {
			*err = "unpack buffer is smaller than raw payload size";
		}
		return 0;
	}
	for (i = 0; i < header->nblocks; i++) {
		uint32_t csize = blocks[i].comp_size;
		uint32_t rsize = blocks[i].raw_size;

		if (rsize > out_left) {
			if (err != 0) {
				*err = "unpacked block exceeds raw payload size";
			}
			return 0;
		}
		if (csize == rsize) {
			copy_block(out_ptr, in_ptr, rsize);
		} else {
			int64_t got = lz4_decompress_block(in_ptr, csize, out_ptr, rsize);

			if (got != (int64_t)rsize) {
				if (err != 0) {
					*err = "corrupt LZ4 block in compressed payload";
				}
				return 0;
			}
		}
		in_ptr += csize;
		out_ptr += rsize;
		out_left -= rsize;
	}
	return 1;
}

void payload_print(const struct payload_info *info)
{
	const struct payload_header *header = info->header;
	uint32_t i;

	pl011_puts(PL011_BASE, "payload:  ");
	pl011_puts(PL011_BASE, PAYLOAD_MAGIC);
	pl011_puts(PL011_BASE, " v");
	pl011_put_hex32(PL011_BASE, header->version);
	pl011_puts(PL011_BASE, " size=");
	pl011_put_hex(PL011_BASE, header->total_size);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "entry:    ");
	pl011_put_hex(PL011_BASE, header->entry_va);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "virt:     ");
	pl011_put_hex(PL011_BASE, header->virt_base);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "phys:     ");
	pl011_put_hex(PL011_BASE, header->phys_base);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "mem:      ");
	pl011_put_hex(PL011_BASE, header->mem_size);
	pl011_puts(PL011_BASE, "\n");
	pl011_puts(PL011_BASE, "segments: ");
	pl011_put_hex32(PL011_BASE, header->nsegs);
	pl011_puts(PL011_BASE, "\n");

	for (i = 0; i < header->nsegs; i++) {
		pl011_puts(PL011_BASE, "  seg ");
		pl011_put_hex(PL011_BASE, info->segments[i].vmaddr);
		pl011_puts(PL011_BASE, " size ");
		pl011_put_hex(PL011_BASE, info->segments[i].file_size);
		pl011_puts(PL011_BASE, "\n");
	}

	if (info->cmdline_size > 0 && info->cmdline[info->cmdline_size - 1] == '\0') {
		pl011_puts(PL011_BASE, "cmdline:  ");
		pl011_puts(PL011_BASE, info->cmdline);
		pl011_puts(PL011_BASE, "\n");
	} else {
		pl011_puts(PL011_BASE, "cmdline:  (invalid)\n");
	}
}
