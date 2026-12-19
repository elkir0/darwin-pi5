/*
 * dtv_pthread.S: where the kernel starts a thread made by dtv_pthread_create().
 *
 * bsdthread_create() (kern/kern_support.c of libpthread) starts the thread at
 * the address the process registered, with
 *
 *     x0 the descriptor, x1 the port of the thread in the kernel, x2 the function,
 *     x3 its argument, x4 the stack, x5 the flags, and sp at the top of the stack
 *
 * and no return address: nothing called this code.  A frame goes on the stack
 * for the body to return to, as libpthread's _thread_start does (pthread_asm.s).
 */

	.text
	.align	2
	.globl	_dtv_pthread_start
_dtv_pthread_start:
	stp	x29, x30, [sp, #-16]!	/* a frame: x29 and x30; sp stays 16 bytes aligned */
	bl	_dtv_pthread_body		/* x0 to x3 as the kernel gave them; it does not return */
	brk	#0			/* never reached: the body ended the thread */
