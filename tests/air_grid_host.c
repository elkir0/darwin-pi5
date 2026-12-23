/* tests/air_grid_host.c — dispatch kernels over grids that their groups do not divide, more than
 * once in one process, and say what their threads left.
 *
 * Metal's -dispatchThreads:threadsPerThreadgroup: hands the library the count the application
 * asked for (rwa_grid_threads). A kernel whose workgroups meet at a barrier is then run in pieces
 * of whole groups, each with the group size its threads really have (tools/gpu/air/air_metal.c,
 * grid_pieces), and a kernel without one as a single variant guarded on the count. softpipe does
 * not hang without the pieces, so the output alone does not show them: this harness keeps each
 * pipeline across its dispatches, so that what RWA_PRINT_CS=1 says of the variants made -- their
 * group sizes, and which are guarded and which are pieces -- can be read beside the words the
 * kernels wrote (tests/test_air_grid.py).
 *
 * usage: air_grid_host        (in the directory of the functions' modules)
 *
 * Each function's module is FUNCTION.bc in the working directory. A job is a line on the standard
 * input:
 *
 *     FUNCTION TX TY TZ GX GY GZ P|W
 *
 * the grid in threads, the group size in threads, and whether the count is one the groups do not
 * divide (P: rwa_grid_threads) or whole groups are dispatched (W). One line is printed for each,
 * the words of the output buffer in order: one a thread, then one a group.
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"

#define WHY 512
#define MOST 16
#define MOST_WORDS (1u << 20) /* threads and groups, of every job's output buffer */

struct pipeline {
	char name[64];
	struct rwa_compute *compute;
};

static uint8_t *read_all(const char *path, size_t *length)
{
	FILE *f = fopen(path, "rb");

	if (!f) {
		perror(path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *bytes = n > 0 ? malloc((size_t)n) : NULL;

	if (!bytes || fread(bytes, 1, (size_t)n, f) != (size_t)n) {
		fprintf(stderr, "%s: not read\n", path);
		free(bytes);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*length = (size_t)n;
	return bytes;
}

int main(void)
{
	struct pipeline pipelines[MOST] = {{0}};
	unsigned made = 0;
	char line[256], why[WHY] = "";

	/* which screen, the environment's, as for tests/air_kernel_host.c: RWA_SOFTWARE=1 for
	 * softpipe, and nothing for a library built with the V3D over the fake kernel */
	struct rwa_device *device = rwa_device_open(why, sizeof(why));
	if (!device) {
		printf("rwa_device_open: %s\n", why);
		return 1;
	}
	printf("device is \"%s\"\n", rwa_device_name(device));

	unsigned jobs = 0, failed = 0;
	while (fgets(line, sizeof(line), stdin)) {
		char name[64];
		unsigned t[3], g[3];
		char how = 0;

		if (sscanf(line, "%63s %u %u %u %u %u %u %c", name, &t[0], &t[1], &t[2], &g[0],
			   &g[1], &g[2], &how) != 8) {
			printf("not a job: %s", line);
			failed++;
			continue;
		}
		struct pipeline *p = NULL;
		for (unsigned i = 0; i < made && !p; i++)
			if (!strcmp(pipelines[i].name, name))
				p = &pipelines[i];
		if (!p) {
			if (made == MOST) {
				printf("no place for %s\n", name);
				failed++;
				continue;
			}
			char path[256];
			size_t length = 0;

			snprintf(path, sizeof(path), "%s.bc", name);
			uint8_t *bitcode = read_all(path, &length);

			if (!bitcode) {
				failed++;
				continue;
			}
			p = &pipelines[made];
			snprintf(p->name, sizeof(p->name), "%s", name);
			p->compute = rwa_compute_create(device, bitcode, length, name, NULL, why,
							sizeof(why));
			free(bitcode);
			if (!p->compute) {
				printf("rwa_compute_create: %s\n", why);
				return 1;
			}
			made++;
			/* the length of a threadgroup buffer is the dispatch's to give, as Metal's
			 * -setThreadgroupMemoryLength:atIndex: makes it */
			rwa_threadgroup_memory_at(p->compute, 0, 16);
		}

		const unsigned groups[3] = {(t[0] + g[0] - 1) / g[0], (t[1] + g[1] - 1) / g[1],
					    (t[2] + g[2] - 1) / g[2]};
		const size_t threads = (size_t)t[0] * t[1] * t[2],
			     count = (size_t)groups[0] * groups[1] * groups[2];
		const size_t bytes = ((threads + count) * 4 + 15) & ~(size_t)15;

		if (threads + count > MOST_WORDS) {
			printf("%s: %zu threads is more than this harness reads\n", name, threads);
			failed++;
			continue;
		}
		struct rwa_buffer *out = rwa_buffer_create(device, bytes, why, sizeof(why));
		if (!out) {
			printf("rwa_buffer_create: %s\n", why);
			return 1;
		}
		memset(rwa_buffer_map(out), 0, bytes);

		/* what Metal's -dispatchThreads: passes on */
		rwa_grid_threads(p->compute, how == 'P' ? t : NULL);
		const struct rwa_bindings bindings = {
		    .buffers = (struct rwa_buffer *[]){out},
		    .buffer_count = 1,
		};
		printf("%s %u %u %u %u %u %u %c:", name, t[0], t[1], t[2], g[0], g[1], g[2], how);
		jobs++;
		if (rwa_dispatch_buffers(p->compute, &bindings, NULL, 0, groups, g, why,
					 sizeof(why)) != 0 ||
		    rwa_finish(device, why, sizeof(why)) != 0) {
			printf(" FAILED: %s\n", why);
			failed++;
		} else {
			const uint32_t *words = rwa_buffer_map(out);

			for (size_t i = 0; i < threads + count; i++)
				printf(" %u", words[i]);
			printf("\n");
		}
		fflush(stdout);
		rwa_buffer_destroy(out);
	}
	for (unsigned i = 0; i < made; i++)
		rwa_compute_destroy(pipelines[i].compute);
	rwa_device_close(device);
	printf("grid: %u jobs, %u failed\n", jobs, failed);
	return failed != 0;
}
