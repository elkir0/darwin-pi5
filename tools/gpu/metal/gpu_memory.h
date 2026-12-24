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
/* dtvgpu_mem=auto: 3/8 of RAM, matching dtv_v3d_quota_scaled_mem_mib() in XNU:
 * 1536 MiB on 4 GB, 3072 MiB on 8 GB, capped at 3584 MiB inside V3D's 4 GiB VA. */
#define RW_GPU_MEMORY_AUTO_MIN (1536ull << 20)
#define RW_GPU_MEMORY_AUTO_MAX (3584ull << 20)

/*
 * Locate the value right after "dtvgpu_mem=" at a word boundary, or NULL when absent.
 */
static inline const char *rw_gpu_memory_arg(const char *bootargs)
{
	static const char key[] = "dtvgpu_mem=";
	const char *at;

	if (bootargs == NULL) {
		return NULL;
	}
	at = strstr(bootargs, key);
	if (at == NULL || (at != bootargs && at[-1] != ' ')) {
		return NULL;
	}
	return at + sizeof(key) - 1;
}

/*
 * The boot argument's value in MiB, or 0 when it is absent, zero, "auto" or not a number.
 */
static inline uint64_t rw_gpu_memory_mib(const char *bootargs)
{
	const char *val = rw_gpu_memory_arg(bootargs);

	if (val == NULL) {
		return 0;
	}
	return strtoull(val, NULL, 10);
}

/*
 * True when dtvgpu_mem=auto is present at a word boundary.
 */
static inline int rw_gpu_memory_is_auto(const char *bootargs)
{
	const char *val = rw_gpu_memory_arg(bootargs);

	return val != NULL && strncmp(val, "auto", 4) == 0 && (val[4] == '\0' || val[4] == ' ');
}

/*
 * Scaled GPU memory quota for dtvgpu_mem=auto: 3/8 of total RAM rounded to whole MiB
 * (rounding RAM up to the next 256 MiB step so 0x0fd000000 on 4 GB gives 1536 MiB and
 * 0x1fd000000 on 8 GB gives 3072 MiB), clamped to [1536 MiB, 3584 MiB].
 */
static inline uint64_t rw_gpu_memory_auto_bytes(uint64_t memsize)
{
	uint64_t rounded;
	uint64_t bytes;

	if (memsize > UINT64_MAX - (256ull << 20)) {
		return RW_GPU_MEMORY_AUTO_MAX;
	}
	rounded = (memsize + (256ull << 20) - 1ull) & ~((256ull << 20) - 1ull);
	bytes = (rounded / 8ull) * 3ull;

	if (bytes < RW_GPU_MEMORY_AUTO_MIN) {
		return RW_GPU_MEMORY_AUTO_MIN;
	}
	if (bytes > RW_GPU_MEMORY_AUTO_MAX) {
		return RW_GPU_MEMORY_AUTO_MAX;
	}
	return bytes;
}

/* The answer in bytes: the argument when it names one, else an eighth of the machine, clamped. */
static inline uint64_t rw_gpu_memory_bytes(const char *bootargs, uint64_t memsize)
{
	uint64_t mib;
	uint64_t bytes;

	if (rw_gpu_memory_is_auto(bootargs)) {
		return rw_gpu_memory_auto_bytes(memsize);
	}
	mib = rw_gpu_memory_mib(bootargs);
	bytes = mib != 0 ? mib << 20 : memsize / 8;

	if (bytes < RW_GPU_MEMORY_MIN) {
		return RW_GPU_MEMORY_MIN;
	}
	if (bytes > RW_GPU_MEMORY_MAX) {
		return RW_GPU_MEMORY_MAX;
	}
	return bytes;
}

#endif /* RW_GPU_MEMORY_H */
