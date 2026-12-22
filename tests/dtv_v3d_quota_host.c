/*
 * What a program may take of the GPU (dtv_v3d_quota.h, DtvV3D's dtvgpu_reserve and
 * dtvgpu_mem), run on the Mac: the edges of each limit, then a random sequence of
 * creations, imports, frees, failed creations and closes compared after each step with a
 * naive model that keeps a list of the live BOs and counts them again each time.
 *
 * Prints one line per scenario and last "N checks, F failed" (tests/test_dtv_v3d_quota.py).
 */
#include <stdio.h>
#include <stdlib.h>

#include "dtv_v3d_quota.h"

#define PLENTY (1ULL << 40)
#define MIB (1ULL << 20)
#define KIB (1ULL << 10)
#define CLIENTS 5 /* the first is the window server */
#define MAX_BOS 512

static unsigned long checks, failed;

static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failed++;
		if (failed <= 20)
			printf("FAIL: %s\n", what);
	}
}

static void test_who(void)
{
	check(dtv_v3d_quota_is_window_server("WindowServer", 88), "WindowServer as 88");
	check(!dtv_v3d_quota_is_window_server("WindowServer", 501), "a program renamed");
	check(!dtv_v3d_quota_is_window_server("WindowServer", 0), "root is not enough");
	check(!dtv_v3d_quota_is_window_server("WindowServer2", 88), "another name");
	check(!dtv_v3d_quota_is_window_server("", 88), "no name");
	printf("test_who\n");
}

static void test_off(void)
{
	struct dtv_v3d_quota q;
	struct dtv_v3d_quota_client c = {0};

	dtv_v3d_quota_init(&q, 4, 0, 0);
	for (int i = 0; i < 6; i++)
		check(dtv_v3d_quota_admit(&q, &c, 256 * MIB, 0) == DTV_V3D_QUOTA_OK,
		      "without an argument nothing is refused here");
	/* A reserve that would leave nothing is off, one less than everything is not. */
	dtv_v3d_quota_init(&q, 4, 4, 0);
	check(q.reserve == 0, "a reserve of every handle is off");
	dtv_v3d_quota_init(&q, 4, 3, 0);
	check(q.reserve == 3, "a reserve of all handles but one");
	printf("test_off\n");
}

static void test_reserve(void)
{
	struct dtv_v3d_quota q;
	struct dtv_v3d_quota_client ws = {.window_server = true}, a = {0}, b = {0};
	int got = 0;

	dtv_v3d_quota_init(&q, 8190, 512, 0);
	while (dtv_v3d_quota_admit(&q, &a, 16 * KIB, PLENTY) == DTV_V3D_QUOTA_OK)
		got++;
	check(got == 8190 - 512, "one program takes all but the reserve");
	check(dtv_v3d_quota_admit(&q, &b, 0, PLENTY) == DTV_V3D_QUOTA_HANDLES,
	      "an import of another program is refused too");
	for (int i = 0; i < 512; i++)
		check(dtv_v3d_quota_admit(&q, &ws, 16 * KIB, 0) == DTV_V3D_QUOTA_OK,
		      "the window server takes the reserve");
	dtv_v3d_quota_release(&q, &a, 16 * KIB);
	check(dtv_v3d_quota_admit(&q, &a, 0, PLENTY) == DTV_V3D_QUOTA_HANDLES,
	      "a handle given back goes to the window server's reserve first");
	printf("test_reserve\n");
}

static void test_memory(void)
{
	struct dtv_v3d_quota q;
	struct dtv_v3d_quota_client ws = {.window_server = true}, a = {0}, b = {0};

	dtv_v3d_quota_init(&q, 8190, 0, 1024);
	for (int i = 0; i < 3; i++)
		check(dtv_v3d_quota_admit(&q, &a, 256 * MIB, PLENTY) == DTV_V3D_QUOTA_OK,
		      "one program: up to 3/4");
	check(dtv_v3d_quota_admit(&q, &a, 1, PLENTY) == DTV_V3D_QUOTA_MEM_CLIENT,
	      "one program: not a byte more");
	check(dtv_v3d_quota_admit(&q, &a, 0, 0) == DTV_V3D_QUOTA_OK, "an import has no memory");
	check(dtv_v3d_quota_admit(&q, &b, 256 * MIB, PLENTY) == DTV_V3D_QUOTA_OK,
	      "the rest is another program's");
	check(dtv_v3d_quota_admit(&q, &b, 1, PLENTY) == DTV_V3D_QUOTA_MEM_ALL,
	      "together: not a byte more");
	check(dtv_v3d_quota_admit(&q, &ws, 1024 * MIB, 0) == DTV_V3D_QUOTA_OK,
	      "the window server has no limit");
	check(q.others == 1024 * MIB, "its memory does not count for the others");
	dtv_v3d_quota_release(&q, &ws, 1024 * MIB);
	dtv_v3d_quota_release(&q, &b, 256 * MIB);
	check(dtv_v3d_quota_admit(&q, &b, MIB, DTV_V3D_QUOTA_FLOOR_BYTES + MIB) == DTV_V3D_QUOTA_OK,
	      "down to the floor");
	check(dtv_v3d_quota_admit(&q, &b, MIB, DTV_V3D_QUOTA_FLOOR_BYTES + MIB - 1) ==
		  DTV_V3D_QUOTA_FLOOR,
	      "not under the floor");
	printf("test_memory\n");
}

/* What two threads that create at once may take: the memory left is less by what the first is
 * still allocating. */
static void test_making(void)
{
	struct dtv_v3d_quota q;
	struct dtv_v3d_quota_client a = {0}, b = {0};
	const uint64_t available = DTV_V3D_QUOTA_FLOOR_BYTES + 10 * MIB;

	dtv_v3d_quota_init(&q, 8190, 0, 1024);
	check(dtv_v3d_quota_left(&q, available) == available, "nothing is being made");
	check(dtv_v3d_quota_admit(&q, &a, 6 * MIB, dtv_v3d_quota_left(&q, available)) ==
		  DTV_V3D_QUOTA_OK,
	      "the first");
	q.making += 6 * MIB;
	check(dtv_v3d_quota_admit(&q, &b, 6 * MIB, dtv_v3d_quota_left(&q, available)) ==
		  DTV_V3D_QUOTA_FLOOR,
	      "the second would take the kernel under the floor");
	check(dtv_v3d_quota_admit(&q, &b, 4 * MIB, dtv_v3d_quota_left(&q, available)) ==
		  DTV_V3D_QUOTA_OK,
	      "down to the floor together");
	check(dtv_v3d_quota_left(&q, 6 * MIB - 1) == 0, "more being made than there is");
	printf("test_making\n");
}

#if defined(DTV_V3D_TOP_CLIENTS)
/* Any 100 clients, added in turn: the 32 largest, in order (DtvGpuClients). */
static void test_top(void)
{
	struct dtv_v3d_top_client top[DTV_V3D_TOP_CLIENTS + 1];
	char name[DTV_V3D_CLIENT_NAME];
	uint32_t n = 0;

	memset(top, 0x5a, sizeof(top));
	for (int i = 0; i < 100; i++) {
		int k = (i * 37) % 100; /* each of 0..99 once */
		struct dtv_v3d_quota_client c = {.handles = (uint32_t)k,
						 .bytes = (uint64_t)(k / 2) * MIB};
		dtv_v3d_client_name(name, "a:b,c");
		n = dtv_v3d_top_add(top, n, name, k, &c);
		check(n == (i < 32 ? (uint32_t)i + 1 : 32), "how many are kept");
	}
	for (int i = 0; i < 32; i++)
		check(top[i].pid == 99 - i && top[i].handles == (uint32_t)(99 - i) &&
			  strcmp(top[i].name, "a_b_c") == 0,
		      "the largest first, by memory then by handles");
	check(top[32].pid == 0x5a5a5a5a, "nothing past the end");
	dtv_v3d_client_name(name, "0123456789012345678901234567890123456789");
	check(strlen(name) == DTV_V3D_CLIENT_NAME - 1, "a long name is cut");
	printf("test_top\n");
}
#endif /* DTV_V3D_TOP_CLIENTS */

/* xorshift64: the same sequence on every run. */
static uint64_t seed = 0x9e3779b97f4a7c15ULL;

static uint32_t rnd(uint32_t n)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return (uint32_t)((seed >> 32) % n);
}

struct live {
	int client;
	uint64_t bytes;
};

static struct live live[MAX_BOS];
static uint32_t lives;

static void model_count(int client, uint32_t *handles, uint64_t *bytes)
{
	*handles = 0;
	*bytes = 0;
	for (uint32_t i = 0; i < lives; i++) {
		if (client < 0 || live[i].client == client) {
			++*handles;
			*bytes += live[i].bytes;
		}
	}
}

/* The naive answer: what the counts would be after, against each limit. */
static bool model_admits(uint32_t capacity, uint32_t reserve, uint64_t limit, int client,
			 uint64_t bytes, uint64_t available)
{
	uint32_t all, own, ws;
	uint64_t all_bytes, own_bytes, ws_bytes;

	if (client == 0)
		return true;
	model_count(-1, &all, &all_bytes);
	model_count(client, &own, &own_bytes);
	model_count(0, &ws, &ws_bytes);
	if (reserve != 0 && (int64_t)capacity - (all + 1) < (int64_t)reserve)
		return false;
	if (limit == 0 || bytes == 0)
		return true;
	return (own_bytes + bytes) * 4 <= limit * 3 && all_bytes - ws_bytes + bytes <= limit &&
	       available >= bytes && available - bytes >= DTV_V3D_QUOTA_FLOOR_BYTES;
}

static void run(uint32_t capacity, uint32_t reserve, uint32_t mem_mib, int steps)
{
	struct dtv_v3d_quota q;
	struct dtv_v3d_quota_client c[CLIENTS] = {{.window_server = true}};
	uint32_t refused = 0;

	lives = 0;
	dtv_v3d_quota_init(&q, capacity, reserve, mem_mib);
	for (int s = 0; s < steps; s++) {
		int who = (int)rnd(CLIENTS);
		uint32_t op = rnd(100);

		if (op < 60) { /* a creation (or an import: 0 bytes), one in ten failing after */
			uint64_t bytes = rnd(4) == 0 ? 0 : (1 + rnd(1024)) * 16 * KIB;
			uint64_t available = DTV_V3D_QUOTA_FLOOR_BYTES + rnd(64) * MIB;
			bool admits =
			    model_admits(capacity, reserve, q.mem_limit, who, bytes, available);

			/* The table itself is full: DtvV3D finds no free handle. */
			if (lives == capacity)
				continue;
			bool ok =
			    dtv_v3d_quota_admit(&q, &c[who], bytes, available) == DTV_V3D_QUOTA_OK;
			check(ok == admits, "admitted as the model");
			refused += !ok;
			if (ok && rnd(10) == 0)
				dtv_v3d_quota_release(&q, &c[who], bytes);
			else if (ok)
				live[lives++] = (struct live){who, bytes};
		} else if (op < 98) { /* FREE_BO of any BO */
			if (lives == 0)
				continue;
			uint32_t i = rnd(lives);
			dtv_v3d_quota_release(&q, &c[live[i].client], live[i].bytes);
			live[i] = live[--lives];
		} else { /* the close of a connection, or the death of its process */
			for (uint32_t i = 0; i < lives;) {
				if (live[i].client != who) {
					i++;
					continue;
				}
				dtv_v3d_quota_release(&q, &c[who], live[i].bytes);
				live[i] = live[--lives];
			}
			check(c[who].handles == 0 && c[who].bytes == 0, "a close leaves nothing");
		}

		uint32_t handles, others = 0;
		uint64_t bytes, others_bytes = 0;
		for (int i = 0; i < CLIENTS; i++) {
			model_count(i, &handles, &bytes);
			check(c[i].handles == handles && c[i].bytes == bytes, "a client's count");
			others += i != 0 ? handles : 0;
			others_bytes += i != 0 ? bytes : 0;
		}
		check(q.used == lives && q.others == others_bytes, "the totals");

		/*
		 * The reserve's promise: whatever the others did, the window server is
		 * admitted, and the table has a handle for it, until it holds `reserve`.
		 */
		check(others + reserve <= capacity, "the others left the reserve alone");
		struct dtv_v3d_quota q2 = q;
		struct dtv_v3d_quota_client ws = c[0];
		while (ws.handles < reserve) {
			if (q2.used >= capacity ||
			    dtv_v3d_quota_admit(&q2, &ws, 16 * MIB, 0) != DTV_V3D_QUOTA_OK) {
				check(false, "the window server can always create its reserve");
				break;
			}
		}
	}
	check(refused > 0 || (reserve == 0 && mem_mib == 0), "the limits were met");
}

int main(void)
{
	test_who();
	test_off();
	test_reserve();
	test_memory();
	test_making();
#if defined(DTV_V3D_TOP_CLIENTS)
	test_top();
#endif
	run(64, 16, 0, 40000);
	run(400, 0, 256, 40000);
	run(100, 25, 128, 40000);
	run(64, 0, 0, 10000);
	printf("test_random\n");
	printf("%lu checks, %lu failed\n", checks, failed);
	return failed != 0;
}
