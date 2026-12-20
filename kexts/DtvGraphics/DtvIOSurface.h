/*
 * DtvIOSurface.h — the declarations of Apple's IOSurface and IOSurfaceRoot our
 * kext calls, shared by DtvMobileFramebuffer.cpp (the present) and
 * DtvSurfaceOps.cpp (the import door of dtvgpu_import=1).
 *
 * No exported header declares IOSurface, and the family's non-virtual helpers
 * are not in the generated header, so they are declared here with Apple's
 * mangled symbol as the asm label (the same technique the generated header uses
 * for the vtable slots): the placer of tools/prelink binds the reference by
 * that name, and every symbol below is N_EXT in kc-vma2-27.2.1.bin.  Field
 * offsets are the ones read in kc-vma2-27.2.1.bin; the method each one was read
 * in is named next to it (the 13.5 study, the lab notes (not published), gives
 * the meaning of each field and AppleParavirtDisplay's implementation of each
 * slot).  IOSurfaceRoot::lookupSurface's mangled name is the one Project Malum's
 * generator carries (malum-kext/gen_vma2_kpi.py:149, MIT): the lookup returns a
 * RETAINED IOSurface* under Apple's own access rule -- the surface by ID given
 * only if the task created it, the task's client holds it, or it is global.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef DTV_IOSURFACE_H
#define DTV_IOSURFACE_H

#include <IOKit/IOMemoryDescriptor.h>
#include <mach/mach_types.h>

class IOSurface {
public:
	/* com.apple.iokit.IOSurface, all N_EXT in kc-vma2-27.2.1.bin.  The four size getters
	 * load a 64-bit field in 27 (13.5 loaded 32 bits), so they return size_t here; the
	 * mangled names do not encode the return type and are the same as 13.5's. */
	size_t getWidth() const __asm__("__ZNK9IOSurface8getWidthEv");             /* +0x58 */
	size_t getHeight() const __asm__("__ZNK9IOSurface9getHeightEv");           /* +0x60 */
	size_t getBytesPerRow() const __asm__("__ZNK9IOSurface14getBytesPerRowEv"); /* +0x68 */
	uint32_t getPixelFormat() const __asm__("__ZNK9IOSurface14getPixelFormatEv"); /* +0x80 */
	size_t getBaseOffset() const __asm__("__ZNK9IOSurface13getBaseOffsetEv");   /* +0x78 */
	uint32_t getSurfaceID() const __asm__("__ZNK9IOSurface12getSurfaceIDEv"); /* +0x10 */
	/* The lock/unlock seeds, read through the signed pointer at +0x178: the lock seed at
	 * +0xc of that object, the unlock seed at +0x10 (kc-vma2-27.2.1.bin).  They bump on
	 * every lockSurface()/unlockSurface(), so a surface nobody locked since the last
	 * present is unchanged. */
	uint32_t getLockSeed() const __asm__("__ZNK9IOSurface11getLockSeedEv");
	uint32_t getUnlockSeed() const __asm__("__ZNK9IOSurface13getUnlockSeedEv");
	IOMemoryDescriptor *getMemoryDescriptor() const
	    __asm__("__ZNK9IOSurface19getMemoryDescriptorEv");                 /* +0x30, not retained */
	bool isTiled() __asm__("__ZN9IOSurface7isTiledEv");
	uint32_t getPlaneCount() const __asm__("__ZNK9IOSurface13getPlaneCountEv");
	IOReturn prepare() __asm__("__ZN9IOSurface7prepareEv");
	IOReturn complete() __asm__("__ZN9IOSurface8completeEv");
	/* OSObject's retain/release, inherited (const in XNU): the reference
	 * IOSurfaceRoot::lookupSurface returns goes back with release(). */
	void retain() const __asm__("__ZNK8OSObject6retainEv");
	void release() const __asm__("__ZNK8OSObject7releaseEv");
};

class IOSurfaceRoot {
public:
	/* looks the surface up for the given task under Apple's own rule and
	 * returns it RETAINED, or NULL (a refusal is logged by the family). */
	IOSurface *lookupSurface(unsigned int surfaceID, task_t task)
	    __asm__("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
};

#endif /* DTV_IOSURFACE_H */
