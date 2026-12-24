#ifndef DARWINTV_LZ4_H
#define DARWINTV_LZ4_H

#include <stddef.h>
#include <stdint.h>

/*
 * Decodes one raw LZ4 block (no frame header) from src[0..src_len) into
 * dst[0..dst_cap). Every read and write is bounds-checked.
 * Returns the decoded length on success, or -1 on any malformed or overflowing
 * input.
 */
int64_t lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap);

/*
 * Decodes at least prefix_len bytes from the start of a raw LZ4 block into
 * dst[0..dst_cap) (with prefix_len <= dst_cap), stopping as soon as prefix_len
 * bytes have been produced or the block ends. Returns the number of bytes
 * written on success, or -1 on malformed input.
 */
int64_t lz4_decompress_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap,
			      size_t prefix_len);

#endif /* DARWINTV_LZ4_H */
