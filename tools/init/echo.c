/*
 * dtv-echo: the second program of the exec test (exec.c), and a way to see what
 * execve(2) hands a program: it prints its arguments and its environment, then
 * exits with the number of its first argument, or 7 when it has none.
 *
 * exit(2) keeps the low eight bits of its argument (kern_exit.c).
 */

#include "dtv.h"

static long
number(const char *s)
{
	long n = 0;

	while (*s >= '0' && *s <= '9') {
		n = n * 10 + (*s - '0');
		s++;
	}
	return n;
}

int
main(int argc, char **argv, char **envp)
{
	int i;

	dtv_printf("dtv-echo: pid %ld, argc %ld\n",
	    scall(SYS_GETPID, 0, 0, 0, 0, 0, 0), (long)argc);
	for (i = 0; i < argc; i++) {
		dtv_printf("dtv-echo: argv[%ld] = %s\n", (long)i, argv[i]);
	}
	for (i = 0; envp[i] != NULL; i++) {
		dtv_printf("dtv-echo: envp[%ld] = %s\n", (long)i, envp[i]);
	}
	return argc > 1 ? (int)number(argv[1]) : 7;
}
