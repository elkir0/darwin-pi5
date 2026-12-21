/* The kernel's FRINTTS (osfmk/arm64/dtv_frintts.h) against the instructions of this machine. */
#include "dtv_frintts.h"

#include <stdio.h>
#include <string.h>

/*
 * The reference: the machine's own instruction, the FPSR cleared before and read after, the FPCR
 * saved and restored.  %0 the result, %1 the FPSR, %2 the saved FPCR; %3 the FPCR to run under,
 * %4 the operand bits.
 */
#define REF_D(NAME, INSN)                                                          \
	static uint64_t NAME(uint64_t bits, uint64_t fpcr, uint32_t *fpsr)            \
	{                                                                               \
		uint64_t out, status, saved;                                             \
		__asm__ volatile("mrs %2, fpcr\n\tmsr fpcr, %3\n\tmsr fpsr, xzr\n\t"         \
		    "fmov d0, %4\n\t" INSN "\n\tfmov %0, d1\n\t"                              \
		    "mrs %1, fpsr\n\tmsr fpcr, %2\n\t"                                        \
		    : "=&r"(out), "=&r"(status), "=&r"(saved)                                 \
		    : "r"(fpcr), "r"(bits)                                                     \
		    : "d0", "d1");                                                             \
		*fpsr = (uint32_t)status;                                                      \
		return out;                                                                    \
	}

#define REF_S(NAME, INSN)                                                          \
	static uint64_t NAME(uint64_t bits, uint64_t fpcr, uint32_t *fpsr)            \
	{                                                                               \
		uint32_t out;                                                            \
		uint64_t status, saved;                                                 \
		__asm__ volatile("mrs %2, fpcr\n\tmsr fpcr, %3\n\tmsr fpsr, xzr\n\t"         \
		    "fmov s0, %w4\n\t" INSN "\n\tfmov %w0, s1\n\t"                            \
		    "mrs %1, fpsr\n\tmsr fpcr, %2\n\t"                                        \
		    : "=&r"(out), "=&r"(status), "=&r"(saved)                                 \
		    : "r"(fpcr), "r"(bits)                                                     \
		    : "d0", "d1");                                                             \
		*fpsr = (uint32_t)status;                                                      \
		return out;                                                                    \
	}

REF_D(ref_32z_d, "frint32z d1, d0")
REF_D(ref_32x_d, "frint32x d1, d0")
REF_D(ref_64z_d, "frint64z d1, d0")
REF_D(ref_64x_d, "frint64x d1, d0")
REF_S(ref_32z_s, "frint32z s1, s0")
REF_S(ref_32x_s, "frint32x s1, s0")
REF_S(ref_64z_s, "frint64z s1, s0")
REF_S(ref_64x_s, "frint64x s1, s0")

typedef uint64_t (*ref_fn)(uint64_t, uint64_t, uint32_t *);

/* indexed by [dbl][form], form being 0 frint32z, 1 frint32x, 2 frint64z, 3 frint64x */
static const ref_fn refs[2][4] = {
	{ref_32z_s, ref_32x_s, ref_64z_s, ref_64x_s},
	{ref_32z_d, ref_32x_d, ref_64z_d, ref_64x_d},
};

static unsigned long checks, bad;

/* one operand, against the four forms under the four rounding modes, FPCR.FZ off and on */
static void
check(unsigned dbl, uint64_t bits)
{
	if (!dbl) {
		bits &= 0xffffffffull;
	}
	for (unsigned c = 0; c < 8u; c++) {
		const uint64_t fpcr = (c & 4u ? (uint64_t)DTV_FPCR_FZ : 0u) |
		    (uint64_t)(c & 3u) << 22;

		for (unsigned form = 0; form < 4u; form++) {
			uint32_t want_fpsr = 0, got_fpsr = 0;
			const uint64_t want = refs[dbl][form](bits, fpcr, &want_fpsr);
			const uint64_t got = dtv_frintts(bits, dbl, (uint32_t)fpcr, form >> 1,
			    form & 1u, &got_fpsr) & (dbl ? ~0ull : 0xffffffffull);

			checks++;
			if (got != want || got_fpsr != want_fpsr) {
				if (bad++ < 20u) {
					printf("FAIL dbl=%u form=%u fpcr=%06llx bits=%016llx: "
					    "ours %016llx fpsr=%02x, machine %016llx fpsr=%02x\n",
					    dbl, form, (unsigned long long)fpcr,
					    (unsigned long long)bits, (unsigned long long)got,
					    got_fpsr, (unsigned long long)want, want_fpsr);
				}
			}
		}
	}
}

/* every exponent, with the fractions where a rounding or a limit can go wrong */
static void
edges(unsigned dbl)
{
	const unsigned shift = dbl ? 52u : 23u;
	const unsigned expmask = dbl ? 0x7ffu : 0xffu;
	const uint64_t fracmask = (1ull << shift) - 1u;
	const uint64_t signbit = 1ull << (dbl ? 63u : 31u);

	for (uint64_t e = 0; e <= expmask; e++) {
		for (unsigned b = 0; b <= shift; b++) {
			const uint64_t one = b == shift ? 0 : 1ull << b;
			const uint64_t f[] = {0, one, one - (b != shift), fracmask, fracmask ^ one};

			for (unsigned i = 0; i < 5u; i++) {
				const uint64_t bits = e << shift | (f[i] & fracmask);

				check(dbl, bits);
				check(dbl, bits | signbit);
			}
		}
	}
}

/* the bounds of a signed 32- and 64-bit integer and their neighbours, and the special values */
static void
bounds(unsigned dbl)
{
	if (dbl) {
		const double v[] = {
			0.0, -0.0, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5, 3.5, -3.5,
			2147483647.0, 2147483648.0, 2147483649.0, 2147483647.5, 2147483648.5,
			-2147483647.0, -2147483648.0, -2147483649.0, -2147483648.5, -2147483647.5,
			4503599627370495.5, 4503599627370496.0, 4503599627370497.0, /* 2^52 */
			9007199254740992.0, 9007199254740994.0,                   /* 2^53 */
			9223372036854774784.0, 9223372036854775808.0, 9223372036854777856.0,
			-9223372036854774784.0, -9223372036854775808.0, -9223372036854777856.0,
		};
		const uint64_t special[] = {
			0x7ff0000000000000ull, 0xfff0000000000000ull,   /* the infinities */
			0x7ff8000000000000ull, 0xfff8000000000000ull,   /* quiet NaNs */
			0x7ff0000000000001ull, 0xfff0000000000001ull,   /* signaling NaNs */
			0x7fffffffffffffull, 0xffffffffffffffffull,     /* NaNs with a payload */
			0x7fefffffffffffffull, 0xffefffffffffffffull,   /* the largest finite */
			0x0010000000000000ull, 0x8010000000000000ull,   /* the smallest normal */
			0x0000000000000001ull, 0x8000000000000001ull,   /* the smallest denormal */
			0x000fffffffffffffull, 0x800fffffffffffffull,   /* the largest denormal */
		};

		for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
			uint64_t bits;

			memcpy(&bits, &v[i], sizeof(bits));
			check(1, bits);
		}
		for (unsigned i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
			check(1, special[i]);
		}
	} else {
		const float v[] = {
			0.0f, -0.0f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, -2.5f, 3.5f, -3.5f,
			2147483392.0f, 2147483520.0f, 2147483648.0f, 2147483904.0f, /* 2^31 */
			-2147483392.0f, -2147483520.0f, -2147483648.0f, -2147483904.0f,
			8388608.0f, 16777216.0f, 16777218.0f,         /* 2^23, 2^24 */
			9223372036854775808.0f, -9223372036854775808.0f, /* 2^63 */
			18446744073709551616.0f, -18446744073709551616.0f, /* 2^64 */
		};
		const uint32_t special[] = {
			0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u,
			0x7f800001u, 0xff800001u, 0x7fffffffu, 0xffffffffu,
			0x7f7fffffu, 0xff7fffffu, 0x00800000u, 0x80800000u,
			0x00000001u, 0x80000001u, 0x007fffffu, 0x807fffffu,
		};

		for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
			uint32_t bits;

			memcpy(&bits, &v[i], sizeof(bits));
			check(0, bits);
		}
		for (unsigned i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
			check(0, special[i]);
		}
	}
}

/* two million random patterns, the exponents near the integer bounds as often as all the others */
static void
randoms(unsigned dbl)
{
	const unsigned shift = dbl ? 52u : 23u;
	const uint64_t expfield = (uint64_t)(dbl ? 0x7ffu : 0xffu) << shift;
	const unsigned lo = dbl ? 1023u - 60u : 127u - 30u;
	const unsigned span = dbl ? 128u : 96u;
	uint64_t x = 0x9e3779b97f4a7c15ull;

	for (unsigned long i = 0; i < 2000000ul; i++) {
		uint64_t bits;

		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		bits = x;
		switch (i & 7u) {
		case 0:                                     /* a NaN or an infinity */
			bits |= expfield;
			break;
		case 1:                                     /* a zero or a denormal */
			bits &= ~expfield;
			break;
		case 2:
		case 3:
		case 4:                                     /* an exponent near the integer bounds */
			bits = (bits & ~expfield) |
			    (uint64_t)(lo + (unsigned)(x >> 32) % span) << shift;
			break;
		default:                                   /* fully random */
			break;
		}
		check(dbl, bits);
	}
}

int
main(void)
{
	edges(0);
	edges(1);
	bounds(0);
	bounds(1);
	randoms(0);
	randoms(1);
	printf("%lu checks, %lu failed\n", checks, bad);
	return bad != 0;
}
