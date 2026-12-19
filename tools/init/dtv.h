/*
 * dtv.h: what a program of tools/init needs to run on a DarwinTV kernel, freestanding.
 *
 * The programs here are static arm64 Mach-O executables with no libSystem, no
 * dyld and no C runtime; init.c says how the kernel takes one (allow_static_exec,
 * an ad hoc signature from the linker) and how a system call is made: the way
 * osfmk/arm64/sleh.c handle_svc() takes it, the number in x16 and the arguments
 * in x0 to x5 (bsd/kern/syscalls.master), svc #0x80.  On return x0 is the result,
 * or the error with the carry set (bsd/dev/arm/systemcalls.c,
 * arm_prepare_u64_syscall_return()).
 *
 * The numbers are those of bsd/kern/syscalls.master at xnu-8796.141.3.
 * A system call that fails answers -1 and leaves the error in dtv_err.
 *
 * dtv_start.S is the entry point of these programs: it calls main() with the
 * count, the arguments and the environment that execve left on the stack
 * (exec_mach_imgact_copyout_strings(), bsd/kern/kern_exec.c), then exits with
 * what main() returns.
 */

#ifndef _DTV_H_
#define _DTV_H_

typedef unsigned long usize;

#define NULL ((void *)0)

/*
 * System call numbers (bsd/kern/syscalls.master; close(2) is sys_close there).
 * tests/test_init_programs.py checks each against that table.
 */
enum {
	SYS_EXIT = 1,
	SYS_FORK = 2,
	SYS_READ = 3,
	SYS_WRITE = 4,
	SYS_OPEN = 5,
	SYS_CLOSE = 6,
	SYS_WAIT4 = 7,
	SYS_GETPID = 20,
	SYS_GETPPID = 39,
	SYS_PIPE = 42,
	SYS_IOCTL = 54,
	SYS_EXECVE = 59,
	SYS_MMAP = 197,
	SYS_POLL = 230,
	SYS_SYSCTLBYNAME = 274,
	/* The calls of the kernel half of libpthread (bsd/pthread/pthread_shims.c). */
	SYS_BSDTHREAD_CREATE = 360,
	SYS_BSDTHREAD_TERMINATE = 361,
	SYS_BSDTHREAD_REGISTER = 366,
	SYS_THREAD_SELFID = 372,
};

/* open() flags (bsd/sys/fcntl.h). */
enum { O_RDONLY = 0, O_WRONLY = 1, O_RDWR = 2 };

/* mmap(2): protections and flags (bsd/sys/mman.h). */
enum { PROT_READ = 0x01, PROT_WRITE = 0x02, MAP_PRIVATE = 0x0002, MAP_ANON = 0x1000 };

/* The error of the last system call that failed, 0 after one that succeeded. */
extern long dtv_err;

/* The two words a system call answers in x0 and x1. */
struct dtv_pair {
	long r0;
	long r1;
};

/*
 * scall2 NUMBER A0 .. A5: one system call of at most six arguments, the missing
 * ones 0, with both words it answers: the kernel returns its two result words
 * in x0 and x1 (arm_prepare_u64_syscall_return(),
 * bsd/dev/arm/systemcalls.c), and pipe() is the call that has two.  On a
 * failure x0 is -1 and the error is in dtv_err.
 *
 * x17 carries the address of dtv_err, which the kernel leaves alone.
 */
static inline struct dtv_pair
scall2(long number, long a0, long a1, long a2, long a3, long a4, long a5)
{
	register long x16 __asm__("x16") = number;
	register long x17 __asm__("x17") = (long)&dtv_err;
	register long x0 __asm__("x0") = a0;
	register long x1 __asm__("x1") = a1;
	register long x2 __asm__("x2") = a2;
	register long x3 __asm__("x3") = a3;
	register long x4 __asm__("x4") = a4;
	register long x5 __asm__("x5") = a5;

	__asm__ volatile(
		"svc #0x80\n"
		"b.cs 1f\n"
		"str xzr, [x17]\n" /* success: no error */
		"b 2f\n"
		"1:\n"
		"str x0, [x17]\n" /* failure: x0 is the error */
		"mov x0, #-1\n"
		"mov x1, #0\n"
		"2:\n"
		: "+r"(x0), "+r"(x1)
		: "r"(x16), "r"(x17), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
		: "memory", "cc");
	return (struct dtv_pair){ x0, x1 };
}

/*
 * scall7 NUMBER A0 .. A6: for the calls of seven arguments (bsdthread_register
 * is one).  On arm64 every argument is in a register, x0 to x6
 * (arm_get_u64_syscall_args(), bsd/dev/arm/systemcalls.c).
 */
static inline long
scall7(long number, long a0, long a1, long a2, long a3, long a4, long a5, long a6)
{
	register long x16 __asm__("x16") = number;
	register long x17 __asm__("x17") = (long)&dtv_err;
	register long x0 __asm__("x0") = a0;
	register long x1 __asm__("x1") = a1;
	register long x2 __asm__("x2") = a2;
	register long x3 __asm__("x3") = a3;
	register long x4 __asm__("x4") = a4;
	register long x5 __asm__("x5") = a5;
	register long x6 __asm__("x6") = a6;

	__asm__ volatile(
		"svc #0x80\n"
		"b.cs 1f\n"
		"str xzr, [x17]\n" /* success: no error */
		"b 2f\n"
		"1:\n"
		"str x0, [x17]\n" /* failure: x0 is the error */
		"mov x0, #-1\n"
		"2:\n"
		: "+r"(x0)
		: "r"(x16), "r"(x17), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6)
		: "memory", "cc");
	return x0;
}

/*
 * dtv_fork: fork(2), the way it answers.  The kernel gives the child's pid to
 * both processes, in x0, and x1 tells them apart: 0 in the parent, 1 in the child
 * (thread_set_child() and thread_set_parent(), osfmk/arm64/status.c).  This
 * answers the pid to the parent, 0 to the child, and -1 (error in dtv_err) when
 * no child was made.
 */
static inline long
dtv_fork(void)
{
	struct dtv_pair answer = scall2(SYS_FORK, 0, 0, 0, 0, 0, 0);

	if (answer.r0 < 0) {
		return -1;
	}
	return answer.r1 == 0 ? answer.r0 : 0;
}

/* scall NUMBER A0 .. A5: the first word of what scall2 answers. */
static inline long
scall(long number, long a0, long a1, long a2, long a3, long a4, long a5)
{
	return scall2(number, a0, a1, a2, a3, a4, a5).r0;
}

/* The console, /dev/console opened for reading and writing; -1 until dtv_open_console(). */
extern int dtv_console;

void dtv_open_console(void);
void dtv_exit(long code) __attribute__((noreturn));
void dtv_sleep(long milliseconds);

/* Memory and strings: the compiler may call these by name (a struct copy, a
 * cleared array), so they are not inlined and do not call themselves. */
void *memcpy(void *dst, const void *src, usize n);
void *memset(void *dst, int c, usize n);
usize strlen(const char *s);
int strcmp(const char *a, const char *b);

/* dtv_printf: write(2) to the console, one call.  The formats are %s, %d, %u, %x,
 * %c and %%, with an l, an ll or a z before %d, %u and %x for a long; each takes
 * what it takes in printf(3), and the compiler checks that. */
void dtv_printf(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* dtv_sprintf: the same formats into BUFFER, which ends with a NUL; more than 511
 * characters is cut.  BUFFER takes 512 bytes. */
void dtv_sprintf(char *buffer, const char *format, ...) __attribute__((format(printf, 2, 3)));

#endif /* _DTV_H_ */
