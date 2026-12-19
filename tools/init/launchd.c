/*
 * launchd: the first process of a root with many files, where a real system runs
 * launchd.
 *
 * load_init_program() execs /sbin/launchd and nothing else (bsd/kern/kern_exec.c).
 * With mockfs that path is the RAM disk itself, and init.c is that program.  With
 * a FAT volume on the RAM disk (msdosfs, tools/init/mkrootfs.sh) it is this file
 * of the image, and it can exec the other programs of the image: each of the
 * list below, once, in order, a child at a time, with what each one printed and
 * how it ended on the console.  Then it does the last job of process 1: whatever
 * is left without a parent ends here, and is waited for.
 */

#include "dtv.h"

#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WEXITSTATUS(status) (((status) & 0xff00) >> 8)

/* What each program of the image starts with. */
char *const environment[] = { "HOME=/", "PATH=/bin:/sbin", NULL };

/* The programs of /bin, in the order they run. */
static const char *const programs[] = {
	"/bin/dtv-fork",
	"/bin/dtv-exec",
	"/bin/dtv-pipe",
	"/bin/dtv-pthread",
};

/* run PATH: one child, one execve(2), one wait4(2); 0 when it exited with 0. */
static int
run(const char *path)
{
	char *argv[] = { (char *)path, NULL };
	long status = 0;
	long pid;

	pid = dtv_fork();
	if (pid == 0) {
		scall(SYS_EXECVE, (long)path, (long)argv, (long)environment, 0, 0, 0);
		dtv_printf("launchd: exec of %s failed, errno %ld\n", path, dtv_err);
		dtv_exit(127);
	}
	if (pid < 0) {
		dtv_printf("launchd: fork for %s failed, errno %ld\n", path, dtv_err);
		return 1;
	}
	pid = scall(SYS_WAIT4, pid, (long)&status, 0, 0, 0, 0);
	if (pid < 0) {
		dtv_printf("launchd: wait4 for %s failed, errno %ld\n", path, dtv_err);
		return 1;
	}
	if (WIFEXITED(status)) {
		dtv_printf("launchd: %s exited with %ld\n", path, WEXITSTATUS(status));
		return WEXITSTATUS(status) == 0 ? 0 : 1;
	}
	dtv_printf("launchd: %s ended with status 0x%lx\n", path, status);
	return 1;
}

int
main(void)
{
	usize i;
	long failures = 0;
	long pid;
	long status;

	dtv_printf("launchd: process 1, pid %ld; %ld programs\n",
	    scall(SYS_GETPID, 0, 0, 0, 0, 0, 0), (long)(sizeof(programs) / sizeof(programs[0])));
	for (i = 0; i < sizeof(programs) / sizeof(programs[0]); i++) {
		failures += run(programs[i]);
	}
	dtv_printf("launchd: %ld of %ld programs failed; adopting what is left\n",
	    failures, (long)(sizeof(programs) / sizeof(programs[0])));

	/* The console: a shell of the image, when the boot arguments take input
	 * from the serial port (serial=3).  A child like the others, but one that
	 * is not waited for here. */
	long fd = scall(SYS_OPEN, (long)"/bin/dtv-sh", O_RDONLY, 0, 0, 0, 0);

	if (fd >= 0) {
		scall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
		pid = dtv_fork();
		if (pid == 0) {
			char *argv[] = { "/bin/dtv-sh", NULL };
			scall(SYS_EXECVE, (long)argv[0], (long)argv, (long)environment, 0, 0, 0);
			dtv_exit(127);
		}
		dtv_printf("launchd: the shell is pid %ld\n", pid);
	}

	/* Process 1 does not exit: what has no other parent ends here. */
	for (;;) {
		status = 0;
		pid = scall(SYS_WAIT4, -1, (long)&status, 0, 0, 0, 0);
		if (pid > 0) {
			dtv_printf("launchd: pid %ld ended with status 0x%lx\n", pid, status);
		} else {
			dtv_sleep(1000);
		}
	}
}
