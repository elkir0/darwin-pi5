/* The kernel's FJCVTZS vector macro (osfmk/arm64/dtv_jscvt_fast.h, through jscvt_fast_host.S)
 * against the instruction of this machine: the same coverage as jscvt_host.c -- every exponent
 * with the fractions where a rounding or a limit can go wrong (+-0, subnormals, NaN and +-Inf
 * included), the integers and halves around the limits of int32_t, and four million random
 * doubles -- each with FPCR.FZ off and on.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint64_t dtv_jscvt_fast_host(uint64_t bits, uint32_t fpcr);

#define DTV_FPCR_FZ (1u << 24)

static uint32_t
machine(uint64_t bits, uint64_t fpcr, unsigned *z, uint32_t *fpsr)
{
	uint64_t flags, status, saved;
	uint32_t w;

	__asm__ volatile("mrs %3, fpcr\n msr fpcr, %5\n msr fpsr, xzr\n fmov d0, %4\n"
	                 "fjcvtzs %w0, d0\n mrs %1, nzcv\n mrs %2, fpsr\n msr fpcr, %3\n"
	                 : "=&r"(w), "=&r"(flags), "=&r"(status), "=&r"(saved) : "r"(bits), "r"(fpcr)
	                 : "d0", "cc");
	*z = (unsigned)(flags >> 28) == 4u ? 1u : (flags >> 28) == 0u ? 0u : 99u; /* N, C and V are 0 */
	*fpsr = (uint32_t)status;
	return w;
}

static unsigned long checks, bad;

static void
check(uint64_t bits)
{
	for (unsigned fz = 0; fz < 2u; fz++) {
		const uint32_t fpcr = fz ? DTV_FPCR_FZ : 0u;
		unsigned z1, z2;
		uint32_t s1, s2;
		const uint32_t b = machine(bits, fpcr, &z2, &s2);
		const uint64_t packed = dtv_jscvt_fast_host(bits, fpcr);
		const uint32_t a = (uint32_t)packed;

		z1 = (unsigned)((packed >> 32) & 1u);
		s1 = (uint32_t)((packed >> 40) & 0xffu);
		checks++;
		if (a != b || z1 != z2 || s1 != s2) {
			if (bad++ < 12u) {
				printf("FAIL %016llx fz=%u: the macro %08x z=%u fpsr=%02x, the machine's %08x z=%u fpsr=%02x\n",
				    (unsigned long long)bits, fz, a, z1, s1, b, z2, s2);
			}
		}
	}
}

int
main(void)
{
	uint64_t x = 0x9e3779b97f4a7c15ull;

	/* every exponent, with the fractions where a rounding or a limit can go wrong */
	for (uint64_t e = 0; e < 0x800u; e++) {
		for (unsigned b = 0; b <= 52u; b++) {
			const uint64_t one = b == 52u ? 0 : 1ull << b;
			const uint64_t f[] = {0, one, one - (b != 52u), 0xfffffffffffffull, 0xfffffffffffffull ^ one};

			for (unsigned i = 0; i < 5u; i++) {
				check(e << 52 | (f[i] & 0xfffffffffffffull));
				check(1ull << 63 | e << 52 | (f[i] & 0xfffffffffffffull));
			}
		}
	}
	/* the integers and halves around the limits of int32_t and uint32_t */
	for (int64_t base = -2; base <= 2; base++) {
		for (int64_t d = -2000; d <= 2000; d++) {
			const double v = (double)(base * (1ll << 31)) + (double)d / 4.0;
			uint64_t bits;

			memcpy(&bits, &v, sizeof(bits));
			check(bits);
		}
	}
	/* random doubles, the exponents near 0 to 2^86 as often as all the others */
	for (unsigned n = 0; n < 4000000u; n++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		check(n & 1u ? x : (x & ~(0x7ffull << 52)) | (1015ull + (x >> 52) % 96u) << 52);
	}
	printf("%lu checks, %lu failed\n", checks, bad);
	return bad != 0;
}
