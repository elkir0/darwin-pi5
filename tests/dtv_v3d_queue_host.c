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
 * With the overlap (dtvgpu_overlap=1) the core also names the job to bin beside the one that
 * runs.  For the model that is the pick it would make were the running job gone, given only when
 * nothing in either job forbids it.
 *
 * The slices (dtvgpu_slice=N): a running job answers AGAIN now and then, and is queued again
 * where it was.  For the model it never left; only the clock of the idle time moves.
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
	bool has_bin, syncs, cleans; /* a bin list, an in_sync_bcl, the flag FLUSH_CACHE */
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
static struct dtv_v3d_queue_job *early; /* the next one, already given to the binner */
static bool early_busy;                 /* its bin outlived the job before it */
static uint32_t in_a_row;               /* how many times that has just happened */
static uint64_t early_taken, early_kept, early_dropped_conn;
static uint32_t served[CONNS]; /* the connections served, the longest ago first */
static uint32_t nserved;
static uint32_t line[CONNS]; /* the connections that wait for a place, the first first */
static uint32_t nline;
static uint32_t holds;
static uint64_t now, last_end, frees;
static struct dtv_v3d_queue_stats stats;
static uint64_t again_taken;   /* the runs that answered AGAIN */
static uint64_t again_dropped; /* ... of a connection closed meanwhile: dropped */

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

/* Whether nothing before it blocks a job, `gone` (or NULL) taken as over. */
static bool runnable_without(uint32_t at, const struct dtv_v3d_queue_job *gone)
{
	for (uint32_t i = 0; i < at; i++) {
		if (gone != NULL && live[i].core == gone)
			continue;
		if (live[i].conn == live[at].conn || (live[i].surfaces & live[at].surfaces) != 0)
			return false;
	}
	return true;
}

static bool runnable(uint32_t at)
{
	return runnable_without(at, NULL);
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

#if defined(DTV_V3D_QUEUE_ROW)
/* The model's answer to dtv_v3d_queue_early(). */
static struct dtv_v3d_queue_job *model_early(void)
{
	uint32_t best = DTV_V3D_QUEUE_JOBS, at = 0;
	bool freed = false;

	if (running == NULL || early != NULL || holds != 0)
		return NULL;
	while (live[at].core != running)
		at++;
	for (uint32_t i = 0; i < nlive; i++) {
		if (i == at || !runnable_without(i, running))
			continue;
		if (best == DTV_V3D_QUEUE_JOBS ||
		    service_rank(live[i].conn) < service_rank(live[best].conn))
			best = i;
	}
	for (uint32_t c = 0; c < CONNS; c++) {
		for (uint32_t i = 0; i < BOS; i++)
			freed |= conn[c].bo[i].freed_at != 0;
	}
	if (best == DTV_V3D_QUEUE_JOBS)
		return NULL;
	if (freed && in_a_row >= 8)
		return NULL;
	if (live[at].cleans || live[best].cleans || live[best].syncs || !live[best].has_bin)
		return NULL;
	if ((live[at].surfaces & live[best].surfaces) != 0)
		return NULL;
	return live[best].core;
}

static void do_early(bool take)
{
	struct dtv_v3d_queue_job *job = model_early();

	CHECK(dtv_v3d_queue_early(&q) == job);
	if (!take)
		return;
	CHECK(dtv_v3d_queue_take_early(&q) == job);
	if (job != NULL) {
		early = job;
		early_taken++;
	}
	CHECK(q.early == early);
}
#endif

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
	bool has_bin = rnd(8) != 0, syncs = rnd(8) == 0, cleans = rnd(8) == 0;
#if defined(DTV_V3D_QUEUE_ROW)
	struct drm_v3d_submit_cl cl = {
		.bcl_start = 0x1000u,
		.bcl_end = has_bin ? 0x1040u : 0x1000u,
		.in_sync_bcl = syncs ? 5u : 0u,
		.in_sync_rcl = rnd(2), /* the render's, which waits for its turn anyway */
		.flags = cleans ? DRM_V3D_SUBMIT_CL_FLUSH_CACHE : 0u,
	};

	if (rnd(16) != 0)
		dtv_v3d_queue_job_cl(job, &cl);
	else
		has_bin = false, cleans = true; /* a compute job, of which nothing is said */
#endif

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
	live[nlive++] = (struct m_job){job, seq, now, surfaces, c, waited, has_bin, syncs, cleans};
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

	if (running != NULL || (holds != 0 && !early_busy) || nlive == 0) {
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
	for (uint32_t i = 0; i < nlive && early != NULL; i++) {
		if (live[i].core == early)
			best = i; /* decided while another ran, whatever came since */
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
	if (!early_busy)
		stats.idle += now - ready;
	in_a_row = early_busy ? in_a_row + 1 : 0;
	early = NULL;
	early_busy = false;
	running = job;
#if defined(DTV_V3D_QUEUE_ROW)
	do_early(rnd(2) == 0);
#endif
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
		if (running != NULL || early_busy || holds != 0 || q.keep_bos)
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
#if defined(DTV_V3D_QUEUE_ROW)
	if (early != NULL && rnd(4) != 0) {
		early_busy = holds == 0;
		CHECK(dtv_v3d_queue_keep_early(&q) == early_busy);
		early_kept += early_busy;
	}
#endif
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

#if defined(DTV_V3D_QUEUE_AGAIN)
/* The running job answers AGAIN (a compute job between two slices): queued again where it was,
 * and nothing of an end: its slot, its number, what waits for it, the count of the jobs, and the
 * statistics of the ends.  Unless its connection closed while the slice ran: then it is dropped
 * as a queued one is. */
static void do_again(void)
{
	struct dtv_v3d_queue_job *job = running, *back;
	struct m_conn *m;
	struct m_job was;
	uint32_t at = 0, failed;

	if (running == NULL || early != NULL) /* a compute job lets no bin beside it */
		return;
	m = (struct m_conn *)job->conn;
	failed = m->nfailed;
	while (live[at].core != job)
		at++;
	was = live[at];
	back = dtv_v3d_queue_again(&q, now);
	again_taken++;
	running = NULL;
	last_end = now;
	if (!m->closed) {
		CHECK(back == NULL);
		CHECK(q.running == NULL && q.job[job->slot] == job);
		CHECK(job->state == DTV_V3D_QUEUE_QUEUED && job->conn->head == job);
		CHECK(q.jobs == nlive &&
		      job->conn->jobs == jobs_of((uint32_t)(m - conn)));
		CHECK(!dtv_v3d_queue_job_ended(&q, job->seq));
		CHECK(!dtv_v3d_queue_conn_ended(job->conn, job->seq));
		CHECK(!dtv_v3d_queue_all_ended(&q, job->seq));
		CHECK(q.stats.ended == stats.ended);
		return;
	}
	again_dropped++;
	memmove(&live[at], &live[at + 1], (nlive - at - 1) * sizeof(live[0]));
	nlive--;
	CHECK(m->core.head == NULL && m->core.tail == NULL && q.jobs == nlive);
	CHECK(m->core.jobs == jobs_of((uint32_t)(m - conn)));
	if (was.waited) {
		CHECK(back == NULL && job->state == DTV_V3D_QUEUE_ENDED);
		CHECK(job->status == DTV_V3D_QUEUE_CANCELLED);
		uncollected[nuncollected++] = job;
	} else {
		CHECK(back == job);
		free(job);
	}
	CHECK(q.stats.ended == stats.ended && m->nfailed == failed); /* a drop fails nothing */
}
#endif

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

		if (job.conn != c || job.core == running || job.core == early) {
			live[kept++] = job;
			early_dropped_conn += job.core == early;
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
#if defined(DTV_V3D_QUEUE_ROW)
	do_early(rnd(2) == 0);
#endif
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
	else if (what < 760 + busy / 8) {
#if defined(DTV_V3D_QUEUE_AGAIN)
		if (early == NULL && rnd(6) == 0)
			do_again();
		else
#endif
			do_complete();
	}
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
	running = early = NULL;
	early_busy = false;
	in_a_row = 0;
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
	CHECK(q.jobs == 0 && q.conns == NULL && q.running == NULL && early == NULL);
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
	running = early = NULL;
	early_busy = false;
	in_a_row = 0;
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
		live[nlive++] = (struct m_job){job, seq, now, 0, 0, false, false, false, true};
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
	CHECK(q.jobs == 0 && q.conns == NULL && q.running == NULL && early == NULL);
}

#if defined(DTV_V3D_QUEUE_ROW)
/* A GPU that always has the next job's bin is never idle, and a BO is given back only then:
 * with one freed, a job in nine starts after the end of the one before, and the BO goes.
 * With none, the bins go on. */
static void test_row_gives_back(bool with_bo)
{
	struct drm_v3d_submit_cl cl = {.bcl_start = 1u, .bcl_end = 2u};
	uint32_t run = 0, longest = 0;
	bool given = false;

	dtv_v3d_queue_init(&q);
	memset(conn, 0, sizeof(conn));
	memset(&stats, 0, sizeof(stats));
	nlive = nserved = nline = holds = nuncollected = in_a_row = 0;
	running = early = NULL;
	early_busy = false;
	dtv_v3d_queue_open(&q, &conn[0].core);
	dtv_v3d_queue_open(&q, &conn[1].core);
	if (with_bo) /* of a connection with no job: free to go at the first idle moment */
		CHECK(dtv_v3d_queue_free_bo(&conn[1].core, &conn[1].bo[0].core));
	for (uint32_t i = 0; i < 40u; i++) {
		struct dtv_v3d_queue_job *job = malloc(sizeof(*job));

		dtv_v3d_queue_job_init(job, false);
		dtv_v3d_queue_job_cl(job, &cl);
		CHECK(dtv_v3d_queue_submit(&q, &conn[0].core, job, i) != 0u);
	}
	CHECK(dtv_v3d_queue_early(&q) == NULL); /* nothing runs: nothing to be beside */
	for (uint32_t i = 0; i < 40u; i++) {
		struct dtv_v3d_queue_job *job = dtv_v3d_queue_pick(&q, 100u + i);
		struct dtv_v3d_queue_job *next = dtv_v3d_queue_take_early(&q);

		CHECK(job != NULL && next != job);
		CHECK(dtv_v3d_queue_early(&q) == NULL); /* one at a time */
		CHECK(dtv_v3d_queue_keep_early(&q) == (next != NULL));
		run = next != NULL ? run + 1u : 0u;
		longest = run > longest ? run : longest;
		CHECK(dtv_v3d_queue_complete(&q, 0, 100u + i) == job);
		free(job);
		if (dtv_v3d_queue_has_freed(&q)) {
			CHECK(next == NULL && !given);
			CHECK(dtv_v3d_queue_freed_bo(&q) == &conn[1].bo[0].core);
			given = true;
		}
	}
	CHECK(given == with_bo && longest == (with_bo ? 30u : 39u));
	for (uint32_t c = 0; c < 2u; c++) {
		CHECK(dtv_v3d_queue_cancel(&q, &conn[c].core) == NULL);
		dtv_v3d_queue_leave(&q, &conn[c].core);
	}
	memset(conn, 0, sizeof(conn));
}
#endif

#if defined(DTV_V3D_QUEUE_AGAIN)
/* A long job of A in three slices, with B's two jobs, A's next job and a job of C that names a
 * surface of A's queued behind: B's pass one each in turn between two slices, C's waits for the
 * last, and so does A's next; a present passes between two slices, and no job is picked while it
 * holds the queue; a BO A frees meanwhile waits for A's jobs. */
static void test_again_in_turn(void)
{
	static struct dtv_v3d_queue_job job[5];
	struct dtv_v3d_queue_bo bo;
	/* J, B1, J, B2, J, J, C's, A's next */
	static const uint32_t order[] = {0, 1, 0, 2, 0, 0, 4, 3};

	dtv_v3d_queue_init(&q);
	memset(conn, 0, sizeof(conn));
	memset(&stats, 0, sizeof(stats));
	nlive = nserved = nline = holds = nuncollected = 0;
	running = early = NULL;
	early_busy = false;
	in_a_row = 0;
	now = last_end = frees = 0;
	for (uint32_t c = 0; c < 3; c++) {
		dtv_v3d_queue_open(&q, &conn[c].core);
		conn[c].open = true;
	}
	/* J of A names a surface, and C's job the same one: it waits for J. */
	for (uint32_t i = 0; i < 5; i++) {
		dtv_v3d_queue_job_init(&job[i], false);
	}
	dtv_v3d_queue_job_key(&job[0], key_of(3));
	dtv_v3d_queue_job_key(&job[4], key_of(3));
	CHECK(dtv_v3d_queue_submit(&q, &conn[0].core, &job[0], now) != 0u); /* J */
	CHECK(dtv_v3d_queue_submit(&q, &conn[1].core, &job[1], now) != 0u); /* B1 */
	CHECK(dtv_v3d_queue_submit(&q, &conn[1].core, &job[2], now) != 0u); /* B2 */
	CHECK(dtv_v3d_queue_submit(&q, &conn[0].core, &job[3], now) != 0u); /* A's next */
	CHECK(dtv_v3d_queue_submit(&q, &conn[2].core, &job[4], now) != 0u); /* C's */
	/* A frees a BO while J runs: it has A's jobs to wait for, J included. */
	CHECK(dtv_v3d_queue_free_bo(&conn[0].core, &bo));

	for (uint32_t i = 0; i < 8; i++) {
		struct dtv_v3d_queue_job *ran = dtv_v3d_queue_pick(&q, now);

		CHECK(ran == &job[order[i]]);
		now += 10;
		if (ran == &job[0] && i < 5) {
			/* Between two slices: nothing of J ended, and what waits for it waits. */
			CHECK(!dtv_v3d_queue_job_ended(&q, job[0].seq));
			CHECK(!dtv_v3d_queue_key_ended(&q, key_of(3), UINT64_MAX));
			CHECK(dtv_v3d_queue_all_ended(&q, UINT64_MAX) == false);
			CHECK(!dtv_v3d_queue_has_freed(&q));
			dtv_v3d_queue_again(&q, now);
			CHECK(q.job[job[0].slot] == &job[0] && conn[0].core.head == &job[0]);
			CHECK(q.jobs == 5u - (i >= 1u) - (i >= 3u) && conn[0].core.jobs == 2);
			if (i == 2) {
				/* A present holds the queue between two slices: no job is picked,
				 * no BO given back, until it lets go. */
				dtv_v3d_queue_hold(&q);
				CHECK(dtv_v3d_queue_pick(&q, now) == NULL);
				CHECK(dtv_v3d_queue_has_freed(&q) == false);
				dtv_v3d_queue_let_go(&q);
			}
		} else {
			CHECK(dtv_v3d_queue_complete(&q, 0, now) == ran);
		}
	}
	CHECK(q.jobs == 0 && q.running == NULL && dtv_v3d_queue_all_ended(&q, UINT64_MAX));
	CHECK(dtv_v3d_queue_freed_bo(&q) == &bo);
	for (uint32_t c = 0; c < 3; c++) {
		CHECK(dtv_v3d_queue_cancel(&q, &conn[c].core) == NULL);
		dtv_v3d_queue_leave(&q, &conn[c].core);
	}
	memset(conn, 0, sizeof(conn));
}
#endif

int main(int argc, char **argv)
{
	uint64_t steps = argc > 1 ? strtoull(argv[1], NULL, 0) : 100000;

	for (int i = 2; i < argc; i++)
		run(strtoull(argv[i], NULL, 0), steps);
	test_place_due_drains();
#if defined(DTV_V3D_QUEUE_ROW)
	test_row_gives_back(false);
	test_row_gives_back(true);
	printf("overlap: %llu jobs early, %llu kept past an end, %llu of a closed connection\n",
	       (unsigned long long)early_taken, (unsigned long long)early_kept,
	       (unsigned long long)early_dropped_conn);
	if (steps >= 100000 && argc > 4)
		CHECK(early_taken > 1000 && early_kept > 1000 && early_dropped_conn > 10);
#else
	(void)early_taken, (void)early_kept, (void)early_dropped_conn;
#endif
#if defined(DTV_V3D_QUEUE_AGAIN)
	test_again_in_turn();
	printf("slices: %llu runs answered again, %llu dropped by a close\n",
	       (unsigned long long)again_taken, (unsigned long long)again_dropped);
	if (steps >= 100000 && argc > 4)
		CHECK(again_taken > 1000 && again_dropped > 0);
#endif
	printf("%lu checks, %lu failed\n", checks, failures);
	return failures != 0;
}
