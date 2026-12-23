/*
 * The overlap (the boot argument dtvgpu_overlap=1) with the kernel's own files put together, on
 * the host: the functions of iokit/Kernel/arm/DtvV3D.cpp from the submission of a job to the
 * memory given back, cut out unchanged by tests/test_dtv_v3d_overlap.py (driver_parts.inc); the
 * queue and its worker, DtvV3DQueue.cpp, over pthreads (dtv_v3d_queue_shim.h); and the hardware
 * core, dtv_v3d_hw.c, over a GPU that bins and renders at once (dtv_v3d_overlap_gpu.h).  Run
 * under ThreadSanitizer, and under ASan and UBSan:
 * dtv_v3d_overlap_threads JOBS SEED [overlap=0] [poll] [limit=SECONDS].
 *
 * Clients submit jobs, of which some wait for others, share surfaces, write to memory, want
 * more overflow memory than there is, meet MMU violations or never end; they free BOs, and
 * close in the middle.  Two presenters take the GPU as DtvV3D::present() does, one for its
 * whole copy (dtvfbring=1) and one that copies beside the jobs (dtvfbring=2).  Beside what the
 * fake GPU finds wrong, these are checked: the order of a connection's jobs and of a surface's,
 * each job's status, that a present finds the core idle, that no cache is maintained for a
 * surface the GPU has, that no lock is taken twice or out of order, that every job runs whose
 * connection stays, and that a close leaves nothing.  The last line is "N checks, F failed".
 */
#include "dtv_v3d_queue_shim.h"

#include <atomic>
#include <vector>

#define task_t shim_task_t
typedef void *shim_task_t;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef int32_t SInt32;
typedef uintptr_t shim_user_addr_t;
typedef const void *event_t;
#define user_addr_t shim_user_addr_t
#define kIOReturnNoMemory 5
#define kIOReturnBadArgument 6
#define kIOReturnNotFound 7
#define kIOReturnIOError 8
#define kIOReturnNotPermitted 9
#define kIOReturnUnsupported 10
#define IOMallocData(size) malloc(size)

class IOMemoryDescriptor
{
      public:
	void release(void);
};
class DtvSurface
{
      public:
	void release(void)
	{
	}
};
class DtvV3DUserClient;
#define OSSafeReleaseNULL(p)                                                                       \
	do {                                                                                       \
		if ((p) != nullptr)                                                                \
			(p)->release();                                                            \
		(p) = nullptr;                                                                     \
	} while (0)
#ifndef __container_of
#define __container_of(p, type, field) ((type *)((char *)(p) - offsetof(type, field)))
#endif

#include "DtvV3DQueue.h"
#include "dtv_v3d_hw.h"
#include "dtv_v3d_kernel.h"
#include "dtv_v3d_overlap_gpu.h"
#include "dtv_v3d_quota.h"

#define CLIENTS 5u
#define SURFACES 4u
#define NAMED 6u /* BOs of a client, the first two of them surfaces */

thread_local struct shim_self *shim_self;
struct IOLock *shim_lock;
struct shim_sleep *shim_sleeps;
uint64_t shim_wakeups;

static std::atomic<unsigned long> checks, failures;

#define CHECK(condition, ...)                                                                      \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s: ", __func__, __LINE__, #condition);                \
			printf(__VA_ARGS__);                                                       \
			printf("\n");                                                              \
		}                                                                                  \
	} while (0)

/* ---- The locks: fJobLock, then fBoLock; the queue's own comes after both -----------------------
 */

static IOLock *job_lock, *bo_lock;
static thread_local unsigned held;
static struct og_gpu gpu; /* under fJobLock, but for og_wake() */

static void ordered_lock(IOLock *lock)
{
	const unsigned bit = lock == job_lock ? 1u : 2u;

	if ((held & bit) != 0u || (bit == 1u && held != 0u)) {
		printf("FAIL: %s taken %s\n", bit == 1u ? "fJobLock" : "fBoLock",
		       (held & bit) != 0u ? "twice" : "under fBoLock");
		fflush(stdout);
		abort();
	}
	pthread_mutex_lock(&lock->mutex);
	held |= bit;
}

static void ordered_unlock(IOLock *lock)
{
	const unsigned bit = lock == job_lock ? 1u : 2u;

	if ((held & bit) == 0u) {
		printf("FAIL: %s released, not held\n", bit == 1u ? "fJobLock" : "fBoLock");
		fflush(stdout);
		abort();
	}
	if (bit == 1u) {
		CHECK(!gpu.bin.busy && !gpu.render.busy,
		      "fJobLock let go of with a job on the core");
	}
	held &= ~bit;
	pthread_mutex_unlock(&lock->mutex);
}
#define IOLockLock(lock) ordered_lock(lock)
#define IOLockUnlock(lock) ordered_unlock(lock)
/* Nothing is printed, and what a line would say is used all the same. */
static void __attribute__((format(printf, 1, 2))) no_log(const char *, ...)
{
}
#define IOLog(...) no_log(__VA_ARGS__)

/* ---- The service ------------------------------------------------------------------------------
 */

class DtvV3D
{
      public:
	IOLock *fBoLock = nullptr;
	IOLock *fJobLock = nullptr;
	uint32_t fFlushSeq = 0;
	bool fImportMode = true;
	uint64_t fCsdJobs = 0, fCsdFailed = 0, fSubmits = 0, fImportSubmits = 0, fFlushedBytes = 0;
	bool fJobKept = false;
	uint32_t fEarlyImports = 0;
	uint64_t fEarlyFlushed = 0;

	void countJob(int)
	{
	}
	void profJob(DtvV3DUserClient *client, struct dtv_v3d_prof_job *job);
	void resetGpu(void);
	bool gpuReady(void);
	int runCL(DtvV3DUserClient *client, const struct drm_v3d_submit_cl *args,
		  const uint32_t *handles, uint32_t count, uint64_t entry);
	int runCSD(DtvV3DUserClient *client, const struct drm_v3d_submit_csd *args,
		   const uint32_t *handles, uint32_t count, uint64_t entry,
		   struct dtv_v3d_csd_slice *slice);
	IOReturn submitQueued(DtvV3DUserClient *client, const struct drm_v3d_submit_cl *cl,
			      const struct drm_v3d_submit_csd *csd, uint64_t *seqOut);
	IOReturn freeBO(DtvV3DUserClient *client, uint32_t handle);
	void giveBack(DtvV3DUserClient *client, bool freed);
	void releaseClientBOs(DtvV3DUserClient *client);
	void flushPass(void);
	uint64_t flushImports(DtvV3DUserClient *client, const uint32_t *handles, uint32_t count,
			      uint32_t *importsOut);
	uint64_t flushAppleImports(DtvV3DUserClient *client, const uint32_t *handles,
				   uint32_t count, uint32_t *importsOut, bool after_job);
	IOReturn queueWaitSurface(uint32_t key, bool unknown_all, uint64_t timeout_ns);
	static int queueRun(void *ctx, struct dtv_v3d_kq_conn *conn, struct dtv_v3d_kq_job *job);
	static void queueReap(void *ctx);
	static void queueNudge(void *ctx);
	static void binBeside(void *ctx);
	bool keepForNext(void);
};

struct dtv_v3d_bo;
static const uint64_t page_size = 16384;
static struct dtv_v3d_hw dtv_v3d_hw_state;
extern struct dtv_v3d_bo dtv_v3d_bo_table[DTV_V3D_MAX_BOS];
static uint32_t dtv_v3d_bo_key[DTV_V3D_MAX_BOS];
static struct dtv_v3d_quota dtv_v3d_quota_state;
static bool dtv_v3d_queue_on;
static uint32_t dtv_v3d_csd_slice_ms; /* dtvgpu_slice=N: off here, a job runs whole */
static struct dtv_v3d_client *dtv_v3d_client_of(DtvV3DUserClient *client);
static struct dtv_v3d_kq_conn *dtv_v3d_client_queue(DtvV3DUserClient *client);
static uint64_t dtv_v3d_maintain(IOLock *lock, const struct dtv_v3d_bo *slot, bool clean_only);

#define DTV_V3D_FIRST_CLIENT_HANDLE 2u
#define DTV_V3D_GIVE_BACK 64u
#define DTV_V3D_RESET_AGAIN_US 1000000u
#define DTV_V3D_LOG_SUBMITS_EVERY 1000000u
#define DTV_V3D_JOBTIME_NAME 24
static bool dtv_v3d_blocked, dtv_v3d_orphans;
static uint64_t dtv_v3d_blocked_until;
static char dtv_v3d_jobtime_name[DTV_V3D_JOBTIME_NAME];
static uint32_t dtv_v3d_jobtime_logged, dtv_v3d_jobtime_max;
static int32_t dtv_v3d_csd_logged, dtv_v3d_csd_failed_logged, dtv_v3d_queue_failed_logged;
static int dtv_v3d_wait_event;

static uint64_t dtv_v3d_now_us(void)
{
	return mach_absolute_time() / 1000u;
}
static bool dtv_v3d_may_log(int32_t *, bool *)
{
	return false;
}
static void dtv_v3d_job_name(DtvV3DUserClient *, char *name, int)
{
	name[0] = '\0';
}
static void dtv_v3d_attribute_violation(DtvV3DUserClient *, uint64_t, uint32_t, uint32_t,
					const uint32_t *, uint32_t, int)
{
}
static void dtv_v3d_note_freed(const struct dtv_v3d_bo *, uint32_t, bool)
{
}
static void dtv_v3d_bo_gone(uint32_t handle)
{
	dtv_v3d_bo_key[handle] = 0u;
}
static void dtv_v3d_surface_drop(const struct dtv_v3d_surface_ops *, struct dtv_v3d_surface *s)
{
	s->md->release();
}
static IOReturn dtv_v3d_status_to_ioreturn(int)
{
	return kIOReturnIOError;
}

static int fake_unmap(uint32_t gpu_offset);
static int fake_csd(const struct drm_v3d_submit_csd *args);
#define copyin(from, to, size) (memcpy((to), (const void *)(from), (size)), 0)
#define bzero(p, size) memset((void *)(p), 0, (size))
#define thread_wakeup(event) ((void)(event), og_wake(&gpu))
#define dtv_v3d_hw_unmap_bo(hw, offset, npages) ((void)(npages), fake_unmap(offset))
#define dtv_v3d_hw_submit_csd(hw, args) fake_csd(args)

#include "driver_structs.inc"

#ifdef DTV_V3D_DAMAGE_H
/* What the jobs write in the surfaces shown (dtvfbdamage), off: test_dtv_v3d_driver.py has it. */
static const bool dtv_v3d_damage_on = false;
static uint32_t dtv_v3d_bo_page[DTV_V3D_MAX_BOS];
static struct dtv_v3d_damage_book dtv_v3d_damage_book;
#endif

#include "driver_parts.inc"

struct dtv_v3d_bo dtv_v3d_bo_table[DTV_V3D_MAX_BOS];

class DtvV3DUserClient
{
      public:
	struct dtv_v3d_client fClient = {};
	struct dtv_v3d_kq_conn fQueue = {};
	/* What the test knows of it: its thread's own but for the last two. */
	uint64_t rng = 0;
	uint32_t bo[NAMED] = {};
	uint32_t last = 0;	 /* the numbers of its last job, ... */
	uint32_t last_flush = 0; /* ... and of the last that writes to memory */
	uint32_t submitted = 0;
	std::atomic<uint32_t> ran{0};
	std::atomic<bool> closing{false};
};

static struct dtv_v3d_client *dtv_v3d_client_of(DtvV3DUserClient *client)
{
	return &client->fClient;
}

static struct dtv_v3d_kq_conn *dtv_v3d_client_queue(DtvV3DUserClient *client)
{
	return &client->fQueue;
}

/* ---- The jobs ---------------------------------------------------------------------------------
 */

/* What the GPU does for each (plan), and what else the test knows of it.  A slot a job, never
 * used again.  Its submitter writes it, then stamp() in the submission; then the worker. */
struct known {
	uint32_t surface[2]; /* the keys it names, or 0 */
	DtvV3DUserClient *client;
	bool is_csd;
	bool flushes;
};

static DtvV3D service;
static struct dtv_v3d_ops ops;
static struct og_job *plan;
static struct known *known;
static uint32_t njobs;
static std::atomic<uint32_t> next_id{1};
static std::vector<uint32_t> *named_by;	     /* by handle, the jobs that name it: under fBoLock */
static uint32_t surface_last[SURFACES + 1u]; /* the last job queued that names each: the same */
static uint32_t surface_ran[SURFACES + 1u];  /* and the last that ran: the worker's */
static std::atomic<bool> stop;
static std::atomic<uint32_t> memories, wakes;
static uint32_t jobs_early, jobs_kept, jobs_again, jobs_failed, jobs_ran;
static std::atomic<uint32_t> presents_done, presents_reset;

void IOMemoryDescriptor::release(void)
{
	memories--;
	delete this;
}

static uint32_t rnd(uint64_t *rng, uint32_t n)
{
	*rng ^= *rng << 13;
	*rng ^= *rng >> 7;
	*rng ^= *rng << 17;
	return (uint32_t)((*rng >> 11) % n);
}

/* A job that never started, of a connection that closes. */
static bool dropped(const struct og_job *job)
{
	return job->bins == 0u && job->renders == 0u && known[job->id].client->closing;
}

/* Under fJobLock and fBoLock: a job that names the BO finds its pages gone from here on. */
static int fake_unmap(uint32_t gpu_offset)
{
	CHECK(held == 3u, "a BO unmapped without the locks");
	CHECK(!gpu.bin.busy && !gpu.render.busy, "a BO unmapped with a job on the core");
	for (uint32_t id : named_by[gpu_offset >> 12]) {
		plan[id].gone = true;
	}
	named_by[gpu_offset >> 12].clear();
	dtv_v3d_hw_state.flush_wanted = true;
	return 0;
}

static bool names(const struct og_unit *unit, uint32_t key)
{
	return unit->busy && key != 0u &&
	       (known[unit->job->id].surface[0] == key || known[unit->job->id].surface[1] == key);
}

static uint64_t dtv_v3d_maintain(IOLock *lock, const struct dtv_v3d_bo *slot, bool)
{
	const uint32_t key = dtv_v3d_bo_key[slot - dtv_v3d_bo_table];

	CHECK(lock == bo_lock && held == 3u, "a cache maintained without the locks");
	CHECK(!names(&gpu.bin, key) && !names(&gpu.render, key),
	      "the caches of surface %u maintained while the GPU has it", key);
	return slot->size;
}

static int fake_csd(const struct drm_v3d_submit_csd *args)
{
	CHECK(held == 1u && !gpu.bin.busy && !gpu.render.busy, "a dispatch beside a job");
	og_delay_us(&gpu, plan[args->cfg[0]].render_us);
	dtv_v3d_hw_state.job_vios = 0u;
	return DTV_V3D_OK;
}

void DtvV3D::profJob(DtvV3DUserClient *, struct dtv_v3d_prof_job *job)
{
	CHECK(job->entry <= job->locked && job->locked <= job->cleaned &&
		  job->cleaned <= job->after,
	      "the times of a job are in their order");
}

/* ---- What the worker calls --------------------------------------------------------------------
 */

static uint32_t id_of(const struct dtv_v3d_kq_job *job)
{
	return job->csd ? job->args.csd.cfg[0] : job->args.cl.rcl_start >> 8;
}

/* In the submission, under fBoLock and the queue's lock: the order of the jobs is known. */
static void stamp(const struct dtv_v3d_kq_job *job, uint64_t seq)
{
	const uint32_t id = id_of(job);
	uint32_t after = 2u;

	dtv_v3d_queue_stamp(job, seq);
	for (uint32_t i = 0; i < job->count; i++) {
		const uint32_t h = job->handles[i], key = dtv_v3d_bo_key[h];

		if (h == 0u)
			continue;
		if (named_by[h].size() > 256u)
			named_by[h].erase(named_by[h].begin(), named_by[h].begin() + 128);
		named_by[h].push_back(id);
		if (key != 0u && key != known[id].surface[0] && after < OG_AFTER) {
			known[id].surface[after - 2u] = key;
			plan[id].after[after++] = surface_last[key];
			surface_last[key] = id;
		}
	}
}

static bool right_status(const struct og_job *job, int rc)
{
	switch (job->bin_end != OG_OK ? job->bin_end : job->render_end) {
	case OG_HANG:
		return rc == DTV_V3D_ERR_TIMEOUT;
	case OG_VIO_HANG:
		return rc == DTV_V3D_ERR_TIMEOUT || rc == DTV_V3D_ERR_IO;
	case OG_VIO:
		return rc == DTV_V3D_ERR_IO;
	default:
		return job->ooms > DTV_V3D_OVERFLOW_COUNT
			   ? rc == DTV_V3D_ERR_NOMEM
			   : rc == DTV_V3D_OK || (rc == DTV_V3D_ERR_IO && job->told);
	}
}

static int run(void *ctx, struct dtv_v3d_kq_conn *conn, struct dtv_v3d_kq_job *kq_job)
{
	static DtvV3DUserClient *last_client;
	static uint64_t last_seq;
	const uint32_t id = id_of(kq_job);
	struct og_job *job = &plan[id];
	DtvV3DUserClient *client = conn->client;
	int rc;

	/* Whose render comes when: this order, and the bins change nothing to it. */
	CHECK(last_client != client || kq_job->q.seq > last_seq, "job %u", id);
	last_client = client;
	last_seq = kq_job->q.seq;
	for (uint32_t i = 0; i < 2u; i++) {
		const uint32_t key = known[id].surface[i];

		CHECK(key == 0u || surface_ran[key] == 0u || plan[surface_ran[key]].rendered,
		      "job %u", id);
		surface_ran[key] = id;
	}
	jobs_early += job->bins != 0u;
	jobs_kept += service.fJobKept;
	CHECK(!service.fJobKept || held == 1u, "job %u", id);
	rc = DtvV3D::queueRun(ctx, conn, kq_job);
	CHECK(held == (service.fJobKept ? 1u : 0u), "job %u leaves %u held", id, held);
	CHECK(right_status(job, rc), "job %u: %d (ends %d/%d, client %#x, %u BOs, told %d)", id, rc,
	      job->bin_end, job->render_end, job->vio_client, job->ooms, job->told);
	CHECK(known[id].is_csd || rc != DTV_V3D_OK || (job->rendered && job->renders == 1u),
	      "job %u answered 0, and was rendered %u times", id, job->renders);
	CHECK(job->bins <= 1u || !known[id].flushes, "job %u writes to memory, binned twice", id);
	jobs_again += job->bins > 1u;
	jobs_failed += rc != DTV_V3D_OK;
	jobs_ran++;
	job->rendered = true; /* or failed: over */
	client->ran++;
	return rc;
}

static void nudge(void *ctx)
{
	wakes++;
	DtvV3D::queueNudge(ctx);
}

/* In a wait of the worker's: the other threads have their time too. */
static void others(void *)
{
	static uint32_t turn;

	if (++turn % 32u == 0u)
		usleep(10);
}

static const struct dtv_v3d_kq_ops queue_ops = {run, DtvV3D::queueReap, stamp, nudge};

/* ---- The clients ------------------------------------------------------------------------------
 */

static const struct dtv_v3d_surface_ops apple_ops = {};

static void create(DtvV3DUserClient *client, uint32_t which)
{
	const uint32_t key = which < 2u ? 1u + rnd(&client->rng, SURFACES) : 0u;

	ordered_lock(bo_lock);
	for (uint32_t h = DTV_V3D_FIRST_CLIENT_HANDLE; h < DTV_V3D_MAX_BOS; h++) {
		struct dtv_v3d_bo *slot = &dtv_v3d_bo_table[h];

		if (slot->in_use)
			continue;
		slot->memory = new IOMemoryDescriptor;
		memories++;
		slot->owner = client;
		slot->gpu_offset = h << 12;
		slot->npages = 1u;
		slot->size = 4096u;
		slot->in_use = true;
		slot->is_import = slot->cpu_cached = key != 0u;
		if (key != 0u && which == 0u) {
			slot->apple_ops = &apple_ops;
			slot->apple.md = slot->memory;
		}
		dtv_v3d_import_open(&slot->import_state, 0);
		dtv_v3d_bo_key[h] = key;
		named_by[h].clear();
		dtv_v3d_hw_state.flush_wanted = true; /* as a map with the queue leaves it */
		client->bo[which] = h;
		client->fClient.quota.handles++;
		client->fClient.quota.bytes += key != 0u ? 0u : dtv_v3d_wired_bytes(slot->size);
		break;
	}
	ordered_unlock(bo_lock);
}

/* One job, with what its bin needs and how it ends; false when there are no more to submit. */
static bool submit(DtvV3DUserClient *client)
{
	const uint32_t id = next_id++;
	uint64_t *rng = &client->rng;
	struct drm_v3d_submit_csd csd = {};
	struct drm_v3d_submit_cl cl;
	uint32_t handles[4], count;
	struct og_job *job;
	const uint32_t bad = rnd(rng, 200u);
	const bool waited = rnd(rng, 24u) == 0u;
	uint64_t seq = 0u;
	IOReturn ret;

	if (id >= njobs)
		return false;
	job = &plan[id];
	job->has_bin = rnd(rng, 10u) != 0u;
	job->bin_us = 5u + rnd(rng, 300u);
	job->render_us = 5u + rnd(rng, rnd(rng, 4u) == 0u ? 2000u : 300u);
	job->ooms = rnd(rng, 3u) == 0u ? rnd(rng, 24u) : 0u;
	job->eager = rnd(rng, 4u) == 0u;
	known[id].is_csd = rnd(rng, 12u) == 0u;
	known[id].client = client;
	if (known[id].is_csd) {
		job->has_bin = false;
		job->ooms = 0u;
	} else if (bad < 8u) {
		const enum og_end end = (enum og_end)(1u + rnd(rng, 3u));
		const uint32_t both[] = {OG_L2T, OG_CLE};

		if (job->has_bin && rnd(rng, 2u) == 0u) {
			job->bin_end = end;
			job->vio_client = rnd(rng, 2u) == 0u ? OG_PTB : both[rnd(rng, 2u)];
		} else {
			job->render_end = end;
			job->vio_client = rnd(rng, 2u) == 0u ? OG_TLB : both[rnd(rng, 2u)];
		}
	} else if (bad < 10u && job->has_bin) {
		job->ooms = DTV_V3D_OVERFLOW_COUNT + 1u;
		job->eager = false;
	}
	cl = og_args(job);
	if (rnd(rng, 5u) == 0u) {
		cl.in_sync_bcl = 7u;
		job->after[0] = client->last;
	}
	known[id].flushes = !known[id].is_csd && rnd(rng, 7u) == 0u;
	cl.flags = known[id].flushes ? DRM_V3D_SUBMIT_CL_FLUSH_CACHE : 0u;
	job->after[1] = client->last_flush;
	client->last = id;
	if (known[id].flushes || known[id].is_csd)
		client->last_flush = id;
	/* Its BOs, one of them by a name that is nobody's or no more; a surface now and then. */
	count = 1u + rnd(rng, 4u);
	for (uint32_t i = 0; i < count; i++)
		handles[i] =
		    client->bo[rnd(rng, 3u) == 0u ? rnd(rng, 2u) : 2u + rnd(rng, NAMED - 2u)];
	cl.bo_handles = csd.bo_handles = (uint64_t)(uintptr_t)handles;
	cl.bo_handle_count = csd.bo_handle_count = count;
	csd.cfg[0] = id;
	ret = service.submitQueued(client, known[id].is_csd ? nullptr : &cl,
				   known[id].is_csd ? &csd : nullptr, waited ? nullptr : &seq);
	client->submitted++;
	if (!waited) {
		CHECK(ret == kIOReturnSuccess, "job %u: %d", id, ret);
	}
	return true;
}

static void *client_main(void *arg)
{
	uint64_t rng = (uint64_t)(uintptr_t)arg;
	bool more = true;

	while (more) {
		DtvV3DUserClient *client = new DtvV3DUserClient;
		const uint32_t life = 20u + rnd(&rng, 300u);
		const bool whole = rnd(&rng, 3u) == 0u;

		client->rng = rng + 7919u;
		dtv_v3d_kq_open(&client->fQueue, client);
		for (uint32_t i = 0; i < NAMED; i++)
			create(client, i);
		for (uint32_t i = 0; more && i < life; i++) {
			const uint32_t which = rnd(&client->rng, NAMED);

			more = submit(client);
			if (rnd(&client->rng, 6u) == 0u && client->bo[which] != 0u) {
				CHECK(service.freeBO(client, client->bo[which]) == kIOReturnSuccess,
				      "a BO of its own");
				client->bo[which] = 0u;
				create(client, which);
			}
			if (rnd(&client->rng, 40u) == 0u)
				(void)dtv_v3d_kq_wait(&client->fQueue, DTV_V3D_KQ_CONN, UINT64_MAX,
						      UINT64_MAX);
		}
		if (whole) { /* else it closes with jobs queued, running and binned */
			(void)dtv_v3d_kq_wait(&client->fQueue, DTV_V3D_KQ_CONN, UINT64_MAX,
					      UINT64_MAX);
			CHECK(client->ran == client->submitted, "%u of %u jobs ran",
			      client->ran.load(), client->submitted);
		}
		client->closing = true;
		service.releaseClientBOs(client);
		CHECK(client->fQueue.q.head == nullptr, "a job of a closed connection");
		ordered_lock(bo_lock);
		for (uint32_t h = 0; h < DTV_V3D_MAX_BOS; h++)
			CHECK(dtv_v3d_bo_table[h].owner != client, "BO %u of a closed connection",
			      h);
		ordered_unlock(bo_lock);
		CHECK(client->fClient.quota.handles == 0u, "%u BOs", client->fClient.quota.handles);
		dtv_v3d_kq_leave(&client->fQueue);
		rng = client->rng;
		/* Not deleted: dropped() may still ask whose a job was. */
		static std::atomic<DtvV3DUserClient *> kept;
		client->fClient.next =
		    reinterpret_cast<struct dtv_v3d_client *>(kept.exchange(client));
	}
	return nullptr;
}

/* DtvV3D::present(), its copy but not the TFU's registers: fJobLock is held for the whole of it,
 * or let go of, and the worker with it, before the copy (beside). */
static void *presenter_main(void *arg)
{
	const bool beside = arg != nullptr;
	uint64_t rng = beside ? 4242u : 777u;

	while (!stop) {
		const uint32_t key = 1u + rnd(&rng, SURFACES + 1u); /* one of them is nobody's */
		uint64_t resets;

		CHECK(service.queueWaitSurface(key, true, UINT64_MAX) == kIOReturnSuccess, "%u",
		      key);
		dtv_v3d_kq_hold();
		ordered_lock(job_lock);
		ordered_lock(bo_lock);
		CHECK(service.gpuReady(), "the GPU is never blocked here");
		ordered_unlock(bo_lock);
		CHECK(!gpu.bin.busy && !gpu.render.busy, "a present finds a job on the core");
		CHECK(!service.fJobKept, "and fJobLock kept by the worker");
		resets = __atomic_load_n(&dtv_v3d_hw_state.reset_count, __ATOMIC_ACQUIRE);
		if (beside) {
			ordered_unlock(job_lock);
			dtv_v3d_kq_let_go();
			usleep(rnd(&rng, 300u));
			presents_reset += resets != __atomic_load_n(&dtv_v3d_hw_state.reset_count,
								    __ATOMIC_ACQUIRE);
		} else {
			usleep(rnd(&rng, 60u));
			if (rnd(&rng, 16u) == 0u) { /* the TFU was stuck */
				ordered_lock(bo_lock);
				service.resetGpu();
				ordered_unlock(bo_lock);
			}
			ordered_unlock(job_lock);
			dtv_v3d_kq_let_go();
		}
		presents_done++;
		usleep(rnd(&rng, 600u));
	}
	return nullptr;
}

int main(int argc, char **argv)
{
	const uint64_t seed = argc > 2 ? strtoull(argv[2], nullptr, 0) : 1;
	pthread_t client[CLIENTS], presenter[2];
	bool overlap = true, irq = true;
	unsigned limit = 500; /* past it a thread sleeps for ever: SIGALRM ends the run */

	for (int i = 3; i < argc; i++) {
		overlap = strcmp(argv[i], "overlap=0") == 0 ? false : overlap;
		irq = strcmp(argv[i], "poll") == 0 ? false : irq;
		if (strncmp(argv[i], "limit=", 6) == 0)
			limit = (unsigned)strtoul(argv[i] + 6, nullptr, 0);
	}
	njobs = argc > 1 ? (uint32_t)strtoul(argv[1], nullptr, 0) + 1u : 3001u;
	alarm(limit);
	plan = (struct og_job *)calloc(njobs, sizeof(*plan));
	known = (struct known *)calloc(njobs, sizeof(*known));
	named_by = new std::vector<uint32_t>[DTV_V3D_MAX_BOS];
	for (uint32_t i = 0; i < njobs; i++)
		plan[i].id = i;
	og_start(&gpu, &dtv_v3d_hw_state, &ops, plan, njobs, irq);
	gpu.quiet = true;
	gpu.others = others;
	gpu.dropped = dropped;
	dtv_v3d_quota_init(&dtv_v3d_quota_state, DTV_V3D_MAX_BOS, 0, 0);
	job_lock = service.fJobLock = IOLockAlloc();
	bo_lock = service.fBoLock = IOLockAlloc();
	dtv_v3d_hw_state.csd_enabled = true;
	dtv_v3d_hw_set_prof(&dtv_v3d_hw_state, seed % 2u == 0u);
	dtv_v3d_queue_on = dtv_v3d_kq_start(&queue_ops, &service, 0u);
	if (!dtv_v3d_queue_on)
		return 1;
	if (overlap) { /* as DtvV3D::start() */
		dtv_v3d_hw_set_overlap(&dtv_v3d_hw_state, DtvV3D::binBeside, &service);
		dtv_v3d_kq_set_overlap(true);
	}
	for (uint32_t i = 0; i < 2u; i++)
		pthread_create(&presenter[i], nullptr, presenter_main, (void *)(uintptr_t)i);
	for (uint32_t i = 0; i < CLIENTS; i++)
		pthread_create(&client[i], nullptr, client_main,
			       (void *)(uintptr_t)(seed * 0x9e3779b97f4a7c15ULL + i * 12345u + 1u));
	for (uint32_t i = 0; i < CLIENTS; i++)
		pthread_join(client[i], nullptr);
	stop = true;
	for (uint32_t i = 0; i < 2u; i++)
		pthread_join(presenter[i], nullptr);
	dtv_v3d_kq_stop();
	CHECK(memories == 0u, "%u memories never given back", memories.load());
	CHECK(gpu.faults == 0u, "%u faults of the GPU", gpu.faults);
	CHECK(dtv_v3d_hw_state.early == nullptr && !gpu.bin.busy && !gpu.render.busy, "at the end");
	CHECK(presents_done > 5u, "%u presents", presents_done.load());
	printf("overlap: %u jobs ran, %u binned early, %u of them past the end of the one before, "
	       "%u binned again, %u failed; %u nudges; %u presents, %u beside a reset; %u resets\n",
	       jobs_ran, jobs_early, jobs_kept, jobs_again, jobs_failed, wakes.load(),
	       presents_done.load(), presents_reset.load(), gpu.resets);
	CHECK(overlap ? jobs_early > jobs_ran / 20u && jobs_kept != 0u
		      : jobs_early == 0u && jobs_kept == 0u,
	      "the overlap is %d", overlap);
	printf("%lu checks, %lu failed\n", checks.load(), failures.load());
	return failures != 0;
}
