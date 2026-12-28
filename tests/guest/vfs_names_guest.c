/*
 * What a program is told of the file systems a kernel knows: getvfsbyname(3) asks for every
 * number below vfs.generic.maxtypenum, one sysctl each.  Two of ours once had four letters for a
 * number ('mock', 'msdo'), and a name that was not there took 1.8 billion of them: netbiosd ran
 * for half an hour after each Wi-Fi join, and mount_msdos never came back.
 *
 *   xcrun clang -arch arm64 -o vfs_names_guest vfs_names_guest.c
 *
 * Run it on a Mac and on the Pi, and compare: vfs_names_guest.expected is the answer of a Mac
 * (macOS 27.0.1).  Only the lines that say "may differ" may differ.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* A lookup without an end is a failure that is said, not a probe that hangs. */
static void
too_long(int signal)
{
	(void)signal;
	static const char text[] = "vfs_names_guest: a lookup took more than 5 s\n";
	(void)!write(STDOUT_FILENO, text, sizeof(text) - 1);
	_exit(1);
}

static void
ask(const char *name)
{
	struct vfsconf conf;
	struct timespec before, after;

	memset(&conf, 0, sizeof(conf));
	errno = 0;
	(void)alarm(5);
	(void)clock_gettime(CLOCK_MONOTONIC, &before);
	int ret = getvfsbyname(name, &conf);
	int error = errno;
	(void)clock_gettime(CLOCK_MONOTONIC, &after);
	(void)alarm(0);
	double ms = (double)(after.tv_sec - before.tv_sec) * 1e3 +
	    (double)(after.tv_nsec - before.tv_nsec) / 1e6;
	printf("%s: %s, errno %d, %s\n", name, ret == 0 ? conf.vfc_name : "not there",
	    ret == 0 ? 0 : error, ms < 50 ? "at once" : "slow");
	(void)fflush(stdout);
}

int
main(void)
{
	int highest = 0;
	size_t size = sizeof(highest);

	(void)signal(SIGALRM, too_long);
	(void)setvbuf(stdout, NULL, _IOLBF, 0);
	int ret = sysctlbyname("vfs.generic.maxtypenum", &highest, &size, NULL, 0);
	printf("vfs.generic.maxtypenum: ret %d, %s\n", ret,
	    highest > 0 && highest <= 100 ? "100 or less" : "more than 100");
	printf("vfs.generic.maxtypenum: %d (may differ)\n", highest);
	ask("devfs");
	ask("apfs");
	ask("hfs");
	ask("no such one");
	ask("");

	/* Every number below it: none is held twice, none is above the number the kernel says. */
	int held = 0, wrong = 0;
	for (int number = 0; number < highest && number <= 100; number++) {
		int mib[4] = { CTL_VFS, VFS_GENERIC, VFS_CONF, number };
		struct vfsconf conf;
		size = sizeof(conf);
		if (sysctl(mib, 4, &conf, &size, NULL, 0) != 0) {
			wrong += errno != ENOTSUP;
			continue;
		}
		held++;
		wrong += conf.vfc_typenum != number || conf.vfc_name[0] == '\0';
	}
	printf("numbers held: %s, %d wrong\n", held > 2 ? "some" : "too few", wrong);
	printf("numbers held: %d (may differ)\n", held);
	printf("vfs_names_guest: end\n");
	return 0;
}
