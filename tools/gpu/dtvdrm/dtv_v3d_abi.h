/*
 * dtv_v3d_abi.h: the interface between the GPU service of DarwinTV's kernel
 * (the IOKit class DtvV3D, whose user client is DtvV3DUserClient) and the
 * library that stands in for libdrm under Mesa's v3d driver (tools/gpu/dtvdrm).
 *
 * This file is the contract: the kernel patch carries an identical copy, and
 * a test checks that the two are the same bytes. Change both or neither.
 *
 * The structures passed are those of Mesa's include/drm-uapi/v3d_drm.h (MIT,
 * Broadcom), unchanged in layout: the library hands the kernel the very
 * structure Mesa gave drmIoctl(), with IOConnectCallStructMethod(), and the
 * kernel copies back the same structure. Only what Mesa's gallium v3d driver
 * needs to clear and draw is here; every other request answers ENOTSUP in the
 * library without reaching the kernel.
 *
 * The design, for the first gate of the GPU (G2a, NEXT_TASK.md):
 *   - one GPU address space for every client: a buffer object (BO) is mapped
 *     in the MMU of the GPU from its creation to its release, and its offset
 *     in that space is returned at creation, as Linux does;
 *   - a submission is synchronous: the call returns when the render of the
 *     job is done (or failed, or timed out), so a sync object of the library
 *     is always signalled and the wait for a BO returns at once (the macOS
 *     route may also queue it: see DTV_V3D_SEL_SUBMIT_CL_QUEUED);
 *   - the memory of a BO is mapped into the caller with
 *     IOConnectMapMemory64(connection, handle, mach_task_self(), ...): the
 *     memory type of the mapping is the handle of the BO;
 *   - the framebuffer the loader hands over (the one on HDMI) can be opened
 *     as a BO, so that the GPU draws straight into what the screen shows;
 *   - an IOSurface can be imported as a BO (DTV_V3D_SEL_IMPORT_SURFACE, the
 *     stand-in for a dmabuf), so that the GPU renders into the surface in
 *     place; its pages stay cached for the CPU, so the kernel cleans and
 *     invalidates them around each submission that names the BO.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_V3D_ABI_H
#define DTV_V3D_ABI_H

#include <stdint.h>

/* The class of the service, as IOServiceMatching() takes it. */
#define DTV_V3D_SERVICE_CLASS "DtvV3D"

/* The type given to IOServiceOpen(). */
#define DTV_V3D_CONNECT_TYPE 0u

/*
 * The other door to the same client: the IOAccelerator of the Metal plug-in, with a type of its own.
 * A sandboxed program may open the clients of an IOAccelerator and no other GPU service (system.sb,
 * system-graphics: iokit-connection "IOAccelerator"), so this one is tried first.
 */
#define DTV_V3D_ACCELERATOR_CLASS "DtvMetalAccelerator"
#define DTV_V3D_ACCELERATOR_TYPE  0x44563344u /* "DV3D" */

/* The version of this interface, returned by DTV_V3D_SEL_VERSION. */
#define DTV_V3D_ABI_VERSION 2u

/*
 * The selectors of DtvV3DUserClient::externalMethod(). "in" and "out" are the
 * structure input and output of IOConnectCallMethod(); "scalar" is one
 * 64-bit scalar input. Every call returns kIOReturnSuccess or an IOReturn.
 */
enum dtv_v3d_selector {
	/* out: uint32_t, DTV_V3D_ABI_VERSION. */
	DTV_V3D_SEL_VERSION = 0,
	/* in and out: struct drm_v3d_get_param. */
	DTV_V3D_SEL_GET_PARAM = 1,
	/* in and out: struct drm_v3d_create_bo (handle and offset filled). */
	DTV_V3D_SEL_CREATE_BO = 2,
	/* scalar: the handle of a BO; the BO is unmapped from the GPU and freed
	 * once no mapping of the caller holds it. */
	DTV_V3D_SEL_FREE_BO = 3,
	/* in and out: struct drm_v3d_get_bo_offset. */
	DTV_V3D_SEL_GET_BO_OFFSET = 4,
	/* in: struct drm_v3d_submit_cl. Synchronous: returns when the render is
	 * done; kIOReturnTimeout after DTV_V3D_SUBMIT_TIMEOUT_MS. Every BO stays
	 * mapped whether the submission names it or not. bo_handles (a pointer
	 * in the caller, to bo_handle_count handles of uint32_t, at most 1024,
	 * or 8192 on the macOS route) names the BOs whose CPU caches are kept
	 * coherent: for each imported surface among them
	 * (DTV_V3D_SEL_IMPORT_SURFACE), the data cache is cleaned and
	 * invalidated before the job starts and again after it ends. Other
	 * handles are ignored; a pointer that cannot be read is kIOReturnBadArgument. */
	DTV_V3D_SEL_SUBMIT_CL = 5,
	/* in and out: struct drm_v3d_wait_bo. Returns at once (submissions are
	 * synchronous). With the job queue (below) it waits for the last job
	 * queued that names the BO, or by anybody the surface it is: at most
	 * timeout_ns (0: a poll), then kIOReturnTimeout, "still busy". It never
	 * reports a job that failed: DTV_V3D_SEL_WAIT_SEQ does. */
	DTV_V3D_SEL_WAIT_BO = 6,
	/* out: struct dtv_v3d_fb. The framebuffer of the loader as a BO; the
	 * same handle is returned to every caller, and it is never freed. */
	DTV_V3D_SEL_OPEN_FB = 7,
	/* in and out: struct dtv_v3d_import_surface (since version 2). The
	 * memory of an IOSurface as a BO of the caller, mapped in the GPU until
	 * DTV_V3D_SEL_FREE_BO or the close of the connection, which keep the
	 * surface alive until then. A second import of the same surface by the
	 * same connection returns the same handle (one handle per surface, as
	 * Linux gives one GEM handle per dmabuf). kIOReturnNotFound when no
	 * surface has that ID; a kernel of version 1 answers
	 * kIOReturnUnsupported. */
	DTV_V3D_SEL_IMPORT_SURFACE = 8,
	/* in: struct drm_v3d_submit_csd (Mesa's, unchanged), a compute shader
	 * dispatch. Synchronous like DTV_V3D_SEL_SUBMIT_CL, with the same
	 * bo_handles rule and kIOReturnTimeout bound; flags and perfmon_id 0.
	 * Answered only by a kernel whose DRM_V3D_PARAM_SUPPORTS_CSD is 1 (the
	 * macOS route under the boot argument dtvgpu_csd=1); every other kernel
	 * answers kIOReturnUnsupported, which is also what a kernel without this
	 * selector answers. */
	DTV_V3D_SEL_SUBMIT_CSD = 9,
	/*
	 * The job queue, on a kernel of the macOS route under the boot argument
	 * dtvgpu_queue=1; every other one answers these three kIOReturnUnsupported
	 * (or kIOReturnBadArgument), and the library then uses 5 and 9.
	 *
	 * in: struct drm_v3d_submit_cl; out: one scalar, the number of the job,
	 * above 0 and rising over the whole service. Returns once the job is
	 * queued: bo_handles is read before. Sleeps while the queue is full.
	 * The jobs of a connection run in the order of their submission; jobs of
	 * several connections that name the same surface, in that order too. A BO
	 * may be freed at once: it goes when the jobs queued before have ended.
	 */
	DTV_V3D_SEL_SUBMIT_CL_QUEUED = 10,
	/* The same with struct drm_v3d_submit_csd. */
	DTV_V3D_SEL_SUBMIT_CSD_QUEUED = 11,
	/*
	 * two scalars in: the number of a job, and a time in nanoseconds (0: a
	 * poll). kIOReturnSuccess when every job this connection had queued up to
	 * that number has ended; kIOReturnTimeout when not in that time. A job of
	 * the connection that failed is reported once, by the first of this call
	 * and the synchronous submissions that finds what it waits for ended:
	 * kIOReturnIOError, whatever the failure was (the kernel's log has it).
	 * Several failed since the last report are one. The number 0 is the
	 * probe: kIOReturnSuccess when the queue is on, and no report.
	 */
	DTV_V3D_SEL_WAIT_SEQ = 12,
	/*
	 * two scalars in: the ID of a surface this connection has imported, and a
	 * value of its lock seed (IOSurfaceGetSeed()). The move of the seed to that
	 * value was made by the caller, by a lock and an unlock around nothing, to
	 * say that the GPU drew in the surface: the processor wrote nothing. Only on
	 * a kernel whose DTV_V3D_PARAM_DAMAGE is 1; the others answer
	 * kIOReturnUnsupported or kIOReturnBadArgument.
	 */
	DTV_V3D_SEL_SURFACE_SEED = 13,
	DTV_V3D_SEL_COUNT
};

/* The bound of one synchronous submission. */
#define DTV_V3D_SUBMIT_TIMEOUT_MS 2000u

/* The framebuffer as a BO. */
struct dtv_v3d_fb {
	uint32_t handle; /* a BO handle, valid for every selector above */
	uint32_t offset; /* its address in the GPU address space */
	uint32_t width;  /* pixels */
	uint32_t height; /* pixels */
	uint32_t stride; /* bytes from one row to the next */
	uint32_t format; /* an OSType, as IOSurface gives it: 'BGRA' = 0x42475241 */
	uint64_t size;   /* bytes of the BO: stride * height, rounded up to 4 KiB */
};

/* An IOSurface imported as a BO (DTV_V3D_SEL_IMPORT_SURFACE). */
struct dtv_v3d_import_surface {
	uint32_t surface_id; /* in: the IOSurface ID */
	uint32_t handle;     /* out: a BO handle, valid for every selector */
	uint32_t offset;     /* out: its address in the GPU address space */
	uint32_t pad;        /* zero */
	uint64_t size;       /* out: bytes of the BO: the surface's memory, rounded up to 4 KiB */
};

/*
 * What a render job writes in the imported surfaces it names (dtvfbdamage=1), so that the
 * display copies only that part of a frame. DTV_V3D_PARAM_DAMAGE, asked with
 * DTV_V3D_SEL_GET_PARAM, is 1 when the kernel wants it; a kernel that does not know the
 * parameter refuses it, and must then not be given the extension, for it refuses the job.
 * Without the extension, as with an older library, and for every compute job, each surface
 * named is taken for written everywhere.
 *
 * The extension goes with DRM_V3D_SUBMIT_EXTENSION in the flags of struct drm_v3d_submit_cl and
 * its address in `extensions`, alone there. Both numbers are far from Linux's, which count from
 * 0 (enum drm_v3d_param) and 1 (DRM_V3D_EXT_ID_*).
 */
#define DTV_V3D_PARAM_DAMAGE      0x64747600u
#define DTV_V3D_EXT_ID_DAMAGE     0x64747601u
#define DTV_V3D_DAMAGE_CLAIMS_MAX 64u /* more: the job must go without the extension */

/* dtv_v3d_damage_claim.writes; any other value is "everywhere" too. */
#define DTV_V3D_WRITES_NOTHING    0u
#define DTV_V3D_WRITES_RECT       1u
#define DTV_V3D_WRITES_EVERYWHERE 2u

/* One BO of the job. Several of the same handle add up; a surface without any is written
 * everywhere. */
struct dtv_v3d_damage_claim {
	uint32_t handle;
	uint32_t writes; /* DTV_V3D_WRITES_* */
	/* The image written, which has to be the surface's own: its first byte in the BO, and
	 * the bytes from one row to the next. */
	uint32_t offset;
	uint32_t stride;
	uint32_t x0, x1; /* bytes from the start of a row, the end not included */
	uint32_t y0, y1; /* rows */
};

struct dtv_v3d_damage_ext {
	uint64_t next;  /* the three fields of struct drm_v3d_extension: 0, */
	uint32_t id;    /* DTV_V3D_EXT_ID_DAMAGE */
	uint32_t flags; /* and 0 */
	uint64_t claims; /* the address of `count` struct dtv_v3d_damage_claim */
	uint32_t count;
	uint32_t pad;   /* zero */
};

/* 'BGRA' as an OSType (the IOSurface format of the display, `fmt 0x42475241` in
 * its log): 32 bits a pixel, blue in the first byte of memory, alpha last. */
#define DTV_V3D_FORMAT_BGRA8888 0x42475241u

#endif /* DTV_V3D_ABI_H */
