/*
 * fake_kernel.c: the DtvV3D kernel service with no GPU behind it, so that Mesa's
 * v3d driver compiles its shaders and builds its command lists on a Mac.
 *
 * It stands under tools/gpu/dtvdrm (compiled with -DDTVDRM_TEST) in place of
 * IOKit: it says it is the Pi 5's V3D 7.1, gives each BO ordinary memory and an
 * address, and checks what a job hands it instead of running it.
 *
 * There is no lock: Mesa is called from one thread here (draw.c).
 *
 * SPDX-License-Identifier: MIT
 */

#include <IOKit/IOReturn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
};

/* The one IOSurface the dry-run bench can import: a 1920x1080 BGRA frame, the
 * size of the loader's. Any other ID is refused with kIOReturnNotFound, as the
 * board's kernel refuses a surface its kext cannot look up. */
#define FAKE_SURFACE_ID 42u
#define FAKE_SURFACE_WIDTH 1920u
#define FAKE_SURFACE_HEIGHT 1080u
#define FAKE_SURFACE_SIZE (1920ull * 1080ull * 4ull)

/* A BO's handle is its index here plus one: 0 is never a handle. */
static struct fake_bo *g_bos;
static uint32_t g_bo_count;
static uint32_t g_bo_cap;

/* Page 0 is never given: some units of the GPU read the address 0 as "none". */
static uint64_t g_next_offset = FAKE_PAGE_SIZE;

static unsigned g_draw_jobs;
static unsigned g_faults;

unsigned rwa_dryrun_draw_jobs(void)
{
	return g_draw_jobs;
}

unsigned rwa_dryrun_faults(void)
{
	return g_faults;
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

	void *memory = calloc(1, size);
	if (!memory)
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
	if (imp->surface_id != FAKE_SURFACE_ID)
		return kIOReturnNotFound;

	for (uint32_t i = 0; i < g_bo_count; i++) {
		if (g_bos[i].alive && g_bos[i].surface_id == imp->surface_id) {
			imp->handle = i + 1u;
			imp->offset = g_bos[i].offset;
			imp->size = g_bos[i].size;
			return kIOReturnSuccess;
		}
	}

	int32_t kr = new_bo(FAKE_SURFACE_SIZE, imp->surface_id, &imp->handle, &imp->offset);

	if (kr == kIOReturnSuccess)
		imp->size = FAKE_SURFACE_SIZE;
	return kr;
}

static void release_memory(struct fake_bo *bo)
{
	if (bo->alive || bo->mappings > 0)
		return;
	free(bo->memory);
	bo->memory = NULL;
}

/* As the board's kernel does: the GPU loses the BO at once, its memory stays while mapped. */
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

static int32_t submit_cl(const struct drm_v3d_submit_cl *job)
{
	int32_t kr = check_handles(job->bo_handles, job->bo_handle_count);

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
	return kIOReturnSuccess;
}

static int32_t fake_call_method(uint32_t conn, uint32_t selector, const uint64_t *input,
				uint32_t input_cnt, const void *input_struct,
				size_t input_struct_cnt, uint64_t *output, uint32_t *output_cnt,
				void *output_struct, size_t *output_struct_cnt)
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

	(void)conn;
	(void)output;
	(void)output_cnt;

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
	case DTV_V3D_SEL_WAIT_BO:
		/* Nothing runs, so nothing is waited for. */
		break;
	case DTV_V3D_SEL_SUBMIT_CL:
		kr = submit_cl(&arg.cl);
		break;
	case DTV_V3D_SEL_SUBMIT_CSD:
		kr = check_handles(arg.csd.bo_handles, arg.csd.bo_handle_count);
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

static int32_t fake_map_memory64(uint32_t conn, uint32_t memory_type, uint64_t *addr_inout,
				 uint64_t *size_inout, uint32_t options)
{
	struct fake_bo *bo = find_bo(memory_type);

	(void)conn;
	(void)options;
	if (!bo)
		return kIOReturnBadArgument;
	bo->mappings++;
	*addr_inout = (uint64_t)(uintptr_t)bo->memory;
	*size_inout = bo->size;
	return kIOReturnSuccess;
}

static int32_t fake_unmap_memory64(uint32_t conn, uint32_t memory_type, uint64_t addr)
{
	(void)conn;
	if (memory_type == 0 || memory_type > g_bo_count)
		return kIOReturnBadArgument;

	struct fake_bo *bo = &g_bos[memory_type - 1u];
	if (bo->mappings == 0 || addr != (uint64_t)(uintptr_t)bo->memory)
		return kIOReturnBadArgument;
	bo->mappings--;
	release_memory(bo);
	return kIOReturnSuccess;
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
	dtvdrm_set_kernel_ops(&g_fake_ops);
}
