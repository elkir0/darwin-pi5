// Bare-metal AArch64 probe for QEMU -M virt: one letter before each instruction, its
// lowercase after it; 'X' comes from the synchronous exception handler, which resumes
// at the next instruction.  FP/SIMD is opened in CPACR_EL1 first, so a trap below is
// an undefined encoding and not "FP disabled".
	.arch armv8.6-a+crypto+sha3+fp16 // v8.6 = pauth (v8.3), rcpc-immo (v8.4), all of it
	.text
	.global _start
_start:
	mov	x26, #0x09000000		// PL011 DR, the virt machine's UART0
	adr	x27, vectors
	msr	vbar_el1, x27
	movz	x9, #0x4ff0, lsl #16
	mov	sp, x9
	mov	x9, #(3 << 20)			// CPACR_EL1.FPEN = 0b11
	msr	cpacr_el1, x9
	isb
	adr	x1, data

	mov	w0, #'A'; bl putc
	ldapr	x0, [x1]
	mov	w0, #'a'; bl putc

	mov	w0, #'B'; bl putc
	ldapur	x0, [x1, #8]
	mov	w0, #'b'; bl putc

	mov	w0, #'C'; bl putc
	mov	x0, #0x55
	stlur	x0, [x1, #8]
	mov	w0, #'c'; bl putc

	mov	w0, #'D'; bl putc
	fjcvtzs	w0, d0
	mov	w0, #'d'; bl putc

	mov	w0, #'E'; bl putc
	sha512h	q0, q1, v2.2d
	mov	w0, #'e'; bl putc

	mov	w0, #'F'; bl putc
	eor3	v0.16b, v1.16b, v2.16b, v3.16b
	mov	w0, #'f'; bl putc

	mov	w0, #'G'; bl putc
	fcmla	v0.8h, v1.8h, v2.8h, #0
	mov	w0, #'g'; bl putc

	mov	w0, #'H'; bl putc
	paciasp
	autiasp
	mov	w0, #'h'; bl putc

	mov	w0, #'I'; bl putc
	aese	v0.16b, v1.16b
	mov	w0, #'i'; bl putc

	mov	w0, #'J'; bl putc
	sha256h	q0, q1, v2.4s
	mov	w0, #'j'; bl putc

	mov	w0, #'K'; bl putc
	ldraa	x0, [x1, #-8]
	mov	w0, #'k'; bl putc

	mov	w0, #'T'; bl putc
	mrs	x8, S3_3_c4_c2_5
	mov	w0, #'t'; bl putc

	mov	w0, #'U'; bl putc
	msr	S3_3_c4_c2_5, x8
	mov	w0, #'u'; bl putc

	mov	w0, #'V'; bl putc
	mrs	x8, S3_3_c4_c2_6
	mov	w0, #'v'; bl putc

	mov	w0, #'W'; bl putc
	mrs	x8, S3_3_c4_c2_7
	mov	w0, #'w'; bl putc

	mov	w0, #'R'; bl putc
	bl	 subr				// retab returns from a subroutine, where LR is valid
	mov	w0, #'r'; bl putc

	mov	w0, #'\n'; bl putc
	mov	x0, #0x18			// SYS_EXIT
	mov	x1, #0
	hlt	#0xf000

subr:
	retab
	ret
putc:
	strb	w0, [x26]
	ret

	.balign 0x800
vectors:
	.org vectors + 0x200			// current EL with SP_ELx, synchronous
	b	handle
handle:
	mov	x29, x30			// the handler calls putc: keep the trapped code's LR
	mov	w0, #'X'; bl putc
	mrs	x9, elr_el1
	add	x9, x9, #4
	msr	elr_el1, x9
	mov	x30, x29
	eret
	.org vectors + 0x400
data:	.quad	0, 0
