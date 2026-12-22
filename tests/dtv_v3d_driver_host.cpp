/*
 * A few functions of the kernel's V3D service (iokit/Kernel/arm/DtvV3D.cpp), run on the host.
 * tests/test_dtv_v3d_driver.py cuts them out of the file as the patches leave it, unchanged,
 * into driver_parts.inc; what they call beside each other is faked here: a BO that is created,
 * the maintenance of a cache, the queue, the GPU.  The last line is "N checks, F failed".
 */
#include "dtv_v3d_queue_shim.h"

#define task_t shim_task_t
typedef void *shim_task_t;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef uint64_t addr64_t;
typedef int32_t SInt32;
#define kIOReturnNoMemory 5
#define kIOReturnBadArgument 6
#define kIOReturnNotFound 7
#define kIOReturnIOError 8
#define kIOReturnNotPermitted 9
#define kIODirectionNone 0
#define kIOMemoryMapperNone 0
#undef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000ULL

class DtvSurface
{
      public:
	int held = 0;
	void release(void)
	{
		held--;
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
#include "dtv_v3d_quota.h"

#define DTV_V3D_MAX_BO_BYTES (256ULL << 20)
#define MIB (1ULL << 20)

thread_local struct shim_self *shim_self;
struct IOLock *shim_lock;
struct shim_sleep *shim_sleeps;

static unsigned long checks, failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

/* A frame's memory: an unwired descriptor asked for its address is a panic in the kernel. */
class IOMemoryDescriptor
{
      public:
	int wired = 0, held = 0, wirings = 0;
	bool refuses = false;
	uint64_t first_page = 0;

	void retain(void)
	{
		held++;
	}
	void release(void);
	IOReturn prepare(int)
	{
		if (refuses)
			return kIOReturnNoMemory;
		wired++;
		wirings++;
		return kIOReturnSuccess;
	}
	IOReturn complete(int)
	{
		wired--;
		return kIOReturnSuccess;
	}
	addr64_t getPhysicalSegment(IOByteCount, IOByteCount *len, int)
	{
		CHECK(wired > 0 && held > 0);
		*len = 16384;
		return first_page << 12;
	}
};

static const uint64_t page_size = 16384;
static uint64_t available_pages;

static uint32_t memorystatus_get_available_page_count(void)
{
	return (uint32_t)available_pages;
}

class DtvV3D
{
      public:
	IOLock *fBoLock = nullptr;
	IOLock *fJobLock = nullptr;
	uint32_t fFlushSeq = 0;
	bool fImportMode = true;
	uint64_t fCsdJobs = 0, fCsdFailed = 0, fSubmits = 0, fImportSubmits = 0, fFlushedBytes = 0;

	void countJob(int)
	{
	}
	void profJob(DtvV3DUserClient *, struct dtv_v3d_prof_job *)
	{
	}
	void resetGpu(void);
	bool gpuReady(void);
	int runCL(DtvV3DUserClient *client, const struct drm_v3d_submit_cl *args,
		  const uint32_t *handles, uint32_t count, uint64_t entry);
	int runCSD(DtvV3DUserClient *client, const struct drm_v3d_submit_csd *args,
		   const uint32_t *handles, uint32_t count, uint64_t entry);
	IOReturn freeBO(DtvV3DUserClient *client, uint32_t handle);
	void giveBack(DtvV3DUserClient *client, bool freed);
	void releaseClientBOs(DtvV3DUserClient *client);

	IOReturn createBO(DtvV3DUserClient *client, struct drm_v3d_create_bo *args);
	IOReturn createCountedBO(DtvV3DUserClient *client, struct drm_v3d_create_bo *args);
	void flushPass(void);
	uint64_t flushImports(DtvV3DUserClient *client, const uint32_t *handles, uint32_t count,
			      uint32_t *importsOut);
	uint64_t flushAppleImports(DtvV3DUserClient *client, const uint32_t *handles,
				   uint32_t count, uint32_t *importsOut, bool after_job);
	IOReturn queueWaitSurface(uint32_t key, bool unknown_all, uint64_t timeout_ns);
	IOReturn waitSeq(DtvV3DUserClient *client, uint64_t seq, uint64_t timeout_ns);
	IOReturn waitBO(DtvV3DUserClient *client, struct drm_v3d_wait_bo *args);
};

static struct dtv_v3d_hw dtv_v3d_hw_state;
static DtvV3D *dtv_v3d_service;
static bool dtv_v3d_queue_on;
static uint32_t dtv_v3d_bo_key[DTV_V3D_MAX_BOS];
static struct dtv_v3d_quota dtv_v3d_quota_state;
static uint64_t dtv_v3d_refused;

struct dtv_v3d_refusal;
struct dtv_v3d_bo;
static struct dtv_v3d_client *dtv_v3d_client_of(DtvV3DUserClient *client);
static struct dtv_v3d_kq_conn *dtv_v3d_client_queue(DtvV3DUserClient *client);
static void dtv_v3d_log_quota(const struct dtv_v3d_refusal *refusal);
static uint64_t dtv_v3d_maintain(IOLock *lock, const struct dtv_v3d_bo *slot, bool clean_only);
extern struct dtv_v3d_bo dtv_v3d_bo_table[DTV_V3D_MAX_BOS];

/* The GPU and what the driver tells of it. */
#define DTV_V3D_FIRST_CLIENT_HANDLE 2u
#define DTV_V3D_GIVE_BACK 64u
#define DTV_V3D_RESET_AGAIN_US 1000000u
#define DTV_V3D_LOG_SUBMITS_EVERY 1000000u
#define DTV_V3D_JOBTIME_NAME 24
static bool dtv_v3d_blocked, dtv_v3d_orphans;
static uint64_t dtv_v3d_blocked_until;
static char dtv_v3d_jobtime_name[DTV_V3D_JOBTIME_NAME];
static uint32_t dtv_v3d_jobtime_logged, dtv_v3d_jobtime_max;
static int32_t dtv_v3d_csd_logged, dtv_v3d_csd_failed_logged;
static uint64_t now_us;

static uint64_t dtv_v3d_now_us(void)
{
	return now_us;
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
static void dtv_v3d_bo_gone(uint32_t);
static void dtv_v3d_surface_drop(const struct dtv_v3d_surface_ops *, struct dtv_v3d_surface *);

static int fake_unmap(uint32_t gpu_offset, uint32_t npages);
static int fake_flush(void);
static int fake_reset(void);
static int fake_job(void);
#define dtv_v3d_hw_unmap_bo(hw, offset, npages) fake_unmap(offset, npages)
#define dtv_v3d_hw_flush_pending(hw) fake_flush()
#define dtv_v3d_hw_reset(hw) fake_reset()
#define dtv_v3d_hw_submit_cl(hw, args) ((void)(args), fake_job())
#define dtv_v3d_hw_submit_csd(hw, args) ((void)(args), fake_job())

#include "driver_parts.inc"

struct dtv_v3d_bo dtv_v3d_bo_table[DTV_V3D_MAX_BOS];

class DtvV3DUserClient
{
      public:
	struct dtv_v3d_client fClient = {};
	struct dtv_v3d_kq_conn fQueue = {};
};

static struct dtv_v3d_client *dtv_v3d_client_of(DtvV3DUserClient *client)
{
	return &client->fClient;
}

static struct dtv_v3d_kq_conn *dtv_v3d_client_queue(DtvV3DUserClient *client)
{
	return &client->fQueue;
}

static DtvV3D service;
static int holds;

static bool unlocked(IOLock *lock)
{
	if (pthread_mutex_trylock(&lock->mutex) != 0)
		return false;
	pthread_mutex_unlock(&lock->mutex);
	return true;
}

/* ---- What the functions call ------------------------------------------------------------------
 */

static int refusal_lines;

static void dtv_v3d_log_quota(const struct dtv_v3d_refusal *refusal)
{
	refusal_lines += refusal->log;
}

static uint32_t created;
static bool creation_fails;
static DtvV3DUserClient *second; /* a thread that creates while the first allocates */
static uint32_t second_size;
static IOReturn second_answer;

/* Its pages are taken at the end of the call: what is available says nothing of it before. */
IOReturn DtvV3D::createBO(DtvV3DUserClient *, struct drm_v3d_create_bo *args)
{
	CHECK(unlocked(fBoLock));
	created++;
	if (second != nullptr) {
		struct drm_v3d_create_bo other = {};
		DtvV3DUserClient *client = second;

		second = nullptr;
		other.size = second_size;
		second_answer = createCountedBO(client, &other);
	}
	if (creation_fails)
		return kIOReturnNoMemory;
	available_pages -= dtv_v3d_wired_bytes(args->size) / page_size;
	return kIOReturnSuccess;
}

static uint32_t cleaned[8], flushed[8];

static uint64_t dtv_v3d_maintain(IOLock *lock, const struct dtv_v3d_bo *slot, bool clean_only)
{
	CHECK(!unlocked(lock));
	(clean_only ? cleaned : flushed)[slot - dtv_v3d_bo_table]++;
	return slot->size;
}

static struct {
	uint32_t calls;
	enum dtv_v3d_kq_what what;
	uint64_t which, timeout_ns;
	const struct dtv_v3d_kq_conn *conn;
	IOReturn answer;
} waited;
static uint32_t errors_taken;

IOReturn dtv_v3d_kq_wait(struct dtv_v3d_kq_conn *conn, enum dtv_v3d_kq_what what, uint64_t which,
			 uint64_t timeout_ns)
{
	CHECK(unlocked(service.fBoLock));
	waited.calls++;
	waited.conn = conn;
	waited.what = what;
	waited.which = which;
	waited.timeout_ns = timeout_ns;
	return waited.answer;
}

/* A job of every connection has failed. */
int dtv_v3d_kq_take_error(struct dtv_v3d_kq_conn *)
{
	errors_taken++;
	return -5;
}

/* The GPU: its MMU forgets the pages of an unmapped BO at the flush, and not before. */
static uint32_t gpu_jobs, gpu_flushes, gpu_resets, early_jobs, early_releases, locked_releases;
static bool flush_fails, reset_fails;
static uint32_t unmapped[DTV_V3D_MAX_BOS]; /* by gpu_offset, a page a BO here */

static int fake_unmap(uint32_t gpu_offset, uint32_t npages)
{
	CHECK(!unlocked(service.fBoLock) && !unlocked(service.fJobLock));
	CHECK(npages == 1 && unmapped[gpu_offset >> 12]++ == 0);
	dtv_v3d_hw_state.flush_wanted = true;
	return 0;
}

static int fake_flush(void)
{
	CHECK(!unlocked(service.fBoLock) && !unlocked(service.fJobLock));
	if (!dtv_v3d_hw_state.flush_wanted)
		return 0;
	gpu_flushes++;
	if (flush_fails)
		return DTV_V3D_ERR_TIMEOUT;
	dtv_v3d_hw_state.flush_wanted = false;
	return 0;
}

static int fake_reset(void)
{
	CHECK(!unlocked(service.fBoLock) && !unlocked(service.fJobLock));
	gpu_resets++;
	if (reset_fails)
		return DTV_V3D_ERR_TIMEOUT;
	dtv_v3d_hw_state.flush_wanted = false;
	return 0;
}

static int fake_job(void)
{
	CHECK(!unlocked(service.fJobLock));
	gpu_jobs++;
	early_jobs += dtv_v3d_hw_state.flush_wanted || dtv_v3d_blocked;
	return 0;
}

static void released(void)
{
	early_releases += dtv_v3d_hw_state.flush_wanted || dtv_v3d_blocked;
	locked_releases += !unlocked(service.fBoLock) || !unlocked(service.fJobLock) || holds != 0;
}

void IOMemoryDescriptor::release(void)
{
	held--;
	released();
}

static void dtv_v3d_surface_drop(const struct dtv_v3d_surface_ops *, struct dtv_v3d_surface *s)
{
	s->md->release();
}

static uint32_t slots_emptied;

static void dtv_v3d_bo_gone(uint32_t)
{
	slots_emptied++;
}

/* The queue: the BOs freed, all of them ready. */
static struct dtv_v3d_queue_bo *freed_list;
static bool queue_closed, bos_kept;

void dtv_v3d_kq_hold(void)
{
	holds++;
}
void dtv_v3d_kq_let_go(void)
{
	holds--;
}
void dtv_v3d_kq_keep_bos(bool keep)
{
	bos_kept = keep;
}
void dtv_v3d_kq_close(struct dtv_v3d_kq_conn *)
{
	queue_closed = true;
	freed_list = nullptr;
}
bool dtv_v3d_kq_free_bo(struct dtv_v3d_kq_conn *, struct dtv_v3d_queue_bo *bo)
{
	if (queue_closed)
		return false;
	bo->next = freed_list;
	freed_list = bo;
	return true;
}
struct dtv_v3d_queue_bo *dtv_v3d_kq_freed_bo(void)
{
	struct dtv_v3d_queue_bo *bo = bos_kept || holds != 0 ? nullptr : freed_list;

	if (bo != nullptr)
		freed_list = bo->next;
	return bo;
}

/* ---- The tests --------------------------------------------------------------------------------
 */

static IOReturn create(DtvV3DUserClient *client, uint32_t size, uint32_t flags = 0)
{
	struct drm_v3d_create_bo args = {};

	args.size = size;
	args.flags = flags;
	return service.createCountedBO(client, &args);
}

static void quota(uint32_t reserve, uint32_t mem_mib, uint64_t above_floor)
{
	dtv_v3d_quota_init(&dtv_v3d_quota_state, 100, reserve, mem_mib);
	available_pages = (DTV_V3D_QUOTA_FLOOR_BYTES + above_floor) / page_size;
	created = 0;
	refusal_lines = 0;
}

/* Two threads that create at once: the pages of the first are not taken yet. */
static void test_two_creations(void)
{
	DtvV3DUserClient a, b;

	quota(0, 1024, 10 * MIB);
	second = &b;
	second_size = 6 * MIB;
	CHECK(create(&a, 6 * MIB) == kIOReturnSuccess);
	CHECK(second_answer == kIOReturnNoMemory);
	CHECK(b.fClient.quota.handles == 0 && b.fClient.quota.bytes == 0);
	/* Its pages taken, it is not counted twice. */
	CHECK(create(&b, 4 * MIB) == kIOReturnSuccess);
	CHECK(create(&b, 16384) == kIOReturnNoMemory);

	/* Both fit: both are made. */
	quota(0, 1024, 10 * MIB);
	second = &b;
	second_size = 4 * MIB;
	CHECK(create(&a, 6 * MIB) == kIOReturnSuccess);
	CHECK(second_answer == kIOReturnSuccess);

	/* The window server's count too: the floor is of the whole kernel. */
	quota(0, 1024, 10 * MIB);
	a.fClient.quota.window_server = true;
	second = &b;
	second_size = 6 * MIB;
	CHECK(create(&a, 6 * MIB) == kIOReturnSuccess);
	CHECK(second_answer == kIOReturnNoMemory);
	a.fClient.quota.window_server = false;

	/* One that failed leaves nothing. */
	quota(0, 1024, 10 * MIB);
	creation_fails = true;
	CHECK(create(&a, 10 * MIB) == kIOReturnNoMemory);
	creation_fails = false;
	CHECK(create(&a, 10 * MIB) == kIOReturnSuccess);
	printf("test_two_creations\n");
}

/* A bad argument is no refusal: its own answer, no line, nothing counted. */
static void test_bad_creations(void)
{
	DtvV3DUserClient a;

	quota(99, 1024, 10 * MIB);
	CHECK(create(&a, 16384) == kIOReturnSuccess); /* the only handle that is not reserved */
	created = 0;
	CHECK(create(&a, 0) == kIOReturnBadArgument);
	CHECK(create(&a, 4096, 1) == kIOReturnBadArgument);
	CHECK(create(&a, (uint32_t)DTV_V3D_MAX_BO_BYTES + 1) == kIOReturnBadArgument);
	CHECK(create(&a, UINT32_MAX) == kIOReturnBadArgument);
	CHECK(refusal_lines == 0 && !a.fClient.refusal_logged && created == 0);
	CHECK(a.fClient.quota.handles == 1);
	CHECK(create(&a, 4096) == kIOReturnNoMemory);
	CHECK(refusal_lines == 1 && created == 0);
	CHECK(create(&a, 4096) == kIOReturnNoMemory);
	CHECK(refusal_lines == 1);
	quota(0, 0, 0);
	CHECK(create(&a, (uint32_t)DTV_V3D_MAX_BO_BYTES) == kIOReturnSuccess && created == 1);
	printf("test_bad_creations\n");
}

static uint64_t pass(DtvV3DUserClient *client, const uint32_t *handles, uint32_t count, bool after)
{
	uint32_t imports = 0, apple = 0;
	uint64_t done;

	memset(cleaned, 0, sizeof(cleaned));
	memset(flushed, 0, sizeof(flushed));
	done = service.flushImports(client, handles, count, &imports);
	done += service.flushAppleImports(client, handles, count, &apple, after);
	CHECK(imports == 3 && apple == 2);
	return done;
}

/* bo_handles[] may name a surface twice: its caches are maintained once before the job and
 * once after it.  Handles 3 and 5 are Apple's surfaces, 4 is one of ours, 6 is another's. */
static void test_flush_once(void)
{
	static const uint32_t handles[] = {3, 5, 3, 0, 4, 3, 5, 9999999, 6, 4, 2};
	const uint32_t count = sizeof(handles) / sizeof(handles[0]);
	static const struct dtv_v3d_surface_ops ops = {};
	DtvV3DUserClient a, b;

	memset(dtv_v3d_bo_table, 0, sizeof(dtv_v3d_bo_table));
	for (uint32_t h = 2; h < 7; h++) {
		struct dtv_v3d_bo *slot = &dtv_v3d_bo_table[h];

		slot->in_use = true;
		slot->owner = h == 6 ? &b : &a;
		slot->size = 1u << (4 * h);
		slot->is_import = slot->cpu_cached = h != 2;
		slot->apple_ops = h == 3 || h >= 5 ? &ops : nullptr;
		dtv_v3d_import_open(&slot->import_state, 0);
	}
	service.fFlushSeq = UINT32_MAX - 5; /* the stamp wraps on the way */
	for (uint32_t job = 0; job < 6; job++) {
		dtv_v3d_import_again(&dtv_v3d_bo_table[5].import_state, job); /* one more seed */
		CHECK(pass(&a, handles, count, false) ==
		      0x10000u + (job == 0 ? 0x101000u : 0x000000u));
		CHECK(cleaned[3] == (job == 0) && flushed[3] == 0);
		CHECK(cleaned[5] == (job == 0) && flushed[5] == 0);
		CHECK(flushed[4] == 1 && cleaned[4] == 0);
		CHECK(pass(&a, handles, count, true) == 0x111000u);
		CHECK(flushed[3] == 1 && flushed[4] == 1 && flushed[5] == 1);
		CHECK(cleaned[3] + cleaned[5] + cleaned[6] + flushed[6] + flushed[2] == 0);
	}
	printf("test_flush_once\n");
}

/* WAIT_BO says busy or not, and leaves a failure to WAIT_SEQ. */
static void test_wait_bo(void)
{
	DtvV3DUserClient a, b;
	struct drm_v3d_wait_bo args = {};

	memset(dtv_v3d_bo_table, 0, sizeof(dtv_v3d_bo_table));
	dtv_v3d_bo_table[3].in_use = true;
	dtv_v3d_bo_table[3].owner = &a;
	dtv_v3d_bo_table[3].queue_seq = 77;
	args.handle = 3;
	args.timeout_ns = 5;
	dtv_v3d_queue_on = true;
	for (uint32_t key = 0; key < 2; key++) {
		dtv_v3d_bo_key[3] = key * 1234;
		errors_taken = 0;
		waited.answer = kIOReturnSuccess;
		CHECK(service.waitBO(&a, &args) == kIOReturnSuccess && errors_taken == 0);
		CHECK(waited.conn == &a.fQueue && waited.timeout_ns == 5);
		CHECK(waited.what == (key ? DTV_V3D_KQ_KEY : DTV_V3D_KQ_JOB));
		CHECK(waited.which == (key ? 1234 : 77));
		waited.answer = kIOReturnTimeout;
		CHECK(service.waitBO(&a, &args) == kIOReturnTimeout && errors_taken == 0);
		CHECK(service.waitSeq(&a, 77, 5) == kIOReturnTimeout && errors_taken == 0);
		waited.answer = kIOReturnSuccess;
		CHECK(service.waitSeq(&a, 77, 5) == kIOReturnIOError && errors_taken == 1);
		CHECK(service.waitSeq(&a, 0, 5) == kIOReturnSuccess && errors_taken == 1);
	}
	waited.calls = 0;
	CHECK(service.waitBO(&b, &args) == kIOReturnNotFound && waited.calls == 0);
	dtv_v3d_queue_on = false;
	CHECK(service.waitBO(&a, &args) == kIOReturnSuccess && waited.calls == 0);
	printf("test_wait_bo\n");
}

/* The framebuffer kext's wait before the processor reads a frame. */
static void test_wait_surface(void)
{
	IOMemoryDescriptor frame;

	memset(dtv_v3d_bo_key, 0, sizeof(dtv_v3d_bo_key));
	dtv_v3d_bo_key[4000] = 1234;
	frame.first_page = 1234;
	waited.calls = 0;
	waited.answer = kIOReturnSuccess;

	dtv_v3d_service = nullptr;
	dtv_v3d_queue_on = true;
	dtv_v3d_hw_state.started = true;
	CHECK(dtv_v3d_wait_surface(&frame, 100) == 0);
	dtv_v3d_service = &service;
	dtv_v3d_queue_on = false;
	CHECK(dtv_v3d_wait_surface(&frame, 100) == 0);
	CHECK(waited.calls == 0 && frame.wirings == 0);

	dtv_v3d_queue_on = true;
	CHECK(dtv_v3d_wait_surface(nullptr, 100) == EINVAL);
	CHECK(dtv_v3d_wait_surface(&frame, 100) == 0);
	CHECK(waited.calls == 1 && waited.conn == nullptr && waited.what == DTV_V3D_KQ_KEY);
	CHECK(waited.which == 1234 && waited.timeout_ns == 100 * NSEC_PER_MSEC);
	waited.answer = kIOReturnTimeout;
	CHECK(dtv_v3d_wait_surface(&frame, 100) == ETIMEDOUT);
	/* A surface no BO is: nothing to wait for, whatever is queued. */
	frame.first_page = 1235;
	CHECK(dtv_v3d_wait_surface(&frame, 100) == 0);
	frame.first_page = 0;
	CHECK(dtv_v3d_wait_surface(&frame, 100) == 0);
	CHECK(waited.calls == 2);
	frame.refuses = true;
	CHECK(dtv_v3d_wait_surface(&frame, 100) == ENOMEM);
	CHECK(frame.wired == 0 && frame.held == 0);

	/* A present waits for every job then. */
	CHECK(service.queueWaitSurface(1235, true, UINT64_MAX) == kIOReturnTimeout);
	CHECK(waited.what == DTV_V3D_KQ_ALL && waited.timeout_ns == UINT64_MAX);
	printf("test_wait_surface\n");
}

static IOMemoryDescriptor memory[300];

/* BOs 2 and up, one page each; every third one is an Apple surface. */
static void fill(DtvV3DUserClient *client, uint32_t count)
{
	static const struct dtv_v3d_surface_ops ops = {};

	memset(dtv_v3d_bo_table, 0, sizeof(dtv_v3d_bo_table));
	memset(unmapped, 0, sizeof(unmapped));
	client->fClient.quota.handles = count;
	client->fClient.quota.bytes = 0;
	for (uint32_t i = 0; i < count; i++) {
		struct dtv_v3d_bo *slot = &dtv_v3d_bo_table[2 + i];

		memory[i].held = 1;
		slot->memory = &memory[i];
		slot->owner = client;
		slot->gpu_offset = (2 + i) << 12;
		slot->npages = 1;
		slot->in_use = true;
		slot->is_import = true;
		if (i % 3 == 0) {
			slot->apple_ops = &ops;
			slot->apple.md = &memory[i];
		}
	}
	dtv_v3d_queue_on = true;
	dtv_v3d_hw_state.flush_wanted = false;
	dtv_v3d_blocked = dtv_v3d_orphans = bos_kept = queue_closed = false;
	flush_fails = reset_fails = false;
	gpu_jobs = gpu_flushes = gpu_resets = early_jobs = early_releases = locked_releases = 0;
	slots_emptied = 0;
	now_us = 5;
}

static int still_held(uint32_t count)
{
	int held = 0;

	for (uint32_t i = 0; i < count; i++) {
		CHECK(memory[i].held == 0 || memory[i].held == 1);
		held += memory[i].held;
	}
	return held;
}

/* No job starts with a flush to do, and none on a GPU that could not be reset. */
static void test_flush_before_job(void)
{
	struct drm_v3d_submit_cl cl = {};
	struct drm_v3d_submit_csd csd = {};
	DtvV3DUserClient a;

	fill(&a, 0);
	for (int i = 0; i < 2; i++) {
		auto job = [&] {
			return i == 0 ? service.runCL(&a, &cl, nullptr, 0, 0)
				      : service.runCSD(&a, &csd, nullptr, 0, 0);
		};

		fill(&a, 0);
		CHECK(job() == 0 && gpu_jobs == 1 && gpu_flushes == 0);
		dtv_v3d_hw_state.flush_wanted = true;
		CHECK(job() == 0 && gpu_jobs == 2 && gpu_flushes == 1 && early_jobs == 0);
		/* The flush fails: a reset. That fails: no job, nor a reset before a second. */
		dtv_v3d_hw_state.flush_wanted = flush_fails = true;
		CHECK(job() == 0 && gpu_jobs == 3 && gpu_resets == 1 && !dtv_v3d_blocked);
		dtv_v3d_hw_state.flush_wanted = reset_fails = true;
		CHECK(job() == DTV_V3D_ERR_IO && gpu_jobs == 3 && gpu_resets == 2);
		CHECK(dtv_v3d_blocked && bos_kept);
		reset_fails = false;
		CHECK(job() == DTV_V3D_ERR_IO && gpu_jobs == 3 && gpu_resets == 2);
		now_us += DTV_V3D_RESET_AGAIN_US;
		CHECK(job() == 0 && gpu_jobs == 4 && gpu_resets == 3);
		CHECK(!dtv_v3d_blocked && !bos_kept && early_jobs == 0);
		/* Without the queue nothing is looked at. */
		dtv_v3d_queue_on = false;
		dtv_v3d_hw_state.flush_wanted = true;
		CHECK(job() == 0 && gpu_resets == 3);
		CHECK(unlocked(service.fJobLock) && unlocked(service.fBoLock));
	}
	printf("test_flush_before_job\n");
}

/* The memory goes back after the flush and without a lock: freed, or left by a close. */
static void test_give_back(void)
{
	DtvV3DUserClient a, b;

	static const uint32_t counts[] = {1, 63, 64, 65, 200};
	for (uint32_t count : counts) {
		fill(&a, count);
		for (uint32_t i = 0; i < count; i++)
			CHECK(service.freeBO(&a, 2 + i) == kIOReturnSuccess);
		CHECK(service.freeBO(&a, 2) == kIOReturnNotFound); /* freed already */
		CHECK(still_held(count) == (int)count);
		service.giveBack(nullptr, true);
		CHECK(still_held(count) == 0 && slots_emptied == count);
		CHECK(gpu_flushes == (count + 63) / 64);
		CHECK(early_releases == 0 && locked_releases == 0);
		CHECK(a.fClient.quota.handles == 0);

		fill(&a, count);
		dtv_v3d_bo_table[2].owner = &b;
		service.releaseClientBOs(&a);
		CHECK(still_held(count) == 1 && memory[0].held == 1);
		CHECK(slots_emptied == count - 1 && holds == 0);
		CHECK(early_releases == 0 && locked_releases == 0 && !dtv_v3d_orphans);
	}
	/* A free that comes after the close says so: the close gives the BO back. */
	fill(&a, 1);
	queue_closed = true;
	CHECK(service.freeBO(&a, 2) == kIOReturnNotOpen);
	service.releaseClientBOs(&a);
	CHECK(still_held(1) == 0);
	printf("test_give_back\n");
}

/* The GPU cannot be made to forget the pages: they are nobody's until it is reset. */
static void test_blocked(void)
{
	DtvV3DUserClient a;

	for (int freed = 0; freed < 2; freed++) {
		fill(&a, 200);
		flush_fails = reset_fails = true;
		if (freed) {
			for (uint32_t i = 0; i < 200; i++)
				CHECK(service.freeBO(&a, 2 + i) == kIOReturnSuccess);
			service.giveBack(nullptr, true);
			CHECK(dtv_v3d_blocked && dtv_v3d_orphans);
		}
		service.releaseClientBOs(&a);
		CHECK(dtv_v3d_blocked && dtv_v3d_orphans && still_held(200) == 200);
		CHECK(gpu_resets == 1 && a.fClient.quota.handles == 0);
		for (uint32_t h = 2; h < 202; h++)
			CHECK(dtv_v3d_bo_table[h].in_use && dtv_v3d_bo_table[h].owner == nullptr);
		service.giveBack(nullptr, false);
		CHECK(still_held(200) == 200 && dtv_v3d_orphans);

		flush_fails = reset_fails = false;
		now_us += DTV_V3D_RESET_AGAIN_US;
		CHECK(service.runCSD(&a, nullptr, nullptr, 0, 0) == 0 && !dtv_v3d_blocked);
		service.giveBack(nullptr, false);
		CHECK(still_held(200) == 0 && !dtv_v3d_orphans && slots_emptied == 200);
		CHECK(early_releases == 0 && locked_releases == 0 && holds == 0);
	}
	printf("test_blocked\n");
}

int main(void)
{
	service.fBoLock = IOLockAlloc();
	service.fJobLock = IOLockAlloc();
	test_two_creations();
	test_bad_creations();
	test_flush_once();
	test_wait_bo();
	test_wait_surface();
	test_flush_before_job();
	test_give_back();
	test_blocked();
	IOLockFree(service.fJobLock);
	IOLockFree(service.fBoLock);
	printf("%lu checks, %lu failed\n", checks, failures);
	return failures != 0;
}
