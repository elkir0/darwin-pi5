/*
 * metal_grid_host.m: tests/guest/grid_guest.m over the Metal plug-in's own objects.
 *
 * Built by tests/test_metal_grid.py. It includes DtvMetalDevice.m, as metal_steps_host.m does, and
 * gives the program its device in the place of the system's.
 *
 * It must stay without a window, a layer or a connection to WindowServer: like metal_device_host.m
 * it runs only in a sandbox that refuses WindowServer's services, and stops at once anywhere else.
 *
 * SPDX-License-Identifier: MIT
 */

#include "DtvMetalDevice.m"

static id<MTLDevice> test_device(void)
{
	id<MTLDevice> made =
	    (id<MTLDevice>)[[DtvMetalDevice alloc] initWithAcceleratorPort:IO_OBJECT_NULL];

	return [(DtvMetalDevice *)made mesaDevice] != NULL ? made : nil;
}

#define MTLCreateSystemDefaultDevice test_device
#define main guest_main
#include "guest/grid_guest.m"
#undef main

/* libsystem_sandbox's, which no header declares */
extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
#define GLOBAL_NAME_QUIETLY 0x40000002

int main(int argc, char **argv)
{
	static const char *const services[] = {
	    "com.apple.windowserver.active", "com.apple.windowserver", "com.apple.CARenderServer"};

	for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
		if (sandbox_check(getpid(), "mach-lookup", GLOBAL_NAME_QUIETLY, services[i]) != 1) {
			printf("%s can be reached: nothing is run\n", services[i]);
			return 4;
		}
	}
	return guest_main(argc, argv);
}
