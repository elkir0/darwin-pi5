/*
 * The GPU's job queue (iokit/Kernel/arm/dtv_v3d_queue.c) against a naive model, on the host.
 * Built and run by tests/test_dtv_v3d_queue.py under ASan and UBSan: dtv_v3d_queue_host STEPS
 * SEED...  Each step is one random call, given to the core and to the model, whose answers
 * must be the same.
 *
 * The model is written another way on purpose: one list of live jobs in the order they came
 * and lists of connections in the order they were served and began to wait, each question
 * answered by going through them; a job's surfaces are the bits of a word.  Beside the
 * comparison, these are checked for themselves at every pick: a connection's order, a
 * surface's order, that the oldest job is never blocked (no cycle), and that no connection
 * is served twice while another has a job that could run.
 *
 * The last line is "N checks, F failed".
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_v3d_queue.h"

#define CONNS 7u
#define BOS 24u
#define SURFACES 40u

static unsigned long checks;
static unsigned long failures;
static uint64_t step;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d step %llu: %s\n", __func__, __LINE__,                   \
			       (unsigned long long)step, #condition);                              \
			if (failures > 20) {                                                       \
				printf("%lu checks, %lu failed\n", checks, failures);              \
				exit(1);                                                           \
			}                                                                          \
		}                                                                                  \
	} while (0)

static uint64_t rng;

static uint32_t rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t)((rng >> 11) % n);
}

/* ---- The model ------------------------------------------------------------------------------ */

struct m_job {
	struct dtv_v3d_queue_job *core;
	uint64_t seq;
	uint64_t came;
	uint64_t surfaces; /* a bit each; all of them when it names more than the core keeps */
	uint32_t conn;
	bool waited;
};

struct m_bo {
	struct dtv_v3d_queue_bo core;
	uint64_t holders[DTV_V3D_QUEUE_CONN_JOBS]; /* the jobs its connection had at the free */
	uint32_t nholders;
	uint64_t freed_at; /* the order of the frees, 0 while it is not freed */
	uint64_t named_by; /* the last job that names it: what a wrong queue would wait for */
};

struct m_conn {
	struct dtv_v3d_queue_conn core;
	struct m_bo bo[BOS];
	int failed[4096]; /* the failures not reported */
	uint32_t nfailed;
	uint32_t waiters;
	uint64_t last;
	bool open;
	bool closed;
	uint32_t passed[CONNS]; /* how often each other one was served while it could run */
};

static struct dtv_v3d_queue q;
static struct m_conn conn[CONNS];
static struct m_job live[DTV_V3D_QUEUE_JOBS]; /* by age */
static uint32_t nlive;
static struct dtv_v3d_queue_job *running;
static uint32_t served[CONNS]; /* the connections served, the longest ago first */
static uint32_t nserved;
static uint32_t line[CONNS]; /* the connections that wait for a place, the first first */
static uint32_t nline;
static uint32_t holds;
static uint64_t now, last_end, frees;
static struct dtv_v3d_queue_stats stats;

/* Jobs that ended and that their submitters have not collected. */
static struct dtv_v3d_queue_job *uncollected[4096];
static uint32_t nuncollected;

static void drop(uint32_t *list, uint32_t *n, uint32_t value)
{
	for (uint32_t i = 0; i < *n; i++) {
		if (list[i] == value) {
			memmove(&list[i], &list[i + 1], (*n - i - 1) * sizeof(*list));
			(*n)--;
			return;
		}
	}
}

static uint32_t jobs_of(uint32_t c)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < nlive; i++)
		n += live[i].conn == c;
	return n;
}

static bool runnable(uint32_t at)
{
	for (uint32_t i = 0; i < at; i++) {
		if (live[i].conn == live[at].conn || (live[i].surfaces & live[at].surfaces) != 0)
			return false;
	}
	return true;
}

static uint32_t service_rank(uint32_t c)
{
	for (uint32_t i = 0; i < nserved; i++) {
		if (served[i] == c)
			return i + 1;
	}
	return 0;
}

/* How many jobs there may be in all when c has submitted one more. */
static uint32_t most(uint32_t c)
{
	uint32_t n = jobs_of(c);

	return n >= 64 ? 0 : n >= 8 ? 128 - 32 : 128;
}

static bool place(uint32_t c)
{
	uint32_t before = 0;

	for (uint32_t i = 0; i < nline && line[i] != c; i++)
		before += nlive + 1 <= most(line[i]);
	return nlive + before + 1 <= most(c);
}

/* The model's answer to dtv_v3d_queue_place_due(), in the same cloth as place(): c has a
 * place, and either few jobs or BATCH more of its would fit, the bounds tried one
 * submission after another with the waiters where they are. */
static bool model_place_due(uint32_t c)
{
	uint32_t before = 0, j = jobs_of(c), n = nlive;

	if (!place(c))
		return false;
	if (j < DTV_V3D_QUEUE_FEW)
		return true;
	for (uint32_t i = 0; i < nline && line[i] != c; i++)
		before += nlive + 1 <= most(line[i]);
	for (uint32_t i = 0; i < DTV_V3D_QUEUE_BATCH; i++, j++, n++) {
		uint32_t m = j >= DTV_V3D_QUEUE_CONN_JOBS ? 0u :
		    j >= DTV_V3D_QUEUE_FEW ? DTV_V3D_QUEUE_JOBS - DTV_V3D_QUEUE_KEPT :
		    DTV_V3D_QUEUE_JOBS;

		if (m == 0u || n + before + 1u > m)
			return false;
	}
	return true;
}

static uint32_t key_of(uint32_t surface)
{
	return 0x81000u + surface * 0x1fa4u;
}

static bool is_live(uint64_t seq)
{
	for (uint32_t i = 0; i < nlive; i++) {
		if (live[i].seq == seq)
			return true;
	}
	return false;
}

/* ---- The steps ------------------------------------------------------------------------------ */

static void do_submit(uint32_t c)
{
	struct m_conn *m = &conn[c];
	bool may = !m->closed && place(c);
	bool waited = rnd(4) == 0;
	struct dtv_v3d_queue_job *job = malloc(sizeof(*job));
	uint64_t surfaces = 0, seq;
	uint32_t n = rnd(10) < 5 ? 0 : rnd(3) + 1;

	if (rnd(400) == 0)
		n = 30 + rnd(30);
	dtv_v3d_queue_job_init(job, waited);
	dtv_v3d_queue_job_key(job, 0);
	for (uint32_t i = 0; i < n; i++) {
		uint32_t s = rnd(rnd(3) != 0 && n < 30 ? 4 : SURFACES);

		dtv_v3d_queue_job_key(job, key_of(s));
		surfaces |= 1ULL << s;
	}
	if (__builtin_popcountll(surfaces) > (int)DTV_V3D_QUEUE_KEYS)
		surfaces = ~0ULL;

	CHECK(dtv_v3d_queue_has_place(&q, &m->core) == place(c));
	seq = dtv_v3d_queue_submit(&q, &m->core, job, now);
	CHECK((seq != 0) == may);
	if (seq == 0) {
		free(job);
		if (!m->closed && m->waiters < 3 && rnd(2) == 0) {
			dtv_v3d_queue_wait_place(&q, &m->core);
			stats.full_waits++;
			if (m->waiters++ == 0)
				line[nline++] = c;
		}
		return;
	}
	CHECK(nlive == 0 || seq > live[nlive - 1].seq);
	CHECK(seq > m->last);
	m->last = seq;
	live[nlive++] = (struct m_job){job, seq, now, surfaces, c, waited};
	if (m->waiters != 0) {
		dtv_v3d_queue_done_waiting(&q, &m->core);
		drop(line, &nline, c);
		if (--m->waiters != 0)
			line[nline++] = c;
	}
	stats.submitted++;
	stats.depth_sum += nlive;
	if (nlive > stats.depth_max)
		stats.depth_max = nlive;
	for (uint32_t i = 0; i < 3; i++)
		m->bo[rnd(BOS)].named_by = seq;
}

static void do_pick(void)
{
	struct dtv_v3d_queue_job *job = dtv_v3d_queue_pick(&q, now);
	uint32_t best = DTV_V3D_QUEUE_JOBS;
	uint64_t ready;
	bool can[CONNS] = {false};

	if (running != NULL || holds != 0 || nlive == 0) {
		CHECK(job == NULL);
		return;
	}
	CHECK(runnable(0)); /* no cycle */
	for (uint32_t i = 0; i < nlive; i++) {
		if (!runnable(i))
			continue;
		can[live[i].conn] = true;
		if (best == DTV_V3D_QUEUE_JOBS ||
		    service_rank(live[i].conn) < service_rank(live[best].conn))
			best = i;
	}
	CHECK(job != NULL && job == live[best].core);
	if (job == NULL)
		exit(1);
	CHECK(job->state == DTV_V3D_QUEUE_RUNNING);

	/* For themselves, from what the core answered. */
	uint32_t c = CONNS, at = 0;
	for (uint32_t i = 0; i < nlive; i++) {
		if (live[i].core == job) {
			c = live[i].conn;
			at = i;
		}
	}
	for (uint32_t i = 0; i < at; i++) {
		CHECK(live[i].conn != c);
		CHECK((live[i].surfaces & live[at].surfaces) == 0);
	}
	for (uint32_t other = 0; other < CONNS; other++) {
		if (other == c || !can[other]) {
			memset(conn[other].passed, 0, sizeof(conn[other].passed));
			continue;
		}
		CHECK(++conn[other].passed[c] <= 1);
	}

	drop(served, &nserved, c);
	served[nserved++] = c;
	ready = live[0].came > last_end ? live[0].came : last_end;
	stats.idle += now - ready;
	running = job;
}

/* Each freed BO as soon as no job of before its free is left, and none is on the GPU. */
static void do_reap(void)
{
	for (;;) {
		bool has = dtv_v3d_queue_has_freed(&q);
		struct dtv_v3d_queue_bo *bo = dtv_v3d_queue_freed_bo(&q);
		struct m_bo *given = NULL;
		uint32_t ready = 0;

		for (uint32_t c = 0; c < CONNS; c++) {
			for (uint32_t i = 0; i < BOS; i++) {
				struct m_bo *b = &conn[c].bo[i];
				bool busy = b->freed_at == 0;

				for (uint32_t k = 0; k < b->nholders && !busy; k++)
					busy = is_live(b->holders[k]);
				ready += !busy;
				if (!busy && bo == &b->core)
					given = b;
			}
		}
		if (running != NULL || holds != 0 || q.keep_bos)
			ready = 0;
		CHECK(has == (ready != 0) && (bo != NULL) == has);
		CHECK(bo == NULL || given != NULL);
		if (bo == NULL || given == NULL)
			return;
		given->freed_at = 0;
	}
}

static void do_complete(void)
{
	int status = rnd(6) == 0 ? -1 - (int)rnd(6) : 0;
	struct dtv_v3d_queue_job *job = running, *back;
	uint32_t at = 0;

	if (running == NULL)
		return;
	while (live[at].core != job)
		at++;
	struct m_job was = live[at];
	back = dtv_v3d_queue_complete(&q, status, now);
	memmove(&live[at], &live[at + 1], (nlive - at - 1) * sizeof(live[0]));
	nlive--;
	running = NULL;
	last_end = now;
	stats.ended++;
	CHECK(back == (was.waited ? NULL : job));
	if (was.waited) {
		CHECK(job->state == DTV_V3D_QUEUE_ENDED && job->status == status);
		uncollected[nuncollected++] = job;
	} else {
		if (status != 0)
			conn[was.conn].failed[conn[was.conn].nfailed++] = status;
		free(job);
	}
	if (rnd(3) != 0)
		do_reap();
}

/* A waiting submitter is killed, before the end of its job or right after it. */
static void do_abandon(void)
{
	if (nuncollected != 0 && rnd(2) == 0) {
		struct dtv_v3d_queue_job *job = uncollected[--nuncollected];

		if (rnd(3) == 0) {
			struct m_conn *m = (struct m_conn *)job->conn;

			if (m->open) {
				/* A job that never ran has not failed. */
				if (job->status != 0 && job->status != DTV_V3D_QUEUE_CANCELLED)
					m->failed[m->nfailed++] = job->status;
				CHECK(dtv_v3d_queue_abandon(job));
			}
		}
		free(job);
		return;
	}
	if (nlive != 0) {
		struct m_job *job = &live[rnd(nlive)];

		if (job->waited) {
			CHECK(!dtv_v3d_queue_abandon(job->core));
			job->waited = false;
		}
	}
}

static void do_free(uint32_t c)
{
	struct m_conn *m = &conn[c];
	struct m_bo *bo = &m->bo[rnd(BOS)];

	if (bo->freed_at != 0)
		return;
	bo->nholders = 0;
	for (uint32_t i = 0; i < nlive; i++) {
		if (live[i].conn == c)
			bo->holders[bo->nholders++] = live[i].seq;
	}
	bo->core.after = bo->named_by; /* not the core's business: it must not believe it */
	CHECK(dtv_v3d_queue_free_bo(&m->core, &bo->core) == !m->closed);
	if (!m->closed)
		bo->freed_at = ++frees;
}

static void do_cancel(uint32_t c)
{
	struct m_conn *m = &conn[c];
	struct dtv_v3d_queue_job *dropped = dtv_v3d_queue_cancel(&q, &m->core), *next;
	uint32_t kept = 0, expected = 0, got = 0;

	m->closed = true;
	for (uint32_t i = 0; i < nlive; i++) {
		struct m_job job = live[i];

		if (job.conn != c || job.core == running) {
			live[kept++] = job;
		} else if (job.waited) {
			CHECK(job.core->state == DTV_V3D_QUEUE_ENDED &&
			      job.core->status == DTV_V3D_QUEUE_CANCELLED);
			uncollected[nuncollected++] = job.core;
		} else {
			expected++;
		}
	}
	nlive = kept;
	for (; dropped != NULL; dropped = next) {
		next = dropped->next;
		CHECK(dropped->conn == &m->core && !dropped->waited);
		got++;
		free(dropped);
	}
	CHECK(got == expected);
	for (uint32_t i = 0; i < BOS; i++)
		m->bo[i].freed_at = 0;
	CHECK(m->core.bo_head == NULL);
}

/* A closed connection goes once nothing of it is left; its place is another's then. */
static void do_leave(uint32_t c)
{
	struct m_conn *m = &conn[c];

	if (!m->closed || jobs_of(c) != 0)
		return;
	CHECK(m->core.head == NULL && m->core.jobs == 0);
	for (; m->waiters != 0; m->waiters--)
		dtv_v3d_queue_done_waiting(&q, &m->core);
	drop(line, &nline, c);
	drop(served, &nserved, c);
	for (uint32_t i = 0; i < CONNS; i++)
		conn[i].passed[c] = 0;
	dtv_v3d_queue_leave(&q, &m->core);
	for (uint32_t i = 0; i < DTV_V3D_QUEUE_JOBS; i++)
		CHECK(q.job[i] == NULL || q.job[i]->conn != &m->core);
	for (const struct dtv_v3d_queue_conn *o = q.conns; o != NULL; o = o->next)
		CHECK(o != &m->core);
	memset(m, 0, sizeof(*m)); /* what is read of it from now on is wrong */
}

static void do_ask(uint32_t c)
{
	struct m_conn *m = &conn[c];
	uint64_t seq = q.last_seq > 200 ? q.last_seq - rnd(200) : rnd(200);
	uint32_t s = rnd(SURFACES);
	bool mine = true, all = true, named = false;

	for (uint32_t i = 0; i < nlive; i++) {
		if (live[i].seq <= seq) {
			all = false;
			mine &= live[i].conn != c;
			named |= (live[i].surfaces >> s & 1) != 0;
		}
	}
	CHECK(dtv_v3d_queue_conn_ended(&m->core, seq) == mine);
	CHECK(dtv_v3d_queue_job_ended(&q, seq) == !is_live(seq));
	CHECK(dtv_v3d_queue_all_ended(&q, seq) == all);
	CHECK(dtv_v3d_queue_key_ended(&q, key_of(s), seq) == !named);
	if (m->open) {
		CHECK(dtv_v3d_queue_place_due(&q, &m->core) == model_place_due(c));
	}
	if (rnd(3) == 0) {
		int error = dtv_v3d_queue_take_error(&m->core);

		CHECK(error == (m->nfailed != 0 ? m->failed[0] : 0));
		CHECK(dtv_v3d_queue_take_error(&m->core) == 0);
		m->nfailed = 0;
	}
	if (rnd(50) == 0) {
		struct dtv_v3d_queue_stats got = dtv_v3d_queue_take_stats(&q);

		CHECK(got.ended == stats.ended && got.submitted == stats.submitted);
		CHECK(got.depth_sum == stats.depth_sum && got.depth_max == stats.depth_max);
		CHECK(got.full_waits == stats.full_waits && got.idle == stats.idle);
		memset(&stats, 0, sizeof(stats));
	}
}

static void one_step(uint32_t busy)
{
	uint32_t c = rnd(CONNS);
	uint32_t what = rnd(1000);

	step++;
	now += rnd(5);
	if (!conn[c].open) {
		dtv_v3d_queue_open(&q, &conn[c].core);
		conn[c].open = true;
		return;
	}
	if (conn[c].nfailed > 4000)
		conn[c].nfailed = 0, (void)dtv_v3d_queue_take_error(&conn[c].core);
	if (nuncollected > 3000)
		what = 900;
	if (what < busy)
		do_submit(rnd(2) == 0 ? c : c % 2); /* two of them submit the most */
	else if (what < 500 + busy / 4)
		do_pick();
	else if (what < 760 + busy / 8)
		do_complete();
	else if (what < 860)
		do_free(c);
	else if (what < 890)
		do_reap();
	else if (what < 920)
		do_abandon();
	else if (what < 922)
		do_cancel(c);
	else if (what < 940)
		do_leave(c);
	else if (what < 950 && holds < 2) {
		dtv_v3d_queue_hold(&q);
		holds++;
	} else if (what < 965 && holds != 0) {
		dtv_v3d_queue_let_go(&q);
		holds--;
	} else if (what < 966) {
		q.keep_bos = !q.keep_bos && rnd(4) == 0;
	} else if (what < 968 && conn[c].waiters != 0) {
		/* killed while it waited for a place */
		dtv_v3d_queue_done_waiting(&q, &conn[c].core);
		drop(line, &nline, c);
		if (--conn[c].waiters != 0)
			line[nline++] = c;
	} else {
		do_ask(c);
	}
}

/* do_submit() may be aimed at a connection that is not open. */
static void run(uint64_t seed, uint64_t steps)
{
	uint32_t busy = 300, deepest = 0;

	rng = seed * 0x9e3779b97f4a7c15ULL + 1;
	dtv_v3d_queue_init(&q);
	memset(conn, 0, sizeof(conn));
	memset(&stats, 0, sizeof(stats));
	nlive = nserved = nline = holds = nuncollected = 0;
	running = NULL;
	now = last_end = frees = 0;
	for (uint32_t c = 0; c < CONNS; c++) {
		dtv_v3d_queue_open(&q, &conn[c].core);
		conn[c].open = true;
	}
	for (uint64_t i = 0; i < steps; i++) {
		if (i % 2000 == 0) /* an empty queue, a full one, and between */
			busy = 100 + rnd(380);
		one_step(busy);
		for (uint32_t c = 0; c < 2; c++) {
			if (!conn[c].open) {
				dtv_v3d_queue_open(&q, &conn[c].core);
				conn[c].open = true;
			}
		}
		if (nlive > deepest)
			deepest = nlive;
	}

	/* A cancelled connection leaves nothing; nor does the whole. */
	q.keep_bos = false;
	while (holds != 0) {
		dtv_v3d_queue_let_go(&q);
		holds--;
	}
	for (uint32_t c = 0; c < CONNS; c++) {
		if (conn[c].open && rnd(2) == 0)
			do_cancel(c);
	}
	for (uint32_t i = 0; i < 2 * DTV_V3D_QUEUE_JOBS && nlive != 0; i++) {
		if (running == NULL)
			do_pick();
		do_complete();
	}
	CHECK(nlive == 0);
	for (uint32_t c = 0; c < CONNS; c++) {
		if (conn[c].open) {
			do_reap();
			do_cancel(c);
			do_leave(c);
		}
	}
	CHECK(q.jobs == 0 && q.conns == NULL && q.running == NULL);
	while (nuncollected != 0)
		free(uncollected[--nuncollected]);
	/* The bound was reached and the places kept were used, or it proves little. */
	CHECK(deepest > DTV_V3D_QUEUE_JOBS - DTV_V3D_QUEUE_KEPT);
}

/* A connection that waits for a place becomes due as its own jobs end, whatever the
 * others do: fill it to its own bound, let it wait, then end jobs one by one while the
 * others submit at random.  It must become due, and the core and the model must agree
 * at every step. */
static void test_place_due_drains(void)
{
	uint32_t due = 0;

	rng = 0x9e3779b97f4a7c15ULL;
	dtv_v3d_queue_init(&q);
	memset(conn, 0, sizeof(conn));
	memset(&stats, 0, sizeof(stats));
	nlive = nserved = nline = holds = nuncollected = 0;
	running = NULL;
	now = last_end = frees = 0;
	for (uint32_t c = 0; c < CONNS; c++) {
		dtv_v3d_queue_open(&q, &conn[c].core);
		conn[c].open = true;
	}

	/* Conn 0 fills to its own bound, then waits for a place. */
	for (;;) {
		struct dtv_v3d_queue_job *job = malloc(sizeof(*job));
		uint64_t seq;

		dtv_v3d_queue_job_init(job, false);
		seq = dtv_v3d_queue_submit(&q, &conn[0].core, job, now);
		if (seq == 0u) {
			free(job);
			break;
		}
		live[nlive++] = (struct m_job){job, seq, now, 0, 0, false};
		conn[0].last = seq;
		stats.submitted++;
		stats.depth_sum += nlive;
		if (nlive > stats.depth_max)
			stats.depth_max = nlive;
	}
	CHECK(nlive == DTV_V3D_QUEUE_CONN_JOBS);
	dtv_v3d_queue_wait_place(&q, &conn[0].core);
	conn[0].waiters = 1;
	line[nline++] = 0;
	stats.full_waits++;
	CHECK(!dtv_v3d_queue_place_due(&q, &conn[0].core));

	/* Jobs end one by one while the others submit at random. */
	for (uint32_t i = 0; i < 4000u && !due; i++) {
		now += rnd(5);
		for (uint32_t c = 1; c < CONNS; c++) {
			if (rnd(3) == 0)
				do_submit(c);
		}
		if (running == NULL)
			do_pick();
		do_complete();
		due = dtv_v3d_queue_place_due(&q, &conn[0].core);
		CHECK(due == model_place_due(0));
	}
	CHECK(due);

	/* Drain what is left and leave, as run() does. */
	q.keep_bos = false;
	while (holds != 0) {
		dtv_v3d_queue_let_go(&q);
		holds--;
	}
	for (uint32_t i = 0; i < 4u * DTV_V3D_QUEUE_JOBS && nlive != 0; i++) {
		if (running == NULL)
			do_pick();
		do_complete();
	}
	CHECK(nlive == 0);
	while (nuncollected != 0)
		free(uncollected[--nuncollected]);
	for (uint32_t c = 0; c < CONNS; c++) {
		if (conn[c].open) {
			do_cancel(c);
			do_leave(c);
		}
	}
	CHECK(q.jobs == 0 && q.conns == NULL && q.running == NULL);
}

int main(int argc, char **argv)
{
	uint64_t steps = argc > 1 ? strtoull(argv[1], NULL, 0) : 100000;

	for (int i = 2; i < argc; i++)
		run(strtoull(argv[i], NULL, 0), steps);
	test_place_due_drains();
	printf("%lu checks, %lu failed\n", checks, failures);
	return failures != 0;
}
