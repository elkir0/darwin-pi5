/*
 * dtv_gpu_hog.c: a program that takes all the GPU gives it, then dies without closing
 * anything: the test of DtvV3D's limits (boot arguments dtvgpu_reserve and dtvgpu_mem) on
 * the board. With them it is refused, and the desktop goes on; without them it takes the
 * last BO, and WindowServer aborts.
 *
 *   dtv_gpu_hog handles|memory [--map] [--hold=SECONDS] [--die=exit|abort|kill9-self]
 *
 *   handles   BOs of 4 KiB until one is refused
 *   memory    BOs of 16 MiB until one is refused
 *   --map     map each BO in the program and write a word in it
 *   --hold    keep them this long (10 s)
 *   --die     how it ends (exit)
 *
 * No Metal: the user client of the kernel (tools/gpu/dtvdrm/dtv_v3d_abi.h). Build:
 *   clang -arch arm64e -mcpu=cortex-a76+pauth -mmacosx-version-min=13.0 -std=c11 -O2 -Wall \
 *     -Wextra -Werror -Itools/gpu/dtvdrm tools/gpu/hog/dtv_gpu_hog.c -framework IOKit \
 *     -o build/scratch/dtv_gpu_hog && codesign -s - build/scratch/dtv_gpu_hog
 */
#include <IOKit/IOKitLib.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "dtv_v3d_abi.h"

/* struct drm_v3d_create_bo of Mesa's include/drm-uapi/v3d_drm.h (MIT). */
struct create_bo {
	uint32_t size;
	uint32_t flags;
	uint32_t handle; /* out */
	uint32_t offset; /* out */
};

static int usage(void)
{
	fprintf(stderr, "usage: dtv_gpu_hog handles|memory [--map] [--hold=SECONDS] "
			"[--die=exit|abort|kill9-self]\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *die = "exit";
	unsigned hold = 10;
	bool map = false;
	uint32_t size;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc >= 2 && strcmp(argv[1], "handles") == 0)
		size = 4u << 10;
	else if (argc >= 2 && strcmp(argv[1], "memory") == 0)
		size = 16u << 20;
	else
		return usage();
	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--map") == 0)
			map = true;
		else if (strncmp(argv[i], "--hold=", 7) == 0)
			hold = (unsigned)strtoul(argv[i] + 7, NULL, 10);
		else if (strncmp(argv[i], "--die=", 6) == 0)
			die = argv[i] + 6;
		else
			return usage();
	}
	if (strcmp(die, "exit") != 0 && strcmp(die, "abort") != 0 && strcmp(die, "kill9-self") != 0)
		return usage();

	io_service_t service = IOServiceGetMatchingService(
	    kIOMainPortDefault, IOServiceMatching(DTV_V3D_SERVICE_CLASS));
	if (service == IO_OBJECT_NULL) {
		fprintf(stderr, "dtv_gpu_hog: no %s service\n", DTV_V3D_SERVICE_CLASS);
		return 1;
	}
	io_connect_t gpu = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(service, mach_task_self(), DTV_V3D_CONNECT_TYPE, &gpu);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "dtv_gpu_hog: IOServiceOpen: 0x%08x\n", kr);
		return 1;
	}

	uint32_t got = 0, mapped = 0;
	for (;;) {
		struct create_bo bo = {.size = size};
		size_t out = sizeof(bo);

		kr = IOConnectCallStructMethod(gpu, DTV_V3D_SEL_CREATE_BO, &bo, sizeof(bo), &bo,
					       &out);
		if (kr != KERN_SUCCESS)
			break;
		got++;
		if (map) {
			mach_vm_address_t at = 0;
			mach_vm_size_t len = 0;

			if (IOConnectMapMemory64(gpu, bo.handle, mach_task_self(), &at, &len,
						 kIOMapAnywhere) == KERN_SUCCESS) {
				*(volatile uint32_t *)at = got;
				mapped++;
			}
		}
	}
	printf("dtv_gpu_hog: pid %d: %u BOs of %u KiB (%llu MiB), %u mapped, then 0x%08x; "
	       "holding %u s, then %s\n",
	       getpid(), got, size >> 10, ((unsigned long long)got * size) >> 20, mapped, kr, hold,
	       die);
	sleep(hold);

	/* Nothing is closed, unmapped or freed: the kernel cleans up after the dead. */
	if (strcmp(die, "abort") == 0)
		abort();
	if (strcmp(die, "kill9-self") == 0)
		kill(getpid(), SIGKILL);
	_exit(0);
}
