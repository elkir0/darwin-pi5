/*
 * dtv-sh: a shell small enough to be read whole, on the serial console.
 *
 * /dev/console is the console tty of the kernel (bsd/dev/arm/km.c): what a
 * program writes goes out of the serial port, and what comes in is read back
 * line by line, since the tty is in its canonical mode: read(2) answers a
 * whole line, with the carriage return turned into a newline.  The characters
 * reach the tty from the kernel thread that polls the serial port
 * (serial_keyboard_poll(), osfmk/console/serial_general.c), which runs when
 * the boot arguments say serial=3: output and input.
 *
 * This prints a prompt, reads a line, splits it into words and runs the first
 * as a program of the image, in a child of fork(2) that it waits for.  A word
 * without a slash is looked up in /bin and /sbin.  It never exits: launchd
 * made it, and a console is kept.
 */

#include "dtv.h"

#define MAX_WORDS 16
#define MAX_LINE 200

static const char *const directories[] = { "/bin/", "/sbin/" };

/* find PROGRAM: its path in BUFFER when it is a program of a directory above;
 * NULL and the error in dtv_err when no such file exists. */
static const char *
find(const char *program, char *buffer)
{
	usize i;

	if (program[0] == '/') {
		return program;
	}
	for (i = 0; i < sizeof(directories) / sizeof(directories[0]); i++) {
		long fd;

		dtv_sprintf(buffer, "%s%s", directories[i], program);
		fd = scall(SYS_OPEN, (long)buffer, O_RDONLY, 0, 0, 0, 0);
		if (fd >= 0) {
			scall(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
			return buffer;
		}
	}
	dtv_printf("dtv-sh: no program %s in /bin or /sbin\n", program);
	return NULL;
}

/* run LINE: the words of LINE as the arguments; 0 unless the child failed to run. */
static long
run(char *line)
{
	char *argv[MAX_WORDS + 1];
	char path[MAX_LINE];
	long argc = 0;
	long pid;
	long status = 0;
	char *s = line;

	/* Words are separated by spaces and tabs, in place. */
	while (*s != '\0' && argc < MAX_WORDS) {
		while (*s == ' ' || *s == '\t') {
			*s++ = '\0';
		}
		if (*s == '\0') {
			break;
		}
		argv[argc++] = s;
		while (*s != '\0' && *s != ' ' && *s != '\t') {
			s++;
		}
	}
	if (argc == 0) {
		return 0;
	}
	argv[argc] = NULL;
	argv[0] = (char *)find(argv[0], path);
	if (argv[0] == NULL) {
		return 1;
	}

	pid = dtv_fork();
	if (pid == 0) {
		char *envp[] = { "HOME=/", "PATH=/bin:/sbin", NULL };

		scall(SYS_EXECVE, (long)argv[0], (long)argv, (long)envp, 0, 0, 0);
		dtv_printf("dtv-sh: exec of %s failed, errno %ld\n", argv[0], dtv_err);
		dtv_exit(127);
	}
	if (pid < 0) {
		dtv_printf("dtv-sh: fork failed, errno %ld\n", dtv_err);
		return 1;
	}
	pid = scall(SYS_WAIT4, pid, (long)&status, 0, 0, 0, 0);
	if (pid < 0) {
		dtv_printf("dtv-sh: wait4 failed, errno %ld\n", dtv_err);
		return 1;
	}
	if ((status & 0x7f) != 0) {
		dtv_printf("dtv-sh: ended with signal %ld\n", status & 0x7f);
	} else if ((status >> 8) & 0xff) {
		dtv_printf("dtv-sh: exited with %ld\n", (status >> 8) & 0xff);
	}
	return 0;
}

int
main(void)
{
	static char line[MAX_LINE];
	long n;

	dtv_printf("dtv-sh: the programs of the image, one to a line; a word without a slash\n");
	dtv_printf("dtv-sh: is looked up in /bin and /sbin (/bin/dtv-echo, /bin/dtv-fork, ...)\n");
	for (;;) {
		dtv_printf("dtv# ");
		n = scall(SYS_READ, dtv_console, (long)line, sizeof(line) - 1, 0, 0, 0);
		if (n < 0) {
			if (dtv_err == 4) { /* EINTR */
				continue;
			}
			dtv_printf("\ndtv-sh: read failed, errno %ld\n", dtv_err);
			dtv_sleep(1000);
			continue;
		}
		if (n == 0) {
			dtv_printf("\ndtv-sh: end of file on the console\n");
			dtv_sleep(1000);
			continue;
		}
		line[n] = '\0';
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
			line[--n] = '\0';
		}
		(void)run(line);
	}
}
