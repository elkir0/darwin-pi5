/*
 * gpu_memory_host.c: the answer of gpu_memory.h (the memory the GPU may really hold), checked
 * on the host by tests/test_metal_gpu_memory.py: the boot argument in and out of range, an
 * eighth of the machine's memory, both clamps at their exact edges, and the key only as a word
 * of its own.
 *
 * SPDX-License-Identifier: MIT
 */

#include "gpu_memory.h"

#include <stdio.h>

static unsigned checks, failed;

static void check(uint64_t got, uint64_t want, const char *what)
{
	checks++;
	if (got != want) {
		failed++;
		printf("FAIL: %s: got %llu, want %llu\n", what, (unsigned long long)got,
		       (unsigned long long)want);
	}
}

int main(void)
{
	const uint64_t mib = 1ull << 20, gib = 1ull << 30;

	/* the boot argument, in MiB as the kernel reads it (patch 0201) */
	check(rw_gpu_memory_bytes("dtvgpu_mem=1536", 8 * gib), 1536 * mib, "dtvgpu_mem=1536");
	check(rw_gpu_memory_bytes("-v dtvgpu_mem=1536 debug=0x1", 8 * gib), 1536 * mib,
	      "the argument after a space");
	check(rw_gpu_memory_bytes("dtvgpu_mem=512", 8 * gib), 512 * mib, "exactly the floor");
	check(rw_gpu_memory_bytes("dtvgpu_mem=4096", 8 * gib), 4 * gib, "exactly the ceiling");
	check(rw_gpu_memory_bytes("dtvgpu_mem=64", 8 * gib), 512 * mib, "under the floor");
	check(rw_gpu_memory_bytes("dtvgpu_mem=8192", 8 * gib), 4 * gib, "over the ceiling");

	/* absent, zero (the kernel's no-limit) or not a number: an eighth of the machine */
	check(rw_gpu_memory_bytes("", 8 * gib), 1 * gib, "absent, 8 GiB");
	check(rw_gpu_memory_bytes("dtvgpu_reserve=512", 8 * gib), 1 * gib, "another argument");
	check(rw_gpu_memory_bytes("dtvgpu_mem=0", 8 * gib), 1 * gib, "zero means no limit");
	check(rw_gpu_memory_bytes("dtvgpu_mem=abc", 8 * gib), 1 * gib, "not a number");
	check(rw_gpu_memory_bytes(NULL, 8 * gib), 1 * gib, "no boot line at all");

	/* the key only as a word of its own */
	check(rw_gpu_memory_bytes("xdtvgpu_mem=1536", 8 * gib), 1 * gib, "a longer key");
	check(rw_gpu_memory_bytes("foo=dtvgpu_mem=1536", 8 * gib), 1 * gib, "inside a value");

	/* an eighth of the machine, and both clamps at their exact edges */
	check(rw_gpu_memory_bytes("", 16 * gib), 2 * gib, "absent, 16 GiB");
	check(rw_gpu_memory_bytes("", 4096 * mib), 512 * mib, "an eighth exactly the floor");
	check(rw_gpu_memory_bytes("", 4095 * mib), 512 * mib, "an eighth under the floor");
	check(rw_gpu_memory_bytes("", 2 * gib), 512 * mib, "a small machine");
	check(rw_gpu_memory_bytes("", 32 * gib), 4 * gib, "an eighth exactly the ceiling");
	check(rw_gpu_memory_bytes("", 33 * gib), 4 * gib, "an eighth over the ceiling");
	check(rw_gpu_memory_bytes("", 64 * gib), 4 * gib, "a large machine");

	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
