/*
 * dtvdrm.c: minimal libdrm replacement translating Mesa's v3d DRM calls into
 * IOKit calls against DarwinTV's DtvV3D / DtvV3DUserClient kernel service.
 *
 * SPDX-License-Identifier: MIT
 */

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/error.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "drm.h"
#include "dtv_v3d_abi.h"
#include "dtvdrm.h"
#include "v3d_drm.h"
#include "xf86drm.h"

#if defined(__has_include) && __has_include(<IOKit/IOKitLib.h>)
#include <IOKit/IOKitLib.h>
#else
/*
 * AppleTVOS SDK omits IOKit.framework headers even though IOKit.framework is
 * present in the tvOS dyld shared cache. Declare the exact C ABI prototypes.
 */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef uint32_t IOOptionBits;

#define kIOReturnSuccess KERN_SUCCESS
#define kIOReturnNoMemory (err_system(0x38) | err_sub(0) | 0x2bd)
#define kIOReturnNoDevice (err_system(0x38) | err_sub(0) | 0x2c0)
#define kIOReturnBadArgument (err_system(0x38) | err_sub(0) | 0x2c2)
#define kIOReturnIOError (err_system(0x38) | err_sub(0) | 0x2ca)
#define kIOReturnTimeout (err_system(0x38) | err_sub(0) | 0x2d6)
#define kIOReturnUnsupported (err_system(0x38) | err_sub(0) | 0x2c7)
#define kIOReturnNotFound (err_system(0x38) | err_sub(0) | 0x2f0)
#define kIOMapAnywhere 0x00000001u

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type,
				   io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
					 const uint64_t *input, uint32_t inputCnt,
					 const void *inputStruct, size_t inputStructCnt,
					 uint64_t *output, uint32_t *outputCnt, void *outputStruct,
					 size_t *outputStructCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType,
					  task_port_t intoTask, mach_vm_address_t *atAddress,
					  mach_vm_size_t *ofSize, IOOptionBits options);
extern kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType,
					    task_port_t fromTask, mach_vm_address_t atAddress);
#endif

#define DTVDRM_MAX_CONNS 16u
#define DTVDRM_MAX_LOGGED 64u
#define DTVDRM_TOKEN_SHIFT 12u

/* A handle is an index in the table of BOs of the kernel, which has 8,192 on the macOS route. */
#define DTVDRM_MAX_HANDLE (1u << 20)

struct dtvdrm_mmap_token {
	uint32_t handle;
	uint64_t offset;
};

struct dtvdrm_mapping {
	void *addr;
	size_t size;
	uint32_t handle;
};

/* A BO this connection holds: created, opened (the framebuffer) or imported (a surface). */
struct dtvdrm_bo {
	bool in_use;
	bool shared; /* the framebuffer or a surface: jobs of other connections may name it */
	uint32_t offset;
	uint64_t size;
	uint64_t seq; /* the last queued job of this connection that names it; 0: none */
};

/* A sync object: signalled by the job seq when that one ends, at once when seq is 0. */
struct dtvdrm_syncobj {
	bool in_use;
	bool signaled; /* has a fence, as Linux says: a job, or signalled by the caller */
	uint64_t seq;
};

struct dtvdrm_conn {
	bool in_use;
	int fd;
	dev_t st_dev;
	ino_t st_ino;
	/* The duplicate of fd that find_conn_locked() last matched, or -1. */
	int alias_fd;
	uint32_t io_conn;

	/*
	 * The kernel's job queue (dtvgpu_queue=1), whose jobs have numbers that rise; the
	 * jobs of a connection end in their order. All zero on a kernel without it.
	 */
	bool queued;
	uint64_t last_seq;    /* the last job queued */
	uint64_t ended_seq;   /* every job up to this one is known to have ended */
	uint64_t settled_seq; /* ... and a wait for a sync object has said how */
	/* A failed job the kernel told of, once: the job that was waited for then, or 0. Who
	 * waited for memory cannot say it, so it is kept for the next wait for a sync object
	 * that stands for that job or a later one. */
	uint64_t failed_seq;

	struct dtvdrm_syncobj *syncobjs; /* by handle - 1 */
	uint32_t syncobj_cap;
	struct dtvdrm_mmap_token *tokens;
	size_t token_count;
	size_t token_cap;
	struct dtvdrm_mapping *mappings;
	size_t mapping_count;
	size_t mapping_cap;
	struct dtvdrm_bo *bos; /* by handle */
	uint32_t bo_cap;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dtvdrm_conn g_conns[DTVDRM_MAX_CONNS];
static unsigned long g_logged_requests[DTVDRM_MAX_LOGGED];
static size_t g_logged_count = 0;

/* --- Default IOKit kernel operations --- */

static int32_t iokit_service_open(const char *service_class, uint32_t connect_type,
				  uint32_t *conn_out)
{
	CFMutableDictionaryRef matching = IOServiceMatching(service_class);
	if (!matching)
		return kIOReturnNoMemory;

	/* IOServiceGetMatchingService consumes one reference on matching. */
	io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, matching);
	if (service == 0)
		return kIOReturnNoDevice;

	io_connect_t connect = 0;
	kern_return_t kr = IOServiceOpen(service, mach_task_self(), connect_type, &connect);
	(void)IOObjectRelease(service);
	if (kr != kIOReturnSuccess)
		return kr;

	*conn_out = connect;
	return kIOReturnSuccess;
}

static int32_t iokit_service_close(uint32_t conn)
{
	return IOServiceClose((io_connect_t)conn);
}

static int32_t iokit_call_method(uint32_t conn, uint32_t selector, const uint64_t *input,
				 uint32_t input_cnt, const void *input_struct,
				 size_t input_struct_cnt, uint64_t *output, uint32_t *output_cnt,
				 void *output_struct, size_t *output_struct_cnt)
{
	return IOConnectCallMethod((mach_port_t)conn, selector, input, input_cnt, input_struct,
				   input_struct_cnt, output, output_cnt, output_struct,
				   output_struct_cnt);
}

static int32_t iokit_map_memory64(uint32_t conn, uint32_t memory_type, uint64_t *addr_inout,
				  uint64_t *size_inout, uint32_t options)
{
	mach_vm_address_t addr = (mach_vm_address_t)*addr_inout;
	mach_vm_size_t size = (mach_vm_size_t)*size_inout;
	kern_return_t kr = IOConnectMapMemory64((io_connect_t)conn, memory_type, mach_task_self(),
						&addr, &size, (IOOptionBits)options);
	if (kr == kIOReturnSuccess) {
		*addr_inout = (uint64_t)addr;
		*size_inout = (uint64_t)size;
	}
	return kr;
}

static int32_t iokit_unmap_memory64(uint32_t conn, uint32_t memory_type, uint64_t addr)
{
	return IOConnectUnmapMemory64((io_connect_t)conn, memory_type, mach_task_self(),
				      (mach_vm_address_t)addr);
}

static const struct dtvdrm_kernel_ops g_default_ops = {
    .service_open = iokit_service_open,
    .service_close = iokit_service_close,
    .call_method = iokit_call_method,
    .map_memory64 = iokit_map_memory64,
    .unmap_memory64 = iokit_unmap_memory64,
};

static const struct dtvdrm_kernel_ops *g_ops = &g_default_ops;

/* The last surface import was answered kIOReturnUnsupported (dtvdrm_surface_import_unsupported). */
static bool g_import_unsupported;

#ifdef DTVDRM_TEST
void dtvdrm_set_kernel_ops(const struct dtvdrm_kernel_ops *ops)
{
	pthread_mutex_lock(&g_lock);
	g_ops = ops ? ops : &g_default_ops;
	pthread_mutex_unlock(&g_lock);
}

/*
 * Host tests: when non-zero, the next recording of a NEW BO handle fails, so
 * keep_bo()'s free_on_failure path runs -- an import that succeeded at the
 * kernel but could not be recorded gives the handle back with FREE_BO instead
 * of leaking the kernel's hold until the connection closes.
 */
int dtvdrm_test_fail_next_bo_record;
#endif

/* --- Internal helpers --- */

static int ioreturn_to_errno(int32_t kr)
{
	switch (kr) {
	case kIOReturnTimeout:
		return ETIMEDOUT;
	case kIOReturnNoMemory:
		return ENOMEM;
	case kIOReturnBadArgument:
		return EINVAL;
	default:
		return EIO;
	}
}

static struct dtvdrm_conn *find_conn_locked(int fd)
{
	if (fd < 0)
		return NULL;

	for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
		if (g_conns[i].in_use && g_conns[i].fd == fd)
			return &g_conns[i];
	}
	for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
		if (g_conns[i].in_use && g_conns[i].alias_fd == fd)
			return &g_conns[i];
	}

	/*
	 * Mesa's v3d_drm_screen_create() duplicates the fd with
	 * os_dupfd_cloexec(). Match a duplicated fd by its (st_dev, st_ino), once:
	 * it is remembered until dtvdrm_forget_fd(), so that a wait that has
	 * nothing to wait for makes no system call.
	 */
	struct stat st;
	if (fstat(fd, &st) == 0) {
		for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
			if (g_conns[i].in_use && g_conns[i].st_dev == st.st_dev &&
			    g_conns[i].st_ino == st.st_ino) {
				g_conns[i].alias_fd = fd;
				return &g_conns[i];
			}
		}
	}

	return NULL;
}

static int record_token_locked(struct dtvdrm_conn *c, uint32_t handle, uint64_t offset)
{
	for (size_t i = 0; i < c->token_count; i++) {
		if (c->tokens[i].handle == handle) {
			c->tokens[i].offset = offset;
			return 0;
		}
	}
	if (c->token_count == c->token_cap) {
		size_t new_cap = c->token_cap ? c->token_cap * 2u : 32u;
		struct dtvdrm_mmap_token *next =
		    realloc(c->tokens, new_cap * sizeof(struct dtvdrm_mmap_token));
		if (!next)
			return -1;
		c->tokens = next;
		c->token_cap = new_cap;
	}
	c->tokens[c->token_count].handle = handle;
	c->tokens[c->token_count].offset = offset;
	c->token_count++;
	return 0;
}

static bool lookup_token_locked(const struct dtvdrm_conn *c, uint64_t offset, uint32_t *handle_out)
{
	for (size_t i = 0; i < c->token_count; i++) {
		if (c->tokens[i].offset == offset) {
			*handle_out = c->tokens[i].handle;
			return true;
		}
	}
	return false;
}

static void remove_token_by_handle_locked(struct dtvdrm_conn *c, uint32_t handle)
{
	for (size_t i = 0; i < c->token_count; i++) {
		if (c->tokens[i].handle == handle) {
			c->tokens[i] = c->tokens[c->token_count - 1u];
			c->token_count--;
			return;
		}
	}
}

static int record_mapping_locked(struct dtvdrm_conn *c, void *addr, size_t size, uint32_t handle)
{
	if (c->mapping_count == c->mapping_cap) {
		size_t new_cap = c->mapping_cap ? c->mapping_cap * 2u : 16u;
		struct dtvdrm_mapping *next =
		    realloc(c->mappings, new_cap * sizeof(struct dtvdrm_mapping));
		if (!next)
			return -1;
		c->mappings = next;
		c->mapping_cap = new_cap;
	}
	c->mappings[c->mapping_count].addr = addr;
	c->mappings[c->mapping_count].size = size;
	c->mappings[c->mapping_count].handle = handle;
	c->mapping_count++;
	return 0;
}

static bool take_mapping_locked(struct dtvdrm_conn *c, void *addr, uint32_t *handle_out)
{
	for (size_t i = 0; i < c->mapping_count; i++) {
		if (c->mappings[i].addr == addr) {
			*handle_out = c->mappings[i].handle;
			c->mappings[i] = c->mappings[c->mapping_count - 1u];
			c->mapping_count--;
			return true;
		}
	}
	return false;
}

static struct dtvdrm_bo *lookup_bo_locked(const struct dtvdrm_conn *c, uint32_t handle)
{
	return handle < c->bo_cap && c->bos[handle].in_use ? &c->bos[handle] : NULL;
}

/* Record a BO of the connection; a handle already known gets the new offset and size. */
static int record_bo_locked(struct dtvdrm_conn *c, uint32_t handle, uint32_t offset, uint64_t size,
			    bool shared)
{
	struct dtvdrm_bo *bo = lookup_bo_locked(c, handle);

	if (bo) {
		bo->offset = offset;
		bo->size = size;
		return 0;
	}
#ifdef DTVDRM_TEST
	if (dtvdrm_test_fail_next_bo_record) {
		dtvdrm_test_fail_next_bo_record = 0;
		return -1;
	}
#endif
	if (handle >= DTVDRM_MAX_HANDLE)
		return -1;
	if (handle >= c->bo_cap) {
		uint32_t new_cap = c->bo_cap ? c->bo_cap : 64u;
		while (new_cap <= handle)
			new_cap *= 2u;
		struct dtvdrm_bo *next = realloc(c->bos, new_cap * sizeof(struct dtvdrm_bo));
		if (!next)
			return -1;
		memset(next + c->bo_cap, 0, (new_cap - c->bo_cap) * sizeof(struct dtvdrm_bo));
		c->bos = next;
		c->bo_cap = new_cap;
	}
	c->bos[handle] =
	    (struct dtvdrm_bo){.in_use = true, .shared = shared, .offset = offset, .size = size};
	return 0;
}

static void remove_bo_locked(struct dtvdrm_conn *c, uint32_t handle)
{
	struct dtvdrm_bo *bo = lookup_bo_locked(c, handle);

	if (bo)
		bo->in_use = false;
}

static struct dtvdrm_syncobj *lookup_syncobj_locked(const struct dtvdrm_conn *c, uint32_t handle)
{
	return handle != 0 && handle <= c->syncobj_cap && c->syncobjs[handle - 1u].in_use
		   ? &c->syncobjs[handle - 1u]
		   : NULL;
}

/* --- Kernel-call statistics (dtvdrm_get_stats) --- */

/*
 * Always counted: two clock reads a call are nothing beside a call. The counters are
 * per process, not per connection, atomic, and no lock is held across the kernel
 * call -- g_lock is only ever held to look a connection up, never around
 * ops->call_method, and these add nothing to that.
 *
 * Beside the submissions (submit_counted, below), every other kernel call is timed
 * and counted too, so that a per-second line can name all of the processor's time
 * spent in the kernel: the BOs created (with their bytes), the BOs mapped into the
 * process (dtvdrm_mmap), the BOs closed (every DTV_V3D_SEL_FREE_BO call), and every
 * remaining kernel call together ("other": the version and parameter queries, the
 * framebuffer open, a surface import, a wait for a job, an unmap, the open and close of the
 * connection itself). A call is counted whether it succeeded or failed -- the
 * processor spent the time either way -- except the bytes of a BO created, which
 * only a successful create has and which the caller adds, knowing the size the
 * kernel answered.
 */
static uint64_t g_cl_calls, g_cl_failed, g_cl_ns;
static uint64_t g_csd_calls, g_csd_failed, g_csd_ns;
static uint64_t g_bo_new_calls, g_bo_new_bytes, g_bo_new_ns;
static uint64_t g_bo_mapped_calls, g_bo_mapped_ns;
static uint64_t g_bo_closed_calls, g_bo_closed_ns;
static uint64_t g_other_calls, g_other_ns;

/* Nanoseconds between two mach_absolute_time() readings. */
static uint64_t
dtvdrm_ns_between(uint64_t t0, uint64_t t1)
{
	mach_timebase_info_data_t tb;   /* not static: two threads submit at once */

	mach_timebase_info(&tb);
	return (t1 - t0) * tb.numer / tb.denom;
}

/*
 * One kernel call that is not a submission, timed and counted (dtvdrm_get_stats):
 * submit_counted's arithmetic for a call whose category needs no failed counter.
 * `t0` is the mach_absolute_time() reading taken just before the call.
 */
static void
dtvdrm_counted(uint64_t *calls, uint64_t *ns_total, uint64_t t0)
{
	__atomic_add_fetch(calls, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(ns_total, dtvdrm_ns_between(t0, mach_absolute_time()),
			    __ATOMIC_RELAXED);
}

/*
 * One submission to the kernel, timed and counted (dtvdrm_get_stats). Without the job
 * queue the kernel runs the job before it answers, so the nanoseconds inside the call are
 * the GPU's, waiting included; with it (seq not NULL: the selectors of the queue) they are
 * what it takes to queue the job, whose number comes back in *seq.
 */
static int
submit_counted(const struct dtvdrm_kernel_ops *ops, uint32_t io_conn, uint32_t selector,
			  void *arg, size_t size, uint64_t *seq, uint64_t *calls, uint64_t *failed,
			  uint64_t *ns_total)
{
	uint32_t seq_cnt = seq ? 1u : 0u;
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->call_method(io_conn, selector, NULL, 0, arg, size, seq,
				      seq ? &seq_cnt : NULL, NULL, NULL);
	uint64_t ns = dtvdrm_ns_between(t0, mach_absolute_time());

	__atomic_add_fetch(calls, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(ns_total, ns, __ATOMIC_RELAXED);
	if (kr != kIOReturnSuccess) {
		__atomic_add_fetch(failed, 1, __ATOMIC_RELAXED);
		errno = ioreturn_to_errno(kr);
		return -1;
	}
	return 0;
}

/*
 * Record a BO the kernel just gave the connection. When the record cannot be
 * kept (no memory), the BO is freed again, so that no handle is left behind
 * that the library does not know. Returns 0, or -1 with errno.
 */
static int keep_bo(int fd, const struct dtvdrm_kernel_ops *ops, uint32_t io_conn, uint32_t handle,
		   uint32_t offset, uint64_t size, bool shared, bool free_on_failure)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	int rc = c ? record_bo_locked(c, handle, offset, size, shared) : -1;
	pthread_mutex_unlock(&g_lock);
	if (rc == 0)
		return 0;

	if (free_on_failure) {
		uint64_t scalar = handle;
		uint64_t t0 = mach_absolute_time();

		(void)ops->call_method(io_conn, DTV_V3D_SEL_FREE_BO, &scalar, 1, NULL, 0, NULL,
				       NULL, NULL, NULL);
		/* a BO closed: every FREE_BO call counts (dtvdrm_get_stats) */
		dtvdrm_counted(&g_bo_closed_calls, &g_bo_closed_ns, t0);
	}
	errno = c ? ENOMEM : EBADF;
	return -1;
}

static void log_unsupported_request_once_locked(unsigned long request)
{
	for (size_t i = 0; i < g_logged_count; i++) {
		if (g_logged_requests[i] == request)
			return;
	}
	if (g_logged_count < DTVDRM_MAX_LOGGED)
		g_logged_requests[g_logged_count++] = request;
	fprintf(stderr, "dtvdrm: unsupported ioctl request 0x%lx\n", request);
}

/*
 * A Sandbox can refuse pipe() and /dev/null and still let this library read its own folder:
 * WebKit's GPU process (com.apple.WebKit.GPUProcess.sb). The library's file, else a folder above
 * it: each is a key of its own, and one a connection has already is passed over. Returns -1 when
 * none is left.
 */
static int own_file_fd(struct stat *st_out)
{
	static const char here; /* an address of this library */
	char path[PATH_MAX];
	Dl_info info;

	if (dladdr(&here, &info) == 0 || info.dli_fname == NULL ||
	    strlcpy(path, info.dli_fname, sizeof(path)) >= sizeof(path)) {
		errno = ENOENT;
		return -1;
	}
	for (;;) {
		int fd = open(path, O_RDONLY | O_CLOEXEC);

		if (fd >= 0 && fstat(fd, st_out) == 0) {
			bool taken = false;

			pthread_mutex_lock(&g_lock);
			for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
				if (g_conns[i].in_use && g_conns[i].st_dev == st_out->st_dev &&
				    g_conns[i].st_ino == st_out->st_ino)
					taken = true;
			}
			pthread_mutex_unlock(&g_lock);
			if (!taken)
				return fd;
		}
		if (fd >= 0)
			close(fd);

		char *slash = strrchr(path, '/');

		if (slash == NULL || slash == path) {
			errno = EMFILE;
			return -1;
		}
		*slash = '\0';
	}
}

static int alloc_key_fd(struct stat *st_out)
{
	int pfd[2];
	int fd = -1;

	/*
	 * Each pipe() on Darwin gets a unique st_ino, preserved across dup()
	 * and F_DUPFD_CLOEXEC, so duplicated fds map unambiguously back to
	 * their connection and do not collide in Mesa's screen hash table.
	 */
	if (pipe(pfd) == 0) {
		close(pfd[1]);
		fd = pfd[0];
		(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	} else {
		fd = own_file_fd(st_out);
		if (fd >= 0)
			return fd;
		fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	}

	if (fd < 0)
		return -1;

	if (fstat(fd, st_out) != 0) {
		int saved = errno;
		close(fd);
		errno = saved;
		return -1;
	}
	return fd;
}

/* call_struct_inout(), and the kernel's own answer in *kr_out (kIOReturnSuccess when the
 * call was not made). */
static int call_struct_inout_kr(const struct dtvdrm_kernel_ops *ops, uint32_t io_conn,
				uint32_t selector, void *arg, size_t size, int32_t *kr_out)
{
	uint8_t out_buf[256];
	*kr_out = kIOReturnSuccess;
	if (size > sizeof(out_buf)) {
		errno = EINVAL;
		return -1;
	}

	size_t out_size = size;
	uint64_t t0 = mach_absolute_time();
	int32_t kr =
	    ops->call_method(io_conn, selector, NULL, 0, arg, size, NULL, NULL, out_buf, &out_size);

	/* counted by selector (dtvdrm_get_stats): a BO created, or "other" for every
	 * call that is neither a submission (submit_counted counts those) nor a
	 * create -- the bytes of a created BO are added at the caller's, on success */
	if (selector == DTV_V3D_SEL_CREATE_BO) {
		dtvdrm_counted(&g_bo_new_calls, &g_bo_new_ns, t0);
	} else {
		dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	}
	*kr_out = kr;
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return -1;
	}
	if (out_size != size) {
		errno = EIO;
		return -1;
	}
	memcpy(arg, out_buf, size);
	return 0;
}

static int call_struct_inout(const struct dtvdrm_kernel_ops *ops, uint32_t io_conn,
			     uint32_t selector, void *arg, size_t size)
{
	int32_t kr;
	return call_struct_inout_kr(ops, io_conn, selector, arg, size, &kr);
}

/* --- The kernel's job queue (DTV_V3D_SEL_SUBMIT_CL_QUEUED and the two after it) --- */

/*
 * Wait until every job of the connection up to seq has ended, UINT64_MAX for as long as it
 * takes (the kernel ends a job after DTV_V3D_SUBMIT_TIMEOUT_MS). Returns 0, a failed job
 * being noted in the connection, or -1 with errno, ETIME when not in time.
 */
static int wait_seq(int fd, const struct dtvdrm_kernel_ops *ops, uint32_t io_conn, uint64_t seq,
		    uint64_t timeout_ns)
{
	const uint64_t in[2] = {seq, timeout_ns};
	uint64_t t0 = mach_absolute_time();
	int32_t kr =
	    ops->call_method(io_conn, DTV_V3D_SEL_WAIT_SEQ, in, 2, NULL, 0, NULL, NULL, NULL, NULL);

	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess && kr != kIOReturnIOError) {
		errno = kr == kIOReturnTimeout ? ETIME : ioreturn_to_errno(kr);
		return -1;
	}
	if (kr == kIOReturnIOError) {
		/* (the kernel does not say of which kind the job was) */
		__atomic_add_fetch(&g_cl_failed, 1, __ATOMIC_RELAXED);
	}
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (c) {
		if (seq > c->ended_seq)
			c->ended_seq = seq;
		if (kr == kIOReturnIOError && (c->failed_seq == 0 || seq < c->failed_seq))
			c->failed_seq = seq;
	}
	pthread_mutex_unlock(&g_lock);
	return 0;
}

/*
 * DRM_IOCTL_V3D_WAIT_BO. Asks the kernel only when a job of this connection that is not
 * known to have ended names the BO, or when other connections may use it. A job that
 * failed is no failure of this wait: the BO is idle, and WAIT_SEQ tells of the job.
 */
static int wait_bo(int fd, const struct dtvdrm_kernel_ops *ops, uint32_t io_conn,
		   struct drm_v3d_wait_bo *wait)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	const struct dtvdrm_bo *bo = c ? lookup_bo_locked(c, wait->handle) : NULL;
	uint64_t seq = bo ? bo->seq : 0;
	/* (without the queue, a submission returned when its job had ended) */
	bool ask = c && c->queued && (!bo || bo->shared || seq > c->ended_seq);
	pthread_mutex_unlock(&g_lock);
	if (!ask)
		return 0;

	int32_t kr;
	if (call_struct_inout_kr(ops, io_conn, DTV_V3D_SEL_WAIT_BO, wait, sizeof(*wait), &kr) !=
	    0) {
		/* still busy: ETIME is Linux's word for it */
		if (kr == kIOReturnTimeout)
			errno = ETIME;
		return -1;
	}
	pthread_mutex_lock(&g_lock);
	c = find_conn_locked(fd);
	if (c && seq > c->ended_seq)
		c->ended_seq = seq;
	pthread_mutex_unlock(&g_lock);
	return 0;
}

/* A job was queued as number seq: its BOs are busy until it ends, and so is its sync object. */
static void job_queued(int fd, uint64_t seq, uint64_t bo_handles, uint32_t bo_handle_count,
		       uint32_t out_sync)
{
	const uint32_t *handles = (const uint32_t *)(uintptr_t)bo_handles;

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (c) {
		if (seq > c->last_seq)
			c->last_seq = seq;
		for (uint32_t i = 0; i < bo_handle_count; i++) {
			struct dtvdrm_bo *bo = lookup_bo_locked(c, handles[i]);
			if (bo && seq > bo->seq)
				bo->seq = seq;
		}
		struct dtvdrm_syncobj *sync = lookup_syncobj_locked(c, out_sync);
		if (sync)
			*sync =
			    (struct dtvdrm_syncobj){.in_use = true, .signaled = true, .seq = seq};
	}
	pthread_mutex_unlock(&g_lock);
}

/* --- Public DarwinTV API --- */

static int open_connection(void)
{
	pthread_mutex_lock(&g_lock);
	const struct dtvdrm_kernel_ops *ops = g_ops;

	struct dtvdrm_conn *slot = NULL;
	for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
		if (!g_conns[i].in_use) {
			slot = &g_conns[i];
			break;
		}
	}
	if (!slot) {
		pthread_mutex_unlock(&g_lock);
		errno = EMFILE;
		return -1;
	}
	pthread_mutex_unlock(&g_lock);

	uint32_t io_conn = 0;
	uint64_t t0 = mach_absolute_time();
	/* The accelerator's door first: the only one a sandboxed program may open. A kernel without it
	 * answers "unsupported", and the GPU's own service is the older door. */
	int32_t kr = ops->service_open(DTV_V3D_ACCELERATOR_CLASS, DTV_V3D_ACCELERATOR_TYPE, &io_conn);

	if (kr != kIOReturnSuccess)
		kr = ops->service_open(DTV_V3D_SERVICE_CLASS, DTV_V3D_CONNECT_TYPE, &io_conn);

	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return -1;
	}

	struct stat st;
	int fd = alloc_key_fd(&st);
	if (fd < 0) {
		int saved = errno;
		uint64_t t_close = mach_absolute_time();

		(void)ops->service_close(io_conn);
		dtvdrm_counted(&g_other_calls, &g_other_ns, t_close);
		errno = saved;
		return -1;
	}

	/* The probe of the job queue: a kernel without it does not know the selector. */
	const uint64_t probe[2] = {0, 0};
	t0 = mach_absolute_time();
	bool queued = ops->call_method(io_conn, DTV_V3D_SEL_WAIT_SEQ, probe, 2, NULL, 0, NULL, NULL,
				       NULL, NULL) == kIOReturnSuccess;
	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);

	pthread_mutex_lock(&g_lock);
	slot = NULL;
	for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
		if (!g_conns[i].in_use) {
			slot = &g_conns[i];
			break;
		}
	}
	if (!slot) {
		uint64_t t_close = mach_absolute_time();

		pthread_mutex_unlock(&g_lock);
		close(fd);
		(void)ops->service_close(io_conn);
		dtvdrm_counted(&g_other_calls, &g_other_ns, t_close);
		errno = EMFILE;
		return -1;
	}

	memset(slot, 0, sizeof(*slot));
	slot->in_use = true;
	slot->fd = fd;
	slot->alias_fd = -1;
	slot->st_dev = st.st_dev;
	slot->st_ino = st.st_ino;
	slot->io_conn = io_conn;
	slot->queued = queued;
	pthread_mutex_unlock(&g_lock);

	return fd;
}

int dtvdrm_open(void)
{
	/* one at a time: a key is chosen before the connection that takes it is recorded */
	static pthread_mutex_t opening = PTHREAD_MUTEX_INITIALIZER;

	pthread_mutex_lock(&opening);
	int fd = open_connection();
	int saved = errno;
	pthread_mutex_unlock(&opening);
	errno = saved;
	return fd;
}

int dtvdrm_close(int fd)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}

	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	int owned_fd = c->fd;
	free(c->tokens);
	free(c->mappings);
	free(c->bos);
	free(c->syncobjs);
	memset(c, 0, sizeof(*c));
	pthread_mutex_unlock(&g_lock);

	close(owned_fd);
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->service_close(io_conn);

	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return -1;
	}
	return 0;
}

void dtvdrm_forget_fd(int fd)
{
	pthread_mutex_lock(&g_lock);
	for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
		if (g_conns[i].in_use && g_conns[i].alias_fd == fd)
			g_conns[i].alias_fd = -1;
	}
	pthread_mutex_unlock(&g_lock);
}

int dtvdrm_queued(int fd)
{
	pthread_mutex_lock(&g_lock);
	const struct dtvdrm_conn *c = find_conn_locked(fd);
	int queued = c && c->queued;
	pthread_mutex_unlock(&g_lock);
	return queued;
}

int dtvdrm_surface_seed(int fd, uint32_t surface_id, uint32_t seed)
{
	pthread_mutex_lock(&g_lock);
	const struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	pthread_mutex_unlock(&g_lock);

	const uint64_t in[2] = {surface_id, seed};
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->call_method(io_conn, DTV_V3D_SEL_SURFACE_SEED, in, 2, NULL, 0, NULL, NULL,
				      NULL, NULL);
	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = kr == kIOReturnNotFound ? ENOENT : ioreturn_to_errno(kr);
		return -1;
	}
	return 0;
}

int dtvdrm_get_version(int fd, uint32_t *version_out)
{
	if (!version_out) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	pthread_mutex_unlock(&g_lock);

	uint32_t ver = 0;
	size_t out_size = sizeof(ver);
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->call_method(io_conn, DTV_V3D_SEL_VERSION, NULL, 0, NULL, 0, NULL, NULL,
				      &ver, &out_size);

	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return -1;
	}
	if (out_size != sizeof(ver)) {
		errno = EIO;
		return -1;
	}
	*version_out = ver;
	return 0;
}

int dtvdrm_bo_size(int fd, uint32_t handle, uint64_t *size_out)
{
	if (!size_out) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	const struct dtvdrm_bo *bo = lookup_bo_locked(c, handle);
	if (!bo) {
		pthread_mutex_unlock(&g_lock);
		errno = ENOENT;
		return -1;
	}
	*size_out = bo->size;
	pthread_mutex_unlock(&g_lock);
	return 0;
}

int dtvdrm_open_fb(int fd, struct dtv_v3d_fb *fb_out)
{
	if (!fb_out) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	pthread_mutex_unlock(&g_lock);

	struct dtv_v3d_fb fb;
	memset(&fb, 0, sizeof(fb));
	size_t out_size = sizeof(fb);
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->call_method(io_conn, DTV_V3D_SEL_OPEN_FB, NULL, 0, NULL, 0, NULL, NULL,
				      &fb, &out_size);

	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return -1;
	}
	if (out_size != sizeof(fb)) {
		errno = EIO;
		return -1;
	}
	*fb_out = fb;
	return 0;
}

/*
 * The totals since the process started (dtvdrm.h). Atomic loads only: no lock, no
 * kernel call, safe from any thread while submissions run on others.
 */
void
dtvdrm_get_stats(struct dtvdrm_stats *out)
{
	if (out == NULL) {
		return;
	}
	out->cl_calls = __atomic_load_n(&g_cl_calls, __ATOMIC_RELAXED);
	out->cl_failed = __atomic_load_n(&g_cl_failed, __ATOMIC_RELAXED);
	out->cl_ns = __atomic_load_n(&g_cl_ns, __ATOMIC_RELAXED);
	out->csd_calls = __atomic_load_n(&g_csd_calls, __ATOMIC_RELAXED);
	out->csd_failed = __atomic_load_n(&g_csd_failed, __ATOMIC_RELAXED);
	out->csd_ns = __atomic_load_n(&g_csd_ns, __ATOMIC_RELAXED);
	out->bo_new_calls = __atomic_load_n(&g_bo_new_calls, __ATOMIC_RELAXED);
	out->bo_new_bytes = __atomic_load_n(&g_bo_new_bytes, __ATOMIC_RELAXED);
	out->bo_new_ns = __atomic_load_n(&g_bo_new_ns, __ATOMIC_RELAXED);
	out->bo_mapped_calls = __atomic_load_n(&g_bo_mapped_calls, __ATOMIC_RELAXED);
	out->bo_mapped_ns = __atomic_load_n(&g_bo_mapped_ns, __ATOMIC_RELAXED);
	out->bo_closed_calls = __atomic_load_n(&g_bo_closed_calls, __ATOMIC_RELAXED);
	out->bo_closed_ns = __atomic_load_n(&g_bo_closed_ns, __ATOMIC_RELAXED);
	out->other_calls = __atomic_load_n(&g_other_calls, __ATOMIC_RELAXED);
	out->other_ns = __atomic_load_n(&g_other_ns, __ATOMIC_RELAXED);
}

void *dtvdrm_mmap(int fd, size_t size, uint64_t offset_token)
{
	if (size == 0) {
		errno = EINVAL;
		return MAP_FAILED;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return MAP_FAILED;
	}

	uint32_t handle = 0;
	if (!lookup_token_locked(c, offset_token, &handle)) {
		pthread_mutex_unlock(&g_lock);
		errno = EINVAL;
		return MAP_FAILED;
	}

	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	pthread_mutex_unlock(&g_lock);

	uint64_t addr = 0;
	uint64_t map_size = (uint64_t)size;
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->map_memory64(io_conn, handle, &addr, &map_size, kIOMapAnywhere);

	/* a BO mapped into the process (dtvdrm_get_stats), succeeding or not */
	dtvdrm_counted(&g_bo_mapped_calls, &g_bo_mapped_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return MAP_FAILED;
	}

	void *ptr = (void *)(uintptr_t)addr;
	pthread_mutex_lock(&g_lock);
	c = find_conn_locked(fd);
	if (!c || record_mapping_locked(c, ptr, size, handle) != 0) {
		uint64_t t_unmap = mach_absolute_time();

		pthread_mutex_unlock(&g_lock);
		(void)ops->unmap_memory64(io_conn, handle, addr);
		dtvdrm_counted(&g_other_calls, &g_other_ns, t_unmap);
		errno = c ? ENOMEM : EBADF;
		return MAP_FAILED;
	}
	pthread_mutex_unlock(&g_lock);

	return ptr;
}

int dtvdrm_munmap(int fd, void *addr, size_t size)
{
	(void)size;
	if (!addr || addr == MAP_FAILED) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}

	uint32_t handle = 0;
	if (!take_mapping_locked(c, addr, &handle)) {
		pthread_mutex_unlock(&g_lock);
		errno = EINVAL;
		return -1;
	}

	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	pthread_mutex_unlock(&g_lock);

	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->unmap_memory64(io_conn, handle, (uint64_t)(uintptr_t)addr);

	dtvdrm_counted(&g_other_calls, &g_other_ns, t0);
	if (kr != kIOReturnSuccess) {
		errno = ioreturn_to_errno(kr);
		return -1;
	}
	return 0;
}

/* --- libdrm compatibility surface --- */

int drmIoctl(int fd, unsigned long request, void *arg)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	bool queued = c->queued;
	uint64_t in_flight = c->last_seq > c->ended_seq ? c->last_seq : 0;
	pthread_mutex_unlock(&g_lock);

	if (!arg) {
		errno = EINVAL;
		return -1;
	}

	switch (request) {
	case DRM_IOCTL_V3D_GET_PARAM:
		return call_struct_inout(ops, io_conn, DTV_V3D_SEL_GET_PARAM, arg,
					 sizeof(struct drm_v3d_get_param));

	case DRM_IOCTL_V3D_CREATE_BO: {
		int rc = call_struct_inout(ops, io_conn, DTV_V3D_SEL_CREATE_BO, arg,
					   sizeof(struct drm_v3d_create_bo));
		/* No memory, or no handle: the kernel keeps the BOs freed while jobs are queued
		 * until these have ended. Once more after them. */
		if (rc != 0 && errno == ENOMEM && in_flight != 0) {
			if (wait_seq(fd, ops, io_conn, in_flight, UINT64_MAX) == 0)
				rc = call_struct_inout(ops, io_conn, DTV_V3D_SEL_CREATE_BO, arg,
						       sizeof(struct drm_v3d_create_bo));
		}
		if (rc != 0)
			return -1;
		const struct drm_v3d_create_bo *bo = (const struct drm_v3d_create_bo *)arg;
		/* the bytes of a BO created (dtvdrm_get_stats): only a successful create
		 * has a size, and it is the size the kernel answered */
		__atomic_add_fetch(&g_bo_new_bytes, bo->size, __ATOMIC_RELAXED);
		return keep_bo(fd, ops, io_conn, bo->handle, bo->offset, bo->size, false, true);
	}

	case DRM_IOCTL_V3D_GET_BO_OFFSET:
		return call_struct_inout(ops, io_conn, DTV_V3D_SEL_GET_BO_OFFSET, arg,
					 sizeof(struct drm_v3d_get_bo_offset));

	case DRM_IOCTL_V3D_SUBMIT_CL: {
		const struct drm_v3d_submit_cl *cl = (const struct drm_v3d_submit_cl *)arg;
		uint64_t seq = 0;
		if (submit_counted(ops, io_conn,
				   queued ? DTV_V3D_SEL_SUBMIT_CL_QUEUED : DTV_V3D_SEL_SUBMIT_CL,
				   arg, sizeof(*cl), queued ? &seq : NULL, &g_cl_calls,
				   &g_cl_failed, &g_cl_ns) != 0)
			return -1;
		/* (in_sync_bcl and in_sync_rcl name jobs of this connection, which the kernel
		 * runs in their order) */
		if (queued)
			job_queued(fd, seq, cl->bo_handles, cl->bo_handle_count, cl->out_sync);
		return 0;
	}

	case DRM_IOCTL_V3D_SUBMIT_CSD: {
		/*
		 * A compute dispatch, like SUBMIT_CL. Mesa's v3d makes it only when
		 * DRM_V3D_PARAM_SUPPORTS_CSD answered 1 (has_csd), which the kernel does
		 * on the macOS route under dtvgpu_csd=1; any other kernel answers
		 * kIOReturnUnsupported (EIO here).
		 */
		const struct drm_v3d_submit_csd *csd = (const struct drm_v3d_submit_csd *)arg;
		uint64_t seq = 0;
		if (submit_counted(ops, io_conn,
				   queued ? DTV_V3D_SEL_SUBMIT_CSD_QUEUED : DTV_V3D_SEL_SUBMIT_CSD,
				   arg, sizeof(*csd), queued ? &seq : NULL, &g_csd_calls,
				   &g_csd_failed, &g_csd_ns) != 0)
			return -1;
		if (queued)
			job_queued(fd, seq, csd->bo_handles, csd->bo_handle_count, csd->out_sync);
		return 0;
	}

	case DRM_IOCTL_V3D_WAIT_BO:
		return wait_bo(fd, ops, io_conn, (struct drm_v3d_wait_bo *)arg);

	case DRM_IOCTL_GEM_CLOSE: {
		const struct drm_gem_close *close_req = (const struct drm_gem_close *)arg;
		uint64_t scalar = close_req->handle;

		/* Forgotten first: once freed, the kernel may give the handle to another thread. */
		pthread_mutex_lock(&g_lock);
		c = find_conn_locked(fd);
		if (c) {
			remove_token_by_handle_locked(c, close_req->handle);
			remove_bo_locked(c, close_req->handle);
		}
		pthread_mutex_unlock(&g_lock);

		uint64_t t0 = mach_absolute_time();
		int32_t kr = ops->call_method(io_conn, DTV_V3D_SEL_FREE_BO, &scalar, 1, NULL, 0,
					      NULL, NULL, NULL, NULL);

		/* a BO closed (dtvdrm_get_stats), succeeding or not */
		dtvdrm_counted(&g_bo_closed_calls, &g_bo_closed_ns, t0);
		if (kr != kIOReturnSuccess) {
			errno = ioreturn_to_errno(kr);
			return -1;
		}
		return 0;
	}

	case DRM_IOCTL_V3D_MMAP_BO: {
		struct drm_v3d_mmap_bo *mmap_req = (struct drm_v3d_mmap_bo *)arg;
		if (mmap_req->handle == 0) {
			errno = EINVAL;
			return -1;
		}
		uint64_t token = ((uint64_t)mmap_req->handle) << DTVDRM_TOKEN_SHIFT;
		pthread_mutex_lock(&g_lock);
		c = find_conn_locked(fd);
		if (!c) {
			pthread_mutex_unlock(&g_lock);
			errno = EBADF;
			return -1;
		}
		int rc = record_token_locked(c, mmap_req->handle, token);
		pthread_mutex_unlock(&g_lock);
		if (rc != 0) {
			errno = ENOMEM;
			return -1;
		}
		mmap_req->offset = token;
		return 0;
	}

	case DRM_IOCTL_GEM_OPEN: {
		struct drm_gem_open *open_req = (struct drm_gem_open *)arg;
		if (open_req->name != DTVDRM_FB_NAME) {
			errno = ENOENT;
			return -1;
		}
		struct dtv_v3d_fb fb;
		if (dtvdrm_open_fb(fd, &fb) != 0)
			return -1;
		/* The framebuffer is never freed: nothing to undo if it cannot be recorded. */
		if (keep_bo(fd, ops, io_conn, fb.handle, fb.offset, fb.size, true, false) != 0)
			return -1;
		open_req->handle = fb.handle;
		open_req->size = fb.size;
		return 0;
	}

	default:
		pthread_mutex_lock(&g_lock);
		log_unsupported_request_once_locked(request);
		pthread_mutex_unlock(&g_lock);
		errno = ENOTSUP;
		return -1;
	}
}

int drmCommandWriteRead(int fd, unsigned long drmCommandIndex, void *data, unsigned long size)
{
	(void)fd;
	(void)drmCommandIndex;
	(void)data;
	(void)size;
	errno = ENOTSUP;
	return -1;
}

drmVersionPtr drmGetVersion(int fd)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	pthread_mutex_unlock(&g_lock);
	if (!c) {
		errno = EBADF;
		return NULL;
	}

	drmVersionPtr v = calloc(1, sizeof(*v));
	if (!v)
		return NULL;

	v->version_major = 1;
	v->version_minor = 0;
	v->version_patchlevel = 0;
	v->name = strdup("v3d");
	v->date = strdup("20261208");
	v->desc = strdup("DarwinTV V3D");
	if (!v->name || !v->date || !v->desc) {
		drmFreeVersion(v);
		errno = ENOMEM;
		return NULL;
	}
	v->name_len = (int)strlen(v->name);
	v->date_len = (int)strlen(v->date);
	v->desc_len = (int)strlen(v->desc);
	return v;
}

void drmFreeVersion(drmVersionPtr v)
{
	if (!v)
		return;
	free(v->name);
	free(v->date);
	free(v->desc);
	free(v);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	(void)capability;
	(void)value;
	errno = ENOTSUP;
	return -1;
}

int drmGetMagic(int fd, drm_magic_t *magic)
{
	(void)fd;
	(void)magic;
	errno = ENOTSUP;
	return -1;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd;
	(void)handle;
	(void)flags;
	(void)prime_fd;
	errno = ENOTSUP;
	return -1;
}

/*
 * On DarwinTV the "dmabuf" Mesa imports is the ID of an IOSurface: the kernel
 * maps the surface's memory in the GPU as a BO of this connection
 * (DTV_V3D_SEL_IMPORT_SURFACE), the same handle for every import of the same
 * surface. A kernel without the selector answers an error, and so does this
 * function: Mesa then fails the import, and its caller copies instead.
 */
int dtvdrm_surface_import_unsupported(void)
{
	return __atomic_load_n(&g_import_unsupported, __ATOMIC_RELAXED) ? 1 : 0;
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	if (!handle || prime_fd < 0) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	pthread_mutex_unlock(&g_lock);

	struct dtv_v3d_import_surface req;
	memset(&req, 0, sizeof(req));
	req.surface_id = (uint32_t)prime_fd;
	int32_t kr;
	int rc =
	    call_struct_inout_kr(ops, io_conn, DTV_V3D_SEL_IMPORT_SURFACE, &req, sizeof(req), &kr);
	/* (the last answer wins: a kernel answers every import alike) */
	__atomic_store_n(&g_import_unsupported, kr == kIOReturnUnsupported, __ATOMIC_RELAXED);
	if (rc != 0)
		return -1;

	pthread_mutex_lock(&g_lock);
	c = find_conn_locked(fd);
	bool known = c && lookup_bo_locked(c, req.handle) != NULL;
	pthread_mutex_unlock(&g_lock);

	/* A second import of the same surface returns a handle already recorded: never free it. */
	if (keep_bo(fd, ops, io_conn, req.handle, req.offset, req.size, true, !known) != 0)
		return -1;
	*handle = req.handle;
	return 0;
}

/*
 * Sync objects live here and not in the kernel: each stands for a job of its connection, by
 * its number, and the kernel is asked only when one is waited for.
 */
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	if (!handle) {
		errno = EINVAL;
		return -1;
	}

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	uint32_t i = 0;
	while (i < c->syncobj_cap && c->syncobjs[i].in_use)
		i++;
	if (i == c->syncobj_cap) {
		uint32_t new_cap = c->syncobj_cap ? c->syncobj_cap * 2u : 8u;
		struct dtvdrm_syncobj *next =
		    realloc(c->syncobjs, new_cap * sizeof(struct dtvdrm_syncobj));
		if (!next) {
			pthread_mutex_unlock(&g_lock);
			errno = ENOMEM;
			return -1;
		}
		memset(next + i, 0, (new_cap - i) * sizeof(struct dtvdrm_syncobj));
		c->syncobjs = next;
		c->syncobj_cap = new_cap;
	}
	c->syncobjs[i] = (struct dtvdrm_syncobj){
	    .in_use = true, .signaled = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0};
	pthread_mutex_unlock(&g_lock);

	*handle = i + 1u;
	return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	struct dtvdrm_syncobj *sync = c ? lookup_syncobj_locked(c, handle) : NULL;
	if (sync)
		sync->in_use = false;
	pthread_mutex_unlock(&g_lock);
	if (!sync) {
		errno = c ? EINVAL : EBADF;
		return -1;
	}
	return 0;
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
	(void)fd;
	(void)handle;
	(void)obj_fd;
	errno = ENOTSUP;
	return -1;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
	(void)fd;
	(void)obj_fd;
	(void)handle;
	errno = ENOTSUP;
	return -1;
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
	(void)fd;
	(void)handle;
	(void)sync_file_fd;
	errno = ENOTSUP;
	return -1;
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
	(void)fd;
	(void)handle;
	(void)sync_file_fd;
	errno = ENOTSUP;
	return -1;
}

/* From an absolute CLOCK_MONOTONIC time to the nanoseconds left, as the kernel takes them. */
static uint64_t ns_left(int64_t abs_ns)
{
	struct timespec now;

	if (abs_ns == INT64_MAX)
		return UINT64_MAX;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t now_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
	return abs_ns > now_ns ? (uint64_t)(abs_ns - now_ns) : 0;
}

/*
 * 0 when the jobs of all the objects (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL), or of the first to
 * end, have ended; -1 with errno ETIME when not in time, and EIO when a job of the
 * connection failed since the last wait here that said so. An object nobody has signalled
 * is EINVAL, as Linux says: waiting for its submission is not done here.
 */
int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
		   unsigned flags, uint32_t *first_signaled)
{
	const bool all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	uint64_t seq = 0;
	uint32_t which = 0;

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		pthread_mutex_unlock(&g_lock);
		errno = EBADF;
		return -1;
	}
	if (!c->queued) {
		/* A submission returned when its job had ended. */
		pthread_mutex_unlock(&g_lock);
		if (first_signaled)
			*first_signaled = 0;
		return 0;
	}
	for (unsigned i = 0; i < num_handles; i++) {
		const struct dtvdrm_syncobj *sync = lookup_syncobj_locked(c, handles[i]);
		if (!sync || !sync->signaled) {
			pthread_mutex_unlock(&g_lock);
			errno = EINVAL;
			return -1;
		}
		if (i == 0 || (all ? sync->seq > seq : sync->seq < seq)) {
			seq = sync->seq;
			which = i;
		}
	}
	const struct dtvdrm_kernel_ops *ops = g_ops;
	uint32_t io_conn = c->io_conn;
	bool settled = seq <= c->settled_seq;
	pthread_mutex_unlock(&g_lock);

	if (!settled && wait_seq(fd, ops, io_conn, seq, ns_left(timeout_nsec)) != 0)
		return -1;

	pthread_mutex_lock(&g_lock);
	bool failed = false;
	c = find_conn_locked(fd);
	if (c) {
		if (seq > c->settled_seq)
			c->settled_seq = seq;
		failed = c->failed_seq != 0 && c->failed_seq <= seq;
		if (failed)
			c->failed_seq = 0;
	}
	pthread_mutex_unlock(&g_lock);
	if (first_signaled)
		*first_signaled = which;
	if (failed) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static int set_syncobjs(int fd, const uint32_t *handles, uint32_t handle_count, bool signaled)
{
	int err = 0;

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c)
		err = EBADF;
	for (uint32_t i = 0; i < handle_count && err == 0; i++) {
		struct dtvdrm_syncobj *sync = lookup_syncobj_locked(c, handles[i]);
		if (sync)
			*sync = (struct dtvdrm_syncobj){.in_use = true, .signaled = signaled};
		else
			err = EINVAL;
	}
	pthread_mutex_unlock(&g_lock);
	if (err != 0) {
		errno = err;
		return -1;
	}
	return 0;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
	return set_syncobjs(fd, handles, handle_count, false);
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
	return set_syncobjs(fd, handles, handle_count, true);
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points,
			     uint32_t handle_count)
{
	(void)fd;
	(void)handles;
	(void)points;
	(void)handle_count;
	errno = ENOTSUP;
	return -1;
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
			   int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
	(void)fd;
	(void)handles;
	(void)points;
	(void)num_handles;
	(void)timeout_nsec;
	(void)flags;
	(void)first_signaled;
	errno = ENOTSUP;
	return -1;
}

int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
	(void)fd;
	(void)handles;
	(void)points;
	(void)handle_count;
	errno = ENOTSUP;
	return -1;
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count,
		     uint32_t flags)
{
	(void)fd;
	(void)handles;
	(void)points;
	(void)handle_count;
	(void)flags;
	errno = ENOTSUP;
	return -1;
}

/* dst stands for the job src stands for now. There are no timelines, so no points. */
int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
		       uint64_t src_point, uint32_t flags)
{
	int err = EINVAL;

	(void)flags;
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	if (!c) {
		err = EBADF;
	} else if (dst_point == 0 && src_point == 0) {
		struct dtvdrm_syncobj *dst = lookup_syncobj_locked(c, dst_handle);
		const struct dtvdrm_syncobj *src = lookup_syncobj_locked(c, src_handle);
		if (dst && src && src->signaled) {
			*dst = *src;
			err = 0;
		}
	}
	pthread_mutex_unlock(&g_lock);
	if (err != 0) {
		errno = err;
		return -1;
	}
	return 0;
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	(void)fd;
	(void)flags;
	(void)device;
	errno = ENOTSUP;
	return -1;
}

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
	(void)flags;
	(void)devices;
	(void)max_devices;
	return 0;
}

int drmGetDeviceFromDevId(dev_t dev_id, uint32_t flags, drmDevicePtr *device)
{
	(void)dev_id;
	(void)flags;
	(void)device;
	errno = ENOTSUP;
	return -1;
}

void drmFreeDevice(drmDevicePtr *device)
{
	if (device)
		*device = NULL;
}

void drmFreeDevices(drmDevicePtr devices[], int count)
{
	(void)devices;
	(void)count;
}

int drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
	return a == b;
}

char *drmGetDeviceNameFromFd2(int fd)
{
	(void)fd;
	return NULL;
}

int drmGetNodeTypeFromFd(int fd)
{
	(void)fd;
	return -1;
}

char *drmGetRenderDeviceNameFromFd(int fd)
{
	(void)fd;
	return NULL;
}
