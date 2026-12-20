/*
 * DtvSurfaceOps.cpp — the kext's half of the IOSurface import door
 * (dtvgpu_import=1, off by default; no class, no personality).
 *
 * The kernel proper cannot call Apple's IOSurfaceRoot::lookupSurface (a kext's
 * non-virtual method), so this file registers the two calls the kernel imports
 * through (dtv_v3d_register_surface_ops, exported by
 * config/Private.arm64.darwintv.exports; the contract is mirrored from
 * third_party/xnu/iokit/Kernel/arm/dtv_v3d_kernel.h): copy() looks a surface up
 * under Apple's own rule for the calling task and hands over its memory
 * descriptor retained and WIRED; drop() unwires it and gives both references
 * back. The kernel holds each surface until FREE_BO, the close of the
 * connection, or an error path, and gives it back exactly once, after the GPU
 * has left the memory.
 *
 * The device logic is after Project Malum's malum-kext/v3d71_hw.cpp (commit
 * 95b707d, MIT): import_iosurface_locked (:907), map_iosurface_locked (:876) and
 * destroy_bo_locked (:924) -- the lookup under Apple's rule, the length bound,
 * the prepare/complete pair around the descriptor, and the release order on the
 * way back (descriptor first, then the surface). Their way in (vma2_kpi.hpp,
 * hand-made vtables, EL2 relays) is their plumbing and is not taken; the
 * lookupSurface mangled name is the one their generator carries
 * (malum-kext/gen_vma2_kpi.py:149). Some of their files credit Pectin (MIT,
 * "ported with permission"); no Pectin code is taken here.
 *
 * Measured on the board: IOSurface::prepare() does NOT wire the descriptor that
 * getMemoryDescriptor() answers, and asking an unwired one for a physical
 * address panics ("IOGMD: not wired for the IODMACommand"); so copy() wires it
 * itself with IOMemoryDescriptor::prepare and drop() undoes it with complete()
 * -- kernel patch 0183 is the same fault corrected on the kernel side.
 *
 * SPDX-License-Identifier: MIT
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOMapTypes.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>

#include "DtvIOSurface.h"

/* The contract with the kernel, mirrored from
 * third_party/xnu/iokit/Kernel/arm/dtv_v3d_kernel.h (the kernel exports the
 * registration by name; the layouts must stay identical). */
struct dtv_v3d_surface {
	uint32_t version;           /* 1 */
	IOMemoryDescriptor *md;     /* retained and wired until drop() */
	uint64_t length;            /* bytes of the descriptor */
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint64_t offset;            /* the first texel, within the descriptor */
	uint32_t pixel_format;      /* an OSType, as IOSurface gives it */
	uint32_t cache_mode;        /* a kIOMap*Cache for client mappings */
	uint32_t seed;              /* the surface's lock seed as copy() read it */
	void *opaque;               /* the kext's own, for drop() */
};

struct dtv_v3d_surface_ops {
	uint32_t version;           /* 1 */
	int  (*copy)(uint32_t surface_id, task_t task, struct dtv_v3d_surface *out);
	void (*drop)(struct dtv_v3d_surface *s);
};

extern "C" int dtv_v3d_register_surface_ops(const struct dtv_v3d_surface_ops *ops);

/* The most memory an import may claim, as the kernel bounds it too. */
#define DTV_SURFACE_MAX_BYTES (256ULL << 20)

/* The buffer cache bits of IOMemoryDescriptor.h's options word (mask 0x70000000,
 * shift 28): the kIO*Cache value the memory was created with. The header keeps
 * them under XNU_KERNEL_PRIVATE, which a kext build does not define, so they are
 * restated here from it; the map cache of IOMapTypes.h is the same value shifted
 * by kIOMapCacheShift (8). kIODefaultCache is 0: no bits set decodes to
 * kIOMapDefaultCache, the safe mode for cached RAM. */
#define DTV_IOMEMORY_BUFFER_CACHE_MASK 0x70000000ULL
#define DTV_IOMEMORY_BUFFER_CACHE_SHIFT 28

static IOLock *g_surface_lock;        /* the root cache below */
static IOSurfaceRoot *g_surface_root; /* cached; looked up lazily at the first copy */

/* The family's root, cached. g_surface_lock held. The reference copyMatchingService
 * returns is kept: the root lives as long as the family, and the door with it. */
static IOSurfaceRoot *
dtv_surface_root_locked(void)
{
	OSDictionary *match;
	IOService *svc;

	if (g_surface_root != NULL) {
		return g_surface_root;
	}
	match = IOService::serviceMatching("IOSurfaceRoot");
	if (match == NULL) {
		return NULL;
	}
	svc = IOService::copyMatchingService(match);
	match->release();
	if (svc == NULL) {
		return NULL;
	}
	g_surface_root = (IOSurfaceRoot *)svc;
	return g_surface_root;
}

/*
 * Look the surface up for the calling task -- Apple's own access rule, so
 * a client imports only what it may see -- and hand over what the importer
 * needs, the descriptor retained and wired. 0, or an errno; on an errno nothing
 * is held.
 */
static int
dtv_surface_copy(uint32_t surface_id, task_t task, struct dtv_v3d_surface *out)
{
	IOSurfaceRoot *root;
	IOSurface *surf;
	IOMemoryDescriptor *md;
	IOReturn kr;
	uint64_t length;
	uint64_t flags;

	if (out == NULL || surface_id == 0u || task == NULL) {
		return EINVAL;
	}
	IOLockLock(g_surface_lock);
	root = dtv_surface_root_locked();
	IOLockUnlock(g_surface_lock);
	if (root == NULL) {
		return ENODEV;
	}

	/* Apple's own rule; the surface comes back retained, or NULL. */
	surf = root->lookupSurface(surface_id, task);
	if (surf == NULL) {
		return ENOENT;
	}
	/* One plane of rows, or not at all: the GPU is given a stride and nothing else, and
	 * would draw rows over the tiles or the planes of any other layout. */
	if (surf->isTiled() || surf->getPlaneCount() > 1u) {
		surf->release();
		return EINVAL;
	}
	md = surf->getMemoryDescriptor(); /* +0x30, not retained */
	if (md == NULL) {
		surf->release();
		return ENOMEM;
	}
	length = md->getLength();
	if (length == 0u || length > DTV_SURFACE_MAX_BYTES) {
		surf->release();
		return ENOMEM;
	}
	md->retain();
	/* Wire it ourselves: IOSurface::prepare() does not wire this descriptor,
	 * and an unwired one panics when asked for a physical address ("IOGMD: not
	 * wired for the IODMACommand", measured on the board; kernel patch 0183 is
	 * the same fault corrected). InOut: the GPU writes the surface and reads
	 * it back. */
	kr = md->prepare(kIODirectionInOut);
	if (kr != kIOReturnSuccess) {
		md->release();
		surf->release();
		return ENOMEM;
	}

	memset(out, 0, sizeof(*out));
	out->version = 1u;
	out->md = md;
	out->length = length;
	out->width = (uint32_t)surf->getWidth();
	out->height = (uint32_t)surf->getHeight();
	out->bytes_per_row = (uint32_t)surf->getBytesPerRow();
	out->offset = (uint64_t)surf->getBaseOffset();
	out->pixel_format = surf->getPixelFormat();
	/* The cache mode client mappings take, from the descriptor's own flags: the
	 * buffer cache bits hold the kIO*Cache value, and the map cache is the same
	 * value shifted by kIOMapCacheShift. The surface's own, never a second cache
	 * mode for pages the client may have mapped already (DtvV3D::retainBOMemory). */
	flags = md->getFlags();
	out->cache_mode = (uint32_t)((flags & DTV_IOMEMORY_BUFFER_CACHE_MASK) >>
	    (DTV_IOMEMORY_BUFFER_CACHE_SHIFT - kIOMapCacheShift));
	out->seed = surf->getLockSeed();
	out->opaque = surf;
	return 0;
}

/* Give a held surface back: undo the wiring, then the two references, in
 * Malum's order (the descriptor before the surface). Exactly once per copy. */
static void
dtv_surface_drop(struct dtv_v3d_surface *s)
{
	IOMemoryDescriptor *md;
	IOSurface *surf;

	if (s == NULL) {
		return;
	}
	md = s->md;
	surf = (IOSurface *)s->opaque;
	if (md != NULL) {
		(void)md->complete(kIODirectionInOut);
		md->release();
		s->md = NULL;
	}
	if (surf != NULL) {
		surf->release();
		s->opaque = NULL;
	}
}

static const struct dtv_v3d_surface_ops g_surface_ops = {
	1u,
	dtv_surface_copy,
	dtv_surface_drop,
};

/*
 * Called once from the kext's _start (kmod_info.c). Without dtvgpu_import=1 it
 * logs nothing and registers nothing; a bad value is off. With it, the door is
 * registered with the kernel, which imports through it only under its own
 * reading of the same boot argument.
 */
extern "C" int
dtv_surface_ops_boot(void)
{
	uint32_t do_import = 0;
	int rc;

	PE_parse_boot_argn("dtvgpu_import", &do_import, sizeof(do_import));
	if (do_import == 0u) {
		return 0;
	}
	if (g_surface_lock == NULL) {
		g_surface_lock = IOLockAlloc();
		if (g_surface_lock == NULL) {
			IOLog("dtv surface-ops: no lock, the import door stays shut\n");
			return ENOMEM;
		}
	}
	rc = dtv_v3d_register_surface_ops(&g_surface_ops);
	if (rc != 0) {
		IOLog("dtv surface-ops: the kernel refused the import door (%d)\n", rc);
		return rc;
	}
	IOLog("dtv surface-ops: import door registered (dtvgpu_import=1): IOSurfaces "
	    "are looked up under Apple's own rule and wired by this kext\n");
	return 0;
}
