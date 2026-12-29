/*
 * What an ordinary program may and may not do, by the rules that XNU keeps for a Mac
 * (XNU_TARGET_OS_OSX): set the clock, take a reserved port, ask another process for its CPU limit,
 * read the memory pressure, start a program with a long command line.  Our kernel is compiled as an
 * embedded one and had the other rules (patches 0259 and 0260).
 *
 *   xcrun clang -arch arm64 -o mac_rights_guest mac_rights_guest.c
 *
 * Run it as an ordinary user, on a Mac and on the Pi, and compare: mac_rights_guest.expected is the
 * answer of a Mac (macOS 27.0.1).  The clock is set to the time that it has.
 */
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
int __process_policy(int scope, int action, int policy, int subtype, void *attribute, pid_t pid,
    uint64_t thread);

enum { SCOPE_PROCESS = 1, ACTION_GET = 11, POLICY_RESOURCE_USAGE = 4, USAGE_CPU = 3 };

static void
say(const char *what, int result)
{
	printf("rights: %s: %s\n", what, result == 0 ? "yes" : strerror(errno));
}

static void
take_port(const char *what, int family, int loopback)
{
	struct sockaddr_storage room;
	socklen_t length;
	int s = socket(family, SOCK_STREAM, 0), on = 1;

	memset(&room, 0, sizeof(room));
	if (family == AF_INET) {
		struct sockaddr_in *a = (struct sockaddr_in *)&room;
		a->sin_len = length = sizeof(*a);
		a->sin_port = htons(987);
		a->sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
	} else {
		struct sockaddr_in6 *a = (struct sockaddr_in6 *)&room;
		a->sin6_len = length = sizeof(*a);
		a->sin6_port = htons(987);
		a->sin6_addr = loopback ? in6addr_loopback : in6addr_any;
		(void)setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
	}
	room.ss_family = (sa_family_t)family;
	(void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	say(what, bind(s, (struct sockaddr *)&room, length));
	close(s);
}

static void
long_line(const char *what, size_t size)
{
	char *word = malloc(size + 1);
	char *const words[] = { "/usr/bin/true", word, NULL };
	char *const nothing[] = { NULL };
	pid_t pid;
	int status = 0, error;

	memset(word, 'a', size);
	word[size] = 0;
	error = posix_spawn(&pid, words[0], NULL, NULL, words, nothing);
	if (error == 0) {
		waitpid(pid, &status, 0);
	}
	errno = error;
	say(what, error);
	free(word);
}

int
main(void)
{
	struct timeval now;
	uint64_t room[8] = { 0 };
	int value = 0;
	size_t size = sizeof(value);
	pid_t child;

	if (getuid() == 0) {
		printf("rights: run it as an ordinary user\n");
		return 2;
	}
	gettimeofday(&now, NULL);
	say("set the clock", settimeofday(&now, NULL));
	take_port("a reserved port of every address", AF_INET, 0);
	take_port("a reserved port of one address", AF_INET, 1);
	take_port("a reserved port of every IPv6 address", AF_INET6, 0);
	take_port("a reserved port of one IPv6 address", AF_INET6, 1);

	child = fork();
	if (child == 0) {
		pause();
		_exit(0);
	}
	say("its own CPU limit",
	    __process_policy(SCOPE_PROCESS, ACTION_GET, POLICY_RESOURCE_USAGE, USAGE_CPU, room, 0, 0));
	say("the CPU limit of another process",
	    __process_policy(SCOPE_PROCESS, ACTION_GET, POLICY_RESOURCE_USAGE, USAGE_CPU, room, child, 0));
	kill(child, SIGKILL);
	waitpid(child, NULL, 0);

	say("the memory pressure",
	    sysctlbyname("kern.memorystatus_vm_pressure_level", &value, &size, NULL, 0));
	size = sizeof(value);
	(void)sysctlbyname("kern.argmax", &value, &size, NULL, 0);
	printf("rights: a command line of %d bytes at most\n", value);
	long_line("a word of 200,000 bytes", 200000);
	long_line("a word of 900,000 bytes", 900000);
	long_line("a word of 1,100,000 bytes", 1100000);
	printf("rights: end\n");
	return 0;
}
