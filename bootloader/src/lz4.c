/*
 * Raw LZ4 block decoder written from the public LZ4 block format description.
 *
 * Every input read and output write is checked against its buffer bounds so a
 * corrupt or truncated block always returns -1 without reading or writing out
 * of bounds. Uses strictly-aligned 64-bit word copies (no SIMD, no unaligned
 * dereferences under -mstrict-align or UBSan).
 */

#include "lz4.h"

#include <stddef.h>
#include <stdint.h>

/*
 * Copies len bytes from src to dst using 8-byte aligned general-register word
 * loads/stores. Safe when src and dst do not overlap, or when dst > src and
 * dst - src >= 16 (each word read is strictly behind dst). src_base is the
 * start of the buffer holding src so aligned back-reads stay in bounds.
 */
static void lz4_copy_words(uint8_t *dst, const uint8_t *src, const uint8_t *src_base, size_t len)
{
	uintptr_t s_off;

	if (len < 16u) {
		while (len-- > 0u) {
			*dst++ = *src++;
		}
		return;
	}

	while (((uintptr_t)dst & 7u) != 0u) {
		*dst++ = *src++;
		len--;
	}

	s_off = (uintptr_t)src & 7u;
	if (s_off == 0u) {
		while (len >= 8u) {
			*(uint64_t *)dst = *(const uint64_t *)src;
			dst += 8u;
			src += 8u;
			len -= 8u;
		}
	} else {
		if ((size_t)(src - src_base) < s_off && len >= 24u) {
			size_t k;

			for (k = 0; k < 8u; k++) {
				*dst++ = *src++;
			}
			len -= 8u;
		}
		if ((size_t)(src - src_base) >= s_off && len >= 16u) {
			const uint64_t *sp = (const uint64_t *)(src - s_off);
			unsigned int sh_r = (unsigned int)(s_off * 8u);
			unsigned int sh_l = 64u - sh_r;
			uint64_t prev = *sp++;

			while (len >= 16u - s_off) {
				uint64_t next = *sp++;

				*(uint64_t *)dst = (prev >> sh_r) | (next << sh_l);
				prev = next;
				dst += 8u;
				src += 8u;
				len -= 8u;
			}
		}
	}

	while (len-- > 0u) {
		*dst++ = *src++;
	}
}

static void lz4_copy_match(uint8_t *dst, const uint8_t *match, const uint8_t *dst_base,
			   uint32_t offset, size_t len)
{
	if (offset == 1u && len >= 16u) {
		uint8_t byte = match[0];
		uint64_t fill = (uint64_t)byte * UINT64_C(0x0101010101010101);

		while (((uintptr_t)dst & 7u) != 0u) {
			*dst++ = byte;
			len--;
		}
		while (len >= 8u) {
			*(uint64_t *)dst = fill;
			dst += 8u;
			len -= 8u;
		}
		while (len-- > 0u) {
			*dst++ = byte;
		}
		return;
	}
	if (offset >= 16u) {
		lz4_copy_words(dst, match, dst_base, len);
		return;
	}
	if (offset >= 8u && (((uintptr_t)dst ^ (uintptr_t)match) & 7u) == 0u) {
		while (len > 0u && ((uintptr_t)dst & 7u) != 0u) {
			*dst++ = *match++;
			len--;
		}
		while (len >= 8u) {
			*(uint64_t *)dst = *(const uint64_t *)match;
			dst += 8u;
			match += 8u;
			len -= 8u;
		}
		while (len-- > 0u) {
			*dst++ = *match++;
		}
		return;
	}
	while (len-- > 0u) {
		*dst++ = *match++;
	}
}

static int64_t lz4_decode(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap,
			  size_t prefix_len)
{
	const uint8_t *ip;
	const uint8_t *iend;
	uint8_t *op;
	uint8_t *oend;

	if ((src == 0 && src_len != 0u) || (dst == 0 && dst_cap != 0u) || prefix_len > dst_cap) {
		return -1;
	}
	if (src_len == 0u) {
		return 0;
	}

	ip = src;
	iend = src + src_len;
	op = dst;
	oend = dst + dst_cap;

	while (ip < iend) {
		uint8_t token = *ip++;
		size_t lit_len = (size_t)(token >> 4);
		size_t match_len = (size_t)(token & 0x0Fu);
		uint32_t offset;

		if (lit_len == 15u) {
			uint8_t extra;

			do {
				if (ip >= iend) {
					return -1;
				}
				extra = *ip++;
				if (lit_len > SIZE_MAX - (size_t)extra) {
					return -1;
				}
				lit_len += (size_t)extra;
				if (prefix_len == 0u && lit_len > (size_t)(oend - op)) {
					return -1;
				}
			} while (extra == 255u);
		}

		if (lit_len > (size_t)(iend - ip)) {
			return -1;
		}
		if (prefix_len != 0u) {
			size_t need = prefix_len - (size_t)(op - dst);
			size_t take = lit_len < need ? lit_len : need;

			lz4_copy_words(op, ip, src, take);
			op += take;
			if ((size_t)(op - dst) >= prefix_len) {
				return (int64_t)(op - dst);
			}
			ip += lit_len;
		} else {
			if (lit_len > (size_t)(oend - op)) {
				return -1;
			}
			lz4_copy_words(op, ip, src, lit_len);
			ip += lit_len;
			op += lit_len;
		}

		/* End of block is valid only right after the final literals. */
		if (ip == iend) {
			if (match_len != 0u) {
				return -1;
			}
			break;
		}

		if ((size_t)(iend - ip) < 2u) {
			return -1;
		}
		offset = (uint32_t)ip[0] | ((uint32_t)ip[1] << 8);
		ip += 2u;
		if (offset == 0u || offset > (size_t)(op - dst)) {
			return -1;
		}

		if (match_len == 15u) {
			uint8_t extra;

			do {
				if (ip >= iend) {
					return -1;
				}
				extra = *ip++;
				if (match_len > SIZE_MAX - 4u - (size_t)extra) {
					return -1;
				}
				match_len += (size_t)extra;
				if (prefix_len == 0u && match_len + 4u > (size_t)(oend - op)) {
					return -1;
				}
			} while (extra == 255u);
		}
		if (match_len > SIZE_MAX - 4u) {
			return -1;
		}
		match_len += 4u;

		if (prefix_len != 0u) {
			size_t need = prefix_len - (size_t)(op - dst);
			size_t take = match_len < need ? match_len : need;

			lz4_copy_match(op, op - offset, dst, offset, take);
			op += take;
			if ((size_t)(op - dst) >= prefix_len) {
				return (int64_t)(op - dst);
			}
		} else {
			if (match_len > (size_t)(oend - op)) {
				return -1;
			}
			lz4_copy_match(op, op - offset, dst, offset, match_len);
			op += match_len;
		}

		/* A match cannot terminate a block; the final sequence holds literals. */
		if (ip == iend) {
			return -1;
		}
	}

	return (int64_t)(op - dst);
}

int64_t lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap)
{
	return lz4_decode(src, src_len, dst, dst_cap, 0u);
}

int64_t lz4_decompress_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap,
			      size_t prefix_len)
{
	return lz4_decode(src, src_len, dst, dst_cap, prefix_len);
}
