/*
 * guard.h: the program runs only where WindowServer cannot be reached.
 *
 * An experiment that bound a surface in a way of our own crashed the Mac's WindowServer and
 * ended the login session (tests/test_gldrawable.py). The programs of tests/video decode and
 * convert pictures and need no display: they link no AppKit, no SkyLight and no QuartzCore, and
 * they run only inside a sandbox that refuses WindowServer's services. The test starts them with
 * sandbox-exec, and they stop at once anywhere else: 1 when the services are refused, 0 when one
 * can be reached.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef GUARD_H
#define GUARD_H

#include <stdio.h>
#include <unistd.h>

/* libsandbox: 1 when the sandbox refuses `operation` on the name; 0x40000002 is "a global
 * service name, and do not log the question" */
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);

static inline int windowserver_refused(void)
{
	static const char *const services[] = {
	    "com.apple.windowserver.active", "com.apple.windowserver", "com.apple.CARenderServer"};

	for (unsigned i = 0; i < sizeof services / sizeof services[0]; i++) {
		if (sandbox_check(getpid(), "mach-lookup", 0x40000002, services[i]) != 1) {
			printf("%s can be reached: nothing is run\n", services[i]);
			return 0;
		}
	}
	return 1;
}

#endif /* GUARD_H */
