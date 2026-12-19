/*
 * Test payload for the bootloader handoff. The bootloader jumps here at EL1
 * with the MMU and caches off, on its own stack. Save the entry state before
 * anything overwrites it, then let C report it on the UART.
 */

	.section .text.boot, "ax"
	.global _start
	.type _start, %function

_start:
	mov	x19, x0
	mov	x20, x1
	mov	x21, x2
	mov	x22, x3
	mov	x23, sp
	mov	x24, x30

	sub	sp, sp, #80
	stp	x19, x20, [sp, #0]
	stp	x21, x22, [sp, #16]
	stp	x23, x24, [sp, #32]
	adr	x19, _start					// where the bootloader really put us
	str	x19, [sp, #48]
	mov	x0, sp

	/* Clear .bss. */
	ldr	x1, =__bss_start
	ldr	x2, =__bss_end
.Lbss:
	cmp	x1, x2
	b.hs	.Lrun
	str	xzr, [x1], #8
	b	.Lbss

.Lrun:
	bl	stub_main

.Lhalt:
	wfe
	b	.Lhalt

	.size _start, . - _start
