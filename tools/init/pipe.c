/*
 * dtv-pipe: a pipe on a DarwinTV kernel.  A child of fork(2) writes four bytes
 * into one end and exits; the parent reads them from the other, checks them and
 * sees EOF when the writer is gone.
 */

#include "dtv.h"

#define WIFEXITED(status) (((status) & 0x7f) == 0)

int
main(void)
{
	struct dtv_pair fds;
	long pid;
	char bytes[8];
	long n;
	long status = 0;

	fds = scall2(SYS_PIPE, 0, 0, 0, 0, 0, 0);
	if (fds.r0 < 0) {
		dtv_printf("dtv-pipe: pipe failed, errno %ld\n", dtv_err);
		return 1;
	}
	dtv_printf("dtv-pipe: read end %ld, write end %ld\n", fds.r0, fds.r1);

	pid = dtv_fork();
	if (pid == 0) {
		n = scall(SYS_WRITE, fds.r1, (long)"ping", 4, 0, 0, 0);
		dtv_exit(n == 4 ? 0 : 1);
	}
	if (pid < 0) {
		dtv_printf("dtv-pipe: fork failed, errno %ld\n", dtv_err);
		return 1;
	}
	scall(SYS_CLOSE, fds.r1, 0, 0, 0, 0, 0);

	memset(bytes, 0, sizeof(bytes));
	n = scall(SYS_READ, fds.r0, (long)bytes, sizeof(bytes), 0, 0, 0);
	if (n != 4 || strcmp(bytes, "ping") != 0) {
		dtv_printf("dtv-pipe: read %ld bytes, \"%s\"; errno %ld\n", n, bytes, dtv_err);
		return 1;
	}
	dtv_printf("dtv-pipe: read \"%s\"\n", bytes);

	/* The only writer is the child, and it is done: the next read answers 0. */
	n = scall(SYS_READ, fds.r0, (long)bytes, sizeof(bytes), 0, 0, 0);
	if (n != 0) {
		dtv_printf("dtv-pipe: read after the writer finished answered %ld, errno %ld\n", n, dtv_err);
		return 1;
	}
	dtv_printf("dtv-pipe: end of file\n");

	pid = scall(SYS_WAIT4, pid, (long)&status, 0, 0, 0, 0);
	if (pid < 0 || !WIFEXITED(status)) {
		dtv_printf("dtv-pipe: the writer left status 0x%lx, errno %ld\n", status, dtv_err);
		return 1;
	}
	dtv_printf("dtv-pipe: ok\n");
	return 0;
}
