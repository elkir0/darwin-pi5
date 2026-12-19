/*
 * dtv-shim-mount: /sbin/mount on a root of ours, answering launchd (Q70).
 *
 * On a root that is a block device, launchd runs /sbin/mount -P 1 as pid 3,
 * and a non-zero exit panics the kernel.  What -P mounts on the volumes of
 * Apple's, a root of ours has none: the disk of DarwinTV is a disk of ours.
 * So -P is answered 0, and it is printed.
 *
 * Every other call goes to Apple's mount, renamed /sbin/mount.real, with the
 * same arguments and environment: the rest of the boot is answered as Apple
 * wrote it.
 *
 * The macOS route's base root carries it as /sbin/mount, beside Apple's mount
 * renamed /sbin/mount.real: a stand-in, in the register of docs/patches.md.
 * It is a program, not a script, because it was first written for a root with
 * no shell, where /bin held df and ps alone.
 *
 * The idea is that of the OnePlus Pad 2 Pro port of macOS
 * (yzddmr6/onepluspad-2pro-macos, image/system-template.sh,
 * BSD-2-Clause-Patent): a script that answers 0 to -P and calls the real mount
 * otherwise.  Read and rewritten here; nothing of it is copied.
 */

#include "dtv.h"

static void
print_arguments(int argc, char **argv)
{
	int i;

	dtv_printf(" %d argument%s:", argc - 1, argc == 1 ? "" : "s");
	for (i = 1; i < argc; i++) {
		dtv_printf(" %s", argv[i]);
	}
	dtv_printf("\n");
}

int
main(int argc, char **argv, char **envp)
{
	if (argc > 1 && strcmp(argv[1], "-P") == 0) {
		dtv_printf("dtv shim: mount -P answers 0;");
		print_arguments(argc, argv);
		return 0;
	}
	dtv_printf("dtv shim: mount goes to /sbin/mount.real;");
	print_arguments(argc, argv);
	scall(SYS_EXECVE, (long)"/sbin/mount.real", (long)argv, (long)envp, 0, 0, 0);
	dtv_printf("dtv shim: execve of /sbin/mount.real failed, errno %ld\n", dtv_err);
	dtv_exit(127);
}
