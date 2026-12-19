/*
 * dtv-init: the first process of a DarwinTV kernel, where a real system runs launchd.
 *
 * This release of XNU has no init= boot-arg: load_init_program() execs /sbin/launchd
 * (bsd/kern/kern_exec.c) and nothing else.  With mockfs as the root file system that path
 * is the root device itself: /sbin resolves to / and launchd to the one regular file,
 * which fronts the device.  So this program is the RAM disk.  tools.payload pack copies
 * it after the kernel image as the last segment of the payload, the RAMDisk property of
 * /chosen/memory-map names it, and rd=md0 makes it the root device.
 *
 * It is freestanding: no libSystem, no dyld, no C runtime.  A release kernel takes a static
 * executable only with allow_static_exec in the boot arguments (bsd/kern/mach_loader.c,
 * parse_machfile()).  The syscalls are the raw BSD ones of bsd/kern/syscalls.master, made the
 * way osfmk/arm64/sleh.c handle_svc() takes them: the number in x16, the arguments in x0 to
 * x2, svc #0x80.  On return x0 is the result, or the error with the carry set
 * (bsd/dev/arm/systemcalls.c, arm_prepare_u64_syscall_return()).
 *
 * It writes to /dev/console, the node devfs provides once bsd_init() has mounted it at /dev,
 * and sleeps with poll(2), so that each line is one round trip through the scheduler.
 */

typedef unsigned long usize;

enum {
	SYS_EXIT = 1,
	SYS_WRITE = 4,
	SYS_OPEN = 5,
	SYS_GETPID = 20,
	SYS_POLL = 230,
};

enum { O_WRONLY = 1 };

/* scall NUMBER A0 A1 A2: one syscall; *ERR is the errno when the carry came back set. */
static long
scall(long number, long a0, long a1, long a2, long *err)
{
	register long x16 __asm__("x16") = number;
	register long x0 __asm__("x0") = a0;
	register long x1 __asm__("x1") = a1;
	register long x2 __asm__("x2") = a2;
	register long x3 __asm__("x3") = (long)err;

	__asm__ volatile(
		"svc #0x80\n"
		"b.cs 1f\n"
		"str xzr, [x3]\n" /* success: no error */
		"b 2f\n"
		"1:\n"
		"str x0, [x3]\n" /* failure: x0 is the errno */
		"mov x0, #-1\n"
		"2:\n"
		: "+r"(x0)
		: "r"(x16), "r"(x1), "r"(x2), "r"(x3)
		: "memory", "cc");
	return x0;
}

static usize
strlen(const char *s)
{
	usize n = 0;

	while (s[n] != '\0') {
		n++;
	}
	return n;
}

/* put TEXT: one write to the console; ignores what it cannot write. */
static void
put(int fd, const char *s)
{
	long err;

	(void)scall(SYS_WRITE, fd, (long)s, (long)strlen(s), &err);
}

/* putnum FD VALUE: VALUE in decimal, no padding. */
static void
putnum(int fd, long value)
{
	char digits[24];
	usize n = 0;
	long v = value;

	do {
		digits[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v > 0);
	while (n > 0) {
		char d[2];

		d[0] = digits[--n];
		d[1] = '\0';
		put(fd, d);
	}
}

/* dtv_exit: what the entry point calls with what main() returns.  The call is
 * made until the kernel takes it. */
void
dtv_exit(long code) __attribute__((noreturn));

void
dtv_exit(long code)
{
	long err;

	for (;;) {
		(void)scall(SYS_EXIT, code, 0, 0, &err);
	}
}

/* main: what the entry point of dtv_start.S calls.  The stack it starts with is
 * aligned there; this program takes no argument and reads none of the three. */
int
main(int argc, char **argv, char **envp)
{
	long err;
	long fd;
	long tick = 0;

	(void)argc;
	(void)argv;
	(void)envp;

	fd = scall(SYS_OPEN, (long)"/dev/console", O_WRONLY, 0, &err);
	if (fd < 0) {
		/* No console: nothing can be printed.  Stay out of the kernel's way. */
		for (;;) {
			__asm__ volatile("wfe");
		}
	}

	put((int)fd, "dtv-init: process 1 is running, pid ");
	putnum((int)fd, scall(SYS_GETPID, 0, 0, 0, &err));
	put((int)fd, ", from the RAM disk behind /sbin/launchd\n");

	for (;;) {
		tick++;
		put((int)fd, "dtv-init: tick ");
		putnum((int)fd, tick);
		put((int)fd, "\n");
		/* Two seconds, as a kernel wait: poll() with no descriptor. */
		(void)scall(SYS_POLL, 0, 0, 2000, &err);
	}
}
