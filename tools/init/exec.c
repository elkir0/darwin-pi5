/*
 * dtv-exec: exec of a second program on a DarwinTV kernel.  A child of fork(2)
 * execs /bin/dtv-echo with two arguments and one variable of environment; dtv-echo
 * prints them and exits with 7, which the parent checks.
 */

#include "dtv.h"

#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WEXITSTATUS(status) (((status) & 0xff00) >> 8)

int
main(void)
{
	char *argv[] = { "dtv-echo", "7", "second program", NULL };
	char *envp[] = { "DTV=from-exec", NULL };
	long status = 0;
	long pid;

	pid = dtv_fork();
	if (pid == 0) {
		/* The child becomes the other program; nothing below runs then. */
		scall(SYS_EXECVE, (long)"/bin/dtv-echo", (long)argv, (long)envp, 0, 0, 0);
		dtv_printf("dtv-exec: execve of /bin/dtv-echo failed, errno %ld\n", dtv_err);
		dtv_exit(127);
	}
	if (pid < 0) {
		dtv_printf("dtv-exec: fork failed, errno %ld\n", dtv_err);
		return 1;
	}
	pid = scall(SYS_WAIT4, pid, (long)&status, 0, 0, 0, 0);
	if (pid < 0) {
		dtv_printf("dtv-exec: wait4 failed, errno %ld\n", dtv_err);
		return 1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 7) {
		dtv_printf("dtv-exec: /bin/dtv-echo left status 0x%lx\n", status);
		return 1;
	}
	dtv_printf("dtv-exec: /bin/dtv-echo exited with 7\n");
	return 0;
}
