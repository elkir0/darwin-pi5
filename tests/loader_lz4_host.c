/*
 * Host driver for the loader's LZ4 raw block decoder (bootloader/src/lz4.c).
 *
 * Built with -fsanitize=address,undefined by tests/test_loader_lz4.py.
 * Every decode allocates exact-size input and output buffers with malloc() so
 * ASan catches a 1-byte over-read or over-write immediately.
 *
 *   loader_lz4_host decode <in.lz4> <out_cap> <out.raw>
 *   loader_lz4_host prefix <in.lz4> <out_cap> <prefix_len> <out.raw>
 *   loader_lz4_host fuzz <corpus.bin> <iterations>
 *
 * In fuzz mode, <corpus.bin> is a sequence of {u32 len, bytes[len]} valid
 * compressed blocks; the driver runs <iterations> deterministic mutations and
 * truncations under exact-size ASan allocations.
 */

#include "lz4.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_all(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	uint8_t *buf;
	long len;

	if (f == 0 || fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 ||
	    fseek(f, 0, SEEK_SET) != 0) {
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
	*out_len = (size_t)len;
	return buf;
}

static uint64_t xorshift64(uint64_t *state)
{
	uint64_t x = *state;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*state = x;
	return x;
}

static int run_decode(const char *in_path, size_t cap, size_t prefix_len, const char *out_path)
{
	size_t in_len = 0;
	uint8_t *raw_in = read_all(in_path, &in_len);
	uint8_t *exact_in = 0;
	uint8_t *out = 0;
	int64_t got;

	if (raw_in == 0) {
		return 2;
	}
	if (in_len > 0) {
		exact_in = malloc(in_len);
		if (exact_in == 0) {
			free(raw_in);
			return 2;
		}
		memcpy(exact_in, raw_in, in_len);
	}
	free(raw_in);

	if (cap > 0) {
		out = malloc(cap);
		if (out == 0) {
			free(exact_in);
			return 2;
		}
	}

	if (prefix_len > 0) {
		got = lz4_decompress_prefix(exact_in, in_len, out, cap, prefix_len);
	} else {
		got = lz4_decompress_block(exact_in, in_len, out, cap);
	}
	printf("%lld\n", (long long)got);

	if (got >= 0 && out_path != 0 && strcmp(out_path, "-") != 0) {
		FILE *f = fopen(out_path, "wb");

		if (f == 0) {
			free(exact_in);
			free(out);
			return 2;
		}
		if (got > 0 && fwrite(out, 1, (size_t)got, f) != (size_t)got) {
			fclose(f);
			free(exact_in);
			free(out);
			return 2;
		}
		fclose(f);
	}

	free(exact_in);
	free(out);
	return 0;
}

struct seed_item {
	const uint8_t *data;
	size_t len;
};

static int run_fuzz(const char *corpus_path, uint64_t iterations)
{
	size_t corpus_len = 0;
	uint8_t *corpus = read_all(corpus_path, &corpus_len);
	struct seed_item seeds[256];
	size_t nseeds = 0;
	size_t pos = 0;
	uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);
	uint64_t ok_count = 0;
	uint64_t err_count = 0;
	uint64_t i;

	if (corpus == 0) {
		return 2;
	}
	while (pos + 4 <= corpus_len && nseeds < 256) {
		uint32_t len = (uint32_t)corpus[pos] | ((uint32_t)corpus[pos + 1] << 8) |
			       ((uint32_t)corpus[pos + 2] << 16) |
			       ((uint32_t)corpus[pos + 3] << 24);
		pos += 4;
		if (len > corpus_len - pos) {
			break;
		}
		seeds[nseeds].data = corpus + pos;
		seeds[nseeds].len = len;
		nseeds++;
		pos += len;
	}
	if (nseeds == 0) {
		free(corpus);
		return 2;
	}

	for (i = 0; i < iterations; i++) {
		const struct seed_item *seed = &seeds[xorshift64(&rng) % nseeds];
		uint64_t mode = xorshift64(&rng) % 8u;
		size_t mut_len = seed->len;
		uint8_t *mut = 0;
		size_t cap;
		uint8_t *out = 0;
		int64_t got;

		if (mode == 0 && mut_len > 0) {
			/* Truncate at a random byte offset. */
			mut_len = (size_t)(xorshift64(&rng) % mut_len);
		} else if (mode == 1) {
			/* Pure random garbage block. */
			mut_len = (size_t)(xorshift64(&rng) % 256u);
		} else if (mode == 2) {
			/* 0xFF extended-length bomb. */
			mut_len = (size_t)(1u + (xorshift64(&rng) % 64u));
		}

		if (mut_len > 0) {
			mut = malloc(mut_len);
			if (mut == 0) {
				free(corpus);
				return 2;
			}
			if (mode == 1) {
				size_t k;

				for (k = 0; k < mut_len; k++) {
					mut[k] = (uint8_t)xorshift64(&rng);
				}
			} else if (mode == 2) {
				memset(mut, 0xFF, mut_len);
				mut[0] = (uint8_t)(0xF0u | (xorshift64(&rng) & 0x0Fu));
			} else {
				size_t copy_len = mut_len < seed->len ? mut_len : seed->len;

				if (copy_len > 0) {
					memcpy(mut, seed->data, copy_len);
				}
				if (mode == 3) {
					/* Flip 1..4 random bits. */
					uint64_t flips = 1u + (xorshift64(&rng) % 4u);

					while (flips-- > 0) {
						size_t idx = (size_t)(xorshift64(&rng) % mut_len);
						uint8_t bit =
						    (uint8_t)(1u << (xorshift64(&rng) & 7u));
						mut[idx] ^= bit;
					}
				} else if (mode == 4) {
					/* Overwrite 1..4 bytes with 0x00 or 0xFF (zero offset /
					 * max length). */
					uint64_t edits = 1u + (xorshift64(&rng) % 4u);

					while (edits-- > 0) {
						size_t idx = (size_t)(xorshift64(&rng) % mut_len);
						mut[idx] = (xorshift64(&rng) & 1u) ? 0x00u : 0xFFu;
					}
				} else if (mode == 5 && mut_len > 1) {
					/* Truncate by 1..8 bytes and flip last byte. */
					size_t cut = 1u + (size_t)(xorshift64(&rng) % 8u);

					if (cut < mut_len) {
						mut_len -= cut;
					}
					mut[mut_len - 1] ^= 0xFFu;
				} else if (mode == 6) {
					/* Zero a 2-byte window (offset=0 trigger). */
					size_t idx = (size_t)(xorshift64(&rng) % mut_len);

					mut[idx] = 0u;
					if (idx + 1 < mut_len) {
						mut[idx + 1] = 0u;
					}
				} else {
					/* Random single byte overwrite. */
					size_t idx = (size_t)(xorshift64(&rng) % mut_len);

					mut[idx] = (uint8_t)xorshift64(&rng);
				}
			}
		}

		/* Vary output capacity: 0, tiny, exact-ish, or large. */
		switch (xorshift64(&rng) % 5u) {
		case 0:
			cap = 0u;
			break;
		case 1:
			cap = (size_t)(1u + (xorshift64(&rng) % 32u));
			break;
		case 2:
			cap = (size_t)(1u + (xorshift64(&rng) % 512u));
			break;
		case 3:
			cap = (size_t)(1u + (xorshift64(&rng) % 4096u));
			break;
		default:
			cap = 65536u;
			break;
		}
		if (cap > 0) {
			out = malloc(cap);
			if (out == 0) {
				free(mut);
				free(corpus);
				return 2;
			}
		}

		if ((i & 15u) == 0u && cap > 0) {
			size_t pref = 1u + (size_t)(xorshift64(&rng) % cap);

			got = lz4_decompress_prefix(mut, mut_len, out, cap, pref);
		} else {
			got = lz4_decompress_block(mut, mut_len, out, cap);
		}

		if (got >= 0) {
			if ((uint64_t)got > (uint64_t)cap) {
				fprintf(stderr, "overflow: got %lld > cap %zu\n", (long long)got,
					cap);
				free(mut);
				free(out);
				free(corpus);
				return 1;
			}
			ok_count++;
		} else {
			err_count++;
		}
		free(mut);
		free(out);
	}

	printf("fuzz ok: iterations=%llu decoded=%llu rejected=%llu\n",
	       (unsigned long long)iterations, (unsigned long long)ok_count,
	       (unsigned long long)err_count);
	free(corpus);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 5 && strcmp(argv[1], "decode") == 0) {
		return run_decode(argv[2], (size_t)strtoull(argv[3], 0, 0), 0u, argv[4]);
	}
	if (argc == 6 && strcmp(argv[1], "prefix") == 0) {
		return run_decode(argv[2], (size_t)strtoull(argv[3], 0, 0),
				  (size_t)strtoull(argv[4], 0, 0), argv[5]);
	}
	if (argc == 4 && strcmp(argv[1], "fuzz") == 0) {
		return run_fuzz(argv[2], strtoull(argv[3], 0, 0));
	}
	return 2;
}
