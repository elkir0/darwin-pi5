/*
 * jscvt-probe: FJCVTZS on this core against the kernel's C reference, then the cost of a trapped
 * one.  On the Pi 5 the Cortex-A76 has no FEAT_JSCVT, so every FJCVTZS below traps into the
 * kernel, which emulates it (patch 0187; with dtvjscvt_fast=1 the EL0 synchronous vector itself
 * does it, patch 0199).  On a Mac the instruction is native and this compares the hardware with
 * the reference.  Run it on the board to check the emulation end to end and to time a trap.
 *
 * Build: clang -arch arm64e -mmacosx-version-min=13.0 -O2 -o jscvt_probe jscvt_probe.c
 */
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* osfmk/arm64/dtv_jscvt.h's dtv_fjcvtzs(), copied: the reference the kernel computes.  With
 * FPCR.FZ a subnormal is flushed to a zero of its sign and raises IDC, and it is NOT exact --
 * Z stays 0 for either sign, as the hardware does (measured on Apple silicon). */
#define REF_FPSR_IOC 0x01u /* cumulative: invalid operation */
#define REF_FPSR_IXC 0x10u /* cumulative: inexact */
#define REF_FPSR_IDC 0x80u /* cumulative: a denormal was taken as zero */
#define REF_FPCR_FZ  (1u << 24)

static uint32_t
ref_fjcvtzs(uint64_t bits, uint32_t fpcr, unsigned *z, uint32_t *fpsr)
{
	const unsigned sign = (unsigned)(bits >> 63);
	const unsigned biased = (unsigned)(bits >> 52) & 0x7ffu;
	const uint64_t fraction = bits & 0xfffffffffffffull;
	const uint64_t mantissa = fraction | (1ull << 52);
	const unsigned e = biased - 1023u;      /* used when biased >= 1023 */
	uint64_t whole;
	uint64_t lost;
	unsigned fits;

	*z = 0;
	*fpsr = 0;
	if (biased == 0x7ffu) {                 /* an infinity or a NaN */
		*fpsr = REF_FPSR_IOC;
		return 0;
	}
	if (biased == 0 && fraction == 0) {
		*z = !sign;
		return 0;
	}
	if (biased == 0 && (fpcr & REF_FPCR_FZ) != 0) {
		*fpsr = REF_FPSR_IDC;           /* flushed to a zero of its sign, but not exact */
		return 0;
	}
	if (biased < 1023u) {                   /* between 0 and 1 */
		*fpsr = REF_FPSR_IXC;
		return 0;
	}
	if (e <= 52u) {
		whole = mantissa >> (52u - e);
		lost = mantissa & ((1ull << (52u - e)) - 1u);
	} else {
		whole = e - 52u < 64u ? mantissa << (e - 52u) : 0;
		lost = 0;
	}
	/* in the range of an int32_t, once rounded: -2^31 is, 2^31 is not */
	fits = e < 31u || (e == 31u && sign && whole == (1ull << 31));
	if (!fits) {
		*fpsr = REF_FPSR_IOC;
	} else if (lost != 0) {
		*fpsr = REF_FPSR_IXC;
	} else {
		*z = 1;
	}
	return sign ? (uint32_t)0 - (uint32_t)whole : (uint32_t)whole;
}

/* one FJCVTZS w8, d0 (0x1e7e0008) on the bits, FPCR set for the duration and restored after */
static uint32_t
machine(uint64_t bits, uint64_t fpcr, unsigned *z, uint32_t *fpsr)
{
	uint64_t flags, status, saved;
	uint32_t w;

	__asm__ volatile("mrs %3, fpcr\n msr fpcr, %5\n msr fpsr, xzr\n fmov d0, %4\n"
	                 ".inst 0x1e7e0008\n mov %w0, w8\n mrs %1, nzcv\n mrs %2, fpsr\n msr fpcr, %3\n"
	                 : "=&r"(w), "=&r"(flags), "=&r"(status), "=&r"(saved)
	                 : "r"(bits), "r"(fpcr)
	                 : "d0", "x8", "cc");
	*z = (unsigned)(flags >> 28) == 4u ? 1u : (flags >> 28) == 0u ? 0u : 99u; /* N, C and V are 0 */
	*fpsr = (uint32_t)status;
	return w;
}

static unsigned long long checked, right;

static void
check(uint64_t bits)
{
	for (unsigned fz = 0; fz < 2u; fz++) {
		const uint32_t fpcr = fz ? REF_FPCR_FZ : 0u;
		unsigned z1, z2;
		uint32_t s1, s2;
		const uint32_t a = ref_fjcvtzs(bits, fpcr, &z1, &s1);
		const uint32_t b = machine(bits, fpcr, &z2, &s2);

		checked++;
		if (a == b && z1 == z2 && s1 == s2) {
			right++;
		} else if (checked - right <= 12u) {
			printf("jscvt-probe: FAIL %016llx fz=%u: ref %08x z=%u fpsr=%02x, machine %08x z=%u fpsr=%02x\n",
			    (unsigned long long)bits, fz, a, z1, s1, b, z2, s2);
		}
	}
}

static double
ns(uint64_t t)
{
	mach_timebase_info_data_t b;

	mach_timebase_info(&b);
	return (double)t * b.numer / b.denom;
}

int
main(void)
{
	/* edge doubles: +-0, the subnormal edges, NaN, +-Inf, +-2^31 and its neighbours */
	static const uint64_t edge[] = {
		0x0000000000000000ull, 0x8000000000000000ull, /* +-0.0 */
		0x0000000000000001ull, 0x8000000000000001ull, /* +-the smallest subnormal */
		0x000fffffffffffffull, 0x800fffffffffffffull, /* +-the largest subnormal */
		0x0010000000000000ull, 0x8010000000000000ull, /* +-the smallest normal */
		0x7ff0000000000000ull, 0xfff0000000000000ull, /* +-Inf */
		0x7ff8000000000000ull, 0xfff8000000000000ull, /* +-NaN */
		0x7ff0000000000001ull,                         /* a signalling NaN */
		0x41dfffffffc00000ull, 0xc1dfffffffc00000ull, /* +-(2^31 - 1 - eps) */
		0x41e0000000000000ull, 0xc1e0000000000000ull, /* +-2^31 */
		0x41e0000000200000ull, 0xc1e0000000200000ull, /* +-(2^31 + eps) */
		0x41e0000000100000ull, 0xc1e0000000100000ull, /* +-(2^31 + 2^-21) */
		0x3ff0000000000000ull, 0xbff0000000000000ull, /* +-1.0 */
		0x3fe0000000000000ull, 0xbfe0000000000000ull, /* +-0.5 */
		0x4330000000000000ull, 0xc330000000000000ull, /* +-2^52 */
		0x43e0000000000000ull, 0xc3e0000000000000ull, /* +-2^31 * 2^32 */
	};
	uint64_t x = 0x9e3779b97f4a7c15ull;

	for (unsigned i = 0; i < sizeof(edge) / sizeof(edge[0]); i++) {
		check(edge[i]);
	}
	/* a million random doubles, the exponents near 0 to 2^86 as often as all the others */
	for (unsigned n = 0; n < 1000000u; n++) {
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		check(n & 1u ? x : (x & ~(0x7ffull << 52)) | (1015ull + (x >> 52) % 96u) << 52);
	}
	printf("jscvt-probe: %llu of %llu right\n", right, checked);

	/* the cost of 200,000 FJCVTZS -- trapped into the kernel on the Pi, native on a Mac */
	{
		const int rounds = 200000;
		const double v = 1234.75;
		uint32_t acc = 0;
		uint64_t a, b;

		a = mach_absolute_time();
		for (int i = 0; i < rounds; i++) {
			uint32_t r;

			__asm__ volatile("fmov d0, %1\n .inst 0x1e7e0008\n mov %w0, w8"
			                 : "=&r"(r)
			                 : "r"(v)
			                 : "d0", "x8", "cc");
			acc += r;
		}
		b = mach_absolute_time();
		printf("jscvt-probe: %.0f ns each (200000 fjcvtzs, check %u)\n", ns(b - a) / rounds, acc);
	}
	return right != checked;
}
