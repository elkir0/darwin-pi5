/*
 * A few functions of the kernel's V3D service (iokit/Kernel/arm/DtvV3D.cpp), run on the host.
 * tests/test_dtv_v3d_driver.py cuts them out of the file as the patches leave it, unchanged,
 * into driver_parts.inc; what they call beside each other is faked here: a BO that is created,
 * the maintenance of a cache, the queue, the GPU, and the presents (the source table, the
 * blit, the buffers of the display's) with their locks traced.  What a job writes in a surface
 * and the presents of a part of a frame (dtvfbdamage) are here when the patches give the kernel
 * dtv_v3d_damage.h.  The last line is "N checks, F failed".
 */
#include "dtv_v3d_queue_shim.h"

#include <string>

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
#define kIOReturnUnsupported 10
#define kIODirectionNone 0
#define kIOMemoryMapperNone 0
#define IOMallocData(size) malloc(size)
#undef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000ULL

/* libkern/OSAtomic.h: the value before the one added to it. */
static inline SInt32 OSIncrementAtomic(volatile SInt32 *value)
{
	return __sync_fetch_and_add(value, 1);
}

class IOMemoryDescriptor;
struct dtv_v3d_present_dst;

/* A surface as DtvV3D::copySurface reads it. */
class DtvSurface
{
      public:
	int held = 0;
	uint32_t bytesPerElement = 4, elementWidth = 1, elementHeight = 1, planeCount = 0;
	uint32_t width = 0, height = 0, bytesPerRow = 0;
	uint64_t offset = 0;
	IOMemoryDescriptor *memory = nullptr;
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
	bool no_pages = false;   /* a page the GPU cannot map */
	bool buffered = false;   /* an IOBufferMemoryDescriptor: cached memory */
	uint64_t length = 0;
	uint64_t first_page = 0;

	void retain(void)
	{
		held++;
	}
	void release(void);
	uint64_t getLength(void) const
	{
		return length;
	}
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
class IOBufferMemoryDescriptor : public IOMemoryDescriptor
{
};
/* What OSDynamicCast answers here: whether the descriptor is a buffer's. */
#define OSDynamicCast(type, obj)																	   \
	(((obj) != nullptr && (obj)->buffered) ? (type *)(obj) : nullptr)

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
	void profJob(DtvV3DUserClient *, struct dtv_v3d_prof_job *job);
	void resetGpu(void);
	bool gpuReady(void);
	int runCL(DtvV3DUserClient *client, const struct drm_v3d_submit_cl *args,
		  const uint32_t *handles, uint32_t count, uint64_t entry);
	int runCSD(DtvV3DUserClient *client, const struct drm_v3d_submit_csd *args,
		   const uint32_t *handles, uint32_t count, uint64_t entry,
		   struct dtv_v3d_csd_slice *slice);
	IOReturn freeBO(DtvV3DUserClient *client, uint32_t handle);
	void giveBack(DtvV3DUserClient *client, bool freed);
	void releaseClientBOs(DtvV3DUserClient *client);
#if defined(DTV_V3D_OVERLAP)
	bool fJobKept = false;
	uint32_t fEarlyImports = 0;
	uint64_t fEarlyFlushed = 0;
	static int queueRun(void *ctx, struct dtv_v3d_kq_conn *conn, struct dtv_v3d_kq_job *job);
	static void queueNudge(void *ctx);
	static void binBeside(void *ctx);
	bool keepForNext(void);
#endif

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

	/* The presents (dtvfbgpu). */
	bool fHasFb = false;
	struct dtv_v3d_fb fFbInfo = {};
	uint64_t fPresents = 0, fPresentFailed = 0;
	uint32_t fPresentMode = 0;
	IOLock *fPresentLock = nullptr;
	int copySurface(DtvSurface *src, DtvSurface *dst, uint64_t *flush_ns, uint64_t *tfu_ns);
	int present(const struct dtv_v3d_present_dst *dst, uint32_t flags, IOMemoryDescriptor *src,
		    uint64_t offset, uint32_t stride, uint32_t width, uint32_t height,
		    uint64_t *clean_ns, uint64_t *wait_ns, uint64_t *copy_ns);
	int presentTo(uint32_t index, uint32_t flags, IOMemoryDescriptor *src, uint64_t offset,
		      uint32_t stride, uint32_t width, uint32_t height, uint64_t *clean_ns,
		      uint64_t *wait_ns, uint64_t *copy_ns);
	int presentTarget(uint32_t index, IOMemoryDescriptor *dst, uint32_t stride, uint32_t width,
			  uint32_t height);
#ifdef DTV_V3D_DAMAGE_H
	int presentPart(uint32_t index, uint32_t flags, IOMemoryDescriptor *src, uint64_t offset,
			uint32_t stride, uint32_t width, uint32_t height,
			const struct dtv_v3d_rect *part, uint32_t parts, uint64_t *clean_ns,
			uint64_t *wait_ns, uint64_t *copy_ns);
	IOReturn submitCL(DtvV3DUserClient *client, const struct drm_v3d_submit_cl *args);
	IOReturn submitCSD(DtvV3DUserClient *client, const struct drm_v3d_submit_csd *args);
	IOReturn submitQueued(DtvV3DUserClient *client, const struct drm_v3d_submit_cl *cl,
			      const struct drm_v3d_submit_csd *csd, uint64_t *seqOut);
	IOReturn surfaceSeed(DtvV3DUserClient *client, uint64_t surface_id, uint64_t seed);
	void takeDamage(uint32_t page, struct dtv_v3d_damage *out);
#endif
};

static struct dtv_v3d_hw dtv_v3d_hw_state;
static DtvV3D *dtv_v3d_service;
static bool dtv_v3d_queue_on;
static uint32_t dtv_v3d_bo_key[DTV_V3D_MAX_BOS];
static uint32_t dtv_v3d_csd_slice_ms; /* dtvgpu_slice=N: the target in ms, 0: a job runs whole */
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
static bool log_once; /* the next question of dtv_v3d_may_log() says yes: a line is looked at */
static bool dtv_v3d_may_log(int32_t *, bool *last)
{
	*last = false;
	if (log_once) {
		log_once = false;
		return true;
	}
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
static int fake_csd_job(const struct drm_v3d_submit_csd *args);
static void note_job_flags(const struct drm_v3d_submit_cl *args);
#define dtv_v3d_hw_unmap_bo(hw, offset, npages) fake_unmap(offset, npages)
#define dtv_v3d_hw_flush_pending(hw) fake_flush()
#define dtv_v3d_hw_reset(hw) fake_reset()
#define dtv_v3d_hw_submit_cl(hw, args) (note_job_flags(args), fake_job())
#define dtv_v3d_hw_submit_csd(hw, args) fake_csd_job(args)

#if defined(DTV_V3D_OVERLAP)
/* The overlap (dtvgpu_overlap=1): the core's side of it, and the wake-up of the worker. */
static int32_t dtv_v3d_queue_failed_logged;
static int dtv_v3d_wait_event;
typedef const void *event_t;
static uint32_t wakeups, nudges;
static bool fake_is_early(const struct drm_v3d_submit_cl *args);
static int fake_finish_cl(const struct drm_v3d_submit_cl *args);
static int fake_bin_beside(const struct drm_v3d_submit_cl *args);
static void fake_finish_bin(void);
#define thread_wakeup(event) ((void)(event), (void)wakeups++)
#define dtv_v3d_hw_nudge(hw) ((void)nudges++)
#define dtv_v3d_hw_is_early(hw, args) fake_is_early(args)
#define dtv_v3d_hw_finish_cl(hw, args) fake_finish_cl(args)
#define dtv_v3d_hw_bin_beside(hw, args) fake_bin_beside(args)
#define dtv_v3d_hw_bin_runs(hw) (early_runs)
#define dtv_v3d_hw_finish_bin(hw) fake_finish_bin()
static struct dtv_v3d_kq_job *next_job; /* what the queue gives to bin beside a render */
static const struct drm_v3d_submit_cl *early_args; /* what the core has of it */
static bool early_runs;                 /* its bin is on the core still */
static int early_status;                /* what its job answers */
static bool present_waits, bin_hangs;
#endif

/* ---- The locks of the presents ------------------------------------------------------------------
 * In the order of DtvV3DQueue.h: fJobLock -> fPresentLock -> fBoLock.  A lock this thread
 * holds taken again, one it does not hold released, or one taken under a lock that comes
 * after it in the order ends the run at once: an IOLock would deadlock, and a path of
 * DtvV3D::present() would hold other than it says.  Every take and release leaves a word
 * in the trace (J+, J-, P+, P-, B+, B-), as the queue's worker held (H) and let go (G)
 * does; a scenario compares the trace with what it expects. */

enum : unsigned { HELD_JOB = 1u, HELD_PRESENT = 2u, HELD_BO = 4u };
static thread_local unsigned held_locks;
static IOLock *job_lock, *present_lock, *bo_lock;
static std::string trace; /* the words so far, each followed by a space */
static uint32_t log_lines; /* what the functions logged: how many lines, the first, the last */
static std::string log_first, log_last;

static void __attribute__((format(printf, 1, 2))) note(const char *format, ...)
{
	char word[96];
	va_list ap;

	va_start(ap, format);
	vsnprintf(word, sizeof(word), format, ap);
	va_end(ap);
	trace += word;
	trace += ' ';
}

static std::string so_far(void)
{
	return trace.empty() ? trace : trace.substr(0, trace.size() - 1);
}

static void forgot(void)
{
	trace.clear();
	log_lines = 0;
	log_first.clear();
	log_last.clear();
}

static unsigned lock_bit(IOLock *lock)
{
	if (lock == job_lock && lock != nullptr) {
		return HELD_JOB;
	}
	if (lock == present_lock && lock != nullptr) {
		return HELD_PRESENT;
	}
	return lock == bo_lock && lock != nullptr ? HELD_BO : 0u;
}

static char lock_of(unsigned bit)
{
	return bit == HELD_JOB ? 'J' : bit == HELD_PRESENT ? 'P' : 'B';
}

static void __attribute__((noreturn)) lock_fault(const char *what, unsigned bit)
{
	printf("FAIL lock: %c: %s; the trace so far: %s\n", lock_of(bit), what, so_far().c_str());
	abort();
}

/* fJobLock is the outermost; fPresentLock is taken under fJobLock alone, never fBoLock. */
static void traced_lock(IOLock *lock)
{
	unsigned bit = lock_bit(lock);

	if (bit != 0u) {
		if ((held_locks & bit) != 0u) {
			lock_fault("taken again", bit);
		}
		if (bit == HELD_JOB ? held_locks != 0u :
		    bit == HELD_PRESENT && (held_locks & HELD_BO) != 0u) {
			lock_fault("taken out of order", bit);
		}
		held_locks |= bit;
		note("%c+", lock_of(bit));
	}
	pthread_mutex_lock(&lock->mutex);
}

static void traced_unlock(IOLock *lock)
{
	unsigned bit = lock_bit(lock);

	if (bit != 0u) {
		if ((held_locks & bit) == 0u) {
			lock_fault("released, not held", bit);
		}
		held_locks &= ~bit;
		note("%c-", lock_of(bit));
	}
	pthread_mutex_unlock(&lock->mutex);
}

#define IOLockLock(lock) traced_lock(lock)
#define IOLockUnlock(lock) traced_unlock(lock)

static void __attribute__((format(printf, 1, 2))) noted_log(const char *format, ...)
{
	char line[320];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	std::string text(line);

	while (!text.empty() && text.back() == '\n') {
		text.pop_back();
	}
	if (log_lines++ == 0) {
		log_first = text;
	}
	log_last = text;
}
#define IOLog(...) noted_log(__VA_ARGS__)

/* ---- What a present calls ----------------------------------------------------------------------- */

static int fake_present_source(void *source, uint64_t length, uint32_t *gpu, uint32_t *npages,
			       bool *hit);
static int fake_present_blit(uint64_t offset, uint32_t src_gpu, uint32_t src_stride,
			     uint32_t width, uint32_t height, uint32_t dst_gpu,
			     uint32_t dst_stride, uint64_t *clean_bytes, uint64_t *clean_us,
			     uint64_t *copy_us);
static int fake_map_bo(const uint32_t *pfns, uint32_t npages, uint32_t *gpu);
static bool fake_may_run_beside(void);
static void other_takes(IOLock *lock);
static void other_gives(IOLock *lock);
static int fake_tfu_copy(uint32_t src_gpu, uint32_t src_stride, uint32_t dst_gpu,
			 uint32_t dst_stride, uint32_t width, uint32_t height);
static bool fake_collect_pfns(IOMemoryDescriptor *md, uint64_t size4k, uint32_t *pfns,
			      uint32_t npages);
static uint64_t fake_flush_memory(IOMemoryDescriptor *md, uint64_t size);

/* The source table's way to a descriptor's memory, as DtvV3D.cpp gives it. */
static uint64_t fake_source_phys(void *, void *source, uint64_t, uint64_t *seg_len)
{
	*seg_len = 16384;
	return ((IOMemoryDescriptor *)source)->first_page << 12;
}
static uint64_t fake_source_clean(void *, void *, uint64_t, uint64_t size)
{
	note("clean");
	return size;
}
static bool fake_source_pfns(void *, void *source, uint32_t npages, uint32_t *pfns)
{
	return fake_collect_pfns((IOMemoryDescriptor *)source, (uint64_t)npages * 4096u, pfns,
				 npages);
}
/* A source in the table stays wired: the retain wires it, the release unwires it. */
static void fake_source_retain(void *, void *source)
{
	IOMemoryDescriptor *md = (IOMemoryDescriptor *)source;

	md->retain();
	(void)md->prepare(kIODirectionNone);
}
static void fake_source_release(void *, void *source)
{
	IOMemoryDescriptor *md = (IOMemoryDescriptor *)source;

	(void)md->complete(kIODirectionNone);
	md->release();
}
static uint32_t *fake_alloc_pages(void *, uint32_t npages)
{
	return (uint32_t *)malloc((size_t)npages * sizeof(uint32_t));
}
static void fake_free_pages(void *, uint32_t *pages, uint32_t)
{
	free(pages);
}
static const struct dtv_v3d_source_ops dtv_v3d_source_ops = {
	fake_source_phys,
	fake_source_clean,
	fake_source_pfns,
	fake_source_retain,
	fake_source_release,
	fake_alloc_pages,
	fake_free_pages,
};

static int32_t dtv_v3d_present_fail_logged;
static int32_t dtv_v3d_target_logged;
#define DTV_V3D_LOG_PRESENT_FAILS   32
#define DTV_V3D_LOG_PRESENT_TOTALS  100000u

#define dtv_v3d_hw_present_source(hw, ops, ctx, source, length, gpu, np, hit)                              \
	fake_present_source(source, length, gpu, np, hit)
#define dtv_v3d_hw_present_blit(hw, ops, ctx, source, offset, src_gpu, src_stride, width, height,        \
	dst_gpu, dst_stride, clean_bytes, clean_us, copy_us)                                                  \
	fake_present_blit(offset, src_gpu, src_stride, width, height, dst_gpu, dst_stride, clean_bytes,    \
	    clean_us, copy_us)
#define dtv_v3d_hw_map_bo(hw, pfns, npages, gpu) fake_map_bo(pfns, npages, gpu)
#define dtv_v3d_hw_tfu_may_run_beside_core(hw) fake_may_run_beside()
#define dtv_v3d_hw_tfu_copy(hw, src_gpu, src_stride, dst_gpu, dst_stride, width, height)                \
	fake_tfu_copy(src_gpu, src_stride, dst_gpu, dst_stride, width, height)
#define dtv_v3d_collect_pfns(md, size4k, pfns, npages) fake_collect_pfns(md, size4k, pfns, npages)
#define dtv_v3d_flush_memory(md, size) fake_flush_memory(md, size)

/* The file's structures, as the patches leave them; between them and its functions, the table
 * they make: the buffers of the display's that are destinations of the presents. */
#include "driver_structs.inc"

static struct dtv_v3d_present_target dtv_v3d_present_targets[DTV_V3D_PRESENT_TARGETS];

#ifdef DTV_V3D_DAMAGE_H
typedef uint64_t user_addr_t;
static bool dtv_v3d_damage_on;
static uint32_t dtv_v3d_bo_count, dtv_v3d_bo_lowest;
static uint32_t dtv_v3d_bo_page[DTV_V3D_MAX_BOS];
static struct dtv_v3d_damage_book dtv_v3d_damage_book;
static uint64_t bad_address; /* what copyin() refuses */

static int copyin(user_addr_t from, void *to, size_t size)
{
	if (from == bad_address) {
		return EFAULT;
	}
	memcpy(to, (const void *)from, size);
	return 0;
}
static IOReturn dtv_v3d_status_to_ioreturn(int rc)
{
	return rc == DTV_V3D_OK ? kIOReturnSuccess : kIOReturnIOError;
}
#endif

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

/* How the GPU answers a present: what a scenario sets before the call. */
static int source_rc, blit_rc, map_rc;
static bool source_hit, may_run_beside = true, blit_stuck, blit_resets, map_fails;
static uint32_t blits, sources, maps; /* the calls of the three */

/* A frame of WindowServer as the source: 2,025 pages, 1920 x 1080 of 4 bytes; the console's
 * frame is as large; a buffer of the display's is mapped 16 pages above the last. */
#define FRAME_PAGES        2025u
#define FRAME_WIDTH        1920u
#define FRAME_HEIGHT       1080u
#define FRAME_STRIDE       (FRAME_WIDTH * 4u)
#define FB_GPU             0x1000u /* the console's frame: handle 1, mapped at start */
#define SOURCE_GPU         (6000u << 12)
#define TARGET_BASE        (7000u << 12)
#define TARGET_STEP_SHIFT  4
#define TARGET_GPU(index)  (uint32_t)(TARGET_BASE + ((index) << (12 + TARGET_STEP_SHIFT)))

static bool fake_collect_pfns(IOMemoryDescriptor *md, uint64_t size4k, uint32_t *pfns,
			      uint32_t npages)
{
	CHECK(size4k == (uint64_t)npages * DTV_V3D_PAGE_SIZE);
	if (md->no_pages) {
		return false;
	}
	for (uint32_t i = 0; i < npages; i++) {
		pfns[i] = (uint32_t)(md->first_page + i);
	}
	return true;
}

static uint64_t fake_flush_memory(IOMemoryDescriptor *, uint64_t size)
{
	return size;
}

/* The source table, read under the two locks a present holds and never without. */
static int fake_present_source(void *source, uint64_t, uint32_t *gpu, uint32_t *npages, bool *hit)
{
	CHECK(!unlocked(bo_lock) && !unlocked(present_lock));
	CHECK(((IOMemoryDescriptor *)source)->wired > 0);
	sources++;
	note("src");
	if (source_rc != DTV_V3D_OK) {
		return source_rc;
	}
	*gpu = SOURCE_GPU;
	*npages = FRAME_PAGES;
	*hit = source_hit;
	return DTV_V3D_OK;
}

/* What each blit copies, the last scenario's. */
struct blitted {
	uint64_t offset;
	uint32_t width, height, dst_gpu;
};
static struct blitted copied[8];

/* The blit: under the present's lock, under no other.  blit_resets has a job of the core
 * time out beside the copy: its thread resets the GPU under fJobLock and fBoLock, never
 * fPresentLock, and a copy that still held fJobLock ends the run here. */
static int fake_present_blit(uint64_t offset, uint32_t src_gpu, uint32_t src_stride,
			     uint32_t width, uint32_t height, uint32_t dst_gpu, uint32_t dst_stride,
			     uint64_t *clean_bytes, uint64_t *clean_us, uint64_t *copy_us)
{
	CHECK(!unlocked(present_lock) && unlocked(bo_lock));
	CHECK(src_gpu == SOURCE_GPU && src_stride >= FRAME_STRIDE);
	copied[blits % 8] = {offset, width, height, dst_gpu};
	blits++;
	note("blit:%#x/%u", dst_gpu, dst_stride);
	*clean_bytes = 4u;
	*clean_us = 3u;
	*copy_us = 5300u;
	dtv_v3d_hw_state.tfu_stuck = blit_stuck;
	if (blit_resets) {
		other_takes(job_lock);
		other_takes(bo_lock);
		(void)fake_reset();
		other_gives(bo_lock);
		other_gives(job_lock);
	}
	return blit_rc;
}

/* A BO mapped under fBoLock alone: the n-th map of a scenario lands n places up. */
static int fake_map_bo(const uint32_t *pfns, uint32_t npages, uint32_t *gpu)
{
	CHECK(!unlocked(bo_lock) && pfns != NULL && npages != 0);
	note("map");
	if (map_fails) {
		return map_rc;
	}
	*gpu = TARGET_GPU(maps);
	maps++;
	return DTV_V3D_OK;
}

static bool fake_may_run_beside(void)
{
	return may_run_beside;
}

/* Another thread's take of a lock, as a job's thread beside a copy: the mutex is taken raw,
 * for that thread holds other than this one, and the trace says it.  The lock must be free:
 * one this thread still holds says the copy did not let it go, and ends the run, as taking
 * it again would never return. */
static void other_takes(IOLock *lock)
{
	unsigned bit = lock_bit(lock);

	if ((held_locks & bit) != 0u) {
		lock_fault("still held by the copy when a job's thread needs it", bit);
	}
	note("%c+", lock_of(bit));
	pthread_mutex_lock(&lock->mutex);
}

static void other_gives(IOLock *lock)
{
	note("%c-", lock_of(lock_bit(lock)));
	pthread_mutex_unlock(&lock->mutex);
}

/* dtv_v3d_hw_tfu_copy(): a present holds fPresentLock, this holds fJobLock. */
static int fake_tfu_copy(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)
{
	CHECK((service.fPresentLock == nullptr || !unlocked(present_lock)) && !unlocked(job_lock));
	note("copy");
	return DTV_V3D_OK;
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
	note("wait");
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
	note("unmap");
	dtv_v3d_hw_state.flush_wanted = true;
	return 0;
}

static int fake_flush(void)
{
	/* Under fBoLock, and under fJobLock as a job is, or under fPresentLock as a present
	 * is (dtvfbgpu=2, or a copy beside the jobs, has let fJobLock go). */
	CHECK(!unlocked(service.fBoLock) &&
	      (!unlocked(service.fJobLock) ||
	       (service.fPresentLock != nullptr && !unlocked(service.fPresentLock))));
	note("flush");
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
	note("reset");
#if defined(DTV_V3D_OVERLAP)
	dtv_v3d_hw_state.reset_wanted = false;
	early_args = early_status == 0 ? nullptr : early_args; /* the bin at fault stays told */
#endif
	gpu_resets++;
	dtv_v3d_hw_state.reset_count++;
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
#if defined(DTV_V3D_OVERLAP)
	CHECK(early_args == nullptr);
	dtv_v3d_hw_state.beside = {};
	if (next_job != nullptr) {
		note("render");
		DtvV3D::binBeside(&service);
	}
#endif
	return 0;
}

static uint32_t job_flags; /* what the core was given with the last command list */

static void note_job_flags(const struct drm_v3d_submit_cl *args)
{
	job_flags = args->flags;
}

/* ---- A compute dispatch, as the core runs it (dtvgpu_slice=N) ---------------------------------
 * What the core was given, its time on the GPU (csd_us, and csd_us_a_batch a batch), and what
 * the scenario asks of its n-th dispatch. */
static uint32_t csd_cfg[7];                       /* the cfg of the last dispatch */
static const struct drm_v3d_submit_csd *csd_args; /* ... and its args: the job's, or a slice's */
static uint32_t csd_runs;                         /* the dispatches so far */
static uint32_t csd_us, csd_us_a_batch;
static uint32_t csd_fails_at; /* the dispatch, from 1, that does not end well; 0: none */
static int csd_fails_how;     /* ... how: an errno of enum dtv_v3d_status */
static bool csd_wants_reset;  /* ... and whether it asks for a reset */
static uint32_t csd_vios;     /* the MMU violations of each dispatch */

static int fake_csd_job(const struct drm_v3d_submit_csd *args)
{
	/* A scenario that cares for nothing of the dispatch gives no args. */
	const uint32_t cfg4 = args != nullptr ? args->cfg[4] : 0u;
	const uint64_t took = csd_us + csd_us_a_batch * dtv_v3d_hw_csd_batches(&dtv_v3d_hw_state, cfg4);

	CHECK(!unlocked(service.fJobLock));
	gpu_jobs++;
	early_jobs += dtv_v3d_hw_state.flush_wanted || dtv_v3d_blocked;
#if defined(DTV_V3D_OVERLAP)
	CHECK(early_args == nullptr);
#endif
	csd_runs++;
	csd_args = args;
	if (args != nullptr) {
		memcpy(csd_cfg, args->cfg, sizeof(csd_cfg));
	}
	/* The stamps the core takes of a dispatch (dtv_v3d_stamp(), dtv_v3d_stage_done()). */
	if (dtv_v3d_hw_state.prof_on) {
		dtv_v3d_hw_state.prof = {};
		dtv_v3d_hw_state.prof.csd = true;
		dtv_v3d_hw_state.prof.render.start = mach_absolute_time();
		dtv_v3d_hw_state.prof.render.irq = mach_absolute_time();
		dtv_v3d_hw_state.prof.render.done = mach_absolute_time();
	}
	dtv_v3d_hw_state.job_vios = csd_vios;
	dtv_v3d_hw_state.csd_last_us = 0u; /* until the GPU says it is done */
	if (csd_runs == csd_fails_at && csd_fails_how == DTV_V3D_ERR_TIMEOUT) {
		/* Never finished: no time of it, and a reset asked for. */
		dtv_v3d_hw_state.prof.render.done = 0u;
		dtv_v3d_hw_state.reset_wanted = csd_wants_reset;
		return DTV_V3D_ERR_TIMEOUT;
	}
	dtv_v3d_hw_state.csd_last_us = took;
	if (csd_runs == csd_fails_at) {
		dtv_v3d_hw_state.reset_wanted = csd_wants_reset;
		return csd_fails_how;
	}
	return 0;
}

/* The profile of a job (dtvgpu_prof=1): the last one given, and how many were. */
static struct dtv_v3d_prof_job profiled;
static uint32_t profiles;

void DtvV3D::profJob(DtvV3DUserClient *, struct dtv_v3d_prof_job *job)
{
	profiled = *job;
	profiled.exit = mach_absolute_time();
	profiles++;
}

#if defined(DTV_V3D_OVERLAP)
struct dtv_v3d_kq_job *dtv_v3d_kq_early(struct dtv_v3d_kq_conn **conn)
{
	struct dtv_v3d_kq_job *job = next_job;

	next_job = nullptr;
	*conn = (struct dtv_v3d_kq_conn *)job->q.conn;
	return job;
}

static struct {
	uint32_t calls;
	bool runs, starved;
	uint64_t ns;
} told_beside;

bool dtv_v3d_kq_beside(bool runs, uint64_t ns, bool starved)
{
	CHECK(!unlocked(service.fJobLock) && unlocked(service.fBoLock));
	told_beside = {told_beside.calls + 1, runs, starved, ns};
	return runs && !present_waits;
}

/* As the core: a bin beside the render, that nothing the CPU left for it comes after. */
static int fake_bin_beside(const struct drm_v3d_submit_cl *args)
{
	CHECK(!unlocked(service.fJobLock) && unlocked(service.fBoLock));
	CHECK(!dtv_v3d_hw_state.flush_wanted && !dtv_v3d_blocked && early_args == nullptr);
	note("bin");
	early_args = args;
	dtv_v3d_hw_state.beside.jobs = 1;
	dtv_v3d_hw_state.beside.us = 70;
	dtv_v3d_hw_state.beside.starved = 1;
	return 0;
}

static bool fake_is_early(const struct drm_v3d_submit_cl *args)
{
	return early_args == args;
}

static int fake_finish_cl(const struct drm_v3d_submit_cl *args)
{
	CHECK(!unlocked(service.fJobLock) && early_args == args);
	note("finish");
	early_args = nullptr;
	early_runs = false;
	dtv_v3d_hw_state.beside = {};
	return early_status;
}

static void fake_finish_bin(void)
{
	CHECK(!unlocked(service.fJobLock) && unlocked(service.fBoLock));
	if (early_runs) {
		note("binned");
		dtv_v3d_hw_state.reset_wanted = bin_hangs;
	}
	early_runs = false;
}
#endif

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

/* The slots emptied: the driver's own dtv_v3d_bo_gone() counts them down, from 0 here. */
static uint32_t *slots_left(void)
{
#ifdef DTV_V3D_DAMAGE_H
	return &dtv_v3d_bo_count;
#else
	static uint32_t left;
	return &left;
#endif
}

static uint32_t slots_emptied(void)
{
	return 0u - *slots_left();
}

#ifndef DTV_V3D_DAMAGE_H
static void dtv_v3d_bo_gone(uint32_t)
{
	(*slots_left())--;
}
#endif

/* The queue: the BOs freed, all of them ready. */
static struct dtv_v3d_queue_bo *freed_list;
static bool queue_closed, bos_kept;

/* The queue's worker: held for one thread at a time here, never held twice nor let go
 * unheld. */
void dtv_v3d_kq_hold(void)
{
	CHECK(holds == 0);
	holds++;
	note("H");
}
void dtv_v3d_kq_let_go(void)
{
	CHECK(holds == 1);
	holds--;
	note("G");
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

#ifdef DTV_V3D_DAMAGE_H
/* A job queued: what is noted of it by now, before the worker can have it. */
static struct dtv_v3d_damage at_queue;
static uint32_t queued_jobs, queue_full;
static struct drm_v3d_submit_cl queued_cl;

void dtv_v3d_queue_job_init(struct dtv_v3d_queue_job *, bool)
{
}
void dtv_v3d_queue_job_key(struct dtv_v3d_queue_job *, uint32_t)
{
}
struct dtv_v3d_kq_job *dtv_v3d_kq_job_alloc(void)
{
	return (struct dtv_v3d_kq_job *)calloc(1, sizeof(struct dtv_v3d_kq_job));
}
void dtv_v3d_kq_job_free(struct dtv_v3d_kq_job *job)
{
	free(job->handles);
	free(job);
}
IOReturn dtv_v3d_kq_submit(struct dtv_v3d_kq_conn *, struct dtv_v3d_kq_job *job, bool *,
			   uint64_t *seq)
{
	CHECK(!unlocked(bo_lock));
	at_queue = dtv_v3d_damage_book.surface[0].damage;
	if (queue_full != 0) {
		queue_full--;
		return kIOReturnBusy;
	}
	queued_jobs++;
	queued_cl = job->args.cl;
	*seq = queued_jobs;
	dtv_v3d_kq_job_free(job);
	return kIOReturnSuccess;
}
IOReturn dtv_v3d_kq_place(struct dtv_v3d_kq_conn *, bool *)
{
	CHECK(unlocked(bo_lock));
	return kIOReturnSuccess;
}
IOReturn dtv_v3d_kq_finish(struct dtv_v3d_kq_job *, int *)
{
	return kIOReturnSuccess;
}
#endif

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
	*slots_left() = 0;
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
				      : service.runCSD(&a, &csd, nullptr, 0, 0, nullptr);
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
		CHECK(still_held(count) == 0 && slots_emptied() == count);
		CHECK(gpu_flushes == (count + 63) / 64);
		CHECK(early_releases == 0 && locked_releases == 0);
		CHECK(a.fClient.quota.handles == 0);

		fill(&a, count);
		dtv_v3d_bo_table[2].owner = &b;
		service.releaseClientBOs(&a);
		CHECK(still_held(count) == 1 && memory[0].held == 1);
		CHECK(slots_emptied() == count - 1 && holds == 0);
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
		CHECK(service.runCSD(&a, nullptr, nullptr, 0, 0, nullptr) == 0 && !dtv_v3d_blocked);
		service.giveBack(nullptr, false);
		CHECK(still_held(200) == 0 && !dtv_v3d_orphans && slots_emptied() == 200);
		CHECK(early_releases == 0 && locked_releases == 0 && holds == 0);
	}
	printf("test_blocked\n");
}

/* ---- The presents ------------------------------------------------------------------------------- */

static IOMemoryDescriptor frame, target[DTV_V3D_PRESENT_TARGETS];
static uint64_t clean_ns, wait_ns, copy_ns;

/* The service as the boot arguments leave it (dtvfbgpu=mode, dtvgpu_queue=queue): a frame
 * held by its caller, no buffer of the display's given, the GPU as at start. */
static void presents(uint32_t mode, bool queue)
{
	service.fPresentMode = mode;
	service.fHasFb = true;
	service.fFbInfo = {};
	service.fFbInfo.offset = FB_GPU;
	service.fFbInfo.stride = FRAME_STRIDE;
	service.fFbInfo.width = FRAME_WIDTH;
	service.fFbInfo.height = FRAME_HEIGHT;
	service.fPresents = service.fPresentFailed = 0;
	dtv_v3d_queue_on = queue;
	dtv_v3d_hw_state.started = true;
	dtv_v3d_hw_state.reset_count = 0;
	dtv_v3d_hw_state.tfu_stuck = false;
	dtv_v3d_hw_state.flush_wanted = false;
	dtv_v3d_service = &service;
	dtv_v3d_blocked = dtv_v3d_orphans = bos_kept = queue_closed = false;
	holds = 0;
	held_locks = 0;
	gpu_resets = gpu_flushes = blits = sources = maps = 0;
	source_rc = blit_rc = map_rc = DTV_V3D_OK;
	source_hit = blit_stuck = blit_resets = map_fails = false;
	may_run_beside = true;
	flush_fails = reset_fails = false;
	waited.answer = kIOReturnSuccess;
	memset(dtv_v3d_bo_key, 0, sizeof(dtv_v3d_bo_key));
	memset(dtv_v3d_bo_table, 0, sizeof(dtv_v3d_bo_table));
	memset(dtv_v3d_present_targets, 0, sizeof(dtv_v3d_present_targets));
	memset(unmapped, 0, sizeof(unmapped));
	frame = IOMemoryDescriptor();
	frame.length = FRAME_PAGES * DTV_V3D_PAGE_SIZE;
	frame.first_page = 5000;
	frame.held = 1; /* the caller's */
	dtv_v3d_target_logged = 0;
	for (uint32_t i = 0; i < DTV_V3D_PRESENT_TARGETS; i++) {
		target[i] = IOMemoryDescriptor();
		target[i].length = FRAME_PAGES * DTV_V3D_PAGE_SIZE;
		target[i].first_page = 5100 + 10 * i;
		target[i].held = 1;
	}
	forgot();
}

/* The three calls of dtv_v3d_kernel.h, as the display driver makes them: the console's frame
 * is no index of the table (every index of it is a buffer's), and takes dtv_v3d_present(). */
#define CONSOLE UINT32_MAX

static int copy(uint32_t index, uint32_t flags = 0, IOMemoryDescriptor *src = &frame,
		uint64_t offset = 0, uint32_t stride = FRAME_STRIDE, uint32_t width = FRAME_WIDTH,
		uint32_t height = FRAME_HEIGHT)
{
	if (index == CONSOLE) {
		return dtv_v3d_present(src, offset, stride, width, height, &clean_ns, &wait_ns,
				       &copy_ns);
	}
	return dtv_v3d_present_to(index, flags, src, offset, stride, width, height, &clean_ns,
				 &wait_ns, &copy_ns);
}

static int give(uint32_t index, IOMemoryDescriptor *dst, uint32_t stride = FRAME_STRIDE,
		uint32_t width = FRAME_WIDTH, uint32_t height = FRAME_HEIGHT)
{
	return dtv_v3d_present_target(index, dst, stride, width, height);
}

/* Between two looks of one scenario: the trace, the counts and the line of the first frame
 * start again. */
static void anew(void)
{
	forgot();
	blits = sources = gpu_resets = 0;
	service.fPresents = service.fPresentFailed = 0;
	dtv_v3d_target_logged = 0;
}

static void give_all(void)
{
	for (uint32_t i = 0; i < DTV_V3D_PRESENT_TARGETS; i++) {
		CHECK(give(i, &target[i]) == 0);
	}
}

/* The trace's word of the blit into the console's frame or into buffer index. */
static std::string blit(uint32_t index)
{
	char word[48];

	snprintf(word, sizeof(word), "blit:%#x/%u", index == CONSOLE ? FB_GPU : TARGET_GPU(index),
		 FRAME_STRIDE);
	return word;
}

/* What a present costs with the queue before its locks (the jobs queued are waited for, the
 * worker is held), what readying the GPU costs under them, and the source's lookup. */
#define QUEUED    "B+ B- wait H "
#define READIED   "B+ flush B- "
#define LOOKED_UP "B+ src flush B- "
#define BESIDE    DTV_V3D_PRESENT_BESIDE

/* The console's frame: fJobLock held from before the source is looked up to after the blit,
 * as ever, with or without the queue; and the refusals of ever. */
static void test_present_console(void)
{
	presents(1, false);
	CHECK(copy(CONSOLE) == 0);
	CHECK(so_far() == "J+ P+ " LOOKED_UP + blit(CONSOLE) + " P- J-");
	CHECK(blits == 1 && clean_ns == 3000 && copy_ns == 5300000);
	CHECK(frame.wired == 0 && frame.held == 1 && service.fPresents == 1 && log_lines == 0);
	CHECK(holds == 0 && held_locks == 0);

	presents(1, true);
	CHECK(copy(CONSOLE) == 0);
	CHECK(so_far() == QUEUED "J+ P+ " READIED LOOKED_UP + blit(CONSOLE) + " P- J- G");
	CHECK(blits == 1 && holds == 0 && held_locks == 0 && frame.wired == 0);

	/* The frame: refused before anything is taken or kept. */
	presents(1, false);
	CHECK(copy(CONSOLE, 0, nullptr) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, 0, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, FRAME_STRIDE, 0, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, FRAME_STRIDE, FRAME_WIDTH, 0) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, FRAME_STRIDE, FRAME_WIDTH + 1, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, FRAME_STRIDE, FRAME_WIDTH, FRAME_HEIGHT + 1) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, FRAME_STRIDE - 4, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, FRAME_STRIDE + 2, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, 0, 0x40000, 4, 4) == EINVAL); /* over 0xffff texels */
	CHECK(copy(CONSOLE, 0, &frame, 4, FRAME_STRIDE, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(CONSOLE, 0, &frame, DTV_V3D_PAGE_SIZE, FRAME_STRIDE, FRAME_WIDTH,
		   FRAME_HEIGHT) == EINVAL);
	frame.length += 64; /* not a whole number of pages */
	CHECK(copy(CONSOLE) == EINVAL);
	frame.length -= 64;
	CHECK(so_far().empty() && blits == 0 && frame.held == 1 && frame.wired == 0);

	/* The frame cannot be wired: ENOMEM, and it is let go. */
	frame.refuses = true;
	CHECK(copy(CONSOLE) == ENOMEM);
	frame.refuses = false;
	CHECK(so_far().empty() && frame.held == 1 && frame.wired == 0);

	/* No console's frame, no presents, no service started: as ever. */
	service.fHasFb = false;
	CHECK(copy(CONSOLE) == ENODEV && so_far().empty());
	presents(0, false);
	CHECK(copy(CONSOLE) == EINVAL && copy(0) == ENODEV && so_far().empty());
	CHECK(give(0, &target[0]) == ENODEV && so_far().empty());
	dtv_v3d_service = nullptr;
	CHECK(dtv_v3d_present(&frame, 0, FRAME_STRIDE, FRAME_WIDTH, FRAME_HEIGHT, &clean_ns,
			      &wait_ns, &copy_ns) == DTV_V3D_ERR_NOTFOUND);
	CHECK(copy(0) == ENODEV && give(0, &target[0]) == ENODEV);
	dtv_v3d_service = &service;
	dtv_v3d_hw_state.started = false;
	CHECK(dtv_v3d_present(&frame, 0, FRAME_STRIDE, FRAME_WIDTH, FRAME_HEIGHT, &clean_ns,
			      &wait_ns, &copy_ns) == DTV_V3D_ERR_NOTFOUND);
	CHECK(copy(0) == ENODEV && give(0, &target[0]) == ENODEV && so_far().empty());
	CHECK(frame.held == 1 && frame.wired == 0 && target[0].held == 1 && target[0].wired == 0);

	/* dtvfbgpu=2: fJobLock is never taken; fPresentLock alone is the copy's. */
	presents(2, false);
	CHECK(copy(CONSOLE) == 0);
	CHECK(so_far() == "P+ " LOOKED_UP + blit(CONSOLE) + " P-");
	/* The MMU is not as the driver left it: not now, nothing held. */
	presents(2, false);
	may_run_beside = false;
	CHECK(copy(CONSOLE) == EIO);
	CHECK(so_far() == "P+ P-" && blits == 0 && frame.wired == 0 && frame.held == 1);
	CHECK(holds == 0 && held_locks == 0);
	printf("test_present_console\n");
}

/* A buffer of the display's is made known once: retained, wired and mapped under the locks in
 * their order; what is refused keeps nothing. */
static void test_present_target(void)
{
	/* The presents off: nothing can be a destination. */
	presents(0, true);
	CHECK(give(0, &target[0]) == ENODEV);
	CHECK(so_far().empty() && target[0].held == 1 && target[0].wired == 0);

	presents(1, true);
	/* What dtv_v3d_kernel.h refuses. */
	CHECK(give(DTV_V3D_PRESENT_TARGETS, &target[0]) == EINVAL); /* no such index */
	CHECK(give(0, nullptr) == EINVAL);
	CHECK(give(0, &target[0], FRAME_STRIDE, 0, FRAME_HEIGHT) == EINVAL);
	CHECK(give(0, &target[0], FRAME_STRIDE, FRAME_WIDTH, 0) == EINVAL);
	CHECK(give(0, &target[0], FRAME_STRIDE - 64, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(give(0, &target[0], FRAME_STRIDE + 4, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(give(0, &target[0], 0x40000, 4, 4) == EINVAL); /* over 0xffff texels */
	CHECK(give(0, &target[0], 0x3ffc0, 4, 1088) == EINVAL); /* a size over the largest BO */
	CHECK(give(0, &target[0], FRAME_STRIDE, DTV_V3D_TFU_MAX_DIM + 1, 1) == EINVAL);
	CHECK(give(0, &target[0], FRAME_STRIDE, 1, DTV_V3D_TFU_MAX_DIM + 1) == EINVAL);
	target[0].length -= DTV_V3D_PAGE_SIZE; /* shorter than stride * height */
	CHECK(give(0, &target[0]) == EINVAL);
	target[0].length += DTV_V3D_PAGE_SIZE + 64; /* not a whole number of pages */
	CHECK(give(0, &target[0]) == EINVAL);
	target[0].length = 300u << 20; /* over the largest BO */
	CHECK(give(0, &target[0]) == EINVAL);
	target[0].length = FRAME_PAGES * DTV_V3D_PAGE_SIZE;
	CHECK(so_far().empty() && maps == 0 && target[0].held == 1 && target[0].wired == 0);

	/* The GPU's refusals: not wired, a page it cannot map, no place (ENOMEM) or a flush
	 * that did not end (ETIMEDOUT): nothing is kept, neither retain, wiring nor mapping. */
	target[0].refuses = true;
	CHECK(give(0, &target[0]) == ENOMEM);
	target[0].refuses = false;
	target[0].no_pages = true;
	CHECK(give(0, &target[0]) == ENOMEM);
	target[0].no_pages = false;
	CHECK(so_far().empty() && target[0].held == 1 && target[0].wired == 0);
	map_fails = true;
	map_rc = DTV_V3D_ERR_NOMEM;
	CHECK(give(0, &target[0]) == ENOMEM);
	CHECK(so_far() == "P+ B+ map B- P-");
	map_rc = DTV_V3D_ERR_TIMEOUT;
	CHECK(give(0, &target[0]) == ETIMEDOUT);
	CHECK(so_far() == "P+ B+ map B- P- P+ B+ map B- P-");
	map_fails = false;
	CHECK(maps == 0 && target[0].held == 1 && target[0].wired == 0);
	CHECK(holds == 0 && held_locks == 0);

	/* Given: the slot under fPresentLock, as a present holds it, the map under fBoLock. */
	trace.clear();
	std::string given_all;
	for (uint32_t i = 0; i < DTV_V3D_PRESENT_TARGETS; i++) {
		CHECK(give(i, &target[i]) == 0);
		given_all += i == 0 ? "P+ B+ map B- P-" : " P+ B+ map B- P-";
	}
	CHECK(so_far() == given_all);
	for (uint32_t i = 0; i < DTV_V3D_PRESENT_TARGETS; i++) {
		const struct dtv_v3d_present_target &given = dtv_v3d_present_targets[i];

		CHECK(given.in_use && given.memory == &target[i] && given.dst.gpu == TARGET_GPU(i));
		CHECK(given.dst.stride == FRAME_STRIDE && given.dst.width == FRAME_WIDTH &&
		      given.dst.height == FRAME_HEIGHT);
		CHECK(target[i].held == 2 && target[i].wired == 1);
	}
	/* The index is taken: EBUSY; the first giving stands, and nothing more is kept. */
	trace.clear();
	CHECK(give(1, &target[0]) == EBUSY);
	CHECK(so_far() == "P+ P-" && maps == DTV_V3D_PRESENT_TARGETS);
	CHECK(target[0].held == 2 && target[0].wired == 1 && target[1].held == 2);
	CHECK(holds == 0 && held_locks == 0);
	printf("test_present_target\n");
}

/* A frame to a buffer of the display's: the present of the console's frame with another
 * destination, which is taken out of the table under fPresentLock before it. */
static void test_present_to(void)
{
	presents(1, true);
	give_all();
	trace.clear();
	CHECK(copy(1) == 0);
	CHECK(so_far() == "P+ P- " QUEUED "J+ P+ " READIED LOOKED_UP + blit(1) + " P- J- G");
	CHECK(blits == 1 && holds == 0 && held_locks == 0 && frame.wired == 0 && frame.held == 1);
	/* One line a boot: how many buffers there are, when the first frame goes to one. */
	CHECK(log_lines == 1);
	CHECK(log_first == "dtv gpu: present: frames go to " +
				   std::to_string(DTV_V3D_PRESENT_TARGETS) +
				   " buffers of the display's");
	CHECK(copy(0) == 0 && log_lines == 1);

	/* Without the queue. */
	presents(1, false);
	give_all();
	trace.clear();
	CHECK(copy(0) == 0);
	CHECK(so_far() == "P+ P- J+ P+ " LOOKED_UP + blit(0) + " P- J-");
	CHECK(holds == 0 && held_locks == 0);
	/* One buffer only: said so. */
	presents(1, true);
	CHECK(give(0, &target[0]) == 0);
	trace.clear();
	CHECK(copy(0) == 0 && log_lines == 1);
	CHECK(log_first == "dtv gpu: present: frames go to 1 buffer of the display's");
	/* From here nothing is logged: the line is said once a boot, and it was. */
	anew();

	/* Refused: an index past the table, a flag unknown, a buffer never given, a frame larger
	 * than its buffer, and all that the console's present refuses: an errno, nothing kept. */
	presents(1, true);
	CHECK(copy(DTV_V3D_PRESENT_TARGETS) == EINVAL && so_far().empty());
	CHECK(copy(0, 2u) == EINVAL && so_far().empty());
	CHECK(copy(0) == ENODEV);
	CHECK(so_far() == "P+ P-" && frame.held == 1 && frame.wired == 0);
	CHECK(give(0, &target[0]) == 0);
	trace.clear();
	CHECK(copy(1) == ENODEV); /* never given */
	CHECK(copy(0, 0, &frame, 0, FRAME_STRIDE, FRAME_WIDTH + 1, FRAME_HEIGHT) == EINVAL);
	CHECK(copy(0, 0, &frame, 0, FRAME_STRIDE, FRAME_WIDTH, FRAME_HEIGHT + 1) == EINVAL);
	CHECK(copy(0, 0, nullptr) == EINVAL);
	CHECK(copy(0, 0, &frame, 0, 0, FRAME_WIDTH, FRAME_HEIGHT) == EINVAL);
	CHECK(so_far() == "P+ P- P+ P- P+ P- P+ P- P+ P-");
	CHECK(blits == 0 && frame.held == 1 && frame.wired == 0 && holds == 0 && held_locks == 0);
	frame.refuses = true;
	CHECK(copy(0) == ENOMEM);
	frame.refuses = false;
	CHECK(frame.held == 1 && frame.wired == 0);
	/* The source has no mapping: the present's own answer, everything given back. */
	source_rc = DTV_V3D_ERR_NOMEM;
	trace.clear();
	CHECK(copy(0) == ENOMEM);
	CHECK(so_far() == "P+ P- " QUEUED "J+ P+ " READIED "B+ src B- P- J- G");
	CHECK(blits == 0 && holds == 0 && held_locks == 0 && frame.wired == 0);
	CHECK(frame.held == 1 && service.fPresents == 1 && service.fPresentFailed == 1);
	/* The presents off: no buffer was ever given. */
	presents(0, true);
	CHECK(copy(0) == ENODEV && so_far().empty());
	printf("test_present_to\n");
}

/* A copy beside the jobs (DTV_V3D_PRESENT_BESIDE, dtvfbgpu=1): as for the console's frame up
 * to the source's mapping and the MMU's flush, under fJobLock; then fJobLock is released and
 * the worker let go, once, before the blit; fPresentLock stays to the blit's end; after it
 * nothing is held. */
static void test_present_beside(void)
{
	presents(1, true);
	give_all();
	trace.clear();
	CHECK(copy(2, BESIDE) == 0);
	CHECK(so_far() ==
	      "P+ P- " QUEUED "J+ P+ " READIED LOOKED_UP "J- G " + blit(2) + " P-");
	CHECK(blits == 1 && holds == 0 && held_locks == 0);
	CHECK(frame.wired == 0 && frame.held == 1 && service.fPresents == 1);
	CHECK(service.fPresentFailed == 0);
	CHECK(log_lines == 1);
	CHECK(log_first == "dtv gpu: present: frames go to " +
				   std::to_string(DTV_V3D_PRESENT_TARGETS) +
				   " buffers of the display's, beside the GPU's jobs");

	/* Without the queue there is no worker: fJobLock only. */
	presents(1, false);
	give_all();
	trace.clear();
	CHECK(copy(0, BESIDE) == 0);
	CHECK(so_far() == "P+ P- J+ P+ " LOOKED_UP "J- " + blit(0) + " P-");
	CHECK(holds == 0 && held_locks == 0 && frame.wired == 0);

	/* dtvfbgpu=2 copies beside the jobs already: the flag asks nothing more, and fJobLock is
	 * not taken for it. */
	presents(2, false);
	give_all();
	trace.clear();
	CHECK(copy(0, BESIDE) == 0);
	CHECK(so_far() == "P+ P- P+ " LOOKED_UP + blit(0) + " P-");
	CHECK(holds == 0 && held_locks == 0);
	printf("test_present_beside\n");
}

/* The TFU does not come back from its own reset: the GPU is reset under fJobLock, taken again
 * when the copy let it go (the worker held first), fPresentLock and fBoLock, as dtvfbgpu=2
 * does it; each is released once, and nothing is held after. */
static void test_present_beside_stuck(void)
{
	presents(1, true);
	give_all();
	trace.clear();
	blit_rc = DTV_V3D_ERR_TIMEOUT;
	blit_stuck = true;
	CHECK(copy(1, BESIDE) == ETIMEDOUT);
	CHECK(so_far() == "P+ P- " QUEUED "J+ P+ " READIED LOOKED_UP "J- G " + blit(1) +
	      " P- H J+ P+ B+ reset B- P- J- G");
	CHECK(gpu_resets == 1 && service.fPresentFailed == 1 && holds == 0 && held_locks == 0);

	/* Without the queue. */
	presents(1, false);
	give_all();
	trace.clear();
	blit_rc = DTV_V3D_ERR_TIMEOUT;
	blit_stuck = true;
	CHECK(copy(1, BESIDE) == ETIMEDOUT);
	CHECK(so_far() == "P+ P- J+ P+ " LOOKED_UP "J- " + blit(1) + " P- J+ P+ B+ reset B- P- J-");
	CHECK(gpu_resets == 1 && holds == 0 && held_locks == 0);

	/* The console's frame, as ever: fJobLock never left this thread, and is not taken again. */
	presents(1, true);
	trace.clear();
	blit_rc = DTV_V3D_ERR_TIMEOUT;
	blit_stuck = true;
	CHECK(copy(CONSOLE) == ETIMEDOUT);
	CHECK(so_far() == QUEUED "J+ P+ " READIED LOOKED_UP + blit(CONSOLE) + " P- P+ B+ reset B- P- J- G");
	CHECK(gpu_resets == 1 && holds == 0 && held_locks == 0);
	printf("test_present_beside_stuck\n");
}

/* A job of the core resets the GPU during a copy beside the jobs: the copy failed, whatever
 * the blit read of the TFU; it is counted like any failure, and nothing more is reset for
 * it: the GPU was. */
static void test_present_beside_reset(void)
{
	presents(1, true);
	give_all();
	trace.clear();
	blit_resets = true; /* the blit says the copy went well */
	CHECK(copy(2, BESIDE) == EIO);
	CHECK(so_far() == "P+ P- " QUEUED "J+ P+ " READIED LOOKED_UP "J- G " + blit(2) +
	      " J+ B+ reset B- J- P-");
	CHECK(gpu_resets == 1 && service.fPresents == 1 && service.fPresentFailed == 1);
	CHECK(holds == 0 && held_locks == 0 && frame.wired == 0 && frame.held == 1);

	/* A reset that crosses a blit the TFU did not finish is not a timeout either. */
	presents(1, true);
	give_all();
	trace.clear();
	blit_resets = true;
	blit_rc = DTV_V3D_ERR_TIMEOUT;
	CHECK(copy(0, BESIDE) == EIO);
	CHECK(gpu_resets == 1 && service.fPresentFailed == 1 && holds == 0 && held_locks == 0);

	/* A reset before the copy, under fJobLock, is the GPU's readying: not a failure of it. */
	presents(1, true);
	give_all();
	trace.clear();
	dtv_v3d_hw_state.flush_wanted = flush_fails = true;
	CHECK(copy(0, BESIDE) == 0);
	CHECK(so_far() == "P+ P- " QUEUED "J+ P+ B+ flush reset B- " LOOKED_UP "J- G " +
	      blit(0) + " P-");
	CHECK(gpu_resets == 1 && service.fPresentFailed == 0 && holds == 0 && held_locks == 0);
	printf("test_present_beside_reset\n");
}

/* The GPU cannot be made ready: no copy, and everything the present took is given back, the
 * worker included. */
static void test_present_not_ready(void)
{
	const uint32_t index[] = {0, 0, CONSOLE};
	const uint32_t flags[] = {0, BESIDE, 0};

	presents(1, true);
	give_all();
	dtv_v3d_blocked = true;
	reset_fails = true;
	for (int i = 0; i < 3; i++) {
		trace.clear();
		dtv_v3d_blocked_until = now_us; /* the delay has passed: the reset is tried again */
		CHECK(copy(index[i], flags[i]) == EIO);
		CHECK(so_far() == std::string(index[i] == CONSOLE ? "" : "P+ P- ") + QUEUED +
		      "J+ P+ B+ reset B- P- J- G");
	}
	CHECK(blits == 0 && sources == 0 && gpu_resets == 3);
	CHECK(holds == 0 && held_locks == 0 && frame.wired == 0 && frame.held == 1);
	CHECK(unlocked(job_lock) && unlocked(present_lock) && unlocked(bo_lock));
	printf("test_present_not_ready\n");
}

/* copySurface(): the TFU is the presents' too.  fPresentLock is taken under fJobLock, before
 * fBoLock, and given back before fJobLock; a service without presents copies as it did. */
static void test_copy_surface_locks(void)
{
	IOBufferMemoryDescriptor a, b;
	DtvSurface src = {}, dst = {};

	presents(1, true);
	src.width = dst.width = 32; /* 16 rows of 128 bytes: a page */
	src.height = dst.height = 16;
	src.bytesPerRow = dst.bytesPerRow = 128;
	a.length = b.length = DTV_V3D_PAGE_SIZE;
	a.buffered = b.buffered = true;
	a.wired = b.wired = a.held = b.held = 1;
	src.memory = &a;
	dst.memory = &b;
	CHECK(service.copySurface(&src, &dst, &clean_ns, &wait_ns) == 0);
	CHECK(so_far() == "B+ B- wait B+ B- wait H J+ P+ B+ map map flush B- copy B+ unmap unmap "
			  "flush B- P- J- G");
	CHECK(gpu_flushes == 1 && holds == 0 && held_locks == 0);
	/* No presents, no lock of theirs. */
	service.fPresentLock = nullptr;
	trace.clear();
	CHECK(service.copySurface(&src, &dst, &clean_ns, &wait_ns) == 0);
	CHECK(so_far() == "B+ B- wait B+ B- wait H J+ B+ map map flush B- copy B+ unmap unmap "
			  "flush B- J- G");
	service.fPresentLock = present_lock;
	CHECK(holds == 0 && held_locks == 0);
	printf("test_copy_surface_locks\n");
}

#ifdef DTV_V3D_DAMAGE_H
#define SHOWN      5u /* the handles of `a` below: the surface shown, another one, a plain BO */
#define OTHER      6u
#define PLAIN      7u
#define THEIRS     8u /* the surface shown, for another program */
#define SHOWN_PAGE 5000u

static void surfaces(DtvV3DUserClient *a, DtvV3DUserClient *b, bool queue)
{
	static const struct dtv_v3d_surface_ops ops = {};

	presents(1, queue);
	dtv_v3d_damage_on = true;
	memset(&dtv_v3d_damage_book, 0, sizeof(dtv_v3d_damage_book));
	memset(dtv_v3d_bo_page, 0, sizeof(dtv_v3d_bo_page));
	for (uint32_t h = SHOWN; h <= THEIRS; h++) {
		struct dtv_v3d_bo *slot = &dtv_v3d_bo_table[h];

		slot->in_use = true;
		slot->owner = h == THEIRS ? b : a;
		slot->memory = &frame;
		slot->gpu_offset = h << 12;
		slot->npages = 1;
		if (h == PLAIN) {
			continue;
		}
		slot->is_import = true;
		slot->apple_ops = &ops;
		slot->apple.md = &frame;
		slot->surface_id = h == OTHER ? 78 : 77;
		slot->apple.width = FRAME_WIDTH;
		slot->apple.height = FRAME_HEIGHT;
		slot->apple.bytes_per_row = FRAME_STRIDE;
		dtv_v3d_bo_page[h] = h == OTHER ? SHOWN_PAGE + 1 : SHOWN_PAGE;
	}
	queued_jobs = queue_full = 0;
	bad_address = 0;
	job_flags = UINT32_MAX;
}

/* What was written in the frame since the last call. */
static struct dtv_v3d_damage taken(void)
{
	struct dtv_v3d_damage damage;

	CHECK(dtv_v3d_take_damage(&frame, &damage) == 0);
	CHECK(frame.wired == 0 && frame.held == 1 && unlocked(bo_lock));
	return damage;
}

static bool part_is(const struct dtv_v3d_damage &d, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	return d.known == 1 && d.rect.x0 == x0 && d.rect.y0 == y0 && d.rect.x1 == x1 &&
	       d.rect.y1 == y1;
}

static bool nothing(const struct dtv_v3d_damage &d)
{
	return d.known == 1 && (d.rect.x1 <= d.rect.x0 || d.rect.y1 <= d.rect.y0);
}

/* A job's word on what it writes, up to the present that asks: with the queue noted before the
 * job is in it, without the queue before and after the run; a job that says nothing, compute
 * and a bad word; the extension never reaches the core. */
static void test_damage_jobs(void)
{
	for (int queue = 0; queue < 2; queue++) {
		DtvV3DUserClient a, b;
		uint32_t handles[] = {OTHER, PLAIN, SHOWN, 0, DTV_V3D_MAX_BOS};
		struct dtv_v3d_damage_claim claims[] = {
			{SHOWN, DTV_V3D_WRITES_RECT, 0, FRAME_STRIDE, 64 * 4, 128 * 4, 10, 20},
			{OTHER, DTV_V3D_WRITES_EVERYWHERE, 0, 0, 0, 0, 0, 0},
		};
		struct dtv_v3d_damage_ext ext = {};
		struct drm_v3d_submit_cl cl = {};
		struct drm_v3d_submit_csd csd = {};

		surfaces(&a, &b, queue != 0);
		dtv_v3d_hw_state.csd_enabled = true;
		cl.bo_handles = (uintptr_t)handles;
		cl.bo_handle_count = 5;
		csd.bo_handles = (uintptr_t)handles;
		csd.bo_handle_count = 5;
		ext.id = DTV_V3D_EXT_ID_DAMAGE;
		ext.claims = (uintptr_t)claims;
		ext.count = 2;
		uint64_t seq = 0;
		auto send = [&](DtvV3DUserClient *client) {
			return queue ? service.submitQueued(client, &cl, NULL, &seq)
				     : service.submitCL(client, &cl);
		};
		auto told = [&] {
			cl.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE | DRM_V3D_SUBMIT_EXTENSION;
			cl.extensions = (uintptr_t)&ext;
			return send(&a);
		};
		auto untold = [&] {
			cl.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;
			cl.extensions = 0;
			return send(&a);
		};

		/* Nobody asked yet: it is followed from the first question on, and the answer to
		 * that one is that nothing is known. */
		CHECK(told() == kIOReturnSuccess);
		CHECK(taken().known == 0);
		CHECK(nothing(taken()));

		CHECK(told() == kIOReturnSuccess);
		if (queue) {
			CHECK(part_is(at_queue, 64, 10, 128, 20) && queued_jobs == 2);
			CHECK(queued_cl.flags == DRM_V3D_SUBMIT_CL_FLUSH_CACHE);
			CHECK(queued_cl.extensions == 0);
		} else {
			CHECK(job_flags == DRM_V3D_SUBMIT_CL_FLUSH_CACHE);
		}
		claims[0].x0 = 0;
		claims[0].x1 = 5; /* a byte of the second texel */
		claims[0].y0 = 1070;
		claims[0].y1 = 5000;
		CHECK(told() == kIOReturnSuccess);
		CHECK(part_is(taken(), 0, 10, 128, 1080));
		CHECK(nothing(taken()));

		/* Only read. */
		claims[0].writes = DTV_V3D_WRITES_NOTHING;
		CHECK(told() == kIOReturnSuccess);
		CHECK(nothing(taken()));

		/* Everywhere: a job that says so, one that says nothing of this surface, nothing
		 * at all, a rectangle of another image in that memory, compute. */
		claims[0].writes = DTV_V3D_WRITES_EVERYWHERE;
		CHECK(told() == kIOReturnSuccess && taken().known == 0 && nothing(taken()));
		claims[0].writes = DTV_V3D_WRITES_RECT;
		claims[0].handle = PLAIN;
		CHECK(told() == kIOReturnSuccess && taken().known == 0 && nothing(taken()));
		claims[0].handle = SHOWN;
		claims[0].stride = FRAME_STRIDE / 2;
		CHECK(told() == kIOReturnSuccess && taken().known == 0 && nothing(taken()));
		claims[0].stride = FRAME_STRIDE;
		claims[0].offset = 4;
		CHECK(told() == kIOReturnSuccess && taken().known == 0 && nothing(taken()));
		claims[0].offset = 0;
		CHECK(untold() == kIOReturnSuccess && taken().known == 0 && nothing(taken()));
		CHECK((queue ? service.submitQueued(&a, NULL, &csd, &seq)
			     : service.submitCSD(&a, &csd)) == kIOReturnSuccess);
		CHECK(taken().known == 0 && nothing(taken()));
		ext.count = 0;
		CHECK(told() == kIOReturnSuccess && taken().known == 0 && nothing(taken()));

		/* A job that names it not: nothing, whatever it claims. */
		ext.count = 2;
		handles[2] = THEIRS;
		CHECK(told() == kIOReturnSuccess && nothing(taken()));
		handles[2] = SHOWN;

		/* A bad word: refused, no job, nothing noted. */
		const uint32_t before = queue ? queued_jobs : gpu_jobs;
		ext.count = DTV_V3D_DAMAGE_CLAIMS_MAX + 1;
		CHECK(told() == kIOReturnBadArgument);
		ext.count = 2;
		ext.id = 1;
		CHECK(told() == kIOReturnBadArgument);
		ext.id = DTV_V3D_EXT_ID_DAMAGE;
		ext.next = 8;
		CHECK(told() == kIOReturnBadArgument);
		ext.next = 0;
		ext.flags = 1;
		CHECK(told() == kIOReturnBadArgument);
		ext.flags = 0;
		bad_address = (uintptr_t)claims;
		CHECK(told() == kIOReturnBadArgument);
		bad_address = (uintptr_t)&ext;
		CHECK(told() == kIOReturnBadArgument);
		bad_address = 0;
		CHECK((queue ? queued_jobs : gpu_jobs) == before && nothing(taken()));

		/* A queue without a place: noted again when there is one. */
		queue_full = queue ? 3 : 0;
		CHECK(told() == kIOReturnSuccess && queue_full == 0);
		CHECK(part_is(taken(), 0, 1070, 2, 1080));

		/* The surface of another program is the same one. */
		handles[2] = THEIRS;
		claims[0].handle = THEIRS;
		cl.flags = DRM_V3D_SUBMIT_EXTENSION;
		cl.extensions = (uintptr_t)&ext;
		CHECK(send(&b) == kIOReturnSuccess);
		CHECK(part_is(taken(), 0, 1070, 2, 1080));

		/* A surface that a program writes by the processor, as a BO: never known. */
		dtv_v3d_bo_table[THEIRS].mapped = true;
		CHECK(taken().known == 0 && taken().known == 0);
		dtv_v3d_bo_table[THEIRS].mapped = false;
		CHECK(nothing(taken()));

		/* One of its BOs goes: its pages may be another surface's when they come back. */
		dtv_v3d_bo_gone(THEIRS);
		CHECK(dtv_v3d_bo_page[THEIRS] == 0 && taken().known == 0);
		CHECK(nothing(taken()));

		/* Not asked for by the boot: the extension goes to the core, which refuses it. */
		dtv_v3d_damage_on = false;
		CHECK(told() == kIOReturnSuccess);
		CHECK(((queue ? queued_cl.flags : job_flags) & DRM_V3D_SUBMIT_EXTENSION) != 0);
		struct dtv_v3d_damage damage;
		damage.known = 1;
		CHECK(dtv_v3d_take_damage(&frame, &damage) == ENODEV && damage.known == 0);
		dtv_v3d_damage_on = true;
		damage.known = 1;
		CHECK(dtv_v3d_take_damage(nullptr, &damage) == EINVAL);
		CHECK(dtv_v3d_take_damage(&frame, nullptr) == EINVAL);
		frame.refuses = true;
		CHECK(dtv_v3d_take_damage(&frame, &damage) == ENOMEM && damage.known == 0);
		frame.refuses = false;
		/* Memory that is no surface here: nothing is known, now nor the next time. */
		frame.first_page = SHOWN_PAGE + 7;
		CHECK(taken().known == 0 && taken().known == 0);
		CHECK(held_locks == 0);
	}
	printf("test_damage_jobs\n");
}

/* The driver's own moves of the seed: of a surface of the caller's that is shown. */
static void test_damage_seed(void)
{
	DtvV3DUserClient a, b;
	struct dtv_v3d_damage damage;

	surfaces(&a, &b, true);
	CHECK(service.surfaceSeed(&a, 77, 5) == kIOReturnSuccess);
	CHECK(taken().seeds == 0); /* it was not followed yet */
	CHECK(service.surfaceSeed(&a, 77, 6) == kIOReturnSuccess);
	CHECK(service.surfaceSeed(&b, 77, 8) == kIOReturnSuccess);
	CHECK(service.surfaceSeed(&a, 78, 7) == kIOReturnSuccess);
	CHECK(service.surfaceSeed(&b, 78, 7) == kIOReturnNotFound);
	CHECK(service.surfaceSeed(&a, 79, 7) == kIOReturnNotFound);
	damage = taken();
	CHECK(nothing(damage) && damage.seed == 8 && damage.seeds == 5);
	/* A frame shown while it is drawn (dtvmetal_early): the move at its end is told after it was
	 * given.  The next one knows all of them, and that nothing else was written. */
	CHECK(service.surfaceSeed(&a, 77, 9) == kIOReturnSuccess);
	damage = taken();
	CHECK(nothing(damage) && damage.seed == 9 && damage.seeds == 11);
	damage = taken(); /* the same surface again */
	CHECK(nothing(damage) && damage.seed == 9 && damage.seeds == 11);
	CHECK(service.surfaceSeed(&a, 77, 7) == kIOReturnSuccess); /* told out of order */
	damage = taken();
	CHECK(nothing(damage) && damage.seed == 9 && damage.seeds == 15);
	dtv_v3d_damage_on = false;
	CHECK(service.surfaceSeed(&a, 77, 10) == kIOReturnUnsupported);
	CHECK(unlocked(bo_lock));
	printf("test_damage_seed\n");
}

/* A part of a frame: the rows and columns asked for alone, the columns out to 64 texels, the
 * addresses moved with them; and the whole frame when a row starts at no multiple of 64 bytes. */
static void test_present_parts(void)
{
	const struct dtv_v3d_rect whole = {0, 0, FRAME_WIDTH, FRAME_HEIGHT};
	struct dtv_v3d_rect two[2] = {{70, 11, 100, 31}, {1900, 1000, 4000, 4000}};
	auto part = [&](const struct dtv_v3d_rect *rect, uint32_t rects,
			uint32_t stride = FRAME_STRIDE) {
		anew();
		return dtv_v3d_present_part(0, 0, &frame, 4096, stride, FRAME_WIDTH, FRAME_HEIGHT,
					    rect, rects, &clean_ns, &wait_ns, &copy_ns);
	};
	auto is = [&](uint32_t i, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
		      uint32_t stride = FRAME_STRIDE) {
		return copied[i].offset == 4096 + (uint64_t)y * stride + x * 4 &&
		       copied[i].dst_gpu == TARGET_GPU(0) + y * FRAME_STRIDE + x * 4 &&
		       copied[i].width == width && copied[i].height == height;
	};

	presents(1, true);
	frame.length = 2 * FRAME_PAGES * DTV_V3D_PAGE_SIZE;
	give_all();
	CHECK(part(two, 2) == 0);
	CHECK(blits == 2 && is(0, 64, 11, 64, 20) && is(1, 1856, 1000, 64, 80));
	CHECK(service.fPresents == 1 && clean_ns == 6000 && copy_ns == 10600000);
	CHECK(frame.wired == 0 && frame.held == 1 && holds == 0 && held_locks == 0);
	two[0] = {0, 5, 1857, 6}; /* the last 64 texels too */
	CHECK(part(two, 1) == 0 && blits == 1 && is(0, 0, 5, FRAME_WIDTH, 1));
	two[0] = {5, 5, 5, 6}; /* empty: the other alone */
	CHECK(part(two, 2) == 0 && blits == 1 && is(0, 1856, 1000, 64, 80));
	CHECK(part(two, 1) == 0 && blits == 0 && sources == 0 && holds == 0);
	CHECK(part(two, 0) == 0 && blits == 0);
	CHECK(part(two, 3) == EINVAL && blits == 0);
	CHECK(part(nullptr, 0) == 0 && blits == 1 && is(0, 0, 0, FRAME_WIDTH, FRAME_HEIGHT));
	CHECK(part(&whole, 1) == 0 && blits == 1 && is(0, 0, 0, FRAME_WIDTH, FRAME_HEIGHT));
	two[0] = {0, 1, 64, 2};
	CHECK(part(two, 2, FRAME_STRIDE + 16) == 0 && blits == 1);
	CHECK(is(0, 0, 0, FRAME_WIDTH, FRAME_HEIGHT, FRAME_STRIDE + 16));
	/* A copy that fails is the end of it, and is said. */
	blit_rc = DTV_V3D_ERR_TIMEOUT;
	CHECK(part(two, 2) == ETIMEDOUT && blits == 1);
	printf("test_present_parts\n");
}
#endif /* DTV_V3D_DAMAGE_H */

#if defined(DTV_V3D_OVERLAP)
/* The next job's bin beside a render (dtvgpu_overlap=1): what the worker does of it, and when
 * fJobLock is free.  A and B are the jobs of one connection; A names handle 3 and B handle 4,
 * of ours, and 5, an Apple surface. */
static void test_overlap(void)
{
	static const struct dtv_v3d_surface_ops ops = {};
	uint32_t of_a[] = {3}, of_b[] = {4, 5};
	struct dtv_v3d_kq_job job[2] = {};
	DtvV3DUserClient a;
	enum { KEPT, OVER, PRESENT, HANGS, STUCK, ORPHANS, CASES };

	a.fQueue.client = &a;
	for (uint32_t i = 0; i < 2; i++) {
		job[i].q.conn = &a.fQueue.q;
		job[i].handles = i == 0 ? of_a : of_b;
		job[i].count = i + 1;
	}
	for (int what = 0; what < CASES; what++) {
		std::string first, second;
		int rc;

		presents(1, true);
		fill(&a, 0);
		for (uint32_t h = 3; h < 6; h++) {
			struct dtv_v3d_bo *slot = &dtv_v3d_bo_table[h];

			slot->in_use = slot->is_import = slot->cpu_cached = true;
			slot->owner = &a;
			slot->size = 4096;
			slot->apple_ops = h == 5 ? &ops : nullptr;
			dtv_v3d_import_open(&slot->import_state, 0);
		}
		memset(cleaned, 0, sizeof(cleaned));
		memset(flushed, 0, sizeof(flushed));
		told_beside = {};
		service.fJobKept = false;
		service.fSubmits = service.fImportSubmits = service.fFlushedBytes = 0;
		early_status = what == HANGS || what == STUCK ? DTV_V3D_ERR_TIMEOUT : 0;
		present_waits = what == PRESENT || what == HANGS || what == STUCK;
		bin_hangs = what == HANGS || what == STUCK;
		reset_fails = what == STUCK;
		early_runs = what != OVER;
		dtv_v3d_orphans = what == ORPHANS; /* of a GPU that was blocked, and is no more */
		next_job = &job[1];
		forgot();
		rc = DtvV3D::queueRun(&service, &a.fQueue, &job[0]);
		CHECK(rc == 0 && next_job == nullptr);
		first = so_far();
		/* Its surfaces before its bin, and not after it; A's on both sides. */
		CHECK(flushed[3] == 2 && cleaned[3] == 0);
		CHECK(flushed[4] == 1 && cleaned[5] == 1 && flushed[5] == 0);
		CHECK(told_beside.calls == 1 && told_beside.ns == 70000 && told_beside.starved);
		CHECK(told_beside.runs == (what != OVER));
		CHECK(service.fJobKept == (what == KEPT || what == ORPHANS));
		CHECK(unlocked(job_lock) == !service.fJobKept && unlocked(bo_lock));
		CHECK((held_locks == HELD_JOB) == service.fJobKept);

		forgot();
		rc = DtvV3D::queueRun(&service, &a.fQueue, &job[1]);
		second = so_far();
		CHECK(rc == early_status);
		CHECK(!service.fJobKept && held_locks == 0 && unlocked(job_lock));
		CHECK(told_beside.calls == 1 && early_args == nullptr && holds == 0);
		/* Its surfaces' second time is after its render; the first is not done again. */
		CHECK(cleaned[5] == 1 && flushed[5] == (what == STUCK ? 0 : 1));
		CHECK(flushed[4] == (what == STUCK ? 1 : 2) && flushed[3] == 2);
		CHECK(gpu_jobs == 1 && service.fSubmits == (what == STUCK ? 1 : 2));

		CHECK(first.find("render") < first.find("bin "));
		CHECK((first.find("binned") != std::string::npos) ==
		      (what == PRESENT || what == HANGS || what == STUCK));
		CHECK((first.find("reset") != std::string::npos) == (what == HANGS || what == STUCK));
		if (what == KEPT || what == ORPHANS) {
			/* Nothing is let go of between the two, nor taken again. */
			CHECK(first.find("J-") == std::string::npos);
			CHECK(second.compare(0, 6, "finish") == 0);
		} else {
			CHECK(first.size() > 2 && first.compare(first.size() - 2, 2, "J-") == 0);
			CHECK(second.compare(0, 3, "J+ ") == 0);
		}
		/* What a GPU that was blocked kept is given back once the lock is free. */
		CHECK(!dtv_v3d_orphans && dtv_v3d_blocked == (what == STUCK));
		dtv_v3d_blocked = dtv_v3d_orphans = bos_kept = false;
		reset_fails = flush_fails = false;
		early_status = 0;
	}

	/* The GPU cannot take it: B is the next still, and begins in its turn, whole. */
	for (int blocked = 0; blocked < 2; blocked++) {
		presents(1, true);
		fill(&a, 0);
		forgot();
		told_beside = {};
		job[1].count = 0;
		next_job = &job[1];
		pthread_mutex_lock(&job_lock->mutex);
		dtv_v3d_blocked = blocked != 0;
		dtv_v3d_hw_state.flush_wanted = flush_fails = blocked == 0;
		DtvV3D::binBeside(&service);
		pthread_mutex_unlock(&job_lock->mutex);
		CHECK(so_far() == (blocked ? "B+ B-" : "B+ flush B-") && early_args == nullptr);
		dtv_v3d_blocked = dtv_v3d_hw_state.flush_wanted = flush_fails = false;
		CHECK(service.runCL(&a, &job[1].args.cl, nullptr, 0, 0) == 0 && gpu_jobs == 1);
		CHECK(told_beside.calls == 0 && held_locks == 0 && !service.fJobKept);
	}

	/* A job that came: the worker is woken, and told why. */
	wakeups = nudges = 0;
	DtvV3D::queueNudge(&service);
	CHECK(wakeups == 1 && nudges == 1);
	printf("test_overlap\n");
}
#endif

/* ---- The slices (dtvgpu_slice=N) ----------------------------------------------------------------
 * Through the worker (DtvV3D::queueRun), as the queue has a job: one slice a call. */
#if defined(DTV_V3D_CSD_SLICE)

/* The compute job of the wallpaper's extension: 60x68x1 workgroups of 256, a supergroup of one,
 * so 65,280 batches (cfg[4] counts them on IP revision 10), cut towards 16 ms by a GPU that takes
 * a microsecond a batch.  The first slice is at most 1,024 batches; each next one takes what took
 * 16 ms at the last one's pace, and at most four times the last one.  A slice is count_y rows of
 * 60 workgroups from first_y. */
static const struct {
	uint32_t count_y, first_y, batches;
} wallpaper[] = {
	{1, 0, 960}, {4, 1, 3840}, {16, 5, 15360}, {16, 21, 15360}, {16, 37, 15360}, {15, 53, 14400},
};
#define WALLPAPER_SLICES (sizeof(wallpaper) / sizeof(wallpaper[0]))

/* A's job of the queue, naming handles 3, 4 and 5: 3 and 5 Apple surfaces, 4 one of ours. */
static void sliced_client(DtvV3DUserClient *a, struct dtv_v3d_kq_job *job, uint32_t *handles)
{
	static const struct dtv_v3d_surface_ops ops = {};

	fill(a, 0);
	memset(cleaned, 0, sizeof(cleaned));
	memset(flushed, 0, sizeof(flushed));
	forgot();
	for (uint32_t h = 3; h < 6; h++) {
		struct dtv_v3d_bo *slot = &dtv_v3d_bo_table[h];

		slot->in_use = slot->is_import = slot->cpu_cached = true;
		slot->owner = a;
		slot->size = 4096;
		slot->apple_ops = h != 4 ? &ops : nullptr;
		dtv_v3d_import_open(&slot->import_state, 0);
	}
	memset(job, 0, sizeof(*job));
	job->q.conn = &a->fQueue.q;
	job->csd = true;
	job->handles = handles;
	job->count = 3;
	handles[0] = 3;
	handles[1] = 4;
	handles[2] = 5;
	job->args.csd.cfg[0] = 60u << 16;
	job->args.csd.cfg[1] = 68u << 16;
	job->args.csd.cfg[2] = 1u << 16;
	job->args.csd.cfg[3] = 1u << DTV_V3D_CSD_CFG3_WGS_PER_SG_SHIFT |
				15u << DTV_V3D_CSD_CFG3_BATCHES_PER_SG_M1_SHIFT;
	job->args.csd.cfg[4] = 65280u;
	job->args.csd.cfg[5] = 0x00400001u;
	job->args.csd.cfg[6] = 0x00410000u;
	a->fQueue.client = a;
	dtv_v3d_hw_state.ver = 71;
	dtv_v3d_hw_state.csd_iprev = 10;
	dtv_v3d_hw_state.prof_on = false;
	dtv_v3d_csd_slice_ms = 16;
	csd_us = 0;
	csd_us_a_batch = 1;
	csd_fails_at = 0;
	csd_fails_how = 0;
	csd_wants_reset = false;
	csd_vios = 0;
	csd_runs = 0;
	profiles = 0;
	service.fCsdJobs = service.fCsdFailed = 0;
}

/* The i-th slice of the wallpaper's was given to the core: a copy of the job whose cfg[0..2] and
 * [4] are the slice's, the job's own cfg untouched, the next slice prepared when there is one
 * more, and the worker's locks let go. */
static void slice_given(uint32_t i, bool more, const struct dtv_v3d_kq_job *job)
{
	CHECK(csd_runs == i + 1u && csd_args != &job->args.csd);
	CHECK(csd_args->cfg[0] == 60u << 16);
	CHECK(csd_args->cfg[1] == ((wallpaper[i].count_y << 16) | wallpaper[i].first_y));
	CHECK(csd_args->cfg[2] == 1u << 16);
	CHECK(csd_args->cfg[3] == job->args.csd.cfg[3] && csd_args->cfg[5] == job->args.csd.cfg[5] &&
	      csd_args->cfg[6] == job->args.csd.cfg[6]);
	CHECK(csd_args->cfg[4] == wallpaper[i].batches);
	CHECK(job->args.csd.cfg[0] == 60u << 16 && job->args.csd.cfg[1] == 68u << 16 &&
	      job->args.csd.cfg[4] == 65280u);
	CHECK(job->slice.count == i + 1u + (more ? 1u : 0u));
	CHECK(held_locks == 0 && unlocked(service.fJobLock) && unlocked(service.fBoLock) && holds == 0);
}

/* A long job in slices: the grid once, and nothing of an end before the last slice; the surfaces
 * maintained once on each side of the job; a failure in the third slice ends the job once; so
 * does a violation; another job's reset between two slices leaves the next one where it was; a
 * GPU blocked between two slices ends the job. */
static void test_csd_slices(void)
{
	uint32_t handles[3];
	DtvV3DUserClient a;
	struct dtv_v3d_kq_job job;
	uint32_t batches = 0;

	sliced_client(&a, &job, handles);
	for (uint32_t i = 0; i < WALLPAPER_SLICES; i++) {
		const bool last = i + 1u == WALLPAPER_SLICES;

		if (last) {
			log_once = true; /* its line is looked at */
		}
		CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) ==
		      (last ? DTV_V3D_OK : DTV_V3D_QUEUE_AGAIN));
		slice_given(i, !last, &job);
		batches += csd_args->cfg[4];
		CHECK(service.fCsdJobs == (last ? 1u : 0u)); /* counted at its end alone */
		CHECK(service.fCsdFailed == 0 && profiles == 0);
	}
	CHECK(batches == 65280u && job.slice.count == WALLPAPER_SLICES && job.slice.spent_us == 65280u);
	CHECK(gpu_resets == 0);
	/* Cleaned before the first slice, invalidated after the last: once each on each side. */
	CHECK(cleaned[3] == 1 && cleaned[5] == 1 && flushed[3] == 1 && flushed[5] == 1);
	CHECK(flushed[4] == 2 && cleaned[4] == 0);
	CHECK(log_lines == 1 && log_last.find("60x68x1 workgroups") != std::string::npos);
	CHECK(log_last.find("65280 batches (cfg4 65280, iprev 10)") != std::string::npos);
	CHECK(log_last.find(": done in 65280 us, 6 slices, 0 mmu violations (0)") != std::string::npos);

	/* The third slice is never finished by the GPU: the job ends with that, once, the GPU reset
	 * for it, and the surfaces invalidated after the failure. */
	sliced_client(&a, &job, handles);
	csd_fails_at = 3;
	csd_fails_how = DTV_V3D_ERR_TIMEOUT;
	csd_wants_reset = true;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(service.fCsdJobs == 0 && flushed[3] == 0 && gpu_resets == 0);
	log_once = true;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_ERR_TIMEOUT);
	slice_given(2, false, &job);
	CHECK(gpu_resets == 1 && service.fCsdJobs == 1 && service.fCsdFailed == 1);
	CHECK(cleaned[3] == 1 && flushed[3] == 1 && flushed[5] == 1 && flushed[4] == 2);
	CHECK(log_lines == 1 && log_last.find(": timeout, GPU reset in 4800 us, 3 slices,") !=
	      std::string::npos);

	/* A slice that meets an MMU violation and finishes ends the job with it: its time counts. */
	sliced_client(&a, &job, handles);
	csd_fails_at = 2;
	csd_fails_how = DTV_V3D_ERR_IO;
	csd_vios = 2;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	log_once = true;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_ERR_IO);
	CHECK(csd_runs == 2 && gpu_resets == 0 && service.fCsdJobs == 1 && service.fCsdFailed == 1);
	CHECK(job.slice.count == 2u && job.slice.spent_us == 4800u);
	CHECK(flushed[3] == 1 && flushed[5] == 1 && flushed[4] == 2);
	CHECK(log_lines == 1 && log_last.find(": done after an mmu violation in 4800 us, 2 slices, "
	      "2 mmu violations (-5)") != std::string::npos);

	/* Another job's reset between two slices, and a map: the next slice goes on from where the
	 * last stopped, after the flush -- the GPU held nothing of the job when it was reset. */
	sliced_client(&a, &job, handles);
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	dtv_v3d_hw_state.reset_count++;
	dtv_v3d_hw_state.flush_wanted = true;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	slice_given(1, true, &job);
	CHECK(gpu_flushes == 1 && gpu_resets == 0 && service.fCsdJobs == 0 && flushed[3] == 0);

	/* The GPU is blocked between two slices: none runs, the job ends for its submitter, and it
	 * is counted for nothing, as a job that could not start is not. */
	dtv_v3d_blocked = true;
	dtv_v3d_blocked_until = now_us + DTV_V3D_RESET_AGAIN_US;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_ERR_IO);
	CHECK(csd_runs == 2 && service.fCsdJobs == 0 && service.fCsdFailed == 0 && held_locks == 0);
	dtv_v3d_blocked = false;
	dtv_v3d_csd_slice_ms = 0;
	printf("test_csd_slices\n");
}

/* Without the argument, and for what is not cut, the core is given the job itself: its own args,
 * whole, as ever. */
static void test_csd_slice_argument(void)
{
	/* The cfg[0], cfg[1], cfg[3] and cfg[4] of jobs that are not cut: under 1,024 batches,
	 * exactly 1,024, an offset, another cfg[4], a cfg[3] that is not what Mesa writes for its
	 * supergroup, a greatest supergroup ID, the overlap with the dispatch before.  The rest is
	 * the wallpaper's. */
	static const uint32_t base3 = 1u << DTV_V3D_CSD_CFG3_WGS_PER_SG_SHIFT |
				      15u << DTV_V3D_CSD_CFG3_BATCHES_PER_SG_M1_SHIFT;
	static const uint32_t whole[][4] = {
		{60u << 16, 1u << 16, base3, 960u},
		{64u << 16, 1u << 16, base3, 1024u},
		{60u << 16 | 3u, 68u << 16, base3, 65280u},
		{60u << 16, 68u << 16, base3, 65281u},
		{60u << 16, 68u << 16, (base3 & ~(15u << 12)) | (14u << 12), 65280u},
		{60u << 16, 68u << 16, (base3 & ~(1u << 8)) | (2u << 8), 65280u},
		{60u << 16, 68u << 16, base3 | 1u << 20, 65280u},
		{60u << 16, 68u << 16, base3 | 1u << 26, 65280u},
	};
	uint32_t handles[3];
	DtvV3DUserClient a;
	struct dtv_v3d_kq_job job;

	/* Without the argument: the job itself, whole. */
	sliced_client(&a, &job, handles);
	dtv_v3d_csd_slice_ms = 0;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_OK);
	CHECK(csd_runs == 1 && csd_args == &job.args.csd && job.slice.count == 0);
	CHECK(cleaned[3] == 1 && flushed[3] == 1 && flushed[5] == 1 && flushed[4] == 2);

	/* No queue: runCSD is given no slice, and gives the core the job itself. */
	sliced_client(&a, &job, handles);
	dtv_v3d_queue_on = false;
	CHECK(service.runCSD(&a, &job.args.csd, handles, 3, 0, nullptr) == DTV_V3D_OK);
	CHECK(csd_runs == 1 && csd_args == &job.args.csd);
	dtv_v3d_queue_on = true;

	/* With the argument: what is not cut is given as it is, once. */
	for (const auto &w : whole) {
		sliced_client(&a, &job, handles);
		job.args.csd.cfg[0] = w[0];
		job.args.csd.cfg[1] = w[1];
		job.args.csd.cfg[3] = w[2];
		job.args.csd.cfg[4] = w[3];
		CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_OK);
		CHECK(csd_runs == 1 && csd_args == &job.args.csd && job.slice.count == 0);
		CHECK(csd_cfg[0] == job.args.csd.cfg[0] && csd_cfg[1] == job.args.csd.cfg[1] &&
		      csd_cfg[3] == job.args.csd.cfg[3] && csd_cfg[4] == job.args.csd.cfg[4]);
	}

	/* No workgroup in a dimension: the core starts none of it, whole. */
	sliced_client(&a, &job, handles);
	job.args.csd.cfg[1] = 0u;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_OK);
	CHECK(csd_runs == 1 && csd_args == &job.args.csd && job.slice.count == 0);

	/* One workgroup over 1,024 batches: cut, the first slice those 1,024 batches, the rest the
	 * next. */
	sliced_client(&a, &job, handles);
	job.args.csd.cfg[0] = 65u << 16;
	job.args.csd.cfg[1] = 1u << 16;
	job.args.csd.cfg[4] = 1040u;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(csd_args != &job.args.csd && csd_cfg[0] == 64u << 16 && csd_cfg[1] == 1u << 16 &&
	      csd_cfg[4] == 1024u && cleaned[3] == 1 && flushed[3] == 0);
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_OK);
	CHECK(csd_runs == 2 && csd_cfg[0] == ((1u << 16) | 64u) && csd_cfg[4] == 16u &&
	      job.slice.count == 2u && job.slice.spent_us == 1040u && flushed[3] == 1);
	CHECK(service.fCsdJobs == 1 && service.fCsdFailed == 0);

	/* Before IP revision 6, cfg[4] is the batches less one: counted so, in the job and in its
	 * slices. */
	sliced_client(&a, &job, handles);
	dtv_v3d_hw_state.csd_iprev = 2;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_OK);
	CHECK(csd_args == &job.args.csd); /* 65,280 is not Mesa's count there: whole */
	sliced_client(&a, &job, handles);
	dtv_v3d_hw_state.csd_iprev = 2;
	job.args.csd.cfg[4] = 65279u;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(csd_cfg[0] == 60u << 16 && csd_cfg[1] == 1u << 16 && csd_cfg[4] == 959u);
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(csd_cfg[1] == ((4u << 16) | 1u) && csd_cfg[4] == 3839u);
	dtv_v3d_csd_slice_ms = 0;
	printf("test_csd_slice_argument\n");
}

/* The profile of a cut job (dtvgpu_prof=1): made once, at its end; its steps cover it from its
 * entry to its exit, and the time the GPU was the others' between its slices is its wait for it. */
static void test_csd_slice_profile(void)
{
	uint32_t handles[3];
	DtvV3DUserClient a;
	struct dtv_v3d_kq_job job;
	struct dtv_v3d_prof prof = {};
	uint64_t steps = 0;

	sliced_client(&a, &job, handles);
	dtv_v3d_hw_state.prof_on = true;
	for (uint32_t i = 0; i < WALLPAPER_SLICES; i++) {
		const bool last = i + 1u == WALLPAPER_SLICES;

		CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) ==
		      (last ? DTV_V3D_OK : DTV_V3D_QUEUE_AGAIN));
		CHECK(profiles == (last ? 1u : 0u)); /* not before the last slice */
		if (!last) {
			usleep(20000); /* the GPU is the others' between two slices */
		}
	}
	dtv_v3d_hw_state.prof_on = false;
	CHECK(!dtv_v3d_prof_add(&prof, &profiled, 1u) && prof.csd == 1u && prof.cl == 0u);
	for (uint32_t i = 0; i < DTV_V3D_PROF_STEPS; i++) {
		steps += prof.ticks[i];
	}
	CHECK(profiled.exit > profiled.entry && steps == profiled.exit - profiled.entry);
	/* Five gaps of 20 ms against microseconds of the job's own: each of its steps a hundredth
	 * of the job at most, and the wait for the GPU nine tenths of it at least. */
	for (uint32_t i = 0; i < DTV_V3D_PROF_STEPS; i++) {
		if (i != DTV_V3D_PROF_LOCK) {
			CHECK(prof.ticks[i] * 100u <= steps);
		}
	}
	CHECK(prof.ticks[DTV_V3D_PROF_LOCK] * 10u >= steps * 9u);

	/* A job whose last slice is never finished counts for nothing, as a whole one would not. */
	struct dtv_v3d_prof again = {};

	sliced_client(&a, &job, handles);
	dtv_v3d_hw_state.prof_on = true;
	csd_fails_at = 3;
	csd_fails_how = DTV_V3D_ERR_TIMEOUT;
	csd_wants_reset = true;
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_QUEUE_AGAIN);
	CHECK(DtvV3D::queueRun(&service, &a.fQueue, &job) == DTV_V3D_ERR_TIMEOUT);
	dtv_v3d_hw_state.prof_on = false;
	CHECK(profiles == 1 && dtv_v3d_prof_add(&again, &profiled, 1u) == false);
	CHECK(again.csd == 0u && again.last_exit == profiled.exit);
	dtv_v3d_csd_slice_ms = 0;
	printf("test_csd_slice_profile\n");
}
#endif /* DTV_V3D_CSD_SLICE */


int main(void)
{
	service.fBoLock = IOLockAlloc();
	service.fJobLock = IOLockAlloc();
	service.fPresentLock = IOLockAlloc();
	job_lock = service.fJobLock;
	present_lock = service.fPresentLock;
	bo_lock = service.fBoLock;
	test_two_creations();
	test_bad_creations();
	test_flush_once();
	test_wait_bo();
	test_wait_surface();
	test_flush_before_job();
	test_give_back();
	test_blocked();
	test_present_console();
	test_present_target();
	test_present_to();
	test_present_beside();
	test_present_beside_stuck();
	test_present_beside_reset();
	test_present_not_ready();
	test_copy_surface_locks();
#if defined(DTV_V3D_CSD_SLICE)
	test_csd_slices();
	test_csd_slice_argument();
	test_csd_slice_profile();
#endif /* DTV_V3D_CSD_SLICE */
#ifdef DTV_V3D_DAMAGE_H
	test_damage_jobs();
	test_damage_seed();
	test_present_parts();
#endif
#if defined(DTV_V3D_OVERLAP)
	test_overlap();
#endif
	CHECK(held_locks == 0 && unlocked(job_lock) && unlocked(present_lock) && unlocked(bo_lock));
	IOLockFree(service.fPresentLock);
	IOLockFree(service.fJobLock);
	IOLockFree(service.fBoLock);
	printf("%lu checks, %lu failed\n", checks, failures);
	return failures != 0;
}
