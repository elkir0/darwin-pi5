/* The kernel's four accesses to memory for FEAT_LSE2 (osfmk/arm64/dtv_lse2_ops.h) as plain
 * functions, for tests/lse2_host.c: machine_routines_asm.s without the copyio recovery.  Each
 * returns 0, or 1 when dtv_lse2_read128 gave up.
 */
#include "dtv_lse2_ops.h"

	.text
	.balign 4
	.globl _dtv_lse2_read64
_dtv_lse2_read64:
	DTV_LSE2_READ64 x0, x8
	str	x8, [x1]
	mov	x0, #0
	ret

	.balign 4
	.globl _dtv_lse2_read128
_dtv_lse2_read128:
	DTV_LSE2_READ128 x0, x8, x9, x10, x11, x12
	mov	x0, #1
	cbz	x12, 1f
	stp	x8, x9, [x1]
	mov	x0, #0
1:	ret

	.balign 4
	.globl _dtv_lse2_cas64
_dtv_lse2_cas64:
	ldr	x4, [x1]
	DTV_LSE2_CAS64 x0, x4, x2
	str	x4, [x1]
	mov	x0, #0
	ret

	.balign 4
	.globl _dtv_lse2_cas128
_dtv_lse2_cas128:
	ldp	x4, x5, [x1]
	ldp	x6, x7, [x2]
	DTV_LSE2_CAS128 x0, x4, x5, x6, x7
	stp	x4, x5, [x1]
	mov	x0, #0
	ret

/*
 * DTV_LSE2_READ128 on a machine that promises less than this one: the macro again, with LDAXP
 * replaced, as the assembler lets a macro take an instruction's name.
 *
 * int read128_halves(const uint64_t *va, uint64_t value[2]): each LDAXP is two loads with time in
 * between, so that other threads tear it; what the macro returns must not be torn.
 */
.macro ldaxp a, b, va
	ldar	\a, \va
	isb
	add	x13, x0, #8
	ldar	\b, [x13]
.endm
	.balign 4
	.globl _read128_halves
_read128_halves:
	DTV_LSE2_READ128 x0, x8, x9, x10, x11, x12
	mov	x0, #1
	cbz	x12, 1f
	stp	x8, x9, [x1]
	mov	x0, #0
1:	ret
.purgem ldaxp

/*
 * uint64_t read128_never(void): no two reads are the same.  0 if it gave up after the first read
 * and DTV_LSE2_READS more.
 */
.macro ldaxp a, b, va
	add	x13, x13, #1
	mov	\a, #7
	mov	\b, x13
.endm
	.balign 4
	.globl _read128_never
_read128_never:
	mov	x13, #0
	DTV_LSE2_READ128 x0, x8, x9, x10, x11, x12
	sub	x13, x13, #(DTV_LSE2_READS + 1)
	orr	x0, x12, x13
	ret
.purgem ldaxp
