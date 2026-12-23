/*
 * dtvdrm_host.c: host test harness for tools/gpu/dtvdrm/dtvdrm.c using fake
 * kernel ops (compiled with -DDTVDRM_TEST).
 *
 * Prints one line per check and "N checks, F failed" on the last line.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <mach/error.h>
#include <mach/kern_return.h>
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
#include "v3d_drm.h"
#include "xf86drm.h"

#define FAKE_IORETURN_SUCCESS KERN_SUCCESS
#define FAKE_IORETURN_ERROR (err_system(0x38) | err_sub(0) | 0x2bc)
#define FAKE_IORETURN_NO_MEMORY (err_system(0x38) | err_sub(0) | 0x2bd)
#define FAKE_IORETURN_NO_DEVICE (err_system(0x38) | err_sub(0) | 0x2c0)
#define FAKE_IORETURN_BAD_ARGUMENT (err_system(0x38) | err_sub(0) | 0x2c2)
#define FAKE_IORETURN_IO_ERROR (err_system(0x38) | err_sub(0) | 0x2ca)
#define FAKE_IORETURN_TIMEOUT (err_system(0x38) | err_sub(0) | 0x2d6)
#define FAKE_IORETURN_UNSUPPORTED (err_system(0x38) | err_sub(0) | 0x2c7)
#define FAKE_IORETURN_NOT_FOUND (err_system(0x38) | err_sub(0) | 0x2f0)
#define FAKE_MAP_ANYWHERE 0x00000001u

/* What the fake kernel answers to DTV_V3D_SEL_IMPORT_SURFACE. */
#define FAKE_IMPORT_HANDLE 77u
#define FAKE_IMPORT_OFFSET 0x00800000u
#define FAKE_IMPORT_SIZE (1920ULL * 1088ULL * 4ULL)

/* Mesa's drm_v3d_submit_csd, as the kernel's copy lays it out (iokit/Kernel/arm/dtv_v3d_drm.h,
 * checked by tests/dtv_v3d_host.c with the same numbers): the kernel reads the 88 bytes Mesa
 * hands drmIoctl(). */
_Static_assert(sizeof(struct drm_v3d_submit_csd) == 88, "submit_csd size");
_Static_assert(offsetof(struct drm_v3d_submit_csd, coef) == 28, "submit_csd coef");
_Static_assert(offsetof(struct drm_v3d_submit_csd, bo_handles) == 48, "submit_csd bo_handles");
_Static_assert(offsetof(struct drm_v3d_submit_csd, bo_handle_count) == 56, "submit_csd count");
_Static_assert(offsetof(struct drm_v3d_submit_csd, perfmon_id) == 68, "submit_csd perfmon_id");
_Static_assert(offsetof(struct drm_v3d_submit_csd, extensions) == 72, "submit_csd extensions");
_Static_assert(offsetof(struct drm_v3d_submit_csd, flags) == 80, "submit_csd flags");
_Static_assert(offsetof(struct drm_v3d_submit_csd, pad) == 84, "submit_csd pad");

static int g_checks = 0;
static int g_failed = 0;

static void check(bool cond, const char *desc)
{
	g_checks++;
	if (cond) {
		printf("PASS: %s\n", desc);
	} else {
		g_failed++;
		printf("FAIL: %s\n", desc);
	}
}

struct fake_kernel_state {
	uint32_t next_conn;
	int open_calls;
	int close_calls;
	int method_calls;
	int map_calls;
	int unmap_calls;

	char last_service_class[64];
	uint32_t last_connect_type;
	uint32_t last_closed_conn;

	uint32_t last_conn;
	uint32_t last_selector;
	uint64_t last_scalars[4];
	uint32_t last_scalar_cnt;
	uint8_t last_in_struct[256];
	size_t last_in_struct_cnt;
	bool last_had_out_struct;
	size_t last_out_struct_cap;

	uint32_t last_map_conn;
	uint32_t last_map_mem_type;
	uint64_t last_map_size;
	uint32_t last_map_options;

	uint32_t last_unmap_conn;
	uint32_t last_unmap_mem_type;
	uint64_t last_unmap_addr;

	int32_t next_open_kr;
	int next_open_refusals;
	int32_t next_method_kr;
	int32_t next_map_kr;
	int32_t next_unmap_kr;
	uint64_t fake_map_base;
};

static struct fake_kernel_state g_fake;

static int32_t fake_service_open(const char *service_class, uint32_t connect_type,
				 uint32_t *conn_out)
{
	g_fake.open_calls++;
	snprintf(g_fake.last_service_class, sizeof(g_fake.last_service_class), "%s",
		 service_class ? service_class : "");
	g_fake.last_connect_type = connect_type;
	if (g_fake.next_open_kr != FAKE_IORETURN_SUCCESS) {
		int32_t kr = g_fake.next_open_kr;

		/* one door refused, or as many as asked */
		if (g_fake.next_open_refusals > 1) {
			g_fake.next_open_refusals--;
		} else {
			g_fake.next_open_kr = FAKE_IORETURN_SUCCESS;
			g_fake.next_open_refusals = 0;
		}
		return kr;
	}
	*conn_out = ++g_fake.next_conn;
	return FAKE_IORETURN_SUCCESS;
}

static int32_t fake_service_close(uint32_t conn)
{
	g_fake.close_calls++;
	g_fake.last_closed_conn = conn;
	return FAKE_IORETURN_SUCCESS;
}

static int32_t fake_call_method(uint32_t conn, uint32_t selector, const uint64_t *input,
				uint32_t input_cnt, const void *input_struct,
				size_t input_struct_cnt, uint64_t *output, uint32_t *output_cnt,
				void *output_struct, size_t *output_struct_cnt)
{
	(void)output;
	(void)output_cnt;
	g_fake.method_calls++;
	g_fake.last_conn = conn;
	g_fake.last_selector = selector;
	g_fake.last_scalar_cnt = input_cnt;
	memset(g_fake.last_scalars, 0, sizeof(g_fake.last_scalars));
	if (input && input_cnt > 0) {
		uint32_t n = input_cnt < 4u ? input_cnt : 4u;
		memcpy(g_fake.last_scalars, input, n * sizeof(uint64_t));
	}
	memset(g_fake.last_in_struct, 0, sizeof(g_fake.last_in_struct));
	g_fake.last_in_struct_cnt = input_struct_cnt;
	if (input_struct && input_struct_cnt > 0 &&
	    input_struct_cnt <= sizeof(g_fake.last_in_struct)) {
		memcpy(g_fake.last_in_struct, input_struct, input_struct_cnt);
	}
	g_fake.last_had_out_struct = (output_struct != NULL);
	g_fake.last_out_struct_cap = output_struct_cnt ? *output_struct_cnt : 0;

	if (g_fake.next_method_kr != FAKE_IORETURN_SUCCESS) {
		int32_t kr = g_fake.next_method_kr;
		g_fake.next_method_kr = FAKE_IORETURN_SUCCESS;
		return kr;
	}

	switch (selector) {
	case DTV_V3D_SEL_VERSION: {
		uint32_t v = DTV_V3D_ABI_VERSION;
		memcpy(output_struct, &v, sizeof(v));
		*output_struct_cnt = sizeof(v);
		break;
	}
	case DTV_V3D_SEL_GET_PARAM: {
		struct drm_v3d_get_param p;
		memcpy(&p, input_struct, sizeof(p));
		p.value = 0x71000000ULL | p.param;
		memcpy(output_struct, &p, sizeof(p));
		*output_struct_cnt = sizeof(p);
		break;
	}
	case DTV_V3D_SEL_CREATE_BO: {
		struct drm_v3d_create_bo b;
		memcpy(&b, input_struct, sizeof(b));
		b.handle = 42u;
		b.offset = 0x00100000u;
		memcpy(output_struct, &b, sizeof(b));
		*output_struct_cnt = sizeof(b);
		break;
	}
	case DTV_V3D_SEL_GET_BO_OFFSET: {
		struct drm_v3d_get_bo_offset g;
		memcpy(&g, input_struct, sizeof(g));
		g.offset = 0x00200000u + (g.handle << 12);
		memcpy(output_struct, &g, sizeof(g));
		*output_struct_cnt = sizeof(g);
		break;
	}
	case DTV_V3D_SEL_SUBMIT_CL:
		break;
	case DTV_V3D_SEL_SUBMIT_CSD:
		if (input_struct_cnt != sizeof(struct drm_v3d_submit_csd) || output_struct)
			return FAKE_IORETURN_BAD_ARGUMENT;
		break;
	case DTV_V3D_SEL_WAIT_BO: {
		struct drm_v3d_wait_bo w;
		memcpy(&w, input_struct, sizeof(w));
		w.timeout_ns = 0;
		memcpy(output_struct, &w, sizeof(w));
		*output_struct_cnt = sizeof(w);
		break;
	}
	case DTV_V3D_SEL_FREE_BO:
	case DTV_V3D_SEL_SURFACE_SEED:
		break;
	case DTV_V3D_SEL_OPEN_FB: {
		struct dtv_v3d_fb fb = {
		    .handle = 99u,
		    .offset = 0x00400000u,
		    .width = 1920u,
		    .height = 1080u,
		    .stride = 1920u * 4u,
		    .format = DTV_V3D_FORMAT_BGRA8888,
		    .size = 1920ULL * 1080ULL * 4ULL,
		};
		memcpy(output_struct, &fb, sizeof(fb));
		*output_struct_cnt = sizeof(fb);
		break;
	}
	case DTV_V3D_SEL_IMPORT_SURFACE: {
		struct dtv_v3d_import_surface imp;
		if (input_struct_cnt != sizeof(imp) || !output_struct || !output_struct_cnt ||
		    *output_struct_cnt < sizeof(imp))
			return FAKE_IORETURN_BAD_ARGUMENT;
		memcpy(&imp, input_struct, sizeof(imp));
		imp.handle = FAKE_IMPORT_HANDLE;
		imp.offset = FAKE_IMPORT_OFFSET;
		imp.size = FAKE_IMPORT_SIZE;
		memcpy(output_struct, &imp, sizeof(imp));
		*output_struct_cnt = sizeof(imp);
		break;
	}
	default:
		return FAKE_IORETURN_BAD_ARGUMENT;
	}

	return FAKE_IORETURN_SUCCESS;
}

static int32_t fake_map_memory64(uint32_t conn, uint32_t memory_type, uint64_t *addr_inout,
				 uint64_t *size_inout, uint32_t options)
{
	g_fake.map_calls++;
	g_fake.last_map_conn = conn;
	g_fake.last_map_mem_type = memory_type;
	g_fake.last_map_size = *size_inout;
	g_fake.last_map_options = options;

	if (g_fake.next_map_kr != FAKE_IORETURN_SUCCESS) {
		int32_t kr = g_fake.next_map_kr;
		g_fake.next_map_kr = FAKE_IORETURN_SUCCESS;
		return kr;
	}

	*addr_inout = g_fake.fake_map_base + ((uint64_t)memory_type << 16);
	return FAKE_IORETURN_SUCCESS;
}

static int32_t fake_unmap_memory64(uint32_t conn, uint32_t memory_type, uint64_t addr)
{
	g_fake.unmap_calls++;
	g_fake.last_unmap_conn = conn;
	g_fake.last_unmap_mem_type = memory_type;
	g_fake.last_unmap_addr = addr;

	if (g_fake.next_unmap_kr != FAKE_IORETURN_SUCCESS) {
		int32_t kr = g_fake.next_unmap_kr;
		g_fake.next_unmap_kr = FAKE_IORETURN_SUCCESS;
		return kr;
	}
	return FAKE_IORETURN_SUCCESS;
}

static const struct dtvdrm_kernel_ops g_fake_ops = {
    .service_open = fake_service_open,
    .service_close = fake_service_close,
    .call_method = fake_call_method,
    .map_memory64 = fake_map_memory64,
    .unmap_memory64 = fake_unmap_memory64,
};

int main(void)
{
	memset(&g_fake, 0, sizeof(g_fake));
	g_fake.fake_map_base = 0x100000000ULL;
	dtvdrm_set_kernel_ops(&g_fake_ops);

	/* 1. Open and ABI version. */
	int fd = dtvdrm_open();
	check(fd >= 0, "dtvdrm_open returns non-negative fd");
	check(g_fake.open_calls == 1, "dtvdrm_open calls service_open once");
	check(g_fake.last_selector == DTV_V3D_SEL_WAIT_SEQ && g_fake.last_scalar_cnt == 2u &&
		  g_fake.last_scalars[0] == 0u && g_fake.last_scalars[1] == 0u,
	      "dtvdrm_open probes the job queue with WAIT_SEQ(0, 0)");
	check(strcmp(g_fake.last_service_class, DTV_V3D_ACCELERATOR_CLASS) == 0,
	      "dtvdrm_open tries the accelerator's door first");
	check(g_fake.last_connect_type == DTV_V3D_ACCELERATOR_TYPE,
	      "dtvdrm_open uses DTV_V3D_ACCELERATOR_TYPE there");

	uint32_t abi_ver = 0;
	check(dtvdrm_get_version(fd, &abi_ver) == 0, "dtvdrm_get_version succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_VERSION,
	      "dtvdrm_get_version calls DTV_V3D_SEL_VERSION");
	check(abi_ver == DTV_V3D_ABI_VERSION && abi_ver == 2u,
	      "dtvdrm_get_version returns ABI version 2");

	/* The driver's own move of a surface's seed. */
	check(dtvdrm_surface_seed(fd, 77u, 0xfffffff0u) == 0, "dtvdrm_surface_seed succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_SURFACE_SEED && g_fake.last_scalar_cnt == 2u &&
		  g_fake.last_scalars[0] == 77u && g_fake.last_scalars[1] == 0xfffffff0u &&
		  g_fake.last_in_struct_cnt == 0,
	      "dtvdrm_surface_seed gives the surface and the seed to DTV_V3D_SEL_SURFACE_SEED");
	g_fake.next_method_kr = FAKE_IORETURN_UNSUPPORTED;
	errno = 0;
	check(dtvdrm_surface_seed(fd, 77u, 1u) == -1 && errno == EIO,
	      "dtvdrm_surface_seed says that the kernel does not want to know");
	g_fake.next_method_kr = FAKE_IORETURN_NOT_FOUND;
	check(dtvdrm_surface_seed(fd, 78u, 1u) == -1 && errno == ENOENT,
	      "and another way that the surface is not imported");
	check(dtvdrm_surface_seed(-1, 77u, 1u) == -1 && errno == EBADF,
	      "dtvdrm_surface_seed refuses a descriptor that is no connection");

	/* 2. DRM_IOCTL_V3D_GET_PARAM. */
	struct drm_v3d_get_param gp = {
	    .param = DRM_V3D_PARAM_V3D_CORE0_IDENT0,
	    .pad = 0x12345678u,
	    .value = 0xdeadbeefULL,
	};
	struct drm_v3d_get_param gp_orig = gp;
	check(drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) == 0, "GET_PARAM succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_GET_PARAM,
	      "GET_PARAM maps to DTV_V3D_SEL_GET_PARAM");
	check(g_fake.last_in_struct_cnt == sizeof(gp) &&
		  memcmp(g_fake.last_in_struct, &gp_orig, sizeof(gp)) == 0,
	      "GET_PARAM passes input struct byte-for-byte unchanged");
	check(gp.value == (0x71000000ULL | DRM_V3D_PARAM_V3D_CORE0_IDENT0),
	      "GET_PARAM copies kernel output struct back");

	/* 3. DRM_IOCTL_V3D_CREATE_BO. */
	struct drm_v3d_create_bo cbo = {
	    .size = 65536u,
	    .flags = 0u,
	    .handle = 0u,
	    .offset = 0u,
	};
	struct drm_v3d_create_bo cbo_orig = cbo;
	check(drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &cbo) == 0, "CREATE_BO succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_CREATE_BO,
	      "CREATE_BO maps to DTV_V3D_SEL_CREATE_BO");
	check(g_fake.last_in_struct_cnt == sizeof(cbo) &&
		  memcmp(g_fake.last_in_struct, &cbo_orig, sizeof(cbo)) == 0,
	      "CREATE_BO passes input struct unchanged");
	check(cbo.handle == 42u && cbo.offset == 0x00100000u,
	      "CREATE_BO copies handle and offset back");
	uint64_t created_size = 0;
	check(dtvdrm_bo_size(fd, 42u, &created_size) == 0 && created_size == 65536u,
	      "dtvdrm_bo_size returns the size of a created BO");

	/* 4. DRM_IOCTL_V3D_GET_BO_OFFSET. */
	struct drm_v3d_get_bo_offset gbo = {
	    .handle = 42u,
	    .offset = 0u,
	};
	struct drm_v3d_get_bo_offset gbo_orig = gbo;
	check(drmIoctl(fd, DRM_IOCTL_V3D_GET_BO_OFFSET, &gbo) == 0, "GET_BO_OFFSET succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_GET_BO_OFFSET,
	      "GET_BO_OFFSET maps to DTV_V3D_SEL_GET_BO_OFFSET");
	check(g_fake.last_in_struct_cnt == sizeof(gbo) &&
		  memcmp(g_fake.last_in_struct, &gbo_orig, sizeof(gbo)) == 0,
	      "GET_BO_OFFSET passes input struct unchanged");
	check(gbo.offset == (0x00200000u + (42u << 12)), "GET_BO_OFFSET copies offset back");

	/* 5. DRM_IOCTL_V3D_SUBMIT_CL. */
	struct drm_v3d_submit_cl scl;
	memset(&scl, 0, sizeof(scl));
	scl.bcl_start = 0x1000u;
	scl.bcl_end = 0x1080u;
	scl.rcl_start = 0x2000u;
	scl.rcl_end = 0x2100u;
	scl.qma = 0x3000u;
	scl.qms = 0x10000u;
	scl.qts = 0x4000u;
	scl.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;
	struct drm_v3d_submit_cl scl_orig = scl;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &scl) == 0, "SUBMIT_CL succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_SUBMIT_CL,
	      "SUBMIT_CL maps to DTV_V3D_SEL_SUBMIT_CL");
	check(g_fake.last_in_struct_cnt == sizeof(scl) &&
		  memcmp(g_fake.last_in_struct, &scl_orig, sizeof(scl)) == 0,
	      "SUBMIT_CL passes input struct unchanged");
	check(!g_fake.last_had_out_struct, "SUBMIT_CL uses input-only structure method per ABI");

	/* 5b. DRM_IOCTL_V3D_SUBMIT_CSD (a compute dispatch, as Mesa's v3d_launch_grid fills it). */
	uint32_t csd_bos[3] = {42u, 43u, 44u};
	struct drm_v3d_submit_csd scsd;
	memset(&scsd, 0, sizeof(scsd));
	scsd.cfg[0] = 8u << 16;
	scsd.cfg[1] = 1u << 16;
	scsd.cfg[2] = 1u << 16;
	scsd.cfg[3] = (4u << 8) | (15u << 12) | 64u;
	scsd.cfg[4] = 32u;
	scsd.cfg[5] = 0x00400001u;
	scsd.cfg[6] = 0x00410000u;
	scsd.bo_handles = (uint64_t)(uintptr_t)csd_bos;
	scsd.bo_handle_count = 3u;
	scsd.in_sync = 1u;
	scsd.out_sync = 1u;
	struct drm_v3d_submit_csd scsd_orig = scsd;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CSD, &scsd) == 0, "SUBMIT_CSD succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_SUBMIT_CSD && DTV_V3D_SEL_SUBMIT_CSD == 9,
	      "SUBMIT_CSD maps to DTV_V3D_SEL_SUBMIT_CSD (9)");
	check(g_fake.last_in_struct_cnt == sizeof(scsd) && sizeof(scsd) == 88u &&
		  memcmp(g_fake.last_in_struct, &scsd_orig, sizeof(scsd)) == 0,
	      "SUBMIT_CSD passes Mesa's 88-byte structure unchanged (cfg, BO list pointer)");
	check(!g_fake.last_had_out_struct, "SUBMIT_CSD uses input-only structure method per ABI");
	g_fake.next_method_kr = FAKE_IORETURN_TIMEOUT;
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CSD, &scsd) == -1 && errno == ETIMEDOUT,
	      "SUBMIT_CSD: kIOReturnTimeout maps to -1 / ETIMEDOUT");
	g_fake.next_method_kr = FAKE_IORETURN_UNSUPPORTED;
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CSD, &scsd) == -1 && errno == EIO,
	      "SUBMIT_CSD to a kernel without the CSD: kIOReturnUnsupported maps to -1 / EIO");

	/* 6. DRM_IOCTL_V3D_WAIT_BO. */
	struct drm_v3d_wait_bo wbo = {
	    .handle = 42u,
	    .pad = 0u,
	    .timeout_ns = 1000000000ULL,
	};
	int calls_before_wait = g_fake.method_calls;
	check(drmIoctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wbo) == 0, "WAIT_BO succeeds");
	check(g_fake.method_calls == calls_before_wait,
	      "WAIT_BO makes no kernel call when the kernel has no job queue");

	/* 7. DRM_IOCTL_V3D_MMAP_BO + dtvdrm_mmap + dtvdrm_munmap. */
	int calls_before_mmap_bo = g_fake.method_calls;
	struct drm_v3d_mmap_bo mbo = {
	    .handle = 42u,
	    .flags = 0u,
	    .offset = 0u,
	};
	check(drmIoctl(fd, DRM_IOCTL_V3D_MMAP_BO, &mbo) == 0, "MMAP_BO succeeds");
	check(g_fake.method_calls == calls_before_mmap_bo, "MMAP_BO makes no kernel call");
	check(mbo.offset == ((uint64_t)42u << 12), "MMAP_BO returns handle << 12 offset token");

	void *mapped = dtvdrm_mmap(fd, 65536u, mbo.offset);
	check(mapped != MAP_FAILED, "dtvdrm_mmap succeeds for registered token");
	check(g_fake.map_calls == 1, "dtvdrm_mmap invokes IOConnectMapMemory64 once");
	check(g_fake.last_map_mem_type == 42u,
	      "dtvdrm_mmap passes BO handle as memoryType to IOConnectMapMemory64");
	check(g_fake.last_map_size == 65536u, "dtvdrm_mmap passes requested size");
	check(g_fake.last_map_options == FAKE_MAP_ANYWHERE,
	      "dtvdrm_mmap passes kIOMapAnywhere option");
	check((uint64_t)(uintptr_t)mapped == (g_fake.fake_map_base + ((uint64_t)42u << 16)),
	      "dtvdrm_mmap returns mapped address from kernel");

	errno = 0;
	void *bad_map = dtvdrm_mmap(fd, 4096u, ((uint64_t)777u << 12));
	check(bad_map == MAP_FAILED && errno == EINVAL,
	      "dtvdrm_mmap rejects unknown offset token with EINVAL");
	check(g_fake.map_calls == 1, "dtvdrm_mmap unknown token makes no kernel call");

	check(dtvdrm_munmap(fd, mapped, 65536u) == 0, "dtvdrm_munmap succeeds");
	check(g_fake.unmap_calls == 1, "dtvdrm_munmap calls IOConnectUnmapMemory64 once");
	check(g_fake.last_unmap_mem_type == 42u &&
		  g_fake.last_unmap_addr == (uint64_t)(uintptr_t)mapped,
	      "dtvdrm_munmap passes BO handle and address");

	errno = 0;
	check(dtvdrm_munmap(fd, mapped, 65536u) == -1 && errno == EINVAL,
	      "dtvdrm_munmap rejects already-unmapped address with EINVAL");

	/* 8. DRM_IOCTL_GEM_OPEN and dtvdrm_open_fb. */
	struct drm_gem_open gopen = {
	    .name = DTVDRM_FB_NAME,
	    .handle = 0u,
	    .size = 0u,
	};
	check(drmIoctl(fd, DRM_IOCTL_GEM_OPEN, &gopen) == 0,
	      "GEM_OPEN with DTVDRM_FB_NAME succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_OPEN_FB,
	      "GEM_OPEN name 1 maps to DTV_V3D_SEL_OPEN_FB");
	check(gopen.handle == 99u && gopen.size == 1920ULL * 1080ULL * 4ULL,
	      "GEM_OPEN returns framebuffer handle and size");
	uint64_t fb_size = 0;
	check(dtvdrm_bo_size(fd, 99u, &fb_size) == 0 && fb_size == 1920ULL * 1080ULL * 4ULL,
	      "dtvdrm_bo_size returns the size of the framebuffer BO");

	int calls_before_bad_open = g_fake.method_calls;
	struct drm_gem_open gopen_bad = {
	    .name = 2u,
	    .handle = 0u,
	    .size = 0u,
	};
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_GEM_OPEN, &gopen_bad) == -1 && errno == ENOENT,
	      "GEM_OPEN with name != 1 fails with ENOENT");
	check(g_fake.method_calls == calls_before_bad_open,
	      "GEM_OPEN with unknown name makes no kernel call");

	struct dtv_v3d_fb fb;
	memset(&fb, 0, sizeof(fb));
	check(dtvdrm_open_fb(fd, &fb) == 0, "dtvdrm_open_fb succeeds");
	check(fb.width == 1920u && fb.height == 1080u && fb.stride == 1920u * 4u &&
		  fb.format == DTV_V3D_FORMAT_BGRA8888,
	      "dtvdrm_open_fb returns geometry and BGRA format");

	/* 9. DRM_IOCTL_GEM_CLOSE frees by scalar and invalidates mmap token. */
	struct drm_gem_close gclose = {
	    .handle = 42u,
	    .pad = 0u,
	};
	check(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose) == 0, "GEM_CLOSE succeeds");
	check(g_fake.last_selector == DTV_V3D_SEL_FREE_BO, "GEM_CLOSE maps to DTV_V3D_SEL_FREE_BO");
	check(g_fake.last_scalar_cnt == 1u && g_fake.last_scalars[0] == 42ULL &&
		  g_fake.last_in_struct_cnt == 0u,
	      "GEM_CLOSE passes handle as a single 64-bit scalar");

	errno = 0;
	check(dtvdrm_mmap(fd, 65536u, mbo.offset) == MAP_FAILED && errno == EINVAL,
	      "GEM_CLOSE invalidates remembered mmap token");
	uint64_t closed_size = 0;
	errno = 0;
	check(dtvdrm_bo_size(fd, 42u, &closed_size) == -1 && errno == ENOENT,
	      "GEM_CLOSE forgets the size of the BO (ENOENT)");

	/* 10. Duplicated fd resolution (as used by v3d_drm_screen_create). */
	int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	check(dup_fd >= 0 && dup_fd != fd, "F_DUPFD_CLOEXEC produces a distinct fd");
	struct drm_v3d_get_param gp_dup = {.param = DRM_V3D_PARAM_V3D_HUB_IDENT3};
	check(drmIoctl(dup_fd, DRM_IOCTL_V3D_GET_PARAM, &gp_dup) == 0 &&
		  g_fake.last_conn == g_fake.next_conn,
	      "drmIoctl on duplicated fd routes to the same IOKit connection");
	close(dup_fd);

	/* 11. Sync objects and PRIME stubs. */
	uint32_t s1 = 0, s2 = 0;
	check(drmSyncobjCreate(fd, 0, &s1) == 0 && s1 != 0,
	      "drmSyncobjCreate returns fresh non-zero handle");
	check(drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &s2) == 0 && s2 != 0 && s2 != s1,
	      "drmSyncobjCreate returns distinct handles");
	uint32_t first_sig = 99u;
	check(drmSyncobjWait(fd, &s1, 1, 0, 0, &first_sig) == 0 && first_sig == 0,
	      "drmSyncobjWait returns 0 immediately with first_signaled=0");
	check(drmSyncobjReset(fd, &s1, 1) == 0, "drmSyncobjReset succeeds");
	check(drmSyncobjSignal(fd, &s1, 1) == 0, "drmSyncobjSignal succeeds");
	check(drmSyncobjDestroy(fd, s1) == 0 && drmSyncobjDestroy(fd, s2) == 0,
	      "drmSyncobjDestroy succeeds");

	int out_fd = -1;
	uint32_t out_h = 0;
	errno = 0;
	check(drmSyncobjExportSyncFile(fd, 1, &out_fd) == -1 && errno == ENOTSUP,
	      "drmSyncobjExportSyncFile returns -1 / ENOTSUP");
	errno = 0;
	check(drmSyncobjImportSyncFile(fd, 1, 0) == -1 && errno == ENOTSUP,
	      "drmSyncobjImportSyncFile returns -1 / ENOTSUP");
	errno = 0;
	check(drmPrimeHandleToFD(fd, 1, 0, &out_fd) == -1 && errno == ENOTSUP,
	      "drmPrimeHandleToFD returns -1 / ENOTSUP");

	/* 12. drmPrimeFDToHandle imports an IOSurface by its ID (DTV_V3D_SEL_IMPORT_SURFACE). */
	const uint32_t surface_id = 1234u;
	out_h = 0;
	check(drmPrimeFDToHandle(fd, (int)surface_id, &out_h) == 0,
	      "drmPrimeFDToHandle succeeds against a kernel with the import selector");
	check(g_fake.last_selector == DTV_V3D_SEL_IMPORT_SURFACE,
	      "drmPrimeFDToHandle calls DTV_V3D_SEL_IMPORT_SURFACE");
	struct dtv_v3d_import_surface sent;
	memcpy(&sent, g_fake.last_in_struct, sizeof(sent));
	check(g_fake.last_in_struct_cnt == sizeof(struct dtv_v3d_import_surface) &&
		  sent.surface_id == surface_id && sent.pad == 0u && sent.handle == 0u &&
		  sent.offset == 0u && sent.size == 0u,
	      "drmPrimeFDToHandle sends the surface ID, everything else zero");
	check(g_fake.last_had_out_struct &&
		  g_fake.last_out_struct_cap == sizeof(struct dtv_v3d_import_surface),
	      "drmPrimeFDToHandle reads back the whole import structure");
	check(out_h == FAKE_IMPORT_HANDLE, "drmPrimeFDToHandle returns the kernel's handle");

	int calls_before_size = g_fake.method_calls;
	uint64_t imported_size = 0;
	check(dtvdrm_bo_size(fd, FAKE_IMPORT_HANDLE, &imported_size) == 0 &&
		  imported_size == FAKE_IMPORT_SIZE,
	      "dtvdrm_bo_size returns the size of the imported surface");
	check(g_fake.method_calls == calls_before_size, "dtvdrm_bo_size makes no kernel call");

	uint32_t again_h = 0;
	check(drmPrimeFDToHandle(fd, (int)surface_id, &again_h) == 0 &&
		  again_h == FAKE_IMPORT_HANDLE,
	      "a second import of the same surface returns the same handle");
	check(dtvdrm_bo_size(fd, FAKE_IMPORT_HANDLE, &imported_size) == 0 &&
		  imported_size == FAKE_IMPORT_SIZE,
	      "the size survives a second import of the same surface");

	struct drm_v3d_mmap_bo imbo = {.handle = FAKE_IMPORT_HANDLE, .flags = 0u, .offset = 0u};
	check(drmIoctl(fd, DRM_IOCTL_V3D_MMAP_BO, &imbo) == 0,
	      "MMAP_BO of the imported BO succeeds");
	void *imapped = dtvdrm_mmap(fd, (size_t)FAKE_IMPORT_SIZE, imbo.offset);
	check(imapped != MAP_FAILED && g_fake.last_map_mem_type == FAKE_IMPORT_HANDLE &&
		  g_fake.last_map_size == FAKE_IMPORT_SIZE,
	      "dtvdrm_mmap maps the imported BO by its handle and size");
	check(dtvdrm_munmap(fd, imapped, (size_t)FAKE_IMPORT_SIZE) == 0 &&
		  g_fake.last_unmap_mem_type == FAKE_IMPORT_HANDLE,
	      "dtvdrm_munmap unmaps the imported BO");

	struct drm_gem_close iclose = {.handle = FAKE_IMPORT_HANDLE, .pad = 0u};
	check(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &iclose) == 0 &&
		  g_fake.last_selector == DTV_V3D_SEL_FREE_BO &&
		  g_fake.last_scalars[0] == FAKE_IMPORT_HANDLE,
	      "GEM_CLOSE frees the imported BO with DTV_V3D_SEL_FREE_BO");
	errno = 0;
	check(dtvdrm_bo_size(fd, FAKE_IMPORT_HANDLE, &imported_size) == -1 && errno == ENOENT,
	      "GEM_CLOSE forgets the imported BO (ENOENT)");

	errno = 0;
	check(dtvdrm_bo_size(fd, 555u, &imported_size) == -1 && errno == ENOENT,
	      "dtvdrm_bo_size of a handle never imported fails with ENOENT");
	errno = 0;
	check(dtvdrm_bo_size(fd, 99u, NULL) == -1 && errno == EINVAL,
	      "dtvdrm_bo_size without an output fails with EINVAL");
	errno = 0;
	check(dtvdrm_bo_size(-1, 99u, &imported_size) == -1 && errno == EBADF,
	      "dtvdrm_bo_size on an unknown fd fails with EBADF");

	/* A kernel of ABI version 1 has no selector 8: the import fails, Mesa copies instead. */
	check(dtvdrm_surface_import_unsupported() == 0,
	      "after a successful import, dtvdrm_surface_import_unsupported() is 0");
	g_fake.next_method_kr = FAKE_IORETURN_UNSUPPORTED;
	out_h = 0;
	errno = 0;
	check(drmPrimeFDToHandle(fd, (int)surface_id, &out_h) == -1 && errno == EIO && out_h == 0,
	      "an old kernel's kIOReturnUnsupported gives -1 / EIO");
	check(dtvdrm_surface_import_unsupported() == 1,
	      "... and dtvdrm_surface_import_unsupported() says the kernel imports no surface");
	errno = 0;
	check(dtvdrm_bo_size(fd, FAKE_IMPORT_HANDLE, &imported_size) == -1 && errno == ENOENT,
	      "a failed import records no BO");
	g_fake.next_method_kr = FAKE_IORETURN_NOT_FOUND;
	errno = 0;
	check(drmPrimeFDToHandle(fd, 4095, &out_h) == -1 && errno == EIO,
	      "an unknown surface (kIOReturnNotFound) gives -1 / EIO");
	check(dtvdrm_surface_import_unsupported() == 0,
	      "... and is not read as a kernel that imports no surface");
	g_fake.next_method_kr = FAKE_IORETURN_BAD_ARGUMENT;
	errno = 0;
	check(drmPrimeFDToHandle(fd, (int)surface_id, &out_h) == -1 && errno == EINVAL,
	      "kIOReturnBadArgument from the import gives -1 / EINVAL");
	g_fake.next_method_kr = FAKE_IORETURN_NO_MEMORY;
	errno = 0;
	check(drmPrimeFDToHandle(fd, (int)surface_id, &out_h) == -1 && errno == ENOMEM,
	      "kIOReturnNoMemory from the import gives -1 / ENOMEM");

	/* An import the kernel answered but that could not be recorded (no memory for
	 * the BO table) must give the handle back with FREE_BO, so that no handle is
	 * left behind that the library does not know (dtvdrm.c, keep_bo). */
	dtvdrm_test_fail_next_bo_record = 1;
	{
		int calls_before_halfway = g_fake.method_calls;
		uint32_t half_h = 0;
		errno = 0;
		check(drmPrimeFDToHandle(fd, 777, &half_h) == -1 && errno == ENOMEM && half_h == 0,
		      "an import that cannot be recorded gives -1 / ENOMEM");
		check(g_fake.method_calls == calls_before_halfway + 2 &&
			  g_fake.last_selector == DTV_V3D_SEL_FREE_BO &&
			  g_fake.last_scalars[0] == FAKE_IMPORT_HANDLE,
		      "the half-way import gives the handle back with FREE_BO");
		errno = 0;
		check(dtvdrm_bo_size(fd, FAKE_IMPORT_HANDLE, &imported_size) == -1 && errno == ENOENT,
		      "the half-way import records no BO");
		check(dtvdrm_surface_import_unsupported() == 0,
		      "a half-way import is not read as a kernel that imports no surface");
	}
	dtvdrm_test_fail_next_bo_record = 0;

	int calls_before_bad_prime = g_fake.method_calls;
	errno = 0;
	check(drmPrimeFDToHandle(fd, -1, &out_h) == -1 && errno == EINVAL,
	      "drmPrimeFDToHandle rejects a negative ID with EINVAL");
	errno = 0;
	check(drmPrimeFDToHandle(fd, (int)surface_id, NULL) == -1 && errno == EINVAL,
	      "drmPrimeFDToHandle rejects a NULL handle with EINVAL");
	check(g_fake.method_calls == calls_before_bad_prime,
	      "a rejected drmPrimeFDToHandle makes no kernel call");
	errno = 0;
	check(drmPrimeFDToHandle(-1, (int)surface_id, &out_h) == -1 && errno == EBADF,
	      "drmPrimeFDToHandle on an unknown fd fails with EBADF");

	/* 13. Version identification. */
	drmVersionPtr ver = drmGetVersion(fd);
	check(ver != NULL && ver->name != NULL && strcmp(ver->name, "v3d") == 0,
	      "drmGetVersion identifies driver as v3d");
	drmFreeVersion(ver);

	/* 14. Unsupported ioctl request fails with ENOTSUP (and logs once). */
	int calls_before_unsup = g_fake.method_calls;
	struct drm_v3d_submit_tfu tfu;
	memset(&tfu, 0, sizeof(tfu));
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_TFU, &tfu) == -1 && errno == ENOTSUP,
	      "unsupported ioctl returns -1 / ENOTSUP (first call)");
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_TFU, &tfu) == -1 && errno == ENOTSUP,
	      "unsupported ioctl returns -1 / ENOTSUP (second call)");
	check(g_fake.method_calls == calls_before_unsup, "unsupported ioctl makes no kernel call");

	/* 15. Kernel IOReturn error mapping. */
	g_fake.next_method_kr = FAKE_IORETURN_TIMEOUT;
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &scl) == -1 && errno == ETIMEDOUT,
	      "kIOReturnTimeout maps to -1 / ETIMEDOUT");

	g_fake.next_method_kr = FAKE_IORETURN_NO_MEMORY;
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &cbo) == -1 && errno == ENOMEM,
	      "kIOReturnNoMemory maps to -1 / ENOMEM");

	g_fake.next_method_kr = FAKE_IORETURN_BAD_ARGUMENT;
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) == -1 && errno == EINVAL,
	      "kIOReturnBadArgument maps to -1 / EINVAL");

	g_fake.next_method_kr = FAKE_IORETURN_IO_ERROR;
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) == -1 && errno == EIO,
	      "other IOReturn maps to -1 / EIO");

	/* An older kernel has no such door on the accelerator: the GPU's own service is next. */
	int calls_before = (int)g_fake.open_calls;
	g_fake.next_open_kr = FAKE_IORETURN_NO_DEVICE;
	int fd_old_door = dtvdrm_open();
	check(fd_old_door >= 0, "dtvdrm_open falls back to the GPU's service");
	check((int)g_fake.open_calls == calls_before + 2 &&
		  strcmp(g_fake.last_service_class, DTV_V3D_SERVICE_CLASS) == 0 &&
		  g_fake.last_connect_type == DTV_V3D_CONNECT_TYPE,
	      "... of class DtvV3D, with DTV_V3D_CONNECT_TYPE");
	check(close(fd_old_door) == 0, "the connection by the older door closes");

	g_fake.next_open_kr = FAKE_IORETURN_NO_DEVICE;
	g_fake.next_open_refusals = 2;
	errno = 0;
	check(dtvdrm_open() == -1 && errno == EIO,
	      "dtvdrm_open maps service_open failure at both doors to -1 / EIO");

	/* 16. Submission statistics (dtvdrm_get_stats): every SUBMIT_CL and SUBMIT_CSD
	 * above, succeeding and failing, counted with the nanoseconds inside the
	 * kernel call. */
	{
		struct dtvdrm_stats st;
		int calls_before_stats = g_fake.method_calls;

		memset(&st, 0, sizeof(st));
		dtvdrm_get_stats(&st);
		check(g_fake.method_calls == calls_before_stats,
		      "dtvdrm_get_stats makes no kernel call");
		/* so far: one SUBMIT_CL that succeeded (5) and one that failed with
		 * kIOReturnTimeout (15); one SUBMIT_CSD that succeeded and two that
		 * failed (5b) */
		check(st.cl_calls == 2 && st.cl_failed == 1,
		      "dtvdrm_get_stats counts the SUBMIT_CL calls and the failed one");
		check(st.csd_calls == 3 && st.csd_failed == 2,
		      "dtvdrm_get_stats counts the SUBMIT_CSD calls and the two failed");
		check(st.cl_ns > 0 && st.csd_ns > 0,
		      "dtvdrm_get_stats counts nanoseconds inside the kernel calls");

		/* three more submissions that succeed move only what they should */
		{
			struct dtvdrm_stats before = st;
			int ok = 1;

			for (int i = 0; i < 3; i++) {
				ok &= drmIoctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &scl) == 0;
			}
			check(ok, "three more SUBMIT_CL succeed");
			dtvdrm_get_stats(&st);
			check(st.cl_calls == before.cl_calls + 3 &&
			      st.cl_failed == before.cl_failed,
			      "three more SUBMIT_CL add three calls and no failure");
			check(st.cl_ns > before.cl_ns && st.csd_calls == before.csd_calls &&
			      st.csd_failed == before.csd_failed &&
			      st.csd_ns == before.csd_ns,
			      "and only the SUBMIT_CL nanoseconds grow");
		}
		dtvdrm_get_stats(NULL);
		check(1, "dtvdrm_get_stats(NULL) is ignored");
	}

	/* 16b. The kernel-call totals (dtvdrm_get_stats): the BOs created (with their
	 * bytes), mapped into the process and closed, and every other kernel call
	 * together -- each counted whether the call succeeded or failed, except the
	 * bytes of a BO created, which only a successful create has. Each kind is
	 * called 256 times succeeding and once failing: a single fake call can measure
	 * 0 ns on a clock whose tick is 41.67 ns (125/3 here), so the nanoseconds are
	 * checked over the whole loop, where the sum cannot come out zero. */
	{
		struct dtvdrm_stats before, after;
		struct drm_v3d_create_bo cbo2 = { .size = 4096u, .flags = 0u, .handle = 0u, .offset = 0u };
		struct drm_v3d_mmap_bo mbo2 = { .handle = 42u, .flags = 0u, .offset = 0u };
		struct drm_gem_close gclose2 = { .handle = 42u, .pad = 0u };
		int ok = 1;

		dtvdrm_get_stats(&before);
		/* 256 creates that succeed, then one that fails: the calls and their time
		 * are all counted, the bytes only of the successful ones */
		for (int i = 0; i < 256; i++) {
			ok &= drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &cbo2) == 0 && cbo2.handle == 42u;
		}
		check(ok, "stats: 256 BO creates succeed");
		g_fake.next_method_kr = FAKE_IORETURN_NO_MEMORY;
		errno = 0;
		check(drmIoctl(fd, DRM_IOCTL_V3D_CREATE_BO, &cbo2) == -1 && errno == ENOMEM,
		      "stats: a BO create that fails");
		/* 256 maps that succeed, then one that fails */
		check(drmIoctl(fd, DRM_IOCTL_V3D_MMAP_BO, &mbo2) == 0, "stats: MMAP_BO for the BO");
		ok = 1;
		for (int i = 0; i < 256; i++) {
			ok &= dtvdrm_mmap(fd, 4096u, mbo2.offset) != MAP_FAILED;
		}
		check(ok, "stats: 256 maps succeed");
		g_fake.next_map_kr = FAKE_IORETURN_IO_ERROR;
		errno = 0;
		check(dtvdrm_mmap(fd, 4096u, mbo2.offset) == MAP_FAILED && errno == EIO,
		      "stats: a map that fails");
		/* 256 closes that succeed, then one that fails */
		ok = 1;
		for (int i = 0; i < 256; i++) {
			ok &= drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose2) == 0;
		}
		check(ok, "stats: 256 closes succeed");
		g_fake.next_method_kr = FAKE_IORETURN_IO_ERROR;
		errno = 0;
		check(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose2) == -1 && errno == EIO,
		      "stats: a close that fails");
		/* 256 other kernel calls that succeed, then one that fails */
		ok = 1;
		for (int i = 0; i < 256; i++) {
			ok &= drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) == 0;
		}
		check(ok, "stats: 256 GET_PARAMs succeed");
		g_fake.next_method_kr = FAKE_IORETURN_BAD_ARGUMENT;
		errno = 0;
		check(drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) == -1 && errno == EINVAL,
		      "stats: a GET_PARAM that fails");
		dtvdrm_get_stats(&after);
		check(after.bo_new_calls == before.bo_new_calls + 257 &&
		      after.bo_new_bytes == before.bo_new_bytes + 256ull * 4096ull &&
		      after.bo_new_ns > before.bo_new_ns,
		      "stats: 257 creates counted, the bytes only of the 256 that succeeded");
		check(after.bo_mapped_calls == before.bo_mapped_calls + 257 &&
		      after.bo_mapped_ns > before.bo_mapped_ns,
		      "stats: 257 maps counted, succeeding and failing");
		check(after.bo_closed_calls == before.bo_closed_calls + 257 &&
		      after.bo_closed_ns > before.bo_closed_ns,
		      "stats: 257 closes counted, succeeding and failing");
		check(after.other_calls == before.other_calls + 257 &&
		      after.other_ns > before.other_ns,
		      "stats: 257 other kernel calls counted, succeeding and failing");
		check(after.cl_calls == before.cl_calls && after.cl_failed == before.cl_failed &&
		      after.cl_ns == before.cl_ns && after.csd_calls == before.csd_calls &&
		      after.csd_failed == before.csd_failed && after.csd_ns == before.csd_ns,
		      "stats: no submission figure moves for BO calls");
	}

	/* 17. Close and EBADF after close. */
	{
		struct dtvdrm_stats before_close, after_close;

		dtvdrm_get_stats(&before_close);
		check(dtvdrm_close(fd) == 0, "dtvdrm_close succeeds");
		dtvdrm_get_stats(&after_close);
		check(after_close.other_calls == before_close.other_calls + 1,
		      "dtvdrm_close's service_close counts as one other kernel call");
	}
	check(g_fake.close_calls == 1 && g_fake.last_closed_conn == 1u,
	      "dtvdrm_close calls service_close with connection handle");
	errno = 0;
	check(drmIoctl(fd, DRM_IOCTL_V3D_GET_PARAM, &gp) == -1 && errno == EBADF,
	      "drmIoctl on closed fd fails with EBADF");

	printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed == 0 ? 0 : 1;
}
