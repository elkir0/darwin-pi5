/*
 * ioturn_host.c: kexts/DtvGraphics/dtv_ioturn.h, the turns of reads and writes on a disk.
 * Built by tests/test_ioturn.py.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "dtv_ioturn.h"

static unsigned checks, failed;

static void check(int good, const char *what)
{
	checks++;
	if (!good) {
		failed++;
		printf("FAIL: %s\n", what);
	}
}

struct one {
	struct dtv_ioturn_req turn;
	unsigned given; /* its place in the order of arrival, from 1; 0: not in a queue */
};

/* A line like "r1 w1 r2": what is asked, in this order; then what comes out. */
static void order(const char *asked, const char *want)
{
	struct one all[32];
	struct dtv_ioturn t;
	char got[128] = "";
	unsigned n = 0;

	memset(&t, 0, sizeof(t));
	memset(all, 0xa5, sizeof(all)); /* put() sets what it needs */
	t.last = 1;
	for (const char *c = asked; *c != 0; c++, n++) {
		all[n].turn.write = *c == 'w';
		all[n].given = n + 1;
		dtv_ioturn_put(&t, &all[n].turn);
	}
	for (struct dtv_ioturn_req *r; (r = dtv_ioturn_take(&t)) != 0;)
		snprintf(got + strlen(got), sizeof(got) - strlen(got), "%u ", ((struct one *)(void *)r)->given);
	if (strcmp(got, want) != 0)
		printf("asked %s, got %s, wanted %s\n", asked, got, want);
	check(strcmp(got, want) == 0, asked);
}

int main(void)
{
	order("", "");
	order("rrrr", "1 2 3 4 ");
	order("wwww", "1 2 3 4 ");
	order("rrrrw", "1 5 2 3 4 "); /* a write waits for one read, not for four */
	order("wwwwr", "5 1 2 3 4 ");
	order("rwrwrw", "1 2 3 4 5 6 ");
	order("rrrwww", "1 4 2 5 3 6 ");

	/* 400,000 steps at random: each comes out once, in the order of its kind, and none waits for more
	 * than one of the other kind between two of its own */
	static struct one pool[256];
	struct dtv_ioturn t = {.last = 0};
	unsigned long long x = 88172645463325252ull;
	unsigned given = 0, last[2] = {0, 0}, waiting[2] = {0, 0}, passed[2] = {0, 0};
	int once = 1, in_order = 1, fair = 1, empty = 1;

	for (unsigned step = 0; step < 400000; step++) {
		x ^= x << 13, x ^= x >> 7, x ^= x << 17;
		if ((x & 3) != 0 && (step / 5000) % 2 == 0) {
			struct one *o = &pool[(x >> 8) % 256];
			if (o->given != 0)
				continue;
			o->turn.write = (x >> 20) & 1;
			o->given = ++given;
			waiting[o->turn.write]++;
			dtv_ioturn_put(&t, &o->turn);
			continue;
		}
		struct one *o = (struct one *)(void *)dtv_ioturn_take(&t);
		if (o == 0) {
			empty &= waiting[0] + waiting[1] == 0;
			continue;
		}
		unsigned kind = o->turn.write;
		once &= o->given != 0;
		in_order &= o->given > last[kind];
		last[kind] = o->given;
		o->given = 0;
		waiting[kind]--;
		passed[kind] = 0;
		passed[kind ^ 1] = waiting[kind ^ 1] != 0 ? passed[kind ^ 1] + 1 : 0;
		fair &= passed[kind ^ 1] <= 1;
	}
	check(once, "each comes out once");
	check(in_order, "reads in their order, writes in theirs");
	check(fair, "no kind goes twice while the other waits");
	check(empty, "none is left behind when it says there is none");
	check(given > 20000, "enough of them");
	printf("%u checks, %u failed\n", checks, failed);
	return failed != 0;
}
