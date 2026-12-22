/*
 * dtvdrm_queue_host.c: tools/gpu/dtvdrm/dtvdrm.c (compiled with -DDTVDRM_TEST) over a fake kernel
 * that has the job queue (dtvgpu_queue=1): DTV_V3D_SEL_SUBMIT_CL_QUEUED, _CSD_QUEUED and WAIT_SEQ.
 * A job of the fake ends when somebody waits for it, or when a check says so, never by itself: a
 * wait that asks nobody is then seen.
 *
 * Prints one line per check and "N checks, F failed" on the last line; with an argument, runs the
 * threads instead (tests/test_dtvdrm.py builds it once more with ThreadSanitizer for them).
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <mach/error.h>
#include <mach/kern_return.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "drm.h"
#include "dtv_v3d_abi.h"
#include "dtvdrm.h"
#include "v3d_drm.h"
#include "xf86drm.h"

#define FAKE_NO_MEMORY (err_system(0x38) | err_sub(0) | 0x2bd)
#define FAKE_BAD_ARGUMENT (err_system(0x38) | err_sub(0) | 0x2c2)
#define FAKE_IO_ERROR (err_system(0x38) | err_sub(0) | 0x2ca)
#define FAKE_TIMEOUT (err_system(0x38) | err_sub(0) | 0x2d6)

#define FAKE_BOS 256u
#define FAKE_SURFACE 200u

static struct {
	pthread_mutex_t lock;
	int calls;     /* kernel calls of every kind */
	int seq_waits; /* WAIT_SEQ, the probe not counted */
	int bo_waits;
	uint64_t last_timeout;
	uint64_t last_seq, done_seq;
	uint64_t fail_seq; /* the job that fails, 0: none */
	bool error;	   /* a job failed and nobody was told */
	uint64_t bo_seq[FAKE_BOS];
	bool bo_used[FAKE_BOS];
	bool full; /* no memory until the jobs have ended */
} g = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void end_jobs_locked(uint64_t seq)
{
	if (g.fail_seq > g.done_seq && g.fail_seq <= seq)
		g.error = true;
	if (seq > g.done_seq)
		g.done_seq = seq;
}

/* The jobs up to seq end now, though nobody waits. */
static void end_jobs(uint64_t seq)
{
	pthread_mutex_lock(&g.lock);
	end_jobs_locked(seq);
	pthread_mutex_unlock(&g.lock);
}

static int32_t wait_locked(uint64_t seq, uint64_t timeout)
{
	g.last_timeout = timeout;
	if (seq > g.done_seq && timeout == 0)
		return FAKE_TIMEOUT;
	end_jobs_locked(seq);
	return KERN_SUCCESS;
}

static int32_t queue_locked(const uint32_t *handles, uint32_t count, uint64_t *out,
			    const uint32_t *out_cnt)
{
	if (!out || !out_cnt || *out_cnt != 1u)
		return FAKE_BAD_ARGUMENT;
	*out = ++g.last_seq;
	for (uint32_t i = 0; i < count; i++) {
		if (handles[i] >= FAKE_BOS || !g.bo_used[handles[i]])
			return FAKE_BAD_ARGUMENT;
		g.bo_seq[handles[i]] = *out;
	}
	return KERN_SUCCESS;
}

static int32_t call_locked(uint32_t selector, const uint64_t *in, uint32_t in_cnt, const void *arg,
			   uint64_t *out, const uint32_t *out_cnt, void *ret, size_t *ret_size)
{
	switch (selector) {
	case DTV_V3D_SEL_CREATE_BO: {
		struct drm_v3d_create_bo b;
		uint32_t h = 1;

		memcpy(&b, arg, sizeof(b));
		if (g.full && g.done_seq < g.last_seq)
			return FAKE_NO_MEMORY;
		while (h < FAKE_SURFACE && g.bo_used[h])
			h++;
		if (h == FAKE_SURFACE)
			return FAKE_NO_MEMORY;
		g.bo_used[h] = true;
		g.bo_seq[h] = 0;
		b.handle = h;
		b.offset = h << 16;
		memcpy(ret, &b, sizeof(b));
		*ret_size = sizeof(b);
		return KERN_SUCCESS;
	}
	case DTV_V3D_SEL_FREE_BO:
		g.bo_used[in[0]] = false;
		return KERN_SUCCESS;
	case DTV_V3D_SEL_IMPORT_SURFACE: {
		struct dtv_v3d_import_surface s;

		memcpy(&s, arg, sizeof(s));
		s.handle = FAKE_SURFACE;
		s.offset = FAKE_SURFACE << 16;
		s.size = 65536;
		g.bo_used[FAKE_SURFACE] = true;
		memcpy(ret, &s, sizeof(s));
		*ret_size = sizeof(s);
		return KERN_SUCCESS;
	}
	case DTV_V3D_SEL_SUBMIT_CL_QUEUED: {
		const struct drm_v3d_submit_cl *s = arg;
		return queue_locked((const uint32_t *)(uintptr_t)s->bo_handles, s->bo_handle_count,
				    out, out_cnt);
	}
	case DTV_V3D_SEL_SUBMIT_CSD_QUEUED: {
		const struct drm_v3d_submit_csd *s = arg;
		return queue_locked((const uint32_t *)(uintptr_t)s->bo_handles, s->bo_handle_count,
				    out, out_cnt);
	}
	case DTV_V3D_SEL_WAIT_BO: {
		struct drm_v3d_wait_bo w;

		memcpy(&w, arg, sizeof(w));
		g.bo_waits++;
		return wait_locked(g.bo_seq[w.handle], w.timeout_ns);
	}
	case DTV_V3D_SEL_WAIT_SEQ:
		if (in_cnt != 2)
			return FAKE_BAD_ARGUMENT;
		if (in[0] == 0)
			return KERN_SUCCESS;
		g.seq_waits++;
		int32_t kr = wait_locked(in[0], in[1]);
		if (kr == KERN_SUCCESS && g.error) {
			g.error = false;
			kr = FAKE_IO_ERROR;
		}
		return kr;
	default:
		return FAKE_BAD_ARGUMENT;
	}
}

static int32_t fake_call(uint32_t conn, uint32_t selector, const uint64_t *in, uint32_t in_cnt,
			 const void *arg, size_t arg_size, uint64_t *out, uint32_t *out_cnt,
			 void *ret, size_t *ret_size)
{
	(void)conn;
	(void)arg_size;
	pthread_mutex_lock(&g.lock);
	g.calls++;
	int32_t kr = call_locked(selector, in, in_cnt, arg, out, out_cnt, ret, ret_size);
	pthread_mutex_unlock(&g.lock);
	return kr;
}

static int32_t fake_open(const char *service_class, uint32_t type, uint32_t *conn)
{
	(void)service_class;
	(void)type;
	*conn = 7;
	return KERN_SUCCESS;
}

static int32_t fake_close(uint32_t conn)
{
	(void)conn;
	return KERN_SUCCESS;
}

static const struct dtvdrm_kernel_ops fake_ops = {
    .service_open = fake_open,
    .service_close = fake_close,
    .call_method = fake_call,
};

static int checks, failed;

static void check(bool ok, const char *what)
{
	checks++;
	failed += !ok;
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

static uint32_t new_bo(int fd)
{
	struct drm_v3d_create_bo b = {.size = 4096};
	return drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &b) == 0 ? b.handle : 0;
}

static int free_bo(int fd, uint32_t handle)
{
	struct drm_gem_close c = {.handle = handle};
	return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

static int draw(int fd, uint32_t bo, uint32_t out_sync)
{
	struct drm_v3d_submit_cl s = {
	    .bo_handles = (uintptr_t)&bo, .bo_handle_count = 1, .out_sync = out_sync};
	return drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &s);
}

static int dispatch(int fd, uint32_t bo, uint32_t out_sync)
{
	struct drm_v3d_submit_csd s = {
	    .bo_handles = (uintptr_t)&bo, .bo_handle_count = 1, .out_sync = out_sync};
	return drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CSD, &s);
}

/* 0, or the errno */
static int wait_bo(int fd, uint32_t bo, uint64_t timeout)
{
	struct drm_v3d_wait_bo w = {.handle = bo, .timeout_ns = timeout};
	return drmIoctl(fd, DRM_IOCTL_V3D_WAIT_BO, &w) == 0 ? 0 : errno;
}

static int wait_sync(int fd, uint32_t sync, int64_t abs_ns)
{
	return drmSyncobjWait(fd, &sync, 1, abs_ns, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0
		   ? 0
		   : errno;
}

static void check_waits(int fd)
{
	uint32_t a = new_bo(fd), b = new_bo(fd);
	int before = g.calls;

	check(a != 0 && b != 0, "two BOs");
	check(wait_bo(fd, a, UINT64_MAX) == 0 && g.calls == before,
	      "a BO no job named is waited for without a call");
	check(draw(fd, a, 0) == 0 && dispatch(fd, b, 0) == 0 && g.last_seq == 2,
	      "a draw and a dispatch are queued with the new selectors");
	check(wait_bo(fd, a, 0) == ETIME, "a busy BO, timeout 0: ETIME");
	check(wait_bo(fd, b, 0) == ETIME, "a busy BO of a dispatch, timeout 0: ETIME");
	check(wait_bo(fd, b, 1000) == 0 && g.last_timeout == 1000 && g.done_seq == 2,
	      "a busy BO is waited for, with the caller's timeout");
	before = g.calls;
	check(wait_bo(fd, b, UINT64_MAX) == 0 && wait_bo(fd, a, UINT64_MAX) == 0 &&
		  g.calls == before,
	      "once the last job is known to have ended, neither its BO nor an earlier one asks");

	/* handles come back: the new BO has no job */
	check(draw(fd, a, 0) == 0 && free_bo(fd, a) == 0 && new_bo(fd) == a,
	      "a freed handle is given again");
	before = g.calls;
	check(wait_bo(fd, a, UINT64_MAX) == 0 && g.calls == before,
	      "the new BO of a freed handle is not busy");
	end_jobs(g.last_seq);

	/* a surface: jobs of other processes name it */
	uint32_t s = 0;
	check(drmPrimeFDToHandle(fd, 5, &s) == 0 && s == FAKE_SURFACE, "a surface imported");
	before = g.bo_waits;
	check(wait_bo(fd, s, UINT64_MAX) == 0 && wait_bo(fd, s, UINT64_MAX) == 0 &&
		  g.bo_waits == before + 2,
	      "an imported surface always asks the kernel");
	g.bo_seq[s] = ++g.last_seq; /* somebody else's job */
	check(wait_bo(fd, s, 0) == ETIME, "another process's job keeps the surface busy");
	end_jobs(g.last_seq);

	/* Mesa's duplicate of the fd: found once by fstat, then remembered, then forgotten */
	int dup = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	check(wait_bo(dup, a, 0) == 0 && draw(dup, a, 0) == 0 && wait_bo(fd, a, 0) == ETIME,
	      "a duplicate of the fd is the same connection");
	dtvdrm_forget_fd(dup);
	close(dup);
	int other = open("/dev/null", O_RDONLY | O_CLOEXEC);
	check(other == dup && wait_bo(other, a, 0) == EBADF,
	      "its number, forgotten and given to another file, is no connection");
	close(other);
	end_jobs(g.last_seq);
}

static void check_syncobjs(int fd)
{
	uint32_t a = new_bo(fd), s1 = 0, s2 = 0, s3 = 0, first = 9;
	struct timespec now;

	check(drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &s1) == 0 &&
		  drmSyncobjCreate(fd, 0, &s2) == 0 && s1 != 0 && s2 != 0 && s1 != s2,
	      "two sync objects");
	int before = g.calls;
	check(wait_sync(fd, s1, 0) == 0 && g.calls == before, "one created signalled: no call");
	check(wait_sync(fd, s2, INT64_MAX) == EINVAL, "one nobody signalled: EINVAL");
	check(draw(fd, a, s1) == 0 && wait_sync(fd, s1, 0) == ETIME,
	      "the object of a queued job: ETIME");
	check(drmSyncobjTransfer(fd, s2, 0, s1, 0, 0) == 0, "transferred to another");
	uint64_t seq = g.last_seq;
	check(draw(fd, a, s1) == 0 && wait_sync(fd, s2, INT64_MAX) == 0 && g.done_seq == seq &&
		  g.last_timeout == UINT64_MAX,
	      "the transferred one waits for the job of then, for as long as it takes");
	check(wait_sync(fd, s1, 0) == ETIME, "and the first for the later job");

	check(drmSyncobjCreate(fd, 0, &s3) == 0 && draw(fd, a, s3) == 0, "a third job");
	uint32_t both[2] = {s3, s1};
	seq = g.last_seq;
	check(drmSyncobjWait(fd, both, 2, INT64_MAX, 0, &first) == 0 && first == 1 &&
		  g.done_seq == seq - 1,
	      "either of two: the first job is enough");
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t in_1s = ((int64_t)now.tv_sec + 1) * 1000000000 + now.tv_nsec;
	check(drmSyncobjWait(fd, both, 2, in_1s, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0 &&
		  g.done_seq == seq && g.last_timeout > 0 && g.last_timeout <= 1000000000,
	      "both of them: the last job, an absolute time given as the time left");
	before = g.calls;
	check(wait_sync(fd, s3, INT64_MAX) == 0 && g.calls == before, "again: no call");

	check(draw(fd, a, s1) == 0 && drmSyncobjReset(fd, &s1, 1) == 0 &&
		  wait_sync(fd, s1, INT64_MAX) == EINVAL,
	      "reset: no fence any more");
	check(drmSyncobjSignal(fd, &s1, 1) == 0 && wait_sync(fd, s1, 0) == 0, "signalled");
	check(drmSyncobjDestroy(fd, s3) == 0 && drmSyncobjDestroy(fd, s3) == -1 && errno == EINVAL,
	      "destroyed once");
	check(drmSyncobjCreate(fd, 0, &s3) == 0 && wait_sync(fd, s3, 0) == EINVAL,
	      "a new object in its place has nothing of the old one");
	end_jobs(g.last_seq);
	drmSyncobjDestroy(fd, s1);
	drmSyncobjDestroy(fd, s2);
	drmSyncobjDestroy(fd, s3);
}

static void check_errors(int fd)
{
	uint32_t a = new_bo(fd), b = new_bo(fd), sync = 0;
	struct dtvdrm_stats before, after;

	drmSyncobjCreate(fd, 0, &sync);
	dtvdrm_get_stats(&before);
	g.fail_seq = g.last_seq + 1;
	draw(fd, a, sync);
	check(wait_sync(fd, sync, INT64_MAX) == EIO, "a job that failed: EIO to who waits for it");
	check(wait_sync(fd, sync, INT64_MAX) == 0, "once");
	dtvdrm_get_stats(&after);
	check(after.cl_failed == before.cl_failed + 1, "and it counts as a failed submission");

	/* a wait for a BO says nothing of its job */
	g.fail_seq = g.last_seq + 1;
	draw(fd, a, sync);
	draw(fd, b, sync);
	check(wait_bo(fd, a, UINT64_MAX) == 0, "a BO whose job failed is idle: 0");
	check(wait_sync(fd, sync, INT64_MAX) == EIO, "the failure is kept for the sync object");
	check(wait_sync(fd, sync, INT64_MAX) == 0 && wait_bo(fd, b, UINT64_MAX) == 0,
	      "and told once there too");

	/* also when the wait for the BO leaves nothing to wait for */
	g.fail_seq = g.last_seq + 1;
	draw(fd, a, sync);
	check(wait_bo(fd, a, UINT64_MAX) == 0 && wait_sync(fd, sync, 0) == EIO &&
		  wait_sync(fd, sync, 0) == 0,
	      "the same when the job had ended already");

	drmSyncobjDestroy(fd, sync);
}

static void check_memory(int fd)
{
	uint32_t a = new_bo(fd), sync = 0;

	g.full = true;
	check(new_bo(fd) != 0, "no job in flight: memory");
	draw(fd, a, 0);
	int waits = g.seq_waits;
	check(new_bo(fd) != 0 && g.done_seq == g.last_seq && g.seq_waits == waits + 1,
	      "no memory with a job in flight: waits for it, and again");
	drmSyncobjCreate(fd, 0, &sync);
	g.fail_seq = g.last_seq + 1;
	draw(fd, a, sync);
	check(new_bo(fd) != 0 && wait_sync(fd, sync, INT64_MAX) == EIO,
	      "a failure met there is kept for the sync object");

	/* an earlier object, waited for in between, does not take it */
	uint32_t early = 0;
	drmSyncobjCreate(fd, 0, &early);
	draw(fd, a, early);
	g.fail_seq = g.last_seq + 1;
	draw(fd, a, sync);
	check(new_bo(fd) != 0 && wait_sync(fd, early, INT64_MAX) == 0 &&
		  wait_sync(fd, sync, INT64_MAX) == EIO,
	      "a failure met there goes to an object of that job, not to an earlier one");
	drmSyncobjDestroy(fd, early);
	g.full = false;

	while (new_bo(fd) != 0) {
	}
	waits = g.seq_waits;
	check(new_bo(fd) == 0 && errno == ENOMEM && g.seq_waits == waits,
	      "no memory and no job in flight: ENOMEM, no wait");
	drmSyncobjDestroy(fd, sync);
}

/* Each thread its own BOs and objects on one connection, as Mesa's contexts are. */
static void *one_thread(void *arg)
{
	int fd = *(const int *)arg;
	uint32_t sync = 0;
	long bad = 0;

	bad += drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &sync) != 0;
	for (int i = 0; i < 2000; i++) {
		uint32_t bo = new_bo(fd);
		bad += bo == 0;
		bad += draw(fd, bo, sync) != 0;
		bad += (i & 1) ? wait_bo(fd, bo, UINT64_MAX) != 0
			       : wait_sync(fd, sync, INT64_MAX) != 0;
		bad += free_bo(fd, bo) != 0;
	}
	bad += drmSyncobjDestroy(fd, sync) != 0;
	return (void *)bad;
}

static int threads(int fd)
{
	pthread_t t[4];
	long bad = 0;

	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, one_thread, &fd);
	for (int i = 0; i < 4; i++) {
		void *ret;
		pthread_join(t[i], &ret);
		bad += (long)ret;
	}
	printf("threads: %ld wrong\n", bad);
	return bad != 0;
}

int main(int argc, char **argv)
{
	(void)argv;
	dtvdrm_set_kernel_ops(&fake_ops);
	int fd = dtvdrm_open();
	check(fd >= 0, "open");
	if (argc > 1)
		return threads(fd);
	check(g.calls == 1, "one call to know that the kernel has the queue");
	check_waits(fd);
	check_syncobjs(fd);
	check_errors(fd);
	check_memory(fd);
	check(dtvdrm_close(fd) == 0, "close");
	printf("%d checks, %d failed\n", checks, failed);
	return failed != 0;
}
