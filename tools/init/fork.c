/*
 * dtv-fork: fork(2) on a DarwinTV kernel.  Five children are created; each
 * says who it is and exits with its own number, and the parent collects the five
 * with wait4(2) and checks what each exited with.  The program exits with 0 when
 * every child did.
 */

#include "dtv.h"

#define CHILDREN 5

/* What wait4(2) reports (bsd/sys/wait.h). */
#define WIFEXITED(status) (((status) & 0x7f) == 0)
#define WEXITSTATUS(status) (((status) & 0xff00) >> 8)

int
main(void)
{
	long pids[CHILDREN];
	long i;
	long collected = 0;

	dtv_printf("dtv-fork: parent, pid %ld\n", scall(SYS_GETPID, 0, 0, 0, 0, 0, 0));
	for (i = 0; i < CHILDREN; i++) {
		pids[i] = dtv_fork();
		if (pids[i] == 0) {
			/* The child: the image of its parent, from here on its own. */
			dtv_printf("dtv-fork: child %ld: pid %ld, ppid %ld\n", i,
			    scall(SYS_GETPID, 0, 0, 0, 0, 0, 0),
			    scall(SYS_GETPPID, 0, 0, 0, 0, 0, 0));
			dtv_exit(10 + i);
		}
		if (pids[i] < 0) {
			dtv_printf("dtv-fork: fork %ld failed, errno %ld\n", i, dtv_err);
			return 1;
		}
	}

	while (collected < CHILDREN) {
		long status = 0;
		long pid = scall(SYS_WAIT4, -1, (long)&status, 0, 0, 0, 0);

		if (pid < 0) {
			dtv_printf("dtv-fork: wait4 failed, errno %ld\n", dtv_err);
			return 1;
		}
		for (i = 0; i < CHILDREN; i++) {
			if (pids[i] == pid) {
				pids[i] = 0;
				break;
			}
		}
		if (i == CHILDREN) {
			dtv_printf("dtv-fork: wait4 answered pid %ld, which is not a child\n", pid);
			return 1;
		}
		if (!WIFEXITED(status) || WEXITSTATUS(status) != 10 + i) {
			dtv_printf("dtv-fork: child %ld (pid %ld) left status 0x%lx\n", i, pid, status);
			return 1;
		}
		collected++;
	}
	dtv_printf("dtv-fork: %ld children exited with their numbers\n", collected);
	return 0;
}
