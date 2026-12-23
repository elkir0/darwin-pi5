/*
 * gpu_memory.h: the memory the GPU may really hold, for -recommendedMaxWorkingSetSize and
 * -sharedMemorySize (tools/gpu/metal/README.md): the dtvgpu_mem= boot argument when it is
 * there, else an eighth of the machine's memory (hw.memsize), never under 512 MiB and never
 * over 4 GiB.
 *
 * The argument is read in MiB, the unit the kernel's own quota reads it in (patch 0201,
 * dtv_v3d_quota.h: "dtvgpu_mem=M the BOs of the other clients hold at most M MiB together"),
 * and 0 means what it means there -- no limit -- so the answer falls back to the eighth.
 * The clamps are binary like the rest of this file's sizes (512ULL << 20 was the old answer).
 *
 * Pure C, tested on the host (tests/gpu_memory_host.c here, tests/test_metal_gpu_memory.py).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RW_GPU_MEMORY_H
#define RW_GPU_MEMORY_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* the floor and the ceiling of the answer, in bytes */
#define RW_GPU_MEMORY_MIN (512ull << 20)
#define RW_GPU_MEMORY_MAX (4ull << 30)

/*
 * The boot argument's value in MiB, or 0 when it is absent, zero or not a number. The key must
 * start the arguments or follow a space, as the plug-in's own readers of kern.bootargs require,
 * so a longer key that ends in these letters and a value that contains them do not count.
 */
static inline uint64_t rw_gpu_memory_mib(const char *bootargs)
{
	static const char key[] = "dtvgpu_mem=";
	const char *at;

	if (bootargs == NULL) {
		return 0;
	}
	at = strstr(bootargs, key);
	if (at == NULL || (at != bootargs && at[-1] != ' ')) {
		return 0;
	}
	return strtoull(at + sizeof(key) - 1, NULL, 10);
}

/* The answer in bytes: the argument when it names one, else an eighth of the machine, clamped. */
static inline uint64_t rw_gpu_memory_bytes(const char *bootargs, uint64_t memsize)
{
	uint64_t mib = rw_gpu_memory_mib(bootargs);
	uint64_t bytes = mib != 0 ? mib << 20 : memsize / 8;

	if (bytes < RW_GPU_MEMORY_MIN) {
		return RW_GPU_MEMORY_MIN;
	}
	if (bytes > RW_GPU_MEMORY_MAX) {
		return RW_GPU_MEMORY_MAX;
	}
	return bytes;
}

#endif /* RW_GPU_MEMORY_H */
