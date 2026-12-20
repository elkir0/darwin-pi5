/*
 * dtvdrm.c: minimal libdrm replacement translating Mesa's v3d DRM calls into
 * IOKit calls against DarwinTV's DtvV3D / DtvV3DUserClient kernel service.
 *
 * SPDX-License-Identifier: MIT
 */

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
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
#define kIOReturnTimeout (err_system(0x38) | err_sub(0) | 0x2d6)
#define kIOReturnUnsupported (err_system(0x38) | err_sub(0) | 0x2c7)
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
	uint32_t handle;
	uint32_t offset;
	uint64_t size;
};

struct dtvdrm_conn {
	bool in_use;
	int fd;
	dev_t st_dev;
	ino_t st_ino;
	uint32_t io_conn;
	uint32_t next_syncobj;
	struct dtvdrm_mmap_token *tokens;
	size_t token_count;
	size_t token_cap;
	struct dtvdrm_mapping *mappings;
	size_t mapping_count;
	size_t mapping_cap;
	struct dtvdrm_bo *bos;
	size_t bo_count;
	size_t bo_cap;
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

	/*
	 * Mesa's v3d_drm_screen_create() duplicates the fd with
	 * os_dupfd_cloexec(). Match a duplicated fd by its (st_dev, st_ino).
	 */
	struct stat st;
	if (fstat(fd, &st) == 0) {
		for (size_t i = 0; i < DTVDRM_MAX_CONNS; i++) {
			if (g_conns[i].in_use && g_conns[i].st_dev == st.st_dev &&
			    g_conns[i].st_ino == st.st_ino)
				return &g_conns[i];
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

/* Record a BO of the connection; a handle already known gets the new offset and size. */
static int record_bo_locked(struct dtvdrm_conn *c, uint32_t handle, uint32_t offset, uint64_t size)
{
	for (size_t i = 0; i < c->bo_count; i++) {
		if (c->bos[i].handle == handle) {
			c->bos[i].offset = offset;
			c->bos[i].size = size;
			return 0;
		}
	}
#ifdef DTVDRM_TEST
	if (dtvdrm_test_fail_next_bo_record) {
		dtvdrm_test_fail_next_bo_record = 0;
		return -1;
	}
#endif
	if (c->bo_count == c->bo_cap) {
		size_t new_cap = c->bo_cap ? c->bo_cap * 2u : 32u;
		struct dtvdrm_bo *next = realloc(c->bos, new_cap * sizeof(struct dtvdrm_bo));
		if (!next)
			return -1;
		c->bos = next;
		c->bo_cap = new_cap;
	}
	c->bos[c->bo_count].handle = handle;
	c->bos[c->bo_count].offset = offset;
	c->bos[c->bo_count].size = size;
	c->bo_count++;
	return 0;
}

static const struct dtvdrm_bo *lookup_bo_locked(const struct dtvdrm_conn *c, uint32_t handle)
{
	for (size_t i = 0; i < c->bo_count; i++) {
		if (c->bos[i].handle == handle)
			return &c->bos[i];
	}
	return NULL;
}

static void remove_bo_locked(struct dtvdrm_conn *c, uint32_t handle)
{
	for (size_t i = 0; i < c->bo_count; i++) {
		if (c->bos[i].handle == handle) {
			c->bos[i] = c->bos[c->bo_count - 1u];
			c->bo_count--;
			return;
		}
	}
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
 * framebuffer open, a surface import, a wait, an unmap, the open and close of the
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
 * One submission to the kernel, timed and counted (dtvdrm_get_stats). The call is
 * synchronous -- the kernel runs the job before it answers -- so the nanoseconds
 * inside it are the GPU's, waiting included.
 */
static int
submit_counted(const struct dtvdrm_kernel_ops *ops, uint32_t io_conn, uint32_t selector, void *arg,
	       size_t size, uint64_t *calls, uint64_t *failed, uint64_t *ns_total)
{
	uint64_t t0 = mach_absolute_time();
	int32_t kr = ops->call_method(io_conn, selector, NULL, 0, arg, size, NULL, NULL, NULL, NULL);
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
		   uint32_t offset, uint64_t size, bool free_on_failure)
{
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	int rc = c ? record_bo_locked(c, handle, offset, size) : -1;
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

/* --- Public DarwinTV API --- */

int dtvdrm_open(void)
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
	int32_t kr = ops->service_open(DTV_V3D_SERVICE_CLASS, DTV_V3D_CONNECT_TYPE, &io_conn);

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
	slot->st_dev = st.st_dev;
	slot->st_ino = st.st_ino;
	slot->io_conn = io_conn;
	slot->next_syncobj = 1u;
	pthread_mutex_unlock(&g_lock);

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
		if (call_struct_inout(ops, io_conn, DTV_V3D_SEL_CREATE_BO, arg,
				      sizeof(struct drm_v3d_create_bo)) != 0)
			return -1;
		const struct drm_v3d_create_bo *bo = (const struct drm_v3d_create_bo *)arg;
		/* the bytes of a BO created (dtvdrm_get_stats): only a successful create
		 * has a size, and it is the size the kernel answered */
		__atomic_add_fetch(&g_bo_new_bytes, bo->size, __ATOMIC_RELAXED);
		return keep_bo(fd, ops, io_conn, bo->handle, bo->offset, bo->size, true);
	}

	case DRM_IOCTL_V3D_GET_BO_OFFSET:
		return call_struct_inout(ops, io_conn, DTV_V3D_SEL_GET_BO_OFFSET, arg,
					 sizeof(struct drm_v3d_get_bo_offset));

	case DRM_IOCTL_V3D_SUBMIT_CL:
		return submit_counted(ops, io_conn, DTV_V3D_SEL_SUBMIT_CL, arg,
				      sizeof(struct drm_v3d_submit_cl), &g_cl_calls, &g_cl_failed,
				      &g_cl_ns);

	case DRM_IOCTL_V3D_SUBMIT_CSD:
		/*
		 * A compute dispatch, synchronous like SUBMIT_CL. Mesa's v3d makes it
		 * only when DRM_V3D_PARAM_SUPPORTS_CSD answered 1 (has_csd), which the
		 * kernel does on the macOS route under dtvgpu_csd=1; any other kernel
		 * answers kIOReturnUnsupported (EIO here).
		 */
		return submit_counted(ops, io_conn, DTV_V3D_SEL_SUBMIT_CSD, arg,
				      sizeof(struct drm_v3d_submit_csd), &g_csd_calls, &g_csd_failed,
				      &g_csd_ns);

	case DRM_IOCTL_V3D_WAIT_BO:
		return call_struct_inout(ops, io_conn, DTV_V3D_SEL_WAIT_BO, arg,
					 sizeof(struct drm_v3d_wait_bo));

	case DRM_IOCTL_GEM_CLOSE: {
		const struct drm_gem_close *close_req = (const struct drm_gem_close *)arg;
		uint64_t scalar = close_req->handle;
		uint64_t t0 = mach_absolute_time();
		int32_t kr = ops->call_method(io_conn, DTV_V3D_SEL_FREE_BO, &scalar, 1, NULL, 0,
					      NULL, NULL, NULL, NULL);

		/* a BO closed (dtvdrm_get_stats), succeeding or not */
		dtvdrm_counted(&g_bo_closed_calls, &g_bo_closed_ns, t0);
		if (kr != kIOReturnSuccess) {
			errno = ioreturn_to_errno(kr);
			return -1;
		}
		pthread_mutex_lock(&g_lock);
		c = find_conn_locked(fd);
		if (c) {
			remove_token_by_handle_locked(c, close_req->handle);
			remove_bo_locked(c, close_req->handle);
		}
		pthread_mutex_unlock(&g_lock);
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
		if (keep_bo(fd, ops, io_conn, fb.handle, fb.offset, fb.size, false) != 0)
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
	int rc = call_struct_inout_kr(ops, io_conn, DTV_V3D_SEL_IMPORT_SURFACE, &req, sizeof(req),
				      &kr);
	/* (the last answer wins: a kernel answers every import alike) */
	__atomic_store_n(&g_import_unsupported, kr == kIOReturnUnsupported, __ATOMIC_RELAXED);
	if (rc != 0)
		return -1;

	pthread_mutex_lock(&g_lock);
	c = find_conn_locked(fd);
	bool known = c && lookup_bo_locked(c, req.handle) != NULL;
	pthread_mutex_unlock(&g_lock);

	/* A second import of the same surface returns a handle already recorded: never free it. */
	if (keep_bo(fd, ops, io_conn, req.handle, req.offset, req.size, !known) != 0)
		return -1;
	*handle = req.handle;
	return 0;
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	(void)flags;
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
	uint32_t h = c->next_syncobj++;
	if (c->next_syncobj == 0)
		c->next_syncobj = 1u;
	pthread_mutex_unlock(&g_lock);

	*handle = h;
	return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
	(void)handle;
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	pthread_mutex_unlock(&g_lock);
	if (!c) {
		errno = EBADF;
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

int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
		   unsigned flags, uint32_t *first_signaled)
{
	(void)handles;
	(void)num_handles;
	(void)timeout_nsec;
	(void)flags;

	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	pthread_mutex_unlock(&g_lock);
	if (!c) {
		errno = EBADF;
		return -1;
	}
	if (first_signaled)
		*first_signaled = 0;
	return 0;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
	(void)handles;
	(void)handle_count;
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	pthread_mutex_unlock(&g_lock);
	if (!c) {
		errno = EBADF;
		return -1;
	}
	return 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
	(void)handles;
	(void)handle_count;
	pthread_mutex_lock(&g_lock);
	struct dtvdrm_conn *c = find_conn_locked(fd);
	pthread_mutex_unlock(&g_lock);
	if (!c) {
		errno = EBADF;
		return -1;
	}
	return 0;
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

int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
		       uint64_t src_point, uint32_t flags)
{
	(void)fd;
	(void)dst_handle;
	(void)dst_point;
	(void)src_handle;
	(void)src_point;
	(void)flags;
	errno = ENOTSUP;
	return -1;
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
