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
 * The GPU's totals since the process started, for a caller's per-second line
 * (dtvmetal_stats in the Metal plug-in, rwa_gpu_stats in libdtv-air): how many
 * SUBMIT_CL and SUBMIT_CSD calls reached the kernel, how many of them failed, and
 * the nanoseconds spent inside each kind's kernel call. The kernel driver is
 * synchronous, so that time is the GPU's, waiting included.
 *
 * Always counted -- two clock reads a job are nothing beside a job -- with atomic
 * 64-bit counters and no lock held across the kernel call. Makes no kernel call
 * itself. A NULL out is ignored.
 */
struct dtvdrm_stats {
	uint64_t cl_calls, cl_failed, cl_ns;
	uint64_t csd_calls, csd_failed, csd_ns;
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
#endif

#ifdef __cplusplus
}
#endif

#endif /* DTVDRM_H */
