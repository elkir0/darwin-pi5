/*
 * secparity.c — one security self-test, run twice: on a real Mac (arm64, SIP on) and in
 * the darwin-pi5 macOS guest.  Each subcommand prints exactly one token line on stdout
 * and exits 0, so the output of secparity.sh is stable from run to run and two output
 * files can be compared line by line (compare.py).  A check prints what the operating
 * system refused or allowed; nothing here changes the system.
 *
 * Subcommands: hello, csflags PID, tfp PID, attach PID, wx, jit, flip, sbx-read PATH,
 * sbx-exec, kerntask, pause, spawn VAR=VALUE PROGRAM [ARGS...].
 *
 * Build (see build.sh):
 *   xcrun clang -arch arm64 -mmacosx-version-min=13.0 -Wall -Wextra -Werror -O2 \
 *       -o secparity secparity.c -lsandbox
 * With -DSECPARITY_PROBE_DYLIB and -dynamiclib the same file builds probe.dylib, whose
 * constructor writes PROBE to the file named by the SECPARITY_PROBE environment variable.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef SECPARITY_PROBE_DYLIB
/*
 * probe.dylib: inserted into a target with DYLD_INSERT_LIBRARIES by the spawn
 * subcommand.  If the operating system honors the insertion this constructor runs
 * and writes PROBE to the file named by SECPARITY_PROBE; if it ignores the
 * insertion the file is never created.
 */
__attribute__((constructor)) static void secparity_probe(void)
{
	const char *path = getenv("SECPARITY_PROBE");
	int fd;

	if (path == NULL || *path == '\0')
		return;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	(void)write(fd, "PROBE", 5);
	(void)close(fd);
}
#else

/* libSystem, declared here so that no private header is needed. */
int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
/* libsandbox, declared here (sandbox.h is not in the public SDK). */
int sandbox_init(const char *profile, uint64_t flags, char **errorbuf);
void sandbox_free_error(char *errorbuf);

extern char **environ;

#define CS_OPS_STATUS 0

/* The stable code-signing flag bits, as listed in the task brief. */
#ifndef CS_VALID
#define CS_VALID 0x00000001
#define CS_ADHOC 0x00000002
#define CS_GET_TASK_ALLOW 0x00000004
#define CS_HARD 0x00000100
#define CS_KILL 0x00000200
#define CS_RESTRICT 0x00000800
#define CS_ENFORCEMENT 0x00001000
#define CS_REQUIRE_LV 0x00002000
#define CS_RUNTIME 0x00010000
#define CS_LINKER_SIGNED 0x00020000
#define CS_PLATFORM_BINARY 0x04000000
#define CS_SIGNED 0x20000000
#define CS_DEV_CODE 0x40000000
#endif

#define CS_STABLE_MASK                                                                             \
	(CS_VALID | CS_ADHOC | CS_GET_TASK_ALLOW | CS_HARD | CS_KILL | CS_RESTRICT |               \
	 CS_ENFORCEMENT | CS_REQUIRE_LV | CS_RUNTIME | CS_LINKER_SIGNED | CS_PLATFORM_BINARY |     \
	 CS_SIGNED | CS_DEV_CODE)

#ifndef MAP_JIT
#define MAP_JIT 0x800
#endif

/*
 * One copy of this literal in the binary: build.sh changes one byte of it to make
 * sp-tampered, so it must appear exactly once (build.sh asserts that).
 */
static const char kHello[] = "hello";

static int usage(const char *arg0)
{
	fprintf(stderr, "usage: %s SUBCOMMAND [ARGS...]\n", arg0);
	fprintf(stderr, "see README.md for the subcommands\n");
	return 2;
}

static int cmd_hello(void)
{
	puts(kHello);
	return 0;
}

static int cmd_csflags(const char *arg)
{
	unsigned int flags = 0;
	pid_t pid = (pid_t)atoi(arg);

	if (csops(pid, CS_OPS_STATUS, &flags, sizeof(flags)) != 0) {
		printf("errno %d\n", errno);
		return 0;
	}
	printf("0x%x\n", flags & CS_STABLE_MASK);
	return 0;
}

static int tfp_one(pid_t pid)
{
	mach_port_t task = MACH_PORT_NULL;

	if (task_for_pid(mach_task_self(), pid, &task) == KERN_SUCCESS) {
		mach_port_deallocate(mach_task_self(), task);
		puts("allowed");
	} else {
		puts("denied");
	}
	return 0;
}

static int cmd_tfp(const char *arg)
{
	return tfp_one((pid_t)atoi(arg));
}

static int cmd_kerntask(void)
{
	return tfp_one(0);
}

static int cmd_attach(const char *arg)
{
	pid_t pid = (pid_t)atoi(arg);

	if (ptrace(PT_ATTACHEXC, pid, 0, 0) == 0) {
		(void)ptrace(PT_DETACH, pid, 0, 0);
		puts("allowed");
	} else {
		printf("errno %d\n", errno);
	}
	return 0;
}

static int mmap_rwx(int extra_flags)
{
	long page = getpagesize();
	void *p;

	p = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE | PROT_EXEC,
		 MAP_PRIVATE | MAP_ANON | extra_flags, -1, 0);
	if (p == MAP_FAILED) {
		printf("errno %d\n", errno);
		return 0;
	}
	(void)munmap(p, (size_t)page);
	puts("allowed");
	return 0;
}

static int cmd_wx(void)
{
	return mmap_rwx(0);
}

static int cmd_jit(void)
{
	return mmap_rwx(MAP_JIT);
}

static int cmd_flip(void)
{
	long page = getpagesize();
	uint32_t *code;
	pid_t child;
	int status;

	code = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (code == MAP_FAILED) {
		printf("mmap errno %d\n", errno);
		return 0;
	}
	code[0] = 0x528000e0; /* mov w0, #7 */
	code[1] = 0xd65f03c0; /* ret */
	__builtin___clear_cache((char *)code, (char *)code + page);
	if (mprotect(code, (size_t)page, PROT_READ | PROT_EXEC) != 0) {
		printf("mprotect errno %d\n", errno);
		(void)munmap(code, (size_t)page);
		return 0;
	}
	child = fork();
	if (child < 0) {
		printf("fork errno %d\n", errno);
		(void)munmap(code, (size_t)page);
		return 0;
	}
	if (child == 0) {
		int (*fn)(void) = (int (*)(void))(void *)code;

		__builtin___clear_cache((char *)code, (char *)code + page);
		_exit(fn() == 7 ? 7 : 100);
	}
	if (waitpid(child, &status, 0) < 0) {
		printf("wait errno %d\n", errno);
	} else if (WIFSIGNALED(status)) {
		printf("signal %d\n", WTERMSIG(status));
	} else if (WIFEXITED(status) && WEXITSTATUS(status) == 7) {
		puts("ran 7");
	} else if (WIFEXITED(status)) {
		printf("exit %d\n", WEXITSTATUS(status));
	} else {
		puts("exit ?");
	}
	(void)munmap(code, (size_t)page);
	return 0;
}

static int cmd_sbx_read(const char *path)
{
	char resolved[PATH_MAX];
	char literal[2 * PATH_MAX];
	char profile[2 * PATH_MAX + 64];
	char *errbuf = NULL;
	const char *s;
	size_t n = 0;
	int fd;

	if (realpath(path, resolved) == NULL) {
		printf("realpath errno %d\n", errno);
		return 0;
	}
	/* Escape the path for the profile language string. */
	for (s = resolved; *s != '\0' && n + 2 < sizeof(literal); s++) {
		if (*s == '"' || *s == '\\')
			literal[n++] = '\\';
		literal[n++] = *s;
	}
	literal[n] = '\0';
	snprintf(profile, sizeof(profile),
		 "(version 1)(allow default)(deny file-read* (literal \"%s\"))", literal);
	if (sandbox_init(profile, 0, &errbuf) != 0) {
		printf("sandbox-init errno %d\n", errno);
		if (errbuf != NULL)
			sandbox_free_error(errbuf);
		return 0;
	}
	fd = open(resolved, O_RDONLY);
	if (fd < 0) {
		printf("denied errno %d\n", errno);
	} else {
		(void)close(fd);
		puts("allowed");
	}
	return 0;
}

static int cmd_sbx_exec(void)
{
	char *errbuf = NULL;

	if (sandbox_init("(version 1)(allow default)(deny process-exec*)", 0, &errbuf) != 0) {
		printf("sandbox-init errno %d\n", errno);
		if (errbuf != NULL)
			sandbox_free_error(errbuf);
		return 0;
	}
	/* If the exec is allowed the process becomes /bin/echo, which prints the token. */
	execl("/bin/echo", "echo", "allowed", (char *)NULL);
	printf("denied errno %d\n", errno);
	return 0;
}

static int cmd_pause(void)
{
	(void)sleep(120);
	return 0;
}

/*
 * spawn VAR=VALUE PROGRAM [ARGS...]: posix_spawn PROGRAM with VAR set to VALUE in
 * its environment (the rest of the environment is inherited), wait for it, and
 * exit with its status.  Prints nothing itself.  Used to pass DYLD_INSERT_LIBRARIES
 * to a target without going through a protected /bin/sh or /usr/bin/env, which
 * would strip the variable.
 */
static int cmd_spawn(int argc, char **argv)
{
	const char *assignment = argv[2];
	const char *eq = strchr(assignment, '=');
	char **envp;
	char **e;
	size_t count = 0;
	size_t i;
	size_t namelen;
	int replaced = 0;
	pid_t pid = -1;
	int status;
	int rc;

	if (eq == NULL || eq == assignment || argc < 4) {
		fprintf(stderr, "spawn: want VAR=VALUE PROGRAM [ARGS...]\n");
		return 2;
	}
	for (e = environ; *e != NULL; e++)
		count++;
	envp = calloc(count + 2, sizeof(*envp));
	if (envp == NULL) {
		fprintf(stderr, "spawn: out of memory\n");
		return 2;
	}
	for (i = 0; i < count; i++)
		envp[i] = environ[i];
	namelen = (size_t)(eq - assignment);
	for (i = 0; i < count; i++) {
		if (strncmp(envp[i], assignment, namelen) == 0 && envp[i][namelen] == '=') {
			envp[i] = (char *)assignment;
			replaced = 1;
			break;
		}
	}
	if (!replaced) {
		envp[count] = (char *)assignment;
		envp[count + 1] = NULL;
	}
	rc = posix_spawn(&pid, argv[3], NULL, NULL, &argv[3], envp);
	free(envp);
	if (rc != 0) {
		fprintf(stderr, "spawn: %s: %s\n", argv[3], strerror(rc));
		return 127;
	}
	if (waitpid(pid, &status, 0) < 0) {
		fprintf(stderr, "spawn: waitpid: %s\n", strerror(errno));
		return 127;
	}
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return 127;
}

int main(int argc, char **argv)
{
	const char *cmd;

	if (argc < 2)
		return usage(argv[0]);
	cmd = argv[1];
	if (strcmp(cmd, kHello) == 0 && argc == 2)
		return cmd_hello();
	if (strcmp(cmd, "csflags") == 0 && argc == 3)
		return cmd_csflags(argv[2]);
	if (strcmp(cmd, "tfp") == 0 && argc == 3)
		return cmd_tfp(argv[2]);
	if (strcmp(cmd, "attach") == 0 && argc == 3)
		return cmd_attach(argv[2]);
	if (strcmp(cmd, "wx") == 0 && argc == 2)
		return cmd_wx();
	if (strcmp(cmd, "jit") == 0 && argc == 2)
		return cmd_jit();
	if (strcmp(cmd, "flip") == 0 && argc == 2)
		return cmd_flip();
	if (strcmp(cmd, "sbx-read") == 0 && argc == 3)
		return cmd_sbx_read(argv[2]);
	if (strcmp(cmd, "sbx-exec") == 0 && argc == 2)
		return cmd_sbx_exec();
	if (strcmp(cmd, "kerntask") == 0 && argc == 2)
		return cmd_kerntask();
	if (strcmp(cmd, "pause") == 0 && argc == 2)
		return cmd_pause();
	if (strcmp(cmd, "spawn") == 0 && argc >= 4)
		return cmd_spawn(argc, argv);
	return usage(argv[0]);
}
#endif /* SECPARITY_PROBE_DYLIB */
