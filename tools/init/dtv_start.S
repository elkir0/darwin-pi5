/*
 * dtv_start.S: the entry point of the programs of tools/init, init.c included.
 * C names take one underscore on Darwin, so this is _start, the symbol the
 * linker is told to start with (LC_UNIXTHREAD).
 *
 * exec_mach_imgact_copyout_strings() (bsd/kern/kern_exec.c) leaves the arguments
 * on the stack the process starts with, and sp at the count:
 *
 *     argc | argv[0] .. argv[argc-1] | NULL | envp[0] .. | NULL | exec_path ..
 *
 * each slot eight bytes, argc included ("argc (int32, stored in a ptr_size
 * area)", says the function).  exec_copyout_strings() makes that slot a multiple
 * of eight and no more, so sp comes a multiple of eight: on the Pi 5 it was
 * eight bytes off a multiple of 16.
 *
 * The kernel checks the alignment of the stack pointer: an SP-relative access
 * at an address that is not a multiple of 16 is an SP alignment fault, which it
 * turns into SIGBUS (SCTLR_EL1.SA0 in osfmk/arm64/proc_reg.h; handle_sp_align(),
 * osfmk/arm64/sleh.c).  QEMU does not make that check.  So sp is aligned here,
 * as a crt0 does, and the sp the kernel left is kept to read the three words.
 */

	.text
	.align	2
	.globl	_start
_start:
	mov	x9, sp			/* x9: the stack as the kernel left it */
	and	sp, x9, #~15		/* sp: the same stack, a multiple of 16 */
	ldr	x0, [x9]		/* x0: argc, the count of arguments */
	add	x1, x9, #8		/* x1: argv, the array after the slot of argc */
	add	x2, x1, x0, lsl #3	/* x2: envp, the array after argv */
	add	x2, x2, #8		/*    ... and the NULL that ends argv */
	bl	_main			/* x0: what main() returns */
	bl	_dtv_exit		/* x0 goes to exit(2) as is */
