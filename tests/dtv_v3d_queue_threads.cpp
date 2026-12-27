/*
 * The kernel's own queue file (iokit/Kernel/arm/DtvV3DQueue.cpp) with threads, on the host:
 * its lock, its sleeps and its worker over pthreads (dtv_v3d_queue_shim.h), a fake GPU, and
 * around it what DtvV3D.cpp does with it.  Built and run by tests/test_dtv_v3d_queue.py under
 * ThreadSanitizer, and under ASan and UBSan:
 * dtv_v3d_queue_threads ROUNDS SEED [STUCK] [quick=BITS] [overlap=1] [slice=1].
 *
 * Six clients submit jobs, in bursts that fill the queue, wait for them in every way, free the
 * BOs the GPU still uses, and are killed in the middle, then come back as new ones; one
 * presenter reads the surfaces.  Jobs fail as chance has it.  A BO is real memory, which the
 * fake GPU reads and writes without the names it was given: one given back too early is a use
 * after free or a race, that the sanitizers see.  A watchdog ends the test, failed, when
 * nothing has moved for STUCK seconds (20); given STUCK, nobody is killed, as a death also
 * wakes a thread whose wake-up was forgotten.  quick=BITS is the boot argument dtvgpu_quick
 * given to dtv_v3d_kq_start (absent: 0, today's behaviour).  Before all that, the shape
 * measured on the board runs in both settings (test_wake_shape).  Between the shape and the
 * random part, isolated tests (a) to (g) each wake one sleeper with nobody else moving, so
 * that a forgotten wake-up is seen by the watchdog or a CHECK and not masked by a killer.
 * With overlap=1 (the boot argument dtvgpu_overlap=1) the fake GPU is given the next job while
 * it runs one, reads its BOs as a bin does, and may be in it still when the first ends: job_lock
 * is then kept from one job to the next, as the driver keeps fJobLock.
 * With slice=1 (the boot argument dtvgpu_slice=N) a job of SLICE_US or more on the GPU is a
 * compute job the service cuts: it runs in SLICES slices, one run of the fake each, and answers
 * AGAIN between two, as DtvV3D::runCSD does; its slice count is the job's own (job->slice).  The
 * tests of it, one at a time, come before the others; then the random part cuts too.
 * The last line is "N checks, F failed".
 */

#include <atomic>
#include <sys/sysctl.h>
#include <unistd.h>

#include "DtvV3DQueue.h"
#include "dtv_v3d_queue_shim.h"

#if defined(DTV_V3D_QUEUE_ROW) && !defined(DTV_V3D_OVERLAP)
#define DTV_V3D_OVERLAP 1 /* the patches have the overlap */
#endif

#define CLIENTS 6
#define SURFACES 3
#define BOS 16
/* slice=1: a job this long on the GPU or more is cut in so many slices. */
#define SLICE_US     30u
#define SLICE_COUNT  3u
/* In how many slices the service cut a job: what the fake is told at the submission. */
#define JOB_SLICES(job) ((job)->args.cl.qts)

thread_local struct shim_self *shim_self;
struct IOLock *shim_lock;
struct shim_sleep *shim_sleeps;
uint64_t shim_wakeups;

static std::atomic<unsigned long> checks, failures, moves;
static std::atomic<bool> over, finished;
static std::atomic<uint64_t> jobs_ended; /* jobs whose run ended on the fake GPU */
static int stuck_s = 20;
static uint32_t g_quick; /* the quick setting of this run, for the isolated tests */
static bool g_slice;     /* slice=1 */

/* What the GPU ran, in order, for the tests of the slices: the client, the job, its slice (0
 * first) and what the run answered.  in_slices is the job between two of its slices. */
struct ran {
	struct client *c;
	uint64_t seq;
	uint32_t slice;
	int answer;
};
static pthread_mutex_t ran_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ran ran_log[256];
static uint32_t ran_n;
static std::atomic<uint32_t> cut_jobs, presents_between;
static std::atomic<bool> in_a_slice; /* the GPU is in one slice of a cut job */

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

/* DtvV3D's own two locks: fJobLock and fBoLock. */
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t bo_lock = PTHREAD_MUTEX_INITIALIZER;
static bool gpu_runs; /* under job_lock */

struct client;

/* A slot of the BO table, under bo_lock but for what the GPU does in mem. */
struct bo {
	struct dtv_v3d_queue_bo node; /* first */
	uint64_t *mem;
	uint64_t queue_seq;
	bool zombie;
};

struct client {
	struct dtv_v3d_kq_conn conn;
	struct shim_self self;
	struct bo bo[BOS];
	uint64_t failed; /* jobs of it that failed: the worker's, read once they have ended */
	uint64_t told;
	uint64_t ran; /* the last job the GPU ran for it */
	uint64_t rng;
	uint32_t force_surface; /* non-zero: every job names this surface (the key test) */
	struct dtv_v3d_kq_job *sliced; /* its job between two slices, under job_lock (slice=1) */
};

/* What a surface holds: written by the GPU, and read by the presenter, under job_lock. */
static uint64_t surface[SURFACES];
/* The last job queued that names it, under bo_lock. */
static uint64_t surface_queued[SURFACES];

/* What a job of the fake GPU does, kept in the fields of the real structure. */
#define JOB_SURFACE(job) ((job)->args.cl.qma) /* 0 is none */
#define JOB_STATUS(job) ((job)->args.cl.qms)
#define JOB_US(job) ((job)->args.cl.rcl_start)
#define JOB_WAITED(job) ((job)->args.cl.rcl_end) /* q.waited is the queue's, under its lock */

static uint32_t rnd(uint64_t *rng, uint32_t n)
{
	*rng ^= *rng << 13;
	*rng ^= *rng >> 7;
	*rng ^= *rng << 17;
	return (uint32_t)((*rng >> 11) % n);
}

/* ---- The GPU -------------------------------------------------------------------------------- */

#if defined(DTV_V3D_OVERLAP)
static bool g_overlap;                   /* overlap=1 */
static struct dtv_v3d_kq_job *early_job; /* the one binned beside the last: the worker's */
static bool bin_runs;                    /* the GPU is in its bin, under job_lock */
static bool lock_kept;                   /* job_lock, from the last job: the worker's */
static uint64_t gpu_rng = 88172645463325252ULL; /* the worker's */
static std::atomic<uint32_t> nudges;
static std::atomic<uint64_t> early_jobs, kept_jobs, held_jobs;

static void gpu_nudge(void *ctx)
{
	CHECK(ctx == &surface);
	nudges++;
}

/* What a bin reads: the BOs its client had at the submission. */
static void bin_reads(const struct dtv_v3d_kq_job *job)
{
	struct client *c = (struct client *)job->q.conn;

	for (uint32_t i = 0; i < job->count; i++)
		c->bo[job->handles[i]].mem[3] += job->q.seq;
}

/* DtvV3D::binBeside(), in the time of job. */
static void bin_beside(const struct dtv_v3d_kq_job *job)
{
	struct dtv_v3d_kq_conn *conn = nullptr;
	struct dtv_v3d_kq_job *next = early_job == nullptr ? dtv_v3d_kq_early(&conn) : nullptr;

	if (next == nullptr)
		return;
	CHECK(next != job && conn == (struct dtv_v3d_kq_conn *)next->q.conn && !next->csd);
	CHECK(next->args.cl.in_sync_bcl == 0u && next->args.cl.flags == 0u);
	CHECK(job->args.cl.flags == 0u);
	CHECK(JOB_SURFACE(next) == 0u || JOB_SURFACE(next) != JOB_SURFACE(job));
	early_job = next;
	bin_runs = true;
	early_jobs++;
	bin_reads(next);
}

/* The time of a job's render, with a look for the next at its start and at each nudge. */
static void render(const struct dtv_v3d_kq_job *job)
{
	uint32_t left = JOB_US(job), seen = nudges - 1u;

	do {
		const uint32_t slice = left < 500u ? left : 500u;

		if (g_overlap && nudges != seen) {
			seen = nudges;
			bin_beside(job);
		}
		if (slice != 0u)
			usleep(slice);
		left -= slice;
	} while (left != 0u);
}

/* DtvV3D::keepForNext(): true, and job_lock stays this thread's for the next job. */
static bool keep_for_next(void)
{
	const bool runs = early_job != nullptr && rnd(&gpu_rng, 2) == 0;

	if (early_job == nullptr)
		return false;
	bin_runs = runs;
	if (dtv_v3d_kq_beside(runs, 1000u, false)) {
		CHECK(runs);
		kept_jobs++;
		return true;
	}
	if (runs) {
		held_jobs++;
		bin_reads(early_job);
		bin_runs = false;
	}
	return false;
}
#endif

/* Each connection's cut job that is between two of its slices (several connections may have one
 * at once), how many, and a client whose jobs reset the GPU: under job_lock. */
#define JOB_BETWEEN(c) ((c)->sliced)
static uint32_t in_slices_n;
static struct client *resets;            /* a client whose jobs reset the GPU, under job_lock */
static std::atomic<uint32_t> resets_done;

/* One run of the GPU, noted for the tests of the slices. */
static void ran_add(struct client *c, uint64_t seq, uint32_t slice, int answer)
{
	pthread_mutex_lock(&ran_lock);
	if (ran_n < sizeof(ran_log) / sizeof(ran_log[0])) {
		ran_log[ran_n] = {c, seq, slice, answer};
	}
	ran_n++;
	pthread_mutex_unlock(&ran_lock);
}

static int gpu_run(void *ctx, struct dtv_v3d_kq_conn *conn, struct dtv_v3d_kq_job *job)
{
	struct client *c = (struct client *)conn;
	uint32_t s = JOB_SURFACE(job);
	int status = -(int)JOB_STATUS(job);
	/* A job the submission marked is a compute job the service cut (slice=1): JOB_SLICES is
	 * how many, and the job's own count says which one runs now.  One that fails does so in the
	 * slice its number says, the last one at most; a whole job in its only one. */
	const uint32_t slices = JOB_SLICES(job) != 0u ? JOB_SLICES(job) : 1u;
	const uint32_t slice = job->slice.count++;
	const uint32_t fails = status != 0 && (uint32_t)(-status) <= slices ? (uint32_t)(-status) :
	    status != 0 ? slices : 0u;
	const bool ends = slice + 1u == slices || slice + 1u == fails;
	int answer;

	CHECK(ctx == &surface);
	CHECK(slice < slices && fails <= slices);
#if defined(DTV_V3D_OVERLAP)
	if (!lock_kept)
		pthread_mutex_lock(&job_lock);
	if (early_job != nullptr) {
		/* A compute job lets no bin beside it: the one binned beside the job before runs
		 * first, whole. */
		CHECK(job == early_job && slices == 1u);
		bin_reads(early_job);
		early_job = nullptr;
		bin_runs = false;
	}
#else
	pthread_mutex_lock(&job_lock);
#endif
	moves++;
	if (slice == 0u) {
		CHECK(job->q.seq > c->ran); /* a job never begins again once it has ended */
		cut_jobs += slices != 1u;
	} else {
		CHECK(job == JOB_BETWEEN(c)); /* the slice after the one before, and no other */
	}
	resets_done += c == resets;
	gpu_runs = true;
	in_a_slice = slices != 1u;
	/* Every BO the client had when it submitted, named or not: a slice after the first still
	 * reaches them, so none may have been given back between two. */
	for (uint32_t i = 0; i < job->count; i++) {
		CHECK(c->bo[job->handles[i]].mem != nullptr);
		c->bo[job->handles[i]].mem[0] += job->q.seq;
	}
#if defined(DTV_V3D_OVERLAP)
	if (slices == 1u) {
		render(job);
	} else if (JOB_US(job) != 0u) {
		usleep(JOB_US(job) / slices);
	}
#else
	if (JOB_US(job) != 0u) {
		usleep(slices == 1u ? JOB_US(job) : JOB_US(job) / slices);
	}
#endif
	CHECK(slice + 1u <= slices);
	for (uint32_t i = 0; i < job->count; i++)
		c->bo[job->handles[i]].mem[1] += 1;
	if (status != 0 && ends && !JOB_WAITED(job))
		c->failed++;
	if (s != 0 && ends) {
		CHECK(surface[s - 1] < job->q.seq);
		surface[s - 1] = job->q.seq;
	}
	if (ends) {
		/* Its last slice, or the one that failed: the job ends here, once. */
		jobs_ended++;
		c->ran = job->q.seq;
		if (JOB_BETWEEN(c) == job) {
			c->sliced = nullptr;
			in_slices_n--;
		}
		answer = status;
	} else {
		CHECK(JOB_BETWEEN(c) == nullptr || JOB_BETWEEN(c) == job);
		in_slices_n += JOB_BETWEEN(c) != job;
		c->sliced = job;
		answer = DTV_V3D_QUEUE_AGAIN;
	}
	ran_add(c, job->q.seq, slice, answer);
	gpu_runs = false;
	in_a_slice = false;
#if defined(DTV_V3D_OVERLAP)
	lock_kept = slices == 1u && keep_for_next();
	if (lock_kept)
		return answer;
#endif
	pthread_mutex_unlock(&job_lock);
	return answer;
}

/* A connection closed with a job between two slices: the job is dropped and never runs again. */
static void forgot_slices(struct client *c)
{
	pthread_mutex_lock(&job_lock);
	if (JOB_BETWEEN(c) != nullptr) {
		c->sliced = nullptr;
		in_slices_n--;
	}
	pthread_mutex_unlock(&job_lock);
}

static void bo_empty(struct bo *bo)
{
	memset(bo->mem, 0xdb, 64);
	free(bo->mem);
	bo->mem = nullptr;
	bo->queue_seq = 0;
	bo->zombie = false;
}

/* A BO freed while the worker gives back others, after the last look of the reap. */
static struct client *late;
static std::atomic<bool> late_freed;

static void bo_free(struct client *c, struct bo *bo);

static void gpu_reap(void *ctx __unused)
{
	struct dtv_v3d_queue_bo *bo;

	pthread_mutex_lock(&job_lock);
	CHECK(!gpu_runs);
#if defined(DTV_V3D_OVERLAP)
	CHECK(!bin_runs);
#endif
	do {
		pthread_mutex_lock(&bo_lock);
		bo = dtv_v3d_kq_freed_bo();
		if (bo != nullptr) {
			CHECK(((struct bo *)bo)->zombie);
			bo_empty((struct bo *)bo);
		}
		pthread_mutex_unlock(&bo_lock);
	} while (bo != nullptr);
	pthread_mutex_unlock(&job_lock);
	if (late != nullptr) {
		bo_free(late, &late->bo[1]);
		late = nullptr;
		late_freed = true;
	}
}

static void gpu_stamp(const struct dtv_v3d_kq_job *job, uint64_t seq)
{
	struct client *c = (struct client *)job->q.conn;

	for (uint32_t i = 0; i < job->count; i++)
		c->bo[job->handles[i]].queue_seq = seq;
	if (JOB_SURFACE(job) != 0)
		surface_queued[JOB_SURFACE(job) - 1] = seq;
}

#if defined(DTV_V3D_OVERLAP)
static const struct dtv_v3d_kq_ops gpu_ops = {gpu_run, gpu_reap, gpu_stamp, gpu_nudge};
#else
static const struct dtv_v3d_kq_ops gpu_ops = {gpu_run, gpu_reap, gpu_stamp};
#endif

/* ---- What DtvV3D.cpp does -------------------------------------------------------------------- */

static bool send(struct client *c, bool waited, uint32_t us, uint32_t surface, uint32_t fail,
    uint32_t sync, bool clean, uint32_t slices, uint64_t *seq, int *status);

/* The submission: false when the client is dead.  *status is the job's when it is waited. */
static bool submit(struct client *c, bool waited, uint32_t us, uint64_t *seq, int *status)
{
	return send(c, waited, us, c->force_surface != 0u ? c->force_surface :
		    rnd(&c->rng, 3) == 0 ? rnd(&c->rng, SURFACES) + 1 : 0,
		    rnd(&c->rng, 12) == 0 ? rnd(&c->rng, 6) + 1 : 0,
		    rnd(&c->rng, 6) == 0 ? 3u : 0u, rnd(&c->rng, 8) == 0,
		    g_slice && us >= SLICE_US ? SLICE_COUNT : 1u, seq, status);
}

/* A job of c as asked: waited or not, us on the GPU, its surface (0: none), the slice that
 * fails when it is cut, or 1 when whole (0: none), something for its bin to wait for, a clean at
 * its end, and in how many slices it runs (1: whole). */
static bool send(struct client *c, bool waited, uint32_t us, uint32_t surface, uint32_t fail,
    uint32_t sync, bool clean, uint32_t slices, uint64_t *seq, int *status)
{
	struct dtv_v3d_kq_job *job = dtv_v3d_kq_job_alloc();
	bool waiting = false;
	IOReturn ret;

	JOB_SURFACE(job) = surface;
	JOB_STATUS(job) = fail;
	JOB_US(job) = us;
	JOB_WAITED(job) = waited;
	JOB_SLICES(job) = slices;
	/* A cut job is a compute job: no bin list of its own, so none is binned beside a render. */
	job->csd = slices != 1u;
	/* A bin list. */
	job->args.cl.bcl_end = 1u;
	job->args.cl.in_sync_bcl = sync;
	job->args.cl.flags = clean ? (uint32_t)DRM_V3D_SUBMIT_CL_FLUSH_CACHE : 0u;
	job->handles = (uint32_t *)malloc(BOS * sizeof(uint32_t));
	for (;;) {
		pthread_mutex_lock(&bo_lock);
		dtv_v3d_queue_job_init(&job->q, waited);
		dtv_v3d_queue_job_key(&job->q, surface);
		job->count = 0;
		for (uint32_t i = 0; i < BOS; i++) {
			if (c->bo[i].mem != nullptr && !c->bo[i].zombie)
				job->handles[job->count++] = i;
		}
		ret = dtv_v3d_kq_submit(&c->conn, job, &waiting, seq);
		pthread_mutex_unlock(&bo_lock);
		if (ret != kIOReturnBusy)
			break;
		CHECK(waiting);
		ret = dtv_v3d_kq_place(&c->conn, &waiting);
		if (ret != kIOReturnSuccess)
			break;
	}
	CHECK(!waiting);
	if (ret != kIOReturnSuccess) {
		CHECK(ret == kIOReturnAborted);
		dtv_v3d_kq_job_free(job);
		return false;
	}
	moves++;
	if (!waited)
		return true;
	ret = dtv_v3d_kq_finish(job, status);
	CHECK(ret == kIOReturnSuccess || ret == kIOReturnAborted);
	return ret == kIOReturnSuccess;
}

static void bo_free(struct client *c, struct bo *bo)
{
	pthread_mutex_lock(&bo_lock);
	if (bo->mem != nullptr && !bo->zombie) {
		bo->zombie = dtv_v3d_kq_free_bo(&c->conn, &bo->node);
		CHECK(bo->zombie);
	}
	pthread_mutex_unlock(&bo_lock);
}

static void bo_create(struct client *c, struct bo *bo)
{
	uint64_t *mem = (uint64_t *)calloc(8, sizeof(uint64_t));

	pthread_mutex_lock(&bo_lock);
	if (bo->mem == nullptr) {
		bo->mem = mem;
		mem = nullptr;
	}
	pthread_mutex_unlock(&bo_lock);
	free(mem);
	(void)c;
}

/* Every job of the client has ended: a failure not told yet is told once, and only then. */
static void check_error(struct client *c)
{
	int error = dtv_v3d_kq_take_error(&c->conn);
	uint64_t failed;

	pthread_mutex_lock(&job_lock);
	failed = c->failed;
	pthread_mutex_unlock(&job_lock);
	CHECK((error != 0) == (failed != c->told));
	CHECK(dtv_v3d_kq_take_error(&c->conn) == 0);
	c->told = failed;
}

/* ---- The clients ----------------------------------------------------------------------------- */

static bool client_step(struct client *c)
{
	struct bo *bo = &c->bo[rnd(&c->rng, BOS)];
	uint64_t seq = 0, last;
	uint32_t n;
	int status = 0;
	IOReturn ret;

	switch (rnd(&c->rng, 8)) {
	case 0: /* a burst: past its own bound now and then */
		n = rnd(&c->rng, 3) == 0 ? 90 : 20;
		for (uint32_t i = 0; i < n; i++) {
			if (!submit(c, false, rnd(&c->rng, 4) == 0 ? 30 : 0, &seq, nullptr))
				return false;
		}
		return true;
	case 1: /* the synchronous selectors */
		if (!submit(c, true, 20, &seq, &status))
			return false;
		CHECK(dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_JOB, seq, 0) == kIOReturnSuccess);
		CHECK(status <= 0);
		return true;
	case 2: /* WAIT_SEQ, for ever */
		if (!submit(c, false, 0, &seq, nullptr))
			return false;
		ret = dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_CONN, seq, UINT64_MAX);
		CHECK(ret == kIOReturnSuccess || ret == kIOReturnAborted);
		if (ret != kIOReturnSuccess)
			return false;
		check_error(c);
		return true;
	case 3: /* a poll, and a wait that may be too short */
		ret = dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_CONN, UINT64_MAX, 0);
		CHECK(ret == kIOReturnSuccess || ret == kIOReturnTimeout);
		ret = dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_CONN, UINT64_MAX,
				      rnd(&c->rng, 200) * 1000ULL);
		return ret != kIOReturnAborted;
	case 4: /* WAIT_BO, then the processor writes in it */
		pthread_mutex_lock(&bo_lock);
		last = bo->mem != nullptr && !bo->zombie ? bo->queue_seq : 0;
		pthread_mutex_unlock(&bo_lock);
		if (last == 0)
			return true;
		ret = dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_JOB, last, UINT64_MAX);
		CHECK(ret == kIOReturnSuccess || ret == kIOReturnAborted);
		if (ret != kIOReturnSuccess)
			return false;
		bo->mem[2]++;
		bo->mem[0] = 0;
		return true;
	case 5:
		bo_free(c, bo);
		if (rnd(&c->rng, 4) != 0)
			return true;
		/* A creation refused waits for what the client has freed. */
		ret = dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_FREED, 0, UINT64_MAX);
		CHECK(ret == kIOReturnSuccess || ret == kIOReturnAborted);
		if (ret != kIOReturnSuccess)
			return false;
		pthread_mutex_lock(&bo_lock);
		CHECK(bo->mem == nullptr);
		pthread_mutex_unlock(&bo_lock);
		return true;
	default:
		bo_create(c, bo);
		return true;
	}
}

static struct client clients[CLIENTS];
static pthread_mutex_t client_lock[CLIENTS]; /* the killer's hold on a client that lives */
static bool client_lives[CLIENTS];
static uint32_t rounds;

static void *client_main(void *arg)
{
	uint32_t me = (uint32_t)(uintptr_t)arg;
	struct client *c = &clients[me];
	uint64_t rng = c->rng;

	for (uint32_t life = 0, done = 0; done < rounds; life++) {
		memset(c, 0, sizeof(*c));
		c->rng = rng + life * 77777;
		shim_self = &c->self;
		dtv_v3d_kq_open(&c->conn, nullptr);
		pthread_mutex_lock(&client_lock[me]);
		client_lives[me] = true;
		pthread_mutex_unlock(&client_lock[me]);

		bool alive = true;
		while (alive && done < rounds) {
			alive = client_step(c);
			done++;
			moves++;
		}
		pthread_mutex_lock(&client_lock[me]);
		client_lives[me] = false;
		pthread_mutex_unlock(&client_lock[me]);
		if (alive &&
		    dtv_v3d_kq_wait(&c->conn, DTV_V3D_KQ_CONN, UINT64_MAX, UINT64_MAX) == 0)
			check_error(c);

		/* clientClose(), and free()'s second time */
		dtv_v3d_kq_close(&c->conn);
		forgot_slices(c);
		pthread_mutex_lock(&bo_lock);
		for (uint32_t i = 0; i < BOS; i++) {
			if (c->bo[i].mem != nullptr)
				bo_empty(&c->bo[i]);
		}
		pthread_mutex_unlock(&bo_lock);
		CHECK(c->conn.q.head == nullptr && c->conn.q.waiters == 0);
		dtv_v3d_kq_close(&c->conn);
		dtv_v3d_kq_leave(&c->conn);
		rng = c->rng;
	}
	return nullptr;
}

/* ---- The presenter, the killer and the watchdog ------------------------------------------------
 */

static void *presenter_main(void *arg)
{
	uint64_t rng = (uint64_t)(uintptr_t)arg, before;
	uint32_t presents = 0;

	while (!over) {
		uint32_t s = rnd(&rng, SURFACES);
		bool known = rnd(&rng, 4) != 0;

		pthread_mutex_lock(&bo_lock);
		before = surface_queued[s];
		pthread_mutex_unlock(&bo_lock);
		CHECK(dtv_v3d_kq_wait(nullptr, known ? DTV_V3D_KQ_KEY : DTV_V3D_KQ_ALL, s + 1,
				      UINT64_MAX) == kIOReturnSuccess);
		dtv_v3d_kq_hold();
		pthread_mutex_lock(&job_lock);
#if defined(DTV_V3D_OVERLAP)
		CHECK(!bin_runs);
#endif
		presents_between += in_slices_n != 0u;
		/* A job dropped with its client did not draw: the surface is then an older one's.
		 */
		CHECK(surface[s] >= before ||
		      dtv_v3d_kq_wait(nullptr, DTV_V3D_KQ_JOB, before, 0) == kIOReturnSuccess);
		pthread_mutex_unlock(&job_lock);
		dtv_v3d_kq_let_go();
		presents++;
		usleep(300);
	}
	CHECK(presents > 10);
	return nullptr;
}

static void *killer_main(void *arg)
{
	uint64_t rng = (uint64_t)(uintptr_t)arg;

	while (!over) {
		uint32_t who = rnd(&rng, CLIENTS);

		usleep(2000 + rnd(&rng, 4000));
		pthread_mutex_lock(&client_lock[who]);
		if (client_lives[who])
			shim_kill(&clients[who].self);
		pthread_mutex_unlock(&client_lock[who]);
	}
	return nullptr;
}

static void *watchdog_main(void *arg __unused)
{
	unsigned long last = 0;
	int still = 0;

	while (!finished) {
		usleep(100000);
		still = moves == last ? still + 1 : 0;
		last = moves;
		if (still == stuck_s * 10) {
			printf("FAIL: nothing has moved for %d s: a thread sleeps for ever\n",
			       stuck_s);
			printf("%lu checks, %lu failed\n", checks.load(), failures + 1);
			fflush(stdout);
			_exit(2);
		}
	}
	return nullptr;
}

/* ---- One at a time -------------------------------------------------------------------------- */

static void test_freed_during_reap(void)
{
	static struct client c;

	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	bo_create(&c, &c.bo[0]);
	bo_create(&c, &c.bo[1]);
	/* The service spins a while after a job, and sees the freed BO then: let it sleep. */
	usleep(20000);
	late = &c;
	bo_free(&c, &c.bo[0]);
	while (!late_freed)
		usleep(1000);
	CHECK(dtv_v3d_kq_wait(&c.conn, DTV_V3D_KQ_FREED, 0, 1000000000) == kIOReturnSuccess);
	dtv_v3d_kq_close(&c.conn);
	if (c.bo[1].mem != nullptr)
		bo_empty(&c.bo[1]);
	dtv_v3d_kq_leave(&c.conn);
}

struct waiter {
	struct client *c; /* NULL: wait with no connection, as a present does */
	enum dtv_v3d_kq_what what;
	uint64_t which;
	IOReturn answer;
	struct shim_self self{}; /* this thread's own, so the shim counts its wake-ups */
	uint64_t ends = 0;       /* jobs ended when the wait returned */
};

static void *waiter_main(void *arg)
{
	struct waiter *w = (struct waiter *)arg;

	shim_self = &w->self;
	w->answer = dtv_v3d_kq_wait(w->c != nullptr ? &w->c->conn : nullptr, w->what, w->which,
	    UINT64_MAX);
	w->ends = jobs_ended.load();
	moves++;
	return nullptr;
}

/* WAIT_BO for the second job when the connection closes: the first one runs still. */
static void test_wait_on_close(void)
{
	static struct client c;
	struct waiter w = {&c, DTV_V3D_KQ_JOB, 0, -1};
	pthread_t thread;

	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(submit(&c, false, 300000, &w.which, nullptr));
	CHECK(submit(&c, false, 0, &w.which, nullptr));
	pthread_create(&thread, nullptr, waiter_main, &w);
	usleep(100000);
	dtv_v3d_kq_close(&c.conn);
	pthread_join(thread, nullptr);
	CHECK(w.answer == kIOReturnAborted);
	dtv_v3d_kq_leave(&c.conn);
}

/* A waiter for a surface key is woken when the jobs naming it have ended: with
 * dtvgpu_quick=1 bit 2, at the job's end, by the worker, and by no wake-up meant for
 * everybody (there is none here: nobody else moves). */
static void test_key_wakeup(void)
{
	static struct client c;
	struct waiter w = {&c, DTV_V3D_KQ_KEY, 1u, -1};
	uint64_t seq = 0;
	pthread_t thread;

	memset(&c, 0, sizeof(c));
	c.rng = 1;
	c.force_surface = 1u; /* the job names the surface 1, so the key 1 */
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(submit(&c, false, 200000, &seq, nullptr));
	pthread_create(&thread, nullptr, waiter_main, &w);
	usleep(100000); /* let the waiter sleep while the job runs on the GPU */
	pthread_join(thread, nullptr); /* the job's end must wake it */
	CHECK(w.answer == kIOReturnSuccess);
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* ---- The slices, one at a time (slice=1) -----------------------------------------------------
 * With nobody else about.  A job of SLICE_US runs in three slices of ten microseconds, one of
 * 90 ms in three of thirty.  What the GPU ran is in the log (ran_at), and a job of a client is
 * asked for as it is (send). */
static void open_client(struct client *c, uint64_t seed)
{
	memset(c, 0, sizeof(*c));
	c->rng = seed;
	dtv_v3d_kq_open(&c->conn, nullptr);
}

static void close_client(struct client *c)
{
	dtv_v3d_kq_close(&c->conn);
	forgot_slices(c);
	dtv_v3d_kq_leave(&c->conn);
}

static void ran_reset(void)
{
	pthread_mutex_lock(&ran_lock);
	ran_n = 0;
	pthread_mutex_unlock(&ran_lock);
}

static uint32_t ran_count(void)
{
	pthread_mutex_lock(&ran_lock);
	const uint32_t n = ran_n;

	pthread_mutex_unlock(&ran_lock);
	return n;
}

static struct ran ran_at(uint32_t i)
{
	struct ran r = {};

	pthread_mutex_lock(&ran_lock);
	if (i < ran_n && i < sizeof(ran_log) / sizeof(ran_log[0])) {
		r = ran_log[i];
	}
	pthread_mutex_unlock(&ran_lock);
	return r;
}

/* The run number of the log is who's, its slice number and its answer.  (The parameters are not
 * named as the members: a parameter replaces every token of its name.) */
#define RAN_IS(r, who, piece, said) \
	(ran_at(r).c == (who) && ran_at(r).slice == (piece) && ran_at(r).answer == (said))

/* Whether n runs were noted within two seconds. */
static bool ran_reached(uint32_t n)
{
	for (uint32_t i = 0; i < 20000u && ran_count() < n; i++) {
		usleep(100);
	}
	return ran_count() >= n;
}

/* Until the GPU is in a slice of a cut job, within two seconds. */
static bool in_slice(void)
{
	for (uint32_t i = 0; i < 20000u && !in_a_slice.load(); i++) {
		usleep(100);
	}
	return in_a_slice.load();
}

static void wait_all(void)
{
	CHECK(dtv_v3d_kq_wait(nullptr, DTV_V3D_KQ_ALL, 0, UINT64_MAX) == kIOReturnSuccess);
}

/* (h) A long job of A, with B's two jobs and D's one queued behind it: they pass one each in turn
 * between two slices of it, and it is every other run of the GPU. */
static void test_slices_in_turn(void)
{
	static struct client a, b, d;

	uint64_t other = 0; /* the number of a job the test does not keep */
	uint64_t ja = 0;

	open_client(&a, 11);
	open_client(&b, 22);
	open_client(&d, 33);
	dtv_v3d_kq_hold(); /* nothing runs until the four are in */
	CHECK(send(&a, false, SLICE_US, 0, 0, 0, false, SLICE_COUNT, &ja, nullptr));
	CHECK(send(&b, false, 0, 0, 0, 0, false, 1u, &other, nullptr));
	CHECK(send(&d, false, 0, 0, 0, 0, false, 1u, &other, nullptr));
	CHECK(send(&b, false, 0, 0, 0, 0, false, 1u, &other, nullptr));
	ran_reset();
	dtv_v3d_kq_let_go();
	wait_all();
	CHECK(ran_count() == 6);
	CHECK(RAN_IS(0, &a, 0, DTV_V3D_QUEUE_AGAIN) && RAN_IS(1, &b, 0, 0) && RAN_IS(2, &d, 0, 0));
	CHECK(RAN_IS(3, &a, 1, DTV_V3D_QUEUE_AGAIN) && RAN_IS(4, &b, 0, 0) && RAN_IS(5, &a, 2, 0));
	CHECK(ran_at(0).seq == ja && ran_at(3).seq == ja && ran_at(5).seq == ja);
	close_client(&a);
	close_client(&b);
	close_client(&d);
}

/* (i) The next job of A, and a job of B that names the surface the long job draws, wait for its
 * last slice: nothing runs between two. */
static void test_slices_wait(void)
{
	static struct client a, b;

	uint64_t other = 0; /* the number of a job the test does not keep */
	uint64_t ja = 0;

	open_client(&a, 11);
	open_client(&b, 22);
	dtv_v3d_kq_hold();
	CHECK(send(&a, false, SLICE_US, 1, 0, 0, false, SLICE_COUNT, &ja, nullptr));
	CHECK(send(&a, false, 0, 0, 0, 0, false, 1u, &other, nullptr));
	CHECK(send(&b, false, 0, 1, 0, 0, false, 1u, &other, nullptr));
	ran_reset();
	dtv_v3d_kq_let_go();
	wait_all();
	CHECK(ran_count() == 5);
	CHECK(RAN_IS(0, &a, 0, DTV_V3D_QUEUE_AGAIN) && RAN_IS(1, &a, 1, DTV_V3D_QUEUE_AGAIN) &&
	      RAN_IS(2, &a, 2, 0));
	CHECK(RAN_IS(3, &b, 0, 0) && RAN_IS(4, &a, 0, 0));
	close_client(&a);
	close_client(&b);
}

/* (j) A present holds the queue from the first slice of a long job on: no slice runs under it,
 * and the job goes on with its second once it lets go.  A wait for the surface the job draws
 * does not end before its last slice. */
static void test_present_between_slices(void)
{
	static struct client a;

	uint64_t other = 0; /* the number of a job the test does not keep */
	const uint64_t base = jobs_ended.load();

	open_client(&a, 11);
	ran_reset();
	CHECK(send(&a, false, 90000, 1, 0, 0, false, SLICE_COUNT, &other, nullptr));
	CHECK(in_slice());
	CHECK(dtv_v3d_kq_wait(nullptr, DTV_V3D_KQ_KEY, 1, 0) == kIOReturnTimeout);
	dtv_v3d_kq_hold();
	/* The slice ends: the job is between two, and the present has the GPU. */
	CHECK(ran_reached(1));
	usleep(50000);
	CHECK(ran_count() == 1 && jobs_ended == base);
	dtv_v3d_kq_let_go();
	wait_all();
	CHECK(ran_count() == 3 && RAN_IS(1, &a, 1, DTV_V3D_QUEUE_AGAIN) && RAN_IS(2, &a, 2, 0));
	CHECK(jobs_ended == base + 1);
	CHECK(dtv_v3d_kq_wait(nullptr, DTV_V3D_KQ_KEY, 1, 0) == kIOReturnSuccess);
	close_client(&a);
}

struct slice_submitter {
	struct client *c;
	bool ok;
	int status;
};

static void *slice_submitter_main(void *arg)
{
	struct slice_submitter *s = (struct slice_submitter *)arg;
	uint64_t seq = 0;

	shim_self = &s->c->self;
	s->ok = send(s->c, true, 90000, 0, 0, 0, false, SLICE_COUNT, &seq, &s->status);
	moves++;
	return nullptr;
}

static bool in_a_virtual_machine(void)
{
	int present = 0;
	size_t size = sizeof(present);

	return sysctlbyname("kern.hv_vmm_present", &present, &size, nullptr, 0) == 0 && present != 0;
}

/* (k) A closes between two slices, a present holding the queue meanwhile: the job is dropped as
 * a queued one is, and no slice more runs.  A closes while a slice runs: that slice ends, the
 * job is dropped, and its submitter, who waits for it, has CANCELLED. */
static void test_close_between_slices(void)
{
	static struct client a;

	uint64_t other = 0; /* the number of a job the test does not keep */
	struct slice_submitter s;
	pthread_t thread;
	uint64_t t0, elapsed;

	open_client(&a, 11);
	ran_reset();
	const uint64_t base = jobs_ended.load();
	CHECK(send(&a, false, 90000, 0, 0, 0, false, SLICE_COUNT, &other, nullptr));
	CHECK(in_slice());
	dtv_v3d_kq_hold();
	CHECK(ran_reached(1));
	dtv_v3d_kq_close(&a.conn);
	CHECK(ran_count() == 1 && jobs_ended == base && a.conn.q.head == nullptr);
	dtv_v3d_kq_let_go();
	usleep(50000);
	CHECK(ran_count() == 1 && jobs_ended == base);
	dtv_v3d_kq_leave(&a.conn);

	ran_reset();
	open_client(&a, 12);
	s = {&a, false, -1};
	pthread_create(&thread, nullptr, slice_submitter_main, &s);
	CHECK(in_slice());
	t0 = mach_absolute_time();
	dtv_v3d_kq_close(&a.conn); /* the slice is 30 ms: it waits for it, not for the job */
	elapsed = mach_absolute_time() - t0;
	if (!in_a_virtual_machine()) { /* there a thread may sleep longer than the whole job */
		CHECK(elapsed < 60000000ULL);
	}
	pthread_join(thread, nullptr);
	CHECK(s.ok && s.status == DTV_V3D_QUEUE_CANCELLED);
	usleep(50000);
	CHECK(ran_count() == 1 && jobs_ended == base);
	dtv_v3d_kq_leave(&a.conn);
}

/* (l) A job that fails in its third slice ends there, once: the failure is told once, and the next
 * job of its connection runs.  One that fails in its second ends there. */
static void test_slice_fails(void)
{
	static struct client a;

	uint64_t other = 0; /* the number of a job the test does not keep */
	const uint64_t base = jobs_ended.load();

	open_client(&a, 11);
	ran_reset();
	CHECK(send(&a, false, SLICE_US, 0, 3, 0, false, SLICE_COUNT, &other, nullptr));
	wait_all();
	CHECK(ran_count() == 3 && RAN_IS(0, &a, 0, DTV_V3D_QUEUE_AGAIN) &&
	      RAN_IS(1, &a, 1, DTV_V3D_QUEUE_AGAIN) && RAN_IS(2, &a, 2, -3));
	CHECK(jobs_ended == base + 1);
	CHECK(send(&a, false, 0, 0, 0, 0, false, 1u, &other, nullptr));
	wait_all();
	CHECK(ran_count() == 4 && RAN_IS(3, &a, 0, 0) && jobs_ended == base + 2);
	check_error(&a);
	ran_reset();
	CHECK(send(&a, false, SLICE_US, 0, 2, 0, false, SLICE_COUNT, &other, nullptr));
	wait_all();
	CHECK(ran_count() == 2 && RAN_IS(0, &a, 0, DTV_V3D_QUEUE_AGAIN) && RAN_IS(1, &a, 1, -2));
	CHECK(send(&a, false, SLICE_US, 0, 6, 0, false, SLICE_COUNT, &other, nullptr));
	wait_all();
	CHECK(ran_count() == 5 && RAN_IS(2, &a, 0, DTV_V3D_QUEUE_AGAIN) && RAN_IS(4, &a, 2, -6));
	CHECK(jobs_ended == base + 4);
	close_client(&a);
}

/* (m) Another job's reset of the GPU between two slices of a long one: the long one goes on with
 * its next slice, then its last, not the first again, and each slice reaches its BOs. */
static void test_reset_between_slices(void)
{
	static struct client a, b;

	uint64_t other = 0; /* the number of a job the test does not keep */
	open_client(&a, 11);
	open_client(&b, 22);
	bo_create(&a, &a.bo[0]);
	bo_create(&a, &a.bo[5]);
	dtv_v3d_kq_hold();
	resets = &b;
	CHECK(send(&a, false, SLICE_US, 0, 0, 0, false, SLICE_COUNT, &other, nullptr));
	CHECK(send(&b, false, 0, 0, 0, 0, false, 1u, &other, nullptr));
	ran_reset();
	dtv_v3d_kq_let_go();
	wait_all();
	resets = nullptr;
	CHECK(ran_count() == 4);
	CHECK(RAN_IS(0, &a, 0, DTV_V3D_QUEUE_AGAIN) && RAN_IS(1, &b, 0, 0) &&
	      RAN_IS(2, &a, 1, DTV_V3D_QUEUE_AGAIN) && RAN_IS(3, &a, 2, 0));
	CHECK(ran_at(0).seq == ran_at(3).seq && resets_done == 1u);
	pthread_mutex_lock(&bo_lock);
	CHECK(a.bo[0].mem != nullptr && a.bo[0].mem[0] == 3u * ran_at(0).seq && a.bo[0].mem[1] == 3u);
	pthread_mutex_unlock(&bo_lock);
	close_client(&a);
	close_client(&b);
}

static void test_the_slices(void)
{
	test_slices_in_turn();
	test_slices_wait();
	test_present_between_slices();
	test_close_between_slices();
	test_slice_fails();
	test_reset_between_slices();
}


/* ---- The isolated wake-up tests, (a) to (g) ---------------------------------------------------
 * Each runs before the random part, with nobody else moving (no killer, no other client),
 * and with the running job long enough (at least 20 ms) for the waiter to be asleep.  Each
 * fails by the watchdog or a CHECK, not by hanging the suite: a forgotten wake-up leaves a
 * thread asleep, and the watchdog ends the run.  asleep() waits until the waiter is really
 * asleep, so no test depends on how fast a thread starts. */

/* Whether the thread of `self` is asleep on the queue's lock, within `ms` milliseconds;
 * self->sleep is read under that lock, as the shim writes it. */
static bool asleep(struct shim_self *self, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10u; i++) {
		bool yes;

		pthread_mutex_lock(&shim_lock->mutex);
		yes = self->sleep != nullptr;
		pthread_mutex_unlock(&shim_lock->mutex);
		if (yes)
			return true;
		usleep(100);
	}
	return false;
}

/* A thread that submits as DtvV3D.cpp does: submit, and on Busy sleep in place() and try
 * again.  `ret` is the last answer, `ends` the jobs ended when place() returned, `waiting`
 * theirs across calls (false at first). */
struct submitter {
	struct client *c;
	struct shim_self self;
	IOReturn ret;
	uint64_t ends;
	bool waiting;
};

static IOReturn submit_one(struct submitter *s, uint32_t us, uint64_t *seq_out)
{
	struct dtv_v3d_kq_job *job = dtv_v3d_kq_job_alloc();
	uint64_t seq = 0;
	IOReturn ret;

	JOB_SURFACE(job) = 0;
	JOB_STATUS(job) = 0;
	JOB_US(job) = us;
	JOB_WAITED(job) = 0;
	job->handles = nullptr;
	job->count = 0;
	for (;;) {
		pthread_mutex_lock(&bo_lock);
		dtv_v3d_queue_job_init(&job->q, false);
		ret = dtv_v3d_kq_submit(&s->c->conn, job, &s->waiting, &seq);
		pthread_mutex_unlock(&bo_lock);
		if (ret != kIOReturnBusy)
			break;
		ret = dtv_v3d_kq_place(&s->c->conn, &s->waiting);
		s->ends = jobs_ended.load();
		if (ret != kIOReturnSuccess)
			break;
	}
	if (ret != kIOReturnSuccess)
		dtv_v3d_kq_job_free(job);
	if (seq_out != nullptr)
		*seq_out = seq;
	s->ret = ret;
	return ret;
}

/* One submission attempt that never sleeps in place(): kIOReturnBusy when there is no
 * place, so the caller can take every place as it comes without ever sleeping. */
static IOReturn submit_try(struct submitter *s, uint32_t us)
{
	struct dtv_v3d_kq_job *job = dtv_v3d_kq_job_alloc();
	uint64_t seq = 0;
	IOReturn ret;

	JOB_SURFACE(job) = 0;
	JOB_STATUS(job) = 0;
	JOB_US(job) = us;
	JOB_WAITED(job) = 0;
	job->handles = nullptr;
	job->count = 0;
	pthread_mutex_lock(&bo_lock);
	dtv_v3d_queue_job_init(&job->q, false);
	ret = dtv_v3d_kq_submit(&s->c->conn, job, &s->waiting, &seq);
	pthread_mutex_unlock(&bo_lock);
	if (ret != kIOReturnSuccess)
		dtv_v3d_kq_job_free(job);
	s->ret = ret;
	return ret;
}

/* One job of an isolated test: no surface, no BO, no failure, `us` on the fake GPU. */
static bool plain_submit(struct client *c, uint32_t us, uint64_t *seq)
{
	struct submitter s;

	memset(&s, 0, sizeof(s));
	s.c = c;
	if (submit_one(&s, us, seq) == kIOReturnSuccess) {
		moves++;
		return true;
	}
	CHECK(s.ret == kIOReturnAborted);
	return false;
}

static void *submitter_main(void *arg)
{
	struct submitter *s = (struct submitter *)arg;

	shim_self = &s->self;
	submit_one(s, 0, nullptr);
	moves++;
	return nullptr;
}

/* (a) A present waits with no connection for everybody's jobs queued by now: its node
 * must be due at the end of the job and woken by the worker, with nobody else moving. */
static void test_all_wakeup(void)
{
	static struct client c;
	struct waiter w = {nullptr, DTV_V3D_KQ_ALL, 0u, -1};
	uint64_t seq = 0;
	pthread_t thread;

	memset(&c, 0, sizeof(c));
	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(plain_submit(&c, 30000, &seq));
	pthread_create(&thread, nullptr, waiter_main, &w);
	CHECK(asleep(&w.self, 5000));
	pthread_join(thread, nullptr); /* the job's end must wake it */
	CHECK(w.answer == kIOReturnSuccess);
	CHECK(w.self.wakeups >= 1u); /* it slept, and was woken */
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* (b) A wait for a connection up to a job ends when that job ends, though a newer job of
 * the same connection is still queued and long: the wait must end well before it does. */
static void test_conn_wakeup(void)
{
	static struct client c;
	struct waiter w = {&c, DTV_V3D_KQ_CONN, 0, -1};
	uint64_t a = 0, b = 0;
	pthread_t thread;

	memset(&c, 0, sizeof(c));
	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(plain_submit(&c, 30000, &a)); /* the job waited up to */
	CHECK(plain_submit(&c, 60000, &b)); /* a newer job, queued and long */
	w.which = a;
	pthread_create(&thread, nullptr, waiter_main, &w);
	CHECK(asleep(&w.self, 5000));
	pthread_join(thread, nullptr); /* A's end must wake it, not B's */
	CHECK(w.answer == kIOReturnSuccess);
	CHECK(w.self.wakeups >= 1u);
	/* The wait ended well before the newer job: that one is still in the queue. */
	CHECK(dtv_v3d_kq_wait(&c.conn, DTV_V3D_KQ_JOB, b, 0) == kIOReturnTimeout);
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* (c) A wait for freed BOs, entered while the running job still holds the freed BO: the
 * job's own end cannot end it (the BO is given back only after), so only the wake-up
 * after reap() can -- with quick=2 the waiter is woken exactly once, by that one. */
static void test_freed_wakeup(void)
{
	static struct client c;
	struct waiter w = {&c, DTV_V3D_KQ_FREED, 0u, -1};
	uint64_t seq = 0;
	pthread_t thread;

	memset(&c, 0, sizeof(c));
	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	bo_create(&c, &c.bo[0]);
	CHECK(submit(&c, false, 30000, &seq, nullptr)); /* names bo[0], 30 ms on the GPU */
	/* The job still holds the BO: it has not ended (picked within microseconds, it runs
	 * the whole 30 ms; gpu_run holds job_lock, so "running" is not observable here). */
	CHECK(dtv_v3d_kq_wait(&c.conn, DTV_V3D_KQ_JOB, seq, 0) == kIOReturnTimeout);
	bo_free(&c, &c.bo[0]);
	pthread_create(&thread, nullptr, waiter_main, &w);
	CHECK(asleep(&w.self, 5000));
	pthread_join(thread, nullptr);
	CHECK(w.answer == kIOReturnSuccess);
	if (g_quick & DTV_V3D_KQ_QUICK_WAKE)
		CHECK(w.self.wakeups == 1u); /* not woken at the job's end, only after reap() */
	else
		CHECK(w.self.wakeups >= 1u); /* woken at every wake-up: 1 or 2, the reap races */
	pthread_mutex_lock(&bo_lock);
	CHECK(c.bo[0].mem == nullptr); /* given back by the reap */
	pthread_mutex_unlock(&bo_lock);
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* (d) dtv_v3d_kq_finish() on a waited job: the worker's wake-up at the job's end must
 * reach finish's own node; finish() sleeps once and is woken once. */
static void test_finish_wakeup(void)
{
	static struct client c;
	uint64_t seq = 0;
	int status = -1;

	memset(&c, 0, sizeof(c));
	c.rng = 1;
	shim_self = &c.self; /* count this thread's wake-ups inside finish() */
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(submit(&c, true, 30000, &seq, &status)); /* a waited job, 30 ms */
	CHECK(status <= 0);
	CHECK(c.self.wakeups == 1u);
	shim_self = nullptr;
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* (e) A close from another thread ends a wait for the running long job at once, with
 * kIOReturnAborted -- not at the job's end. */
static void test_close_wakes_waiter(void)
{
	static struct client c;
	struct waiter w = {&c, DTV_V3D_KQ_JOB, 0, -1};
	uint64_t seq = 0;
	pthread_t thread;

	memset(&c, 0, sizeof(c));
	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(plain_submit(&c, 60000, &seq)); /* 60 ms, running while the waiter sleeps */
	w.which = seq;
	uint64_t base = jobs_ended.load();
	pthread_create(&thread, nullptr, waiter_main, &w);
	CHECK(asleep(&w.self, 5000));
	dtv_v3d_kq_close(&c.conn); /* from this thread, while the job runs */
	pthread_join(thread, nullptr);
	CHECK(w.answer == kIOReturnAborted);
	CHECK(w.ends == base); /* woken by the close, before the job ended */
	dtv_v3d_kq_leave(&c.conn);
}

#define E2_FILLERS 16u
#define E2_EACH    8u /* 16 x 8 = 128 jobs: the queue is full */

/* (e) Again: a close from another thread wakes a submitter asleep in place() at once, so
 * that its submission ends (kIOReturnNotOpen) before any job ends.  The queue stays full
 * of other connections' jobs, so no job end can wake it first. */
static void test_close_wakes_place(void)
{
	static struct client fillers[E2_FILLERS];
	static struct client c;
	static struct submitter sub;
	pthread_t thread;

	memset(fillers, 0, sizeof(fillers));
	memset(&c, 0, sizeof(c));
	memset(&sub, 0, sizeof(sub));
	c.rng = 1;
	sub.c = &c;
	dtv_v3d_kq_hold(); /* no job runs while the queue is filled: no end can wake it */
	for (uint32_t i = 0; i < E2_FILLERS; i++) {
		dtv_v3d_kq_open(&fillers[i].conn, nullptr);
		for (uint32_t j = 0; j < E2_EACH; j++) {
			uint64_t seq = 0;

			CHECK(plain_submit(&fillers[i], 30000, &seq));
		}
	}
	dtv_v3d_kq_open(&c.conn, nullptr);
	uint64_t base = jobs_ended.load(); /* no job can end while the queue is held */
	pthread_create(&thread, nullptr, submitter_main, &sub); /* no place: 128 taken */
	CHECK(asleep(&sub.self, 5000));
	dtv_v3d_kq_close(&c.conn); /* from this thread: wakes the submitter at once */
	dtv_v3d_kq_let_go();
	pthread_join(thread, nullptr);
	CHECK(sub.ret == kIOReturnNotOpen);
	CHECK(sub.ends == base); /* woken by the close, before any job ended */
	CHECK(sub.self.wakeups >= 1u);
	dtv_v3d_kq_hold(); /* stop the worker before the cleanup closes */
	for (uint32_t i = 0; i < E2_FILLERS; i++) {
		dtv_v3d_kq_close(&fillers[i].conn);
		dtv_v3d_kq_leave(&fillers[i].conn);
	}
	dtv_v3d_kq_leave(&c.conn);
	dtv_v3d_kq_let_go();
}

/* (f) cannot be built, so it is skipped: with only A (older ticket) and B waiting, before_A
 * is empty, so has_place(A) is under_bounds(A, q->jobs) -- the same predicate that lets A
 * count in before_B; A asleep while counting must be not due (A->jobs >= 8, q->jobs < 96),
 * where B's one-place margin is q->jobs == 95 with place_due(B) false and passed == 0, so
 * A's kill leaves B not due: B would need 15 more wake-ups, other events helping it. */

/* (g) Two submitters on ONE connection: T1 waits for a place, T2 submits a short job as
 * soon as a job ends, 2,000 times, taking each place as it comes.  T1 must be woken within
 * a bounded number of job ends -- the passed bound in dtv_v3d_kq_due() wakes it at the
 * 16th place it had -- not sleep through all of T2's submissions.  What is counted is
 * T1's wake-ups, not whether T1 wins the place against T2. */
#define G_T2_JOBS 2000u
#define G_US 20u /* T2's jobs: long enough that T2 answers each end well before the next */
static std::atomic<bool> g_t2_done;
static std::atomic<uint64_t> g_t2_submitted;
static std::atomic<bool> g_t1_seen;
static std::atomic<uint64_t> g_first_wakeup_ends; /* ends when T1 was first seen woken */

struct g_pair {
	struct client *c;
	struct submitter t1, t2;
};

static void *g_t1_main(void *arg)
{
	struct g_pair *p = (struct g_pair *)arg;

	shim_self = &p->t1.self;
	submit_one(&p->t1, G_US, nullptr);
	moves++;
	return nullptr;
}

static void *g_t2_main(void *arg)
{
	struct g_pair *p = (struct g_pair *)arg;
	struct submitter *s = &p->t2;
	uint64_t seen = jobs_ended.load();

	shim_self = &s->self;
	while (g_t2_submitted.load() < G_T2_JOBS) {
		IOReturn ret = kIOReturnBusy;
		uint64_t w;

		while (jobs_ended.load() == seen) {
			/* wait for the next job to end, then take every place it freed */
		}
		seen = jobs_ended.load();
		while (g_t2_submitted.load() < G_T2_JOBS &&
		       (ret = submit_try(s, G_US)) == kIOReturnSuccess) {
			g_t2_submitted++;
			moves++;
		}
		if (ret != kIOReturnBusy && ret != kIOReturnSuccess)
			break; /* the connection closed under us */
		pthread_mutex_lock(&shim_lock->mutex);
		w = p->t1.self.wakeups;
		pthread_mutex_unlock(&shim_lock->mutex);
		if (w != 0u && !g_t1_seen.load()) {
			g_t1_seen = true;
			g_first_wakeup_ends = jobs_ended.load();
		}
	}
	g_t2_done = true;
	moves++;
	return nullptr;
}

static void test_place_passed_bound(void)
{
	static struct client c;
	static struct g_pair p;
	pthread_t th1, th2;

	memset(&c, 0, sizeof(c));
	memset(&p, 0, sizeof(p));
	c.rng = 1;
	p.c = &c;
	p.t1.c = &c;
	p.t2.c = &c;
	g_t2_done = false;
	g_t2_submitted = 0;
	g_t1_seen = false;
	g_first_wakeup_ends = UINT64_MAX;
	dtv_v3d_kq_open(&c.conn, nullptr);
	dtv_v3d_kq_hold(); /* no job runs while the connection is filled */
	for (uint32_t i = 0; i < DTV_V3D_QUEUE_CONN_JOBS; i++) {
		uint64_t seq = 0;

		CHECK(plain_submit(&c, G_US, &seq)); /* 64 jobs: the connection is full */
	}
	pthread_create(&th1, nullptr, g_t1_main, &p); /* T1: no place, sleeps in place() */
	CHECK(asleep(&p.t1.self, 5000));
	uint64_t base = jobs_ended.load(); /* no job can end while the queue is held */
	pthread_create(&th2, nullptr, g_t2_main, &p); /* T2: one short job per end */
	dtv_v3d_kq_let_go();
	while (!g_t2_done.load())
		usleep(100);
	pthread_join(th2, nullptr);
	CHECK(g_t1_seen.load()); /* T1 was woken while T2 went on */
	CHECK(g_first_wakeup_ends.load() - base < 200u); /* after a bounded number of ends */
	CHECK(g_t2_submitted.load() >= G_T2_JOBS);
	dtv_v3d_kq_close(&c.conn); /* releases T1, whichever way it is asleep */
	pthread_join(th1, nullptr);
	dtv_v3d_kq_leave(&c.conn);
}

/* A deadline nearer than the look before a sleep ends the wait too. */
static void test_short_deadline(void)
{
	static struct client c;
	uint64_t seq = 0, best = UINT64_MAX;

	c.rng = 1;
	dtv_v3d_kq_open(&c.conn, nullptr);
	CHECK(submit(&c, false, 200000, &seq, nullptr));
	for (int i = 0; i < 50; i++) {
		uint64_t start = mach_absolute_time();

		CHECK(dtv_v3d_kq_wait(&c.conn, DTV_V3D_KQ_CONN, seq, 10000) == kIOReturnTimeout);
		start = mach_absolute_time() - start;
		best = start < best ? start : best;
	}
	CHECK(best < 45000); /* it looks for 50 us */
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* --------------------------------------------------------------------------
 * The shape measured on the board: one submitter that keeps the queue full with
 * 5,000 jobs of a few microseconds, and one waiter for each hundredth job.  With
 * dtvgpu_quick=1 bit 2 the wake-ups that reach a sleeping thread are at most a
 * quarter of those without it.  Both settings run here, one after the other, each
 * with its own queue; the two counts are printed.
 * -------------------------------------------------------------------------- */
#define SHAPE_JOBS       5000u
#define SHAPE_EVERY      100u
#define SHAPE_US         5u

/* One job of the shape: no surface, no BO, a few microseconds on the fake GPU. */
static bool shape_submit(struct client *c, uint64_t *seq)
{
	struct dtv_v3d_kq_job *job = dtv_v3d_kq_job_alloc();
	bool waiting = false;
	IOReturn ret;

	JOB_SURFACE(job) = 0;
	JOB_STATUS(job) = 0;
	JOB_US(job) = SHAPE_US;
	JOB_WAITED(job) = 0;
	job->handles = nullptr;
	job->count = 0;
	for (;;) {
		pthread_mutex_lock(&bo_lock);
		dtv_v3d_queue_job_init(&job->q, false);
		ret = dtv_v3d_kq_submit(&c->conn, job, &waiting, seq);
		pthread_mutex_unlock(&bo_lock);
		if (ret != kIOReturnBusy)
			break;
		CHECK(waiting);
		ret = dtv_v3d_kq_place(&c->conn, &waiting);
		if (ret != kIOReturnSuccess)
			break;
	}
	CHECK(!waiting);
	if (ret != kIOReturnSuccess) {
		CHECK(ret == kIOReturnAborted);
		dtv_v3d_kq_job_free(job);
		return false;
	}
	moves++;
	return true;
}

static void test_wake_shape(void)
{
	static struct client c;
	static struct waiter waiters[SHAPE_JOBS / SHAPE_EVERY];
	static pthread_t threads[SHAPE_JOBS / SHAPE_EVERY];
	uint64_t counts[2] = {0, 0};

	for (uint32_t pass = 0; pass < 2u; pass++) {
		uint32_t nwaiters = 0;

		memset(&c, 0, sizeof(c));
		c.rng = 1;
		shim_wakeups = 0;
		if (!dtv_v3d_kq_start(&gpu_ops, &surface,
		    pass == 0u ? 0u : DTV_V3D_KQ_QUICK_WAKE)) {
			CHECK(false);
			return;
		}
		dtv_v3d_kq_open(&c.conn, nullptr);
		for (uint32_t i = 0; i < SHAPE_JOBS; i++) {
			uint64_t seq = 0;

			if (!shape_submit(&c, &seq))
				break;
			if ((i + 1u) % SHAPE_EVERY == 0u) {
				waiters[nwaiters].c = &c;
				waiters[nwaiters].what = DTV_V3D_KQ_JOB;
				waiters[nwaiters].which = seq;
				waiters[nwaiters].answer = -1;
				pthread_create(&threads[nwaiters], nullptr, waiter_main,
				    &waiters[nwaiters]);
				nwaiters++;
			}
		}
		for (uint32_t i = 0; i < nwaiters; i++)
			pthread_join(threads[i], nullptr);
		for (uint32_t i = 0; i < nwaiters; i++)
			CHECK(waiters[i].answer == kIOReturnSuccess);
		dtv_v3d_kq_close(&c.conn);
		dtv_v3d_kq_leave(&c.conn);
		dtv_v3d_kq_stop();
		counts[pass] = shim_wakeups;
	}
	printf("shape: wake-ups that reached a sleeping thread, bit off %llu, bit on %llu\n",
	    (unsigned long long)counts[0], (unsigned long long)counts[1]);
	CHECK(counts[1] * 4u <= counts[0]);
}

#if defined(DTV_V3D_OVERLAP)
/* A job with nothing for its bin to wait for, of us microseconds. */
static uint64_t plain_submit(struct client *c, uint32_t us, uint32_t sync)
{
	struct dtv_v3d_kq_job *job = dtv_v3d_kq_job_alloc();
	bool waiting = false;
	uint64_t seq = 0;

	JOB_US(job) = us;
	job->args.cl.bcl_end = 1u;
	job->args.cl.in_sync_bcl = sync;
	pthread_mutex_lock(&bo_lock);
	dtv_v3d_queue_job_init(&job->q, false);
	CHECK(dtv_v3d_kq_submit(&c->conn, job, &waiting, &seq) == kIOReturnSuccess);
	pthread_mutex_unlock(&bo_lock);
	return seq;
}

/* With nobody else about: a job that comes in the middle of another's render is nudged for and
 * binned there, one that waits for something is not, and none is with the overlap off. */
static void test_overlap_nudge(void)
{
	static struct client c;

	dtv_v3d_kq_open(&c.conn, nullptr);
	for (uint32_t turn = 0; turn < 3u; turn++) {
		const uint64_t early = early_jobs, ended = jobs_ended;
		const uint32_t before = nudges;
		uint64_t seq;

		(void)plain_submit(&c, 60000u, 0u);
		usleep(20000);
		seq = plain_submit(&c, 0u, turn == 1u ? 9u : 0u);
		CHECK(jobs_ended == ended);
		CHECK((nudges != before) == (g_overlap && turn != 1u));
		CHECK(dtv_v3d_kq_wait(&c.conn, DTV_V3D_KQ_CONN, seq, UINT64_MAX) == kIOReturnSuccess);
		CHECK(early_jobs - early == (g_overlap && turn != 1u ? 1u : 0u));
	}
	dtv_v3d_kq_close(&c.conn);
	dtv_v3d_kq_leave(&c.conn);
}

/* A connection that closes with a job of its running and the next one binned: both run to their
 * end before the close returns, and no other of its does. */
static void test_close_with_early(void)
{
	static struct client c;
	uint64_t ended;

	dtv_v3d_kq_open(&c.conn, nullptr);
	ended = jobs_ended;
	for (uint32_t i = 0; i < 5u; i++)
		(void)plain_submit(&c, 30000u, 0u);
	usleep(10000);
	dtv_v3d_kq_close(&c.conn);
	CHECK(jobs_ended - ended == (g_overlap ? 2u : 1u));
	CHECK(c.conn.q.head == nullptr);
	dtv_v3d_kq_leave(&c.conn);
}
#endif

int main(int argc, char **argv)
{
	uint64_t seed = argc > 2 ? strtoull(argv[2], nullptr, 0) : 1;
	uint32_t quick = 0;
	bool stuck_given = false;
	pthread_t thread[CLIENTS], presenter, killer, watchdog;

	for (int i = 3; i < argc; i++) {
		if (strncmp(argv[i], "quick=", 6) == 0) {
			quick = (uint32_t)strtoul(argv[i] + 6, nullptr, 0);
#if defined(DTV_V3D_OVERLAP)
		} else if (strcmp(argv[i], "overlap=1") == 0) {
			g_overlap = true;
#endif
		} else if (strcmp(argv[i], "slice=1") == 0) {
			g_slice = true;
		} else {
			stuck_s = atoi(argv[i]);
			stuck_given = true;
		}
	}
	rounds = argc > 1 ? (uint32_t)strtoul(argv[1], nullptr, 0) : 1000;
	g_quick = quick;
	pthread_create(&watchdog, nullptr, watchdog_main, nullptr);
	test_wake_shape();
	if (!dtv_v3d_kq_start(&gpu_ops, &surface, quick))
		return 1;
#if defined(DTV_V3D_OVERLAP)
	if (g_overlap)
		dtv_v3d_kq_set_overlap(true);
	test_overlap_nudge();
	test_close_with_early();
#endif
	if (g_slice)
		test_the_slices();
	test_freed_during_reap();
	test_wait_on_close();
	test_short_deadline();
	test_key_wakeup();
	test_all_wakeup();
	test_conn_wakeup();
	test_freed_wakeup();
	test_finish_wakeup();
	test_close_wakes_waiter();
	test_close_wakes_place();
	/* (f) cannot be built: see the comment above test_place_passed_bound. */
	test_place_passed_bound();
	for (uint32_t i = 0; i < CLIENTS; i++) {
		pthread_mutex_init(&client_lock[i], nullptr);
		clients[i].rng = seed * 0x9e3779b97f4a7c15ULL + i * 12345 + 1;
		pthread_create(&thread[i], nullptr, client_main, (void *)(uintptr_t)i);
	}
	pthread_create(&presenter, nullptr, presenter_main, (void *)(uintptr_t)(seed + 99));
	if (!stuck_given)
		pthread_create(&killer, nullptr, killer_main, (void *)(uintptr_t)(seed + 7));
	for (uint32_t i = 0; i < CLIENTS; i++)
		pthread_join(thread[i], nullptr);
	over = true;
	pthread_join(presenter, nullptr);
	if (!stuck_given)
		pthread_join(killer, nullptr);
	dtv_v3d_kq_stop();
	finished = true;
	pthread_join(watchdog, nullptr);
#if defined(DTV_V3D_OVERLAP)
	printf("overlap: %llu jobs binned early, %llu of them past the end of the one before, %llu "
	       "waited for with a present there\n",
	       (unsigned long long)early_jobs.load(), (unsigned long long)kept_jobs.load(),
	       (unsigned long long)held_jobs.load());
	CHECK(g_overlap ? early_jobs > 100u && kept_jobs > 50u : early_jobs == 0u);
#endif
	if (g_slice) {
		printf("slices: %u jobs cut, %u presents between two slices\n", cut_jobs.load(),
		    presents_between.load());
		CHECK(cut_jobs > 100u && presents_between > 0u);
	} else {
		CHECK(cut_jobs == 0u && presents_between == 0u);
	}
	printf("%lu checks, %lu failed\n", checks.load(), failures.load());
	return failures != 0;
}
