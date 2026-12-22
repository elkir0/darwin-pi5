/* The kernel's FJCVTZS vector macro (osfmk/arm64/dtv_jscvt_fast.h) as a callable function, for
 * tests/test_jscvt.py to compare against the FJCVTZS of the machine it runs on.
 *
 * uint64_t dtv_jscvt_fast_host(uint64_t bits, uint32_t fpcr)
 *   returns the 32-bit result | (Z << 32) | (the cumulative FPSR bits << 40).
 */
#define DARWIN_TV_KEXT_ABI_MACOSX 1
#include <arm64/dtv_jscvt_fast.h>

	.text
	.balign 4
	.globl _dtv_jscvt_fast_host
_dtv_jscvt_fast_host:
	DTV_JSCVT_FAST 0, 1, 2, 3, 4		// x0 = bits, w1 = fpcr; w0 = result, w1 = Z, w2 = FPSR bits
	orr	x0, x0, x1, lsl #32
	orr	x0, x0, x2, lsl #40
	ret
