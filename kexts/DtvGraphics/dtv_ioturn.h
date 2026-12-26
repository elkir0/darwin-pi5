/*
 * dtv_ioturn.h: whose turn it is on a disk that does one thing at a time.
 *
 * Two queues, one of reads and one of writes, each in the order of arrival; while both have
 * something, they take turns.  In one queue a page that must go to the swap file, or a
 * transaction of APFS, stood behind every read that a busy machine had asked for before it, and a
 * large copy kept everybody's reads waiting (m27-hw-268).  A disk is free to do so: nobody may
 * count on the order of two requests that are both under way, on SATA or NVMe either.
 *
 * A request that flushes the disk goes with the writes: those given before it are done when its
 * turn comes, the others are not promised.
 *
 * Plain C, no lock of its own: the caller holds one.  Tested by tests/test_ioturn.py.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_IOTURN_H
#define DTV_IOTURN_H

#include <stdint.h>

/* The first member of the driver's own request. */
struct dtv_ioturn_req {
	struct dtv_ioturn_req *next;
	uint32_t write; /* 1 for a write or a flush */
};

struct dtv_ioturn {
	struct dtv_ioturn_req *head[2];
	struct dtv_ioturn_req *tail[2];
	uint32_t last; /* the kind that went last */
};

static inline void dtv_ioturn_put(struct dtv_ioturn *t, struct dtv_ioturn_req *req)
{
	uint32_t kind = req->write != 0u;

	req->next = 0;
	if (t->tail[kind] != 0)
		t->tail[kind]->next = req;
	else
		t->head[kind] = req;
	t->tail[kind] = req;
}

/* The next one to do, taken out; 0 when there is none. */
static inline struct dtv_ioturn_req *dtv_ioturn_take(struct dtv_ioturn *t)
{
	uint32_t kind = t->last ^ 1u;
	struct dtv_ioturn_req *req;

	if (t->head[kind] == 0)
		kind ^= 1u;
	req = t->head[kind];
	if (req == 0)
		return 0;
	t->head[kind] = req->next;
	if (t->head[kind] == 0)
		t->tail[kind] = 0;
	req->next = 0;
	t->last = kind;
	return req;
}

#endif /* DTV_IOTURN_H */
