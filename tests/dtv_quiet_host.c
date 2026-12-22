/*
 * Host test of the pure decision functions of the kernel's dtvquiet=1 helper,
 * third_party/xnu/osfmk/kern/dtv_quiet.h — included here as <kern/dtv_quiet.h>, with
 * -I third_party/xnu/osfmk, the same include the kernel's call sites (bsd, security, iokit)
 * use.  The header is pure C (no kernel header), so the same file compiles here and in the
 * kernel; this program exercises the decisions alone, without the boot argument.
 *
 * The scenarios, one "== " line each:
 *   - the first-8 bound (dtv_quiet_first), at 8 and 9;
 *   - the powers of two (dtv_quiet_power_of_two), including 0 and 2^63;
 *   - the cadence of a counted kind (dtv_quiet_cadence): the first 8, then 16, 32, ...;
 *   - the count helpers (dtv_quiet_count_event, dtv_quiet_first_event) over a counter;
 *   - the call decision (dtv_quiet_call): the per-call line for the first 8 calls, the
 *     totals line at each power of two beyond them, nothing between;
 *   - the new-pair rule: an error whose (selector, result) pair was never seen prints
 *     whatever the count, a repeated pair is quiet, success records nothing;
 *   - the errors of the first 8 calls record their pair, so a repeat after them is quiet;
 *   - the pair table full: a seventeenth distinct pair is treated as new and printed;
 *   - four threads on dtv_quiet_call and on dtv_quiet_pair_new: exact totals, each pair
 *     recorded once, each pair printed once — under ThreadSanitizer in the second build
 *     of tests/test_dtv_quiet.py.
 *
 * Every check prints one line on failure; the last line is "N checks, F failed".
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <kern/dtv_quiet.h>

static uint32_t checks;
static uint32_t failures;

#define CHECK(cond)                                                                                \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(cond)) {                                                                     \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);                    \
		}                                                                                  \
	} while (0)

/* ---- The bounds ---------------------------------------------------------------------------- */

static void test_first_bound(void)
{
	for (uint64_t n = 1; n <= DTV_QUIET_FIRST; n++) {
		CHECK(dtv_quiet_first(n));
	}
	CHECK(!dtv_quiet_first(DTV_QUIET_FIRST + 1u));
	CHECK(!dtv_quiet_first(9u));
	CHECK(!dtv_quiet_first(16u));
	CHECK(!dtv_quiet_first(1000u));
	CHECK(!dtv_quiet_first(0u)); /* the count is 1-based */
}

static void test_power_of_two(void)
{
	CHECK(dtv_quiet_power_of_two(1u));
	CHECK(dtv_quiet_power_of_two(2u));
	CHECK(dtv_quiet_power_of_two(4u));
	CHECK(dtv_quiet_power_of_two(8u));
	CHECK(dtv_quiet_power_of_two(16u));
	CHECK(dtv_quiet_power_of_two(1024u));
	CHECK(dtv_quiet_power_of_two(4096u));
	CHECK(dtv_quiet_power_of_two(1ull << 63));
	CHECK(!dtv_quiet_power_of_two(0u));
	CHECK(!dtv_quiet_power_of_two(3u));
	CHECK(!dtv_quiet_power_of_two(5u));
	CHECK(!dtv_quiet_power_of_two(6u));
	CHECK(!dtv_quiet_power_of_two(7u));
	CHECK(!dtv_quiet_power_of_two(9u));
	CHECK(!dtv_quiet_power_of_two(15u));
	CHECK(!dtv_quiet_power_of_two(17u));
	CHECK(!dtv_quiet_power_of_two(1023u));
	CHECK(!dtv_quiet_power_of_two(1025u));
	CHECK(!dtv_quiet_power_of_two((1ull << 63) + 1u));
}

static void test_cadence(void)
{
	for (uint64_t n = 1; n <= 40u; n++) {
		bool want = n <= DTV_QUIET_FIRST || dtv_quiet_power_of_two(n);

		CHECK(dtv_quiet_cadence(n) == want);
	}
	CHECK(dtv_quiet_cadence(1024u));
	CHECK(!dtv_quiet_cadence(1023u));
	CHECK(dtv_quiet_cadence(4096u));
	CHECK(dtv_quiet_cadence(8192u));
	CHECK(!dtv_quiet_cadence(8191u));
}

/* ---- The counter helpers ------------------------------------------------------------------- */

static void test_count_event(void)
{
	struct dtv_quiet_count c = {0};

	for (uint64_t n = 1; n <= 40u; n++) {
		bool want = n <= DTV_QUIET_FIRST || dtv_quiet_power_of_two(n);

		CHECK(dtv_quiet_count_event(&c) == want);
	}
	CHECK(c.total == 40u);
}

static void test_first_event_then_silent(void)
{
	struct dtv_quiet_count c = {0};

	for (uint64_t n = 1; n <= 20u; n++) {
		CHECK(dtv_quiet_first_event(&c) == (n <= DTV_QUIET_FIRST));
	}
	CHECK(c.total == 20u);
}

/* ---- The call decision ---------------------------------------------------------------------- */

static void test_call_first_eight_then_totals(void)
{
	struct dtv_quiet_count count = {0};
	struct dtv_quiet_pairs pairs = {{0}};

	/* the first 8 calls keep their per-call line, success included */
	for (uint64_t n = 1; n <= DTV_QUIET_FIRST; n++) {
		CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == DTV_QUIET_LINE);
	}
	/* then nothing until the next power of two */
	for (uint64_t n = DTV_QUIET_FIRST + 1u; n < 16u; n++) {
		CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == 0u);
	}
	CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == DTV_QUIET_TOTAL); /* n = 16 */
	CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == 0u);	     /* n = 17 */
	for (uint64_t n = 18u; n < 32u; n++) {
		CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == 0u);
	}
	CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == DTV_QUIET_TOTAL); /* n = 32 */
	CHECK(count.total == 32u);
	/* success never recorded a pair */
	for (unsigned i = 0; i < DTV_QUIET_PAIRS_MAX; i++) {
		CHECK(pairs.word[i] == 0u);
	}
}

static void test_call_new_pair_rule(void)
{
	struct dtv_quiet_count count = {0};
	struct dtv_quiet_pairs pairs = {{0}};

	for (uint64_t n = 1; n <= DTV_QUIET_FIRST; n++) {
		CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == DTV_QUIET_LINE);
	}
	/* n = 9: an error whose (selector, result) pair is new prints, whatever the count */
	CHECK(dtv_quiet_call(&count, &pairs, 3u, -5) == DTV_QUIET_LINE);
	/* n = 10: the same pair again is quiet */
	CHECK(dtv_quiet_call(&count, &pairs, 3u, -5) == 0u);
	/* n = 11: the same selector with another result is a new pair */
	CHECK(dtv_quiet_call(&count, &pairs, 3u, -6) == DTV_QUIET_LINE);
	/* n = 12: another selector with the same result is a new pair */
	CHECK(dtv_quiet_call(&count, &pairs, 4u, -5) == DTV_QUIET_LINE);
	/* n = 13: success is quiet and records nothing */
	CHECK(dtv_quiet_call(&count, &pairs, 3u, 0) == 0u);
	CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == 0u); /* n = 14 */
	CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == 0u); /* n = 15 */
	/* n = 16: a power of two, and the pair is known: the totals line only */
	CHECK(dtv_quiet_call(&count, &pairs, 3u, -5) == DTV_QUIET_TOTAL);
	for (uint64_t n = 17u; n < 32u; n++) {
		CHECK(dtv_quiet_call(&count, &pairs, 7u, 0) == 0u);
	}
	/* n = 32: a power of two AND a new pair: both lines */
	CHECK(dtv_quiet_call(&count, &pairs, 9u, -9) == (DTV_QUIET_TOTAL | DTV_QUIET_LINE));
	/* n = 33: the pair is known now */
	CHECK(dtv_quiet_call(&count, &pairs, 9u, -9) == 0u);
}

static void test_first_eight_errors_record_the_pair(void)
{
	struct dtv_quiet_count count = {0};
	struct dtv_quiet_pairs pairs = {{0}};

	/* n = 1: an error inside the first 8 prints (first) and records its pair */
	CHECK(dtv_quiet_call(&count, &pairs, 1u, -1) == DTV_QUIET_LINE);
	/* n = 2: the same error still prints, as one of the first 8 */
	CHECK(dtv_quiet_call(&count, &pairs, 1u, -1) == DTV_QUIET_LINE);
	for (uint64_t n = 3u; n <= DTV_QUIET_FIRST; n++) {
		CHECK(dtv_quiet_call(&count, &pairs, 2u, 0) == DTV_QUIET_LINE);
	}
	/* n = 9: the pair seen at calls 1-2 is known: quiet */
	CHECK(dtv_quiet_call(&count, &pairs, 1u, -1) == 0u);
}

/* ---- The pair table ------------------------------------------------------------------------- */

static void test_table_full(void)
{
	struct dtv_quiet_pairs pairs = {{0}};
	uint32_t recorded = 0;

	/* sixteen distinct pairs are recorded, each once */
	for (uint32_t i = 0; i < DTV_QUIET_PAIRS_MAX; i++) {
		CHECK(dtv_quiet_pair_new(&pairs, 100u + i, -(int32_t)(i + 1u)));
		CHECK(!dtv_quiet_pair_new(&pairs, 100u + i, -(int32_t)(i + 1u)));
	}
	/* the seventeenth pair finds no free word: treated as new, printed every time */
	CHECK(dtv_quiet_pair_new(&pairs, 999u, -99));
	CHECK(dtv_quiet_pair_new(&pairs, 999u, -99));
	CHECK(dtv_quiet_pair_new(&pairs, 998u, -98));
	/* a recorded pair is still quiet */
	CHECK(!dtv_quiet_pair_new(&pairs, 100u, -1));
	/* result 0 (kIOReturnSuccess) is never recorded */
	CHECK(!dtv_quiet_pair_new(&pairs, 5u, 0));
	for (unsigned i = 0; i < DTV_QUIET_PAIRS_MAX; i++) {
		if (pairs.word[i] != 0u) {
			recorded++;
		}
	}
	CHECK(recorded == DTV_QUIET_PAIRS_MAX);
}

/* ---- Four threads --------------------------------------------------------------------------- */

#define THREADS 4u
#define ITERS 20000u

struct shared_call {
	struct dtv_quiet_count count;
	struct dtv_quiet_pairs pairs;
};

static struct shared_call g_call;

static void *thread_call(void *arg)
{
	uintptr_t id = (uintptr_t)arg;

	(void)id;
	for (uint32_t i = 0; i < ITERS; i++) {
		uint32_t sel = i % 4u;
		int32_t res = (i % 5u == 0u) ? -(int32_t)(1u + (i % 3u)) : 0;

		(void)dtv_quiet_call(&g_call.count, &g_call.pairs, sel, res);
	}
	return NULL;
}

static void test_four_threads_call(void)
{
	pthread_t t[THREADS];
	uint32_t expected[DTV_QUIET_PAIRS_MAX];
	uint32_t n_expected = 0;
	uint32_t recorded = 0;

	/* the pairs the workload uses, replayed alone */
	for (uint32_t i = 0; i < ITERS; i++) {
		if (i % 5u != 0u) {
			continue;
		}
		uint32_t sel = i % 4u;
		int32_t res = -(int32_t)(1u + (i % 3u));
		uint32_t packed = sel | ((uint32_t)res << 16);
		bool seen = false;

		for (uint32_t k = 0; k < n_expected; k++) {
			if (expected[k] == packed) {
				seen = true;
			}
		}
		if (!seen) {
			/* keep (selector, result) packed in one word for the comparison */
			expected[n_expected++] = packed;
		}
	}
	for (uintptr_t i = 0; i < THREADS; i++) {
		CHECK(pthread_create(&t[i], NULL, thread_call, (void *)i) == 0);
	}
	for (uint32_t i = 0; i < THREADS; i++) {
		CHECK(pthread_join(t[i], NULL) == 0);
	}
	/* the counter is exact */
	CHECK(g_call.count.total == (uint64_t)THREADS * ITERS);
	/* every pair of the workload is recorded, once, and nothing else */
	for (unsigned i = 0; i < DTV_QUIET_PAIRS_MAX; i++) {
		uint64_t w = g_call.pairs.word[i];

		if (w == 0u) {
			continue;
		}
		recorded++;
		uint32_t sel = (uint32_t)(w >> 32);
		int32_t res = (int32_t)(uint32_t)w;
		bool want = false;

		for (uint32_t k = 0; k < n_expected; k++) {
			if (expected[k] == (sel | ((uint32_t)res << 16))) {
				want = true;
			}
		}
		CHECK(want);
		CHECK(res != 0);
		/* no word twice */
		for (unsigned j = i + 1u; j < DTV_QUIET_PAIRS_MAX; j++) {
			CHECK(g_call.pairs.word[j] != w);
		}
	}
	CHECK(recorded == n_expected);
}

struct shared_pairs {
	struct dtv_quiet_pairs pairs;
	uint32_t trues[6]; /* how many calls recorded each pair, __atomic only */
};

static struct shared_pairs g_pairs;

static void *thread_pair(void *arg)
{
	uintptr_t id = (uintptr_t)arg;

	for (uint32_t i = 0; i < ITERS; i++) {
		uint32_t k = (i + (uint32_t)id) % 6u;

		if (dtv_quiet_pair_new(&g_pairs.pairs, 10u + k, -(int32_t)(k + 1u))) {
			__atomic_add_fetch(&g_pairs.trues[k], 1u, __ATOMIC_RELAXED);
		}
	}
	return NULL;
}

static void test_four_threads_pair_once(void)
{
	pthread_t t[THREADS];
	uint32_t recorded = 0;

	for (uintptr_t i = 0; i < THREADS; i++) {
		CHECK(pthread_create(&t[i], NULL, thread_pair, (void *)i) == 0);
	}
	for (uint32_t i = 0; i < THREADS; i++) {
		CHECK(pthread_join(t[i], NULL) == 0);
	}
	/* each of the six pairs was recorded by exactly one call, under the race */
	for (uint32_t k = 0; k < 6u; k++) {
		CHECK(g_pairs.trues[k] == 1u);
	}
	for (unsigned i = 0; i < DTV_QUIET_PAIRS_MAX; i++) {
		uint64_t w = g_pairs.pairs.word[i];

		if (w == 0u) {
			continue;
		}
		recorded++;
		uint32_t sel = (uint32_t)(w >> 32);
		int32_t res = (int32_t)(uint32_t)w;

		CHECK(sel >= 10u && sel < 16u);
		CHECK(res == -(int32_t)(sel - 9u));
		for (unsigned j = i + 1u; j < DTV_QUIET_PAIRS_MAX; j++) {
			CHECK(g_pairs.pairs.word[j] != w);
		}
	}
	CHECK(recorded == 6u);
}

int main(void)
{
	printf("== the first-8 bound\n");
	test_first_bound();
	printf("== the powers of two\n");
	test_power_of_two();
	printf("== the cadence of a counted kind\n");
	test_cadence();
	printf("== the count event helper\n");
	test_count_event();
	printf("== the first-event helper, then silent\n");
	test_first_event_then_silent();
	printf("== the call decision: first 8, then totals at powers of two\n");
	test_call_first_eight_then_totals();
	printf("== the call decision: a new (selector, result) pair always prints\n");
	test_call_new_pair_rule();
	printf("== the errors of the first 8 record their pair\n");
	test_first_eight_errors_record_the_pair();
	printf("== the pair table full\n");
	test_table_full();
	printf("== four threads on the call decision\n");
	test_four_threads_call();
	printf("== four threads on the pair table\n");
	test_four_threads_pair_once();
	printf("%u checks, %u failed\n", checks, failures);
	return failures != 0u ? 1 : 0;
}
