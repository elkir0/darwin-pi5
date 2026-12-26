/*
 * boot_args.h: the kernel's boot line, where the driver and its library read their options.
 *
 * A program's sandbox may hide it: Chromium's has a list of the sysctls it lets through, and
 * kern.bootargs is not on it. Its GPU process then had every option at its default, among them the
 * answer ANGLE waits for, and drew without the GPU (Chrome, Visual Studio Code; m27-hw-278). It is
 * given what the everyday profile says of Metal instead: tests/test_metal_boot_args.py keeps the
 * two the same.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_BOOT_ARGS_H
#define DTV_BOOT_ARGS_H

#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>

/* configs/macos-27/profiles/daily.conf, without what only prints (dtvmetal_stderr, dtvmetal_stats) */
#define DTV_HIDDEN_BOOT_ARGS \
	"dtvmetal_generic=1 dtvmetal_fc=1 dtvmetal_xrclamp=1 dtvmetal_async=2 dtvmetal_fence=1 " \
	"dtvmetal_early=1 dtvgpu_import=1 dtvmetal_gpuout=1 dtvmetal_wrapper=1 dtvmetal_cache=1 " \
	"dtvmetal_aircache=1 dtvmetal_ycbcr=1 dtvmetal_auto=31"

/* As sysctlbyname("kern.bootargs", args, size, NULL, 0). */
static inline int dtv_boot_args(char *args, size_t *size)
{
	size_t room = *size;

	if (sysctlbyname("kern.bootargs", args, size, NULL, 0) == 0) {
		return 0;
	}
	if ((errno != EPERM && errno != EACCES) || room < sizeof(DTV_HIDDEN_BOOT_ARGS)) {
		return -1;
	}
	memcpy(args, DTV_HIDDEN_BOOT_ARGS, sizeof(DTV_HIDDEN_BOOT_ARGS));
	*size = sizeof(DTV_HIDDEN_BOOT_ARGS);
	return 0;
}

#endif /* DTV_BOOT_ARGS_H */
