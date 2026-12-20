/*
 * A test of SecureDTFindEntry (pexpert/gen/device_tree.c) on the host: many threads search one tree at once.
 *
 * Apple's code kept the position of the search in a global. At boot one core searches; on the Pi 5 the kext's
 * drivers start in parallel, and two searches that moved one position walked out of the tree: panic "Device tree
 * pointer outside of device tree region" 84 s into a boot (logs/uart_20261219-161413.log). Built and run by
 * tests/test_dt_search.py, under ThreadSanitizer, with empty headers in place of the kernel's.
 */

#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_size_t;
typedef uint64_t addr64_t;

#define __APPLE_API_PRIVATE 1
#define SECURITY_READ_ONLY_LATE(t) t
#define Z_WAITOK 0
#define kalloc_type(type, flags) calloc(1, sizeof(type))
#define kfree_type(type, p) free(p)
#define os_add3_overflow(a, b, c, r) \
	({ uintptr_t t_; __builtin_add_overflow((a), (b), &t_) || __builtin_add_overflow(t_, (c), (r)); })

static void __attribute__((noreturn, format(printf, 1, 2)))
panic(const char *format, ...)
{
	va_list ap;

	printf("FAIL panic: ");
	va_start(ap, format);
	vprintf(format, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
	_Exit(1);
}

#include "device_tree.c"

#define NODES 64u
#define THREADS 8u
#define ROUNDS 4000u

static uint32_t tree[1u << 16];
static size_t words;
static const void *node_at[NODES];
static unsigned int failures[THREADS];

static void
put_property(const char *name, const char *value)
{
	DeviceTreeNodeProperty p = { .length = (uint32_t)strlen(value) + 1u };

	strncpy(p.name, name, sizeof(p.name) - 1u);
	memcpy(&tree[words], &p, sizeof(p));
	words += sizeof(p) / 4u;
	memcpy(&tree[words], value, p.length);
	words += (p.length + 3u) / 4u;
}

/* a root with NODES children, each with a name and a compatible of its own, of different lengths */
static void
make_tree(void)
{
	tree[words++] = 1u;
	tree[words++] = NODES;
	put_property("name", "device-tree");
	for (unsigned int i = 0; i < NODES; i++) {
		char name[32], compatible[64];

		snprintf(name, sizeof(name), "node-%u", i);
		snprintf(compatible, sizeof(compatible), "test,device-%u%.*s", i, (int)(i % 13u), "-longer-names");
		node_at[i] = &tree[words];
		tree[words++] = 2u;
		tree[words++] = 0u;
		put_property("name", name);
		put_property("compatible", compatible);
	}
}

static void *
search(void *arg)
{
	unsigned int self = (unsigned int)(uintptr_t)arg;

	for (unsigned int round = 0; round < ROUNDS; round++) {
		unsigned int want = (round * 7u + self * 11u) % NODES;
		char name[32];
		DTEntry found = NULL;

		snprintf(name, sizeof(name), "node-%u", want);
		if (SecureDTFindEntry("name", name, &found) != kSuccess || (const void *)found != node_at[want]) {
			failures[self]++;
		}
	}
	return NULL;
}

int
main(void)
{
	pthread_t threads[THREADS];
	unsigned int failed = 0;
	DTEntry found = NULL;

	make_tree();
	DTRootNode = (RealDTEntry)(const void *)tree;
	DTSize = words * 4u;
	DTEnd = (vm_offset_t)tree + DTSize;
	DTInitialized = 1;

	/* alone: each node is found, one that is not there is not */
	for (unsigned int i = 0; i < NODES; i++) {
		char name[32];

		snprintf(name, sizeof(name), "node-%u", i);
		failed += SecureDTFindEntry("name", name, &found) != kSuccess || (const void *)found != node_at[i];
	}
	failed += SecureDTFindEntry("name", "node-none", &found) == kSuccess;
	failed += SecureDTFindEntry("compatible", NULL, &found) != kSuccess || (const void *)found != node_at[0];

	for (uintptr_t i = 0; i < THREADS; i++) {
		if (pthread_create(&threads[i], NULL, search, (void *)i) != 0) {
			return 2;
		}
	}
	for (unsigned int i = 0; i < THREADS; i++) {
		pthread_join(threads[i], NULL);
		failed += failures[i];
	}
	printf("%u searches, %u failed\n", NODES + 2u + THREADS * ROUNDS, failed);
	return failed != 0;
}
