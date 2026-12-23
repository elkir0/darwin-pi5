/*
 * dtvdrm.h: public interface of DarwinTV's minimal libdrm replacement over
 * IOKit (DtvV3D / DtvV3DUserClient).
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTVDRM_H
#define DTVDRM_H

#include <stddef.h>
#include <stdint.h>

#include "dtv_v3d_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GEM global name used with DRM_IOCTL_GEM_OPEN to import the display framebuffer. */
#define DTVDRM_FB_NAME 1u

/* Open a DtvV3D user client and return a pseudo-fd key, or -1 on error. */
int dtvdrm_open(void);

/* Close the DtvV3D user client associated with fd. Returns 0 or -1 on error. */
int dtvdrm_close(int fd);

/*
 * A duplicate of the fd is about to be closed by its owner (Mesa's screen): its number may
 * then name another file, and dtvdrm no longer takes it for the connection's without
 * looking. Never needed for the fd of dtvdrm_open(), which dtvdrm_close() closes.
 */
void dtvdrm_forget_fd(int fd);

/* 1 when the kernel queues this connection's jobs (dtvgpu_queue=1) and a submission returns
 * before its job has ended; 0 when it returns after. */
int dtvdrm_queued(int fd);

/* Query DTV_V3D_SEL_VERSION from the kernel driver. Returns 0 or -1 on error. */
int dtvdrm_get_version(int fd, uint32_t *version_out);

/* Query DTV_V3D_SEL_OPEN_FB from the kernel driver. Returns 0 or -1 on error. */
int dtvdrm_open_fb(int fd, struct dtv_v3d_fb *fb_out);

/*
 * 1 when the last surface import (drmPrimeFDToHandle()) was answered kIOReturnUnsupported:
 * the kernel imports no surface at all (a DtvV3D of ABI version 1, or the macOS route's,
 * whose IOSurfaces are Apple's and not DtvSurfaces), so a caller may copy at once instead of
 * asking for every surface; 0 otherwise. Makes no kernel call. The import itself still
 * fails with errno EIO, as before.
 */
int dtvdrm_surface_import_unsupported(void);

/*
 * Tell the kernel that this driver moved the lock seed of the imported IOSurface `surface_id` to
 * `seed`, to say that it drew in it, and wrote nothing by the processor (DTV_V3D_SEL_SURFACE_SEED).
 * Returns 0, or -1: EIO from a kernel that does not want to know (no dtvfbdamage, or an older one),
 * ENOENT for a surface that is not imported. Nothing depends on it but the part of a frame that is
 * copied to the screen.
 */
int dtvdrm_surface_seed(int fd, uint32_t surface_id, uint32_t seed);

/*
 * The GPU's totals since the process started, for a caller's per-second line
 * (dtvmetal_stats in the Metal plug-in, rwa_gpu_stats in libdtv-air): how many
 * SUBMIT_CL and SUBMIT_CSD calls reached the kernel, how many of them failed, and
 * the nanoseconds spent inside each kind's kernel call. On a kernel without the job
 * queue a submission returns when its job has ended, so that time is the GPU's, waiting
 * included. With it (dtvgpu_queue=1) it is the time to queue the jobs, the waits for them
 * are among the other calls, and a job that failed counts in cl_failed when a wait is
 * told, whatever its kind.
 *
 * The appended fields are every OTHER kernel call, timed the same way so that the
 * line can name all of the processor's time in the kernel: the BOs created (count,
 * bytes, nanoseconds in the call), the BOs mapped into the process (dtvdrm_mmap:
 * count, ns), the BOs closed (every DTV_V3D_SEL_FREE_BO call: count, ns), and every
 * remaining kernel call together (count, ns). A call is counted whether it
 * succeeded or failed -- the processor spent the time either way -- except the
 * bytes of a BO created, which only a successful create has.
 *
 * Always counted -- two clock reads a call are nothing beside a call -- with atomic
 * 64-bit counters and no lock held across the kernel call. Makes no kernel call
 * itself. A NULL out is ignored.
 *
 * The structure has grown by appending: this shim is linked into libdtv-air.dylib
 * and the two are always installed together, so both are rebuilt from the same tree.
 */
struct dtvdrm_stats {
	uint64_t cl_calls, cl_failed, cl_ns;
	uint64_t csd_calls, csd_failed, csd_ns;
	uint64_t bo_new_calls, bo_new_bytes, bo_new_ns;
	uint64_t bo_mapped_calls, bo_mapped_ns;
	uint64_t bo_closed_calls, bo_closed_ns;
	uint64_t other_calls, other_ns;
};
void dtvdrm_get_stats(struct dtvdrm_stats *out);

/*
 * The size in bytes of a BO of this connection: created (DRM_IOCTL_V3D_CREATE_BO), the
 * framebuffer (DRM_IOCTL_GEM_OPEN) or an imported surface (drmPrimeFDToHandle(), whose
 * "fd" is an IOSurface ID and cannot be measured with lseek()). Makes no kernel call.
 * Returns 0, or -1 with errno EINVAL (no size_out), EBADF (unknown fd) or ENOENT (a handle
 * the connection does not hold).
 */
int dtvdrm_bo_size(int fd, uint32_t handle, uint64_t *size_out);

/* Map a BO previously prepared with DRM_IOCTL_V3D_MMAP_BO. Returns MAP_FAILED on error. */
void *dtvdrm_mmap(int fd, size_t size, uint64_t offset_token);

/* Unmap a BO previously mapped with dtvdrm_mmap(). Returns 0 or -1 on error. */
int dtvdrm_munmap(int fd, void *addr, size_t size);

/* Table of IOKit calls, swappable in host tests compiled with -DDTVDRM_TEST. */
struct dtvdrm_kernel_ops {
	int32_t (*service_open)(const char *service_class, uint32_t connect_type,
				uint32_t *conn_out);
	int32_t (*service_close)(uint32_t conn);
	int32_t (*call_method)(uint32_t conn, uint32_t selector, const uint64_t *input,
			       uint32_t input_cnt, const void *input_struct,
			       size_t input_struct_cnt, uint64_t *output, uint32_t *output_cnt,
			       void *output_struct, size_t *output_struct_cnt);
	int32_t (*map_memory64)(uint32_t conn, uint32_t memory_type, uint64_t *addr_inout,
				uint64_t *size_inout, uint32_t options);
	int32_t (*unmap_memory64)(uint32_t conn, uint32_t memory_type, uint64_t addr);
};

#ifdef DTVDRM_TEST
/* Install fake kernel ops for host testing (pass NULL to restore defaults). */
void dtvdrm_set_kernel_ops(const struct dtvdrm_kernel_ops *ops);
/* Host tests: set to make the next recording of a new BO handle fail, so an
import that succeeded at the kernel but could not be recorded is seen to give
the handle back with FREE_BO (dtvdrm.c, keep_bo's free_on_failure). */
extern int dtvdrm_test_fail_next_bo_record;
#endif

#ifdef __cplusplus
}
#endif

#endif /* DTVDRM_H */
