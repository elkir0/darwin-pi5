#ifndef DARWINTV_PAYLOAD_H
#define DARWINTV_PAYLOAD_H

#include <stdint.h>

struct fdt;
struct fdt_region;

#define PAYLOAD_MAGIC "DTVPLD01"
#define PAYLOAD_VERSION 1u
#define PAYLOAD_HEADER_SIZE 128u
#define PAYLOAD_SEGMENT_SIZE 40u
#ifndef PAYLOAD_MAX_SIZE
#define PAYLOAD_MAX_SIZE 0x04000000u
#endif
#define PAYLOAD_MAX_SEGMENTS 64u

#define PAYLOAD_LZ4_MAGIC "DTVPLZ41"
#define PAYLOAD_LZ4_HEADER_SIZE 64u
#define PAYLOAD_LZ4_ENTRY_SIZE 8u
#define PAYLOAD_LZ4_CRC_OFFSET 36u

struct payload_header {
	char magic[8];
	uint32_t version;
	uint32_t header_size;
	uint64_t total_size;
	uint64_t entry_va;
	uint64_t virt_base;
	uint64_t phys_base;
	uint64_t mem_size;
	uint64_t adt_offset;
	uint64_t adt_size;
	uint64_t cmdline_offset;
	uint64_t cmdline_size;
	uint32_t nsegs;
	uint32_t crc32;
	uint8_t reserved[32];
} __attribute__((packed));

struct payload_segment {
	uint64_t file_offset;
	uint64_t file_size;
	uint64_t vmaddr;
	uint64_t vmsize;
	uint64_t reserved;
} __attribute__((packed));

struct payload_info {
	const struct payload_header *header;
	const struct payload_segment *segments;
	const uint8_t *adt;
	const char *cmdline;
	uint32_t cmdline_size;
};

struct payload_lz4_header {
	char magic[8];
	uint32_t header_size;
	uint32_t nblocks;
	uint64_t total_size;
	uint64_t raw_size;
	uint32_t block_size;
	uint32_t crc32;
	uint8_t reserved[24];
} __attribute__((packed));

struct payload_lz4_block {
	uint32_t comp_size;
	uint32_t raw_size;
} __attribute__((packed));

uint32_t payload_crc32_update(uint32_t crc, const uint8_t *data, uint64_t length);
uint32_t payload_crc32_zeroed(const uint8_t *data, uint64_t length, uint64_t zero_offset);

int payload_validate(const void *buffer, uint32_t max_size, struct payload_info *info);
int payload_validate_timed(const void *buffer, uint32_t max_size, struct payload_info *info,
			   uint64_t *crc_ticks);
void payload_print(const struct payload_info *info);

int payload_is_lz4(const void *buffer, uint64_t max_size);
int payload_lz4_validate(const void *buffer, uint64_t region_size, uint64_t max_raw_size,
			 const char **err, uint64_t *crc_ticks);
int payload_lz4_peek_kernel(const void *buffer, uint64_t *out_phys_base,
			    uint64_t *out_top_of_kernel_data, const char **err);
uint64_t payload_choose_unpack_addr(uint64_t container_addr, uint64_t container_size,
				    uint64_t raw_size, const struct fdt *fdt, uint64_t dtb,
				    const struct fdt_region *fallback_bank, uint64_t loader_start,
				    uint64_t loader_end, uint64_t kernel_phys_base,
				    uint64_t kernel_top);
int payload_lz4_unpack(const void *buffer, uint8_t *dst, uint64_t dst_size, const char **err);

#endif /* DARWINTV_PAYLOAD_H */
