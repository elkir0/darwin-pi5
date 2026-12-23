/*
 * fake_kernel.c: the DtvV3D kernel service with no GPU behind it, so that Mesa's
 * v3d driver compiles its shaders and builds its command lists on a Mac.
 *
 * It stands under tools/gpu/dtvdrm (compiled with -DDTVDRM_TEST) in place of
 * IOKit: it says it is the Pi 5's V3D 7.1, gives each BO ordinary memory and an
 * address, and checks what a job hands it instead of running it.
 *
 * DTV_FAKE_QUEUE gives it the board's queue of jobs (dtvgpu_queue=1), which it has not without:
 *   1: a job ends a little later, on another thread, each after the one before it
 *      (DTV_FAKE_SEED chooses the delays);
 *   2: a job ends only when somebody waits for it, or when the queue is full. A wait
 *      forgotten is then found each time.
 * The memory of the BOs a job names cannot be touched until it ends: the processor that reads
 * or writes it too early stops the program, with a line that names the BO. A job does not say
 * which it only reads, and the processor may read those too: rwa_dryrun_only_read() does.
 *
 * DTV_FAKE_DAMAGE=1 makes it a kernel that wants to know what a job writes in the surfaces it
 * names (dtvfbdamage): fake_kernel.h, rwa_dryrun_surface_written().
 *
 * SPDX-License-Identifier: MIT
 */

#include <IOKit/IOReturn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "drm.h"
#include "dtv_v3d_abi.h"
#include "dtvdrm.h"
#include "fake_kernel.h"
#include "v3d_drm.h"

#define FAKE_PAGE_SIZE 4096u
#define FAKE_ADDRESS_SPACE (1ull << 32)

/* The board's kernel refuses a job that names more BOs (dtv_v3d_abi.h). */
#define FAKE_MAX_JOB_HANDLES 1024u

/* What the board's registers read (docs/facts.md, "The identification of the GPU"):
 * HUB_IDENT3's revision 10 is what makes Mesa pack the shader record of the 2712D0.
 * The features are the macOS route's, with dtvgpu_csd=1. A parameter that is not here
 * is refused, as that kernel refuses it. */
static const struct {
	uint32_t param;
	uint32_t value;
} g_params[] = {
    {DRM_V3D_PARAM_V3D_UIFCFG, 0x00000045u},
    {DRM_V3D_PARAM_V3D_HUB_IDENT1, 0x00081117u},
    {DRM_V3D_PARAM_V3D_HUB_IDENT2, 0x00001900u},
    {DRM_V3D_PARAM_V3D_HUB_IDENT3, 0x00020a10u},
    {DRM_V3D_PARAM_V3D_CORE0_IDENT0, 0x07443356u},
    {DRM_V3D_PARAM_V3D_CORE0_IDENT1, 0x81001431u},
    {DRM_V3D_PARAM_V3D_CORE0_IDENT2, 0xc0078101u},
    {DRM_V3D_PARAM_SUPPORTS_TFU, 0u},
    {DRM_V3D_PARAM_SUPPORTS_CSD, 1u},
    {DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH, 1u},
    {DRM_V3D_PARAM_SUPPORTS_PERFMON, 0u},
    {DRM_V3D_PARAM_SUPPORTS_MULTISYNC_EXT, 0u},
    {DRM_V3D_PARAM_SUPPORTS_CPU_QUEUE, 0u},
};

struct fake_bo {
	void *memory;
	uint64_t size;
	uint32_t offset;
	uint32_t mappings;
	uint32_t surface_id; /* 0: created with CREATE_BO; else an imported IOSurface */
	bool alive;
	bool only_read; /* what rwa_dryrun_only_read() said */
	uint32_t jobs;	/* the queued jobs that name it, */
	uint64_t seq;	/* and the last of them */
};

/* The one IOSurface the dry-run bench can import: a 1920x1080 BGRA frame, the
 * size of the loader's. Any other ID is refused with kIOReturnNotFound, as the
 * board's kernel refuses a surface its kext cannot look up. (The IDs of a Mac's
 * own surfaces are small and used again: 42 was one of a test's, now and then,
 * and the bench then took a surface that the test had not given.) */
#define FAKE_SURFACE_ID 0xdf000001u
#define FAKE_SURFACE_WIDTH 1920u
#define FAKE_SURFACE_HEIGHT 1080u
#define FAKE_SURFACE_SIZE (1920ull * 1080ull * 4ull)

/* The surfaces a test gives (rwa_dryrun_surface), beside that one. */
struct fake_surface {
	uint32_t id;
	void *memory;
	uint64_t size;
	unsigned (*seed)(unsigned id);
	unsigned char fill;
	bool dirty; /* the processor wrote, and nobody cleaned its caches */
	/* the kernel's: struct dtv_v3d_import */
	uint32_t known_seed;
	bool cpu_dirty, job_since;
	/* what the jobs said that they write (DTV_FAKE_DAMAGE), as rwa_dryrun_surface_written() */
	int written;
	uint32_t rect[4];
	uint32_t own_seed;
};
static struct fake_surface g_surfaces[16];
static unsigned g_surface_count, g_imports, g_surface_jobs;

/* A BO's handle is its index here plus one: 0 is never a handle. */
static struct fake_bo *g_bos;
static uint32_t g_bo_count;
static uint32_t g_bo_cap;

/* Page 0 is never given: some units of the GPU read the address 0 as "none". */
static uint64_t g_next_offset = FAKE_PAGE_SIZE;

static unsigned g_draw_jobs;
static unsigned g_faults;

/* --- The queue of jobs (DTV_FAKE_QUEUE) --- */

#define FAKE_QUEUE_JOBS 16u

struct fake_job {
	uint32_t *handles;
	uint32_t count;
};

/* Every call of dtvdrm holds it: with a queue, Mesa is waited for on other threads. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_changed = PTHREAD_COND_INITIALIZER;

static int g_queue;	  /* DTV_FAKE_QUEUE */
static bool g_damage;	  /* DTV_FAKE_DAMAGE: the kernel is told what a job writes */
static bool g_reads_free; /* DTV_FAKE_READS: the processor may read what a job uses */
static uint32_t g_seed;
static struct fake_job g_jobs[FAKE_QUEUE_JOBS]; /* job seq is at seq % FAKE_QUEUE_JOBS */
static uint64_t g_queued, g_ended;		/* the last job queued, the last that ended */
static uint64_t g_fails;			/* the job that fails, 0: none */
static bool g_error;				/* it ended, and nobody was told */
static unsigned g_waits;

unsigned rwa_dryrun_draw_jobs(void)
{
	return g_draw_jobs;
}

unsigned rwa_dryrun_faults(void)
{
	return g_faults;
}

unsigned rwa_dryrun_jobs(void)
{
	return (unsigned)__atomic_load_n(&g_queued, __ATOMIC_RELAXED);
}

unsigned rwa_dryrun_waits(void)
{
	return __atomic_load_n(&g_waits, __ATOMIC_RELAXED);
}

void rwa_dryrun_fail(unsigned n)
{
	pthread_mutex_lock(&g_lock);
	g_fails = g_queued + n;
	pthread_mutex_unlock(&g_lock);
}

void rwa_dryrun_only_read(const void *map, int only_read)
{
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0; i < g_bo_count; i++) {
		if (g_bos[i].alive && g_bos[i].memory == map)
			g_bos[i].only_read = only_read != 0;
	}
	pthread_mutex_unlock(&g_lock);
}

/* Refuse a job, in one line. */
static int32_t __attribute__((format(printf, 1, 2))) fault(const char *format, ...)
{
	va_list args;

	fputs("v3d-dryrun: the kernel refuses a job: ", stderr);
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
	g_faults++;
	return kIOReturnBadArgument;
}

static struct fake_surface *find_surface(uint32_t id)
{
	for (unsigned i = 0; id != 0 && i < g_surface_count; i++) {
		if (g_surfaces[i].id == id)
			return &g_surfaces[i];
	}
	return NULL;
}

void rwa_dryrun_surface(unsigned id, void *memory, unsigned long long size,
			unsigned (*seed)(unsigned id), unsigned char fill)
{
	pthread_mutex_lock(&g_lock);
	struct fake_surface *s = find_surface(id);
	if (!s && g_surface_count < sizeof(g_surfaces) / sizeof(g_surfaces[0]))
		s = &g_surfaces[g_surface_count++];
	if (s && memory && s->memory == memory)
		s->fill = fill;
	else if (s)
		*s = (struct fake_surface){.id = memory ? id : UINT32_MAX,
					   .memory = memory,
					   .size = size,
					   .seed = seed,
					   .fill = fill};
	pthread_mutex_unlock(&g_lock);
}

void rwa_dryrun_surface_wrote(unsigned id)
{
	pthread_mutex_lock(&g_lock);
	struct fake_surface *s = find_surface(id);
	if (s)
		s->dirty = true;
	pthread_mutex_unlock(&g_lock);
}

unsigned rwa_dryrun_surfaces_held(void)
{
	unsigned held = 0;

	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0; i < g_bo_count; i++)
		held += g_bos[i].alive && g_bos[i].surface_id != 0;
	pthread_mutex_unlock(&g_lock);
	return held;
}

unsigned rwa_dryrun_imports(void)
{
	return __atomic_load_n(&g_imports, __ATOMIC_RELAXED);
}

unsigned rwa_dryrun_surface_jobs(void)
{
	return __atomic_load_n(&g_surface_jobs, __ATOMIC_RELAXED);
}

int rwa_dryrun_surface_written(unsigned id, unsigned rect[4])
{
	int written = 0;

	pthread_mutex_lock(&g_lock);
	struct fake_surface *s = find_surface(id);
	if (s) {
		written = s->written;
		memcpy(rect, s->rect, sizeof(s->rect));
		s->written = 0;
	}
	pthread_mutex_unlock(&g_lock);
	return written;
}

unsigned rwa_dryrun_surface_seed(unsigned id)
{
	pthread_mutex_lock(&g_lock);
	const struct fake_surface *s = find_surface(id);
	unsigned seed = s ? s->own_seed : 0;
	pthread_mutex_unlock(&g_lock);
	return seed;
}

static struct fake_bo *find_bo(uint32_t handle)
{
	if (handle == 0 || handle > g_bo_count || !g_bos[handle - 1u].alive)
		return NULL;
	return &g_bos[handle - 1u];
}

/* Whether [address, address + size) lies in one living BO. */
static bool in_a_bo(uint32_t address, uint64_t size)
{
	for (uint32_t i = 0; i < g_bo_count; i++) {
		const struct fake_bo *bo = &g_bos[i];

		if (bo->alive && address >= bo->offset && address - bo->offset < bo->size)
			return size <= bo->size - (address - bo->offset);
	}
	return false;
}

/* --- The selectors --- */

static int32_t get_param(struct drm_v3d_get_param *param)
{
	if (param->pad != 0)
		return kIOReturnBadArgument;
	if (param->param == DTV_V3D_PARAM_DAMAGE && g_damage) {
		param->value = 1;
		return kIOReturnSuccess;
	}
	for (size_t i = 0; i < sizeof(g_params) / sizeof(g_params[0]); i++) {
		if (g_params[i].param == param->param) {
			param->value = g_params[i].value;
			return kIOReturnSuccess;
		}
	}
	return kIOReturnUnsupported;
}

/* Give a new BO its memory and its address in the GPU's space; *handle is its
 * index in g_bos plus one. surface_id is 0 for a created BO, else the ID of the
 * IOSurface it stands for. Returns 0, or an IOReturn. */
static int32_t new_bo(uint64_t size, uint32_t surface_id, uint32_t *handle, uint32_t *offset)
{
	if (size == 0)
		return kIOReturnBadArgument;

	/* An address is never given twice, so that one kept past its BO's end is found,
	 * and a page is left out after each BO, so that one past a BO's end is in none. */
	if (size + FAKE_PAGE_SIZE > FAKE_ADDRESS_SPACE - g_next_offset)
		return kIOReturnNoMemory;

	if (g_bo_count == g_bo_cap) {
		uint32_t cap = g_bo_cap ? g_bo_cap * 2u : 64u;
		struct fake_bo *next = realloc(g_bos, cap * sizeof(*next));
		if (!next)
			return kIOReturnNoMemory;
		g_bos = next;
		g_bo_cap = cap;
	}

	/* (with a queue, pages of its own, to protect) */
	const struct fake_surface *surface = find_surface(surface_id);
	void *memory = surface ? surface->memory
		       : g_queue
			   ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0)
			   : calloc(1, size);
	if (!memory || memory == MAP_FAILED)
		return kIOReturnNoMemory;

	g_bos[g_bo_count++] = (struct fake_bo){
	    .memory = memory,
	    .size = size,
	    .offset = (uint32_t)g_next_offset,
	    .surface_id = surface_id,
	    .alive = true,
	};
	*handle = g_bo_count;
	*offset = (uint32_t)g_next_offset;
	g_next_offset += size + FAKE_PAGE_SIZE;
	return kIOReturnSuccess;
}

static int32_t create_bo(struct drm_v3d_create_bo *create)
{
	uint64_t size = ((uint64_t)create->size + FAKE_PAGE_SIZE - 1u) & ~(FAKE_PAGE_SIZE - 1ull);

	return new_bo(size, 0, &create->handle, &create->offset);
}

/* As the board's kernel does: one handle per surface and connection, so a second
 * import of the same surface returns the BO it already has. */
static int32_t import_surface(struct dtv_v3d_import_surface *imp)
{
	if (imp->pad != 0)
		return kIOReturnBadArgument;
	struct fake_surface *s = find_surface(imp->surface_id);
	if (!s && (g_surface_count != 0 || imp->surface_id != FAKE_SURFACE_ID))
		return kIOReturnNotFound;
	g_imports++;
	const uint32_t seed = s ? s->seed(s->id) : 0;

	for (uint32_t i = 0; i < g_bo_count; i++) {
		if (g_bos[i].alive && g_bos[i].surface_id == imp->surface_id) {
			imp->handle = i + 1u;
			imp->offset = g_bos[i].offset;
			imp->size = g_bos[i].size;
			if (s) {
				s->cpu_dirty |= seed != s->known_seed && !s->job_since;
				s->known_seed = seed;
				s->job_since = false;
			}
			return kIOReturnSuccess;
		}
	}

	const uint64_t size = s ? s->size : FAKE_SURFACE_SIZE;
	int32_t kr = new_bo(size, imp->surface_id, &imp->handle, &imp->offset);

	if (kr == kIOReturnSuccess)
		imp->size = size;
	if (kr == kIOReturnSuccess && s) {
		s->cpu_dirty = true;
		s->known_seed = seed;
		s->job_since = false;
	}
	return kr;
}

static void release_memory(struct fake_bo *bo)
{
	if (bo->alive || bo->mappings > 0 || bo->jobs > 0 || !bo->memory)
		return;
	if (find_surface(bo->surface_id))
		; /* (the test's) */
	else if (g_queue)
		munmap(bo->memory, bo->size);
	else
		free(bo->memory);
	bo->memory = NULL;
}

/* As the board's kernel does: the GPU loses the BO at once (with the queue, after the jobs that
 * name it), its memory stays while mapped. */
static int32_t free_bo(uint32_t handle)
{
	struct fake_bo *bo = find_bo(handle);

	if (!bo)
		return kIOReturnBadArgument;
	bo->alive = false;
	release_memory(bo);
	return kIOReturnSuccess;
}

static int32_t check_handles(uint64_t handles_pointer, uint32_t count)
{
	const uint32_t *handles = (const uint32_t *)(uintptr_t)handles_pointer;

	if (count > FAKE_MAX_JOB_HANDLES)
		return fault("it names %u BOs, and the board's kernel takes %u", count,
			     FAKE_MAX_JOB_HANDLES);
	if (count > 0 && !handles)
		return fault("it names %u BOs and gives no list of them", count);
	for (uint32_t i = 0; i < count; i++) {
		if (!find_bo(handles[i]))
			return fault("its BO %u of %u, handle %u, does not exist", i, count,
				     handles[i]);
	}
	return kIOReturnSuccess;
}

/* A command list may go on from one BO to the next (Mesa's BRANCH), so its two ends are
 * looked up apart. Its end is the first byte after it, which a full BO does not hold. */
static int32_t check_list(const char *name, uint32_t start, uint32_t end)
{
	if (!in_a_bo(start, 1))
		return fault("its %s list starts at 0x%08x, in no BO", name, start);
	if (end == 0 || !in_a_bo(end - 1u, 1))
		return fault("its %s list ends at 0x%08x, in no BO", name, end);
	return kIOReturnSuccess;
}

/* The surfaces among a job's BOs: their caches before it, and what it leaves in them. */
static void surfaces_before(const uint32_t *handles, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		struct fake_surface *s = find_surface(g_bos[handles[i] - 1u].surface_id);

		if (!s)
			continue;
		g_surface_jobs++;
		if (s->cpu_dirty)
			s->dirty = false;
		s->cpu_dirty = false;
		if (s->dirty)
			(void)fault("the processor's lines of surface %u are still dirty", s->id);
	}
}

static void surfaces_after(const uint32_t *handles, uint32_t count, bool failed)
{
	for (uint32_t i = 0; i < count; i++) {
		struct fake_surface *s = find_surface(g_bos[handles[i] - 1u].surface_id);

		if (!s)
			continue;
		s->job_since = true;
		/* (one that fails has written something) */
		memset(s->memory, failed ? 0xee : s->fill, s->size);
	}
}

/*
 * What a job writes in the surfaces that it names: anywhere, or what its extension claims, which
 * is held to more here than in the kernel: every claim is of a BO of the job, once, every surface
 * has one, and a rectangle lies in its rows and in the BO.
 */
static int32_t surfaces_written(const uint32_t *handles, uint32_t count, uint32_t flags,
				uint64_t extension)
{
	const struct dtv_v3d_damage_ext *ext = NULL;

	if (flags & DRM_V3D_SUBMIT_EXTENSION) {
		ext = (const struct dtv_v3d_damage_ext *)(uintptr_t)extension;
		if (!g_damage || !ext)
			return fault("it has an extension, which the board's kernel refuses");
		if (ext->next != 0 || ext->id != DTV_V3D_EXT_ID_DAMAGE || ext->flags != 0 ||
		    ext->pad != 0 || ext->count > DTV_V3D_DAMAGE_CLAIMS_MAX)
			return fault("its extension %#x is not as the kernel takes it", ext->id);
	}
	for (uint32_t i = 0; i < count; i++) {
		struct fake_surface *s = find_surface(g_bos[handles[i] - 1u].surface_id);
		const struct dtv_v3d_damage_claim *claims =
		    ext ? (const struct dtv_v3d_damage_claim *)(uintptr_t)ext->claims : NULL;
		const struct dtv_v3d_damage_claim *claim = NULL;

		for (uint32_t c = 0; ext && c < ext->count; c++) {
			if (claims[c].handle == handles[i] && claim)
				return fault("it claims BO %u twice", handles[i]);
			if (claims[c].handle == handles[i])
				claim = &claims[c];
		}
		if (!s)
			continue;
		if (ext && !claim)
			return fault("it says nothing of surface %u", s->id);
		if (!claim || claim->writes == DTV_V3D_WRITES_EVERYWHERE) {
			s->written = 2;
			continue;
		}
		if (claim->writes == DTV_V3D_WRITES_NOTHING)
			continue;
		if (claim->x0 >= claim->x1 || claim->y0 >= claim->y1 || claim->x1 > claim->stride ||
		    claim->offset + (uint64_t)claim->y1 * claim->stride > s->size)
			return fault("its rectangle of surface %u is not in it", s->id);
		if (s->written == 0) {
			memcpy(s->rect, (uint32_t[4]){claim->x0, claim->y0, claim->x1, claim->y1},
			       sizeof(s->rect));
			s->written = 1;
			continue;
		}
		s->rect[0] = claim->x0 < s->rect[0] ? claim->x0 : s->rect[0];
		s->rect[1] = claim->y0 < s->rect[1] ? claim->y0 : s->rect[1];
		s->rect[2] = claim->x1 > s->rect[2] ? claim->x1 : s->rect[2];
		s->rect[3] = claim->y1 > s->rect[3] ? claim->y1 : s->rect[3];
	}
	return kIOReturnSuccess;
}

static int32_t submit_cl(const struct drm_v3d_submit_cl *job)
{
	int32_t kr = check_handles(job->bo_handles, job->bo_handle_count);

	if (kr == kIOReturnSuccess)
		kr = surfaces_written((const uint32_t *)(uintptr_t)job->bo_handles,
				      job->bo_handle_count, job->flags, job->extensions);
	if (kr != kIOReturnSuccess)
		return kr;
	if (job->rcl_start == job->rcl_end)
		return fault("it has no render list");
	kr = check_list("render", job->rcl_start, job->rcl_end);
	if (kr != kIOReturnSuccess)
		return kr;

	/* (a job that only clears or copies has no binning list) */
	if (job->bcl_start == job->bcl_end)
		return kIOReturnSuccess;
	kr = check_list("binning", job->bcl_start, job->bcl_end);
	if (kr != kIOReturnSuccess)
		return kr;
	if (job->qms == 0 || !in_a_bo(job->qma, job->qms))
		return fault("its tile memory, %u bytes at 0x%08x, is in no BO", job->qms,
			     job->qma);
	if (!in_a_bo(job->qts, 1))
		return fault("its tile state, at 0x%08x, is in no BO", job->qts);

	g_draw_jobs++;
	return kIOReturnSuccess;
}

/*
 * Whether the processor may write a BO that a job uses: only Mesa's two upload managers do, past
 * what the jobs read (u_upload_mgr.c), and here the size tells them: a page of the Mac's and 1 MB
 * (v3d_context_create), each with the page v3d adds for the TFU's reading ahead. A test that
 * wants its own buffers watched gives them another size.
 */
static bool is_upload(const struct fake_bo *bo)
{
	return bo->size == (uint64_t)getpagesize() + FAKE_PAGE_SIZE ||
	       bo->size == 1024u * 1024u + FAKE_PAGE_SIZE;
}

static void guard(const struct fake_bo *bo, int protection)
{
	if (!is_upload(bo) && !find_surface(bo->surface_id) &&
	    mprotect(bo->memory, bo->size, protection) != 0) {
		perror("v3d-dryrun: mprotect");
		abort();
	}
}

/* The oldest job ends. */
static void end_job_locked(void)
{
	struct fake_job *job = &g_jobs[++g_ended % FAKE_QUEUE_JOBS];

	surfaces_after(job->handles, job->count, g_ended == g_fails);
	for (uint32_t i = 0; i < job->count; i++) {
		struct fake_bo *bo = &g_bos[job->handles[i] - 1u];
		if (--bo->jobs == 0) {
			guard(bo, PROT_READ | PROT_WRITE);
			release_memory(bo);
		}
	}
	free(job->handles);
	if (g_ended == g_fails)
		g_error = true;
	pthread_cond_broadcast(&g_changed);
}

static void *run_jobs(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g_lock);
	for (;;) {
		while (g_ended == g_queued)
			pthread_cond_wait(&g_changed, &g_lock);
		g_seed = g_seed * 1664525u + 1013904223u;
		useconds_t us = (g_seed >> 28) == 0 ? 3000 : (g_seed >> 16) % 200;
		pthread_mutex_unlock(&g_lock);
		usleep(us);
		pthread_mutex_lock(&g_lock);
		/* (closing the connection may have ended it) */
		if (g_ended != g_queued)
			end_job_locked();
	}
	return NULL;
}

/* Until job seq has ended, or for timeout_ns. */
static int32_t wait_job_locked(uint64_t seq, uint64_t timeout_ns)
{
	g_waits += timeout_ns != 0;
	while (g_ended < seq) {
		if (timeout_ns == 0)
			return kIOReturnTimeout;
		if (g_queue == 2) {
			end_job_locked();
		} else if (timeout_ns > INT64_MAX) {
			pthread_cond_wait(&g_changed, &g_lock);
		} else {
			struct timespec left = {.tv_sec = (time_t)(timeout_ns / 1000000000u),
						.tv_nsec = (long)(timeout_ns % 1000000000u)};
			if (pthread_cond_timedwait_relative_np(&g_changed, &g_lock, &left) ==
				ETIMEDOUT &&
			    g_ended < seq)
				return kIOReturnTimeout;
		}
	}
	return kIOReturnSuccess;
}

/* A job already checked, whose BOs are the GPU's from now on. */
static int32_t queue_job_locked(uint64_t handles_pointer, uint32_t count, uint64_t *seq)
{
	static bool running;

	while (g_queued - g_ended == FAKE_QUEUE_JOBS) {
		if (g_queue == 2)
			end_job_locked();
		else
			pthread_cond_wait(&g_changed, &g_lock);
	}
	uint32_t *handles = malloc((count + 1u) * sizeof(*handles));
	if (!handles)
		return kIOReturnNoMemory;
	if (count > 0)
		memcpy(handles, (const void *)(uintptr_t)handles_pointer, count * sizeof(*handles));

	surfaces_before(handles, count);
	*seq = g_queued + 1u;
	for (uint32_t i = 0; i < count; i++) {
		struct fake_bo *bo = &g_bos[handles[i] - 1u];
		if (!bo->only_read)
			guard(bo, g_reads_free ? PROT_READ : PROT_NONE);
		else if (bo->jobs == 0)
			guard(bo, PROT_READ);
		bo->jobs++;
		bo->seq = *seq;
	}
	g_jobs[*seq % FAKE_QUEUE_JOBS] = (struct fake_job){.handles = handles, .count = count};
	g_queued = *seq;
	pthread_cond_broadcast(&g_changed);
	if (g_queue == 1 && !running) {
		pthread_t thread;
		running = pthread_create(&thread, NULL, run_jobs, NULL) == 0;
		if (running)
			pthread_detach(thread);
	}
	return kIOReturnSuccess;
}

/* The processor touched memory it may not: say so when it is a BO's a job uses. */
static void on_bad_access(int number, siginfo_t *info, void *context)
{
	uintptr_t at = (uintptr_t)info->si_addr;

	(void)context;
	for (uint32_t i = 0; i < g_bo_count; i++) {
		const struct fake_bo *bo = &g_bos[i];
		uintptr_t start = (uintptr_t)bo->memory;
		if (start != 0 && bo->jobs > 0 && at >= start && at - start < bo->size) {
			dprintf(STDERR_FILENO,
				"v3d-dryrun: the processor touches BO %u, %llu bytes, at %p (+%lu) "
				"before job %llu that uses it has ended\n",
				i + 1u, bo->size, info->si_addr, (unsigned long)(at - start),
				bo->seq);
			_exit(86);
		}
	}
	signal(number, SIG_DFL);
}

/* --- dtvdrm's table of kernel calls --- */

static int32_t fake_service_open(const char *service_class, uint32_t connect_type,
				 uint32_t *conn_out)
{
	(void)service_class;
	(void)connect_type;
	*conn_out = 1;
	return kIOReturnSuccess;
}

static int32_t fake_service_close(uint32_t conn)
{
	(void)conn;
	pthread_mutex_lock(&g_lock);
	while (g_ended < g_queued)
		end_job_locked();
	pthread_mutex_unlock(&g_lock);
	return kIOReturnSuccess;
}

static int32_t call_method_locked(uint32_t selector, const uint64_t *input, uint32_t input_cnt,
				  const void *input_struct, size_t input_struct_cnt,
				  uint64_t *output, uint32_t *output_cnt, void *output_struct,
				  size_t *output_struct_cnt)
{
	union {
		uint32_t version;
		struct drm_v3d_get_param param;
		struct drm_v3d_create_bo create;
		struct drm_v3d_get_bo_offset offset;
		struct drm_v3d_wait_bo wait;
		struct drm_v3d_submit_cl cl;
		struct drm_v3d_submit_csd csd;
		struct dtv_v3d_import_surface import;
	} arg;
	size_t in_size = 0, out_size = 0;
	int32_t kr = kIOReturnSuccess;

	switch (selector) {
	case DTV_V3D_SEL_VERSION:
		out_size = sizeof(arg.version);
		break;
	case DTV_V3D_SEL_GET_PARAM:
		in_size = out_size = sizeof(arg.param);
		break;
	case DTV_V3D_SEL_CREATE_BO:
		in_size = out_size = sizeof(arg.create);
		break;
	case DTV_V3D_SEL_FREE_BO:
		return input && input_cnt == 1 && input[0] <= UINT32_MAX
			   ? free_bo((uint32_t)input[0])
			   : kIOReturnBadArgument;
	case DTV_V3D_SEL_GET_BO_OFFSET:
		in_size = out_size = sizeof(arg.offset);
		break;
	case DTV_V3D_SEL_WAIT_BO:
		in_size = out_size = sizeof(arg.wait);
		break;
	case DTV_V3D_SEL_SUBMIT_CL:
		in_size = sizeof(arg.cl);
		break;
	case DTV_V3D_SEL_SUBMIT_CSD:
		in_size = sizeof(arg.csd);
		break;
	case DTV_V3D_SEL_IMPORT_SURFACE:
		in_size = out_size = sizeof(arg.import);
		break;
	case DTV_V3D_SEL_SUBMIT_CL_QUEUED:
	case DTV_V3D_SEL_SUBMIT_CSD_QUEUED:
		if (!g_queue)
			return kIOReturnUnsupported;
		if (!output || !output_cnt || *output_cnt != 1)
			return kIOReturnBadArgument;
		in_size =
		    selector == DTV_V3D_SEL_SUBMIT_CL_QUEUED ? sizeof(arg.cl) : sizeof(arg.csd);
		break;
	case DTV_V3D_SEL_SURFACE_SEED: {
		struct fake_surface *s =
		    input && input_cnt == 2 ? find_surface((uint32_t)input[0]) : NULL;
		if (!g_damage)
			return kIOReturnUnsupported;
		if (!s)
			return kIOReturnNotFound;
		s->own_seed = (uint32_t)input[1];
		return kIOReturnSuccess;
	}
	case DTV_V3D_SEL_WAIT_SEQ:
		if (!g_queue)
			return kIOReturnUnsupported;
		if (!input || input_cnt != 2 || input[0] > g_queued)
			return kIOReturnBadArgument;
		if (input[0] == 0)
			return kIOReturnSuccess;
		kr = wait_job_locked(input[0], input[1]);
		/* the failure nobody was told of yet */
		if (kr == kIOReturnSuccess && g_error) {
			g_error = false;
			kr = kIOReturnIOError;
		}
		return kr;
	default:
		/* The loader's framebuffer: there is none. */
		return kIOReturnUnsupported;
	}

	if (input_struct_cnt != in_size || (in_size > 0 && !input_struct))
		return kIOReturnBadArgument;
	if (out_size > 0 && (!output_struct || !output_struct_cnt || *output_struct_cnt < out_size))
		return kIOReturnBadArgument;
	memset(&arg, 0, sizeof(arg));
	if (in_size > 0)
		memcpy(&arg, input_struct, in_size);

	switch (selector) {
	case DTV_V3D_SEL_VERSION:
		arg.version = DTV_V3D_ABI_VERSION;
		break;
	case DTV_V3D_SEL_GET_PARAM:
		kr = get_param(&arg.param);
		break;
	case DTV_V3D_SEL_CREATE_BO:
		kr = create_bo(&arg.create);
		break;
	case DTV_V3D_SEL_GET_BO_OFFSET: {
		const struct fake_bo *bo = find_bo(arg.offset.handle);
		if (bo)
			arg.offset.offset = bo->offset;
		else
			kr = kIOReturnBadArgument;
		break;
	}
	case DTV_V3D_SEL_WAIT_BO: {
		/* Without a queue nothing runs, so nothing is waited for. */
		const struct fake_bo *bo = find_bo(arg.wait.handle);
		if (g_queue)
			kr = bo ? wait_job_locked(bo->seq, arg.wait.timeout_ns) : kIOReturnNotFound;
		break;
	}
	case DTV_V3D_SEL_SUBMIT_CL:
		kr = submit_cl(&arg.cl);
		if (kr == kIOReturnSuccess) {
			const uint32_t *handles = (const uint32_t *)(uintptr_t)arg.cl.bo_handles;
			surfaces_before(handles, arg.cl.bo_handle_count);
			surfaces_after(handles, arg.cl.bo_handle_count, false);
		}
		break;
	case DTV_V3D_SEL_SUBMIT_CSD:
		kr = check_handles(arg.csd.bo_handles, arg.csd.bo_handle_count);
		if (kr == kIOReturnSuccess)
			kr = surfaces_written((const uint32_t *)(uintptr_t)arg.csd.bo_handles,
					      arg.csd.bo_handle_count, 0, 0);
		break;
	case DTV_V3D_SEL_SUBMIT_CL_QUEUED:
		kr = submit_cl(&arg.cl);
		if (kr == kIOReturnSuccess)
			kr = queue_job_locked(arg.cl.bo_handles, arg.cl.bo_handle_count, output);
		break;
	case DTV_V3D_SEL_SUBMIT_CSD_QUEUED:
		kr = check_handles(arg.csd.bo_handles, arg.csd.bo_handle_count);
		if (kr == kIOReturnSuccess)
			kr = surfaces_written((const uint32_t *)(uintptr_t)arg.csd.bo_handles,
					      arg.csd.bo_handle_count, 0, 0);
		if (kr == kIOReturnSuccess)
			kr = queue_job_locked(arg.csd.bo_handles, arg.csd.bo_handle_count, output);
		break;
	case DTV_V3D_SEL_IMPORT_SURFACE:
		kr = import_surface(&arg.import);
		break;
	}

	if (kr == kIOReturnSuccess && out_size > 0) {
		memcpy(output_struct, &arg, out_size);
		*output_struct_cnt = out_size;
	}
	return kr;
}

static int32_t fake_call_method(uint32_t conn, uint32_t selector, const uint64_t *input,
				uint32_t input_cnt, const void *input_struct,
				size_t input_struct_cnt, uint64_t *output, uint32_t *output_cnt,
				void *output_struct, size_t *output_struct_cnt)
{
	(void)conn;
	pthread_mutex_lock(&g_lock);
	int32_t kr = call_method_locked(selector, input, input_cnt, input_struct, input_struct_cnt,
					output, output_cnt, output_struct, output_struct_cnt);
	pthread_mutex_unlock(&g_lock);
	return kr;
}

static int32_t fake_map_memory64(uint32_t conn, uint32_t memory_type, uint64_t *addr_inout,
				 uint64_t *size_inout, uint32_t options)
{
	int32_t kr = kIOReturnBadArgument;

	(void)conn;
	(void)options;
	pthread_mutex_lock(&g_lock);
	struct fake_bo *bo = find_bo(memory_type);
	if (bo) {
		bo->mappings++;
		*addr_inout = (uint64_t)(uintptr_t)bo->memory;
		*size_inout = bo->size;
		kr = kIOReturnSuccess;
	}
	pthread_mutex_unlock(&g_lock);
	return kr;
}

static int32_t fake_unmap_memory64(uint32_t conn, uint32_t memory_type, uint64_t addr)
{
	int32_t kr = kIOReturnBadArgument;

	(void)conn;
	pthread_mutex_lock(&g_lock);
	struct fake_bo *bo =
	    memory_type != 0 && memory_type <= g_bo_count ? &g_bos[memory_type - 1u] : NULL;
	if (bo && bo->mappings != 0 && addr == (uint64_t)(uintptr_t)bo->memory) {
		bo->mappings--;
		release_memory(bo);
		kr = kIOReturnSuccess;
	}
	pthread_mutex_unlock(&g_lock);
	return kr;
}

static const struct dtvdrm_kernel_ops g_fake_ops = {
    .service_open = fake_service_open,
    .service_close = fake_service_close,
    .call_method = fake_call_method,
    .map_memory64 = fake_map_memory64,
    .unmap_memory64 = fake_unmap_memory64,
};

/* libdtv-air.dylib exports no way to choose its kernel, so the fake one puts itself in place
 * when the library is loaded. Nothing refers to this function: build-mesa.sh links the two
 * objects into one, so that the linker cannot take dtvdrm.o and leave this file out. */
__attribute__((constructor)) static void install_fake_kernel(void)
{
	const char *queue = getenv("DTV_FAKE_QUEUE"), *seed = getenv("DTV_FAKE_SEED");
	g_reads_free = getenv("DTV_FAKE_READS") != NULL;
	const char *damage = getenv("DTV_FAKE_DAMAGE");
	g_damage = damage && atoi(damage) != 0;

	g_queue = queue ? atoi(queue) : 0;
	g_seed = seed ? (uint32_t)strtoul(seed, NULL, 0) : 1u;
	if (g_queue) {
		struct sigaction action = {.sa_sigaction = on_bad_access, .sa_flags = SA_SIGINFO};
		sigaction(SIGBUS, &action, NULL);
		sigaction(SIGSEGV, &action, NULL);
	}
	dtvdrm_set_kernel_ops(&g_fake_ops);
}
