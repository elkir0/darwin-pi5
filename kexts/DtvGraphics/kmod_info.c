/*
 * The kmod glue of DtvGraphics (ADR 0020).
 *
 * No SDK libkmod.a / libkmodc++.a: they carry x86_64 and arm64e.kernel slices only, no arm64
 * (measured with lipo, ADR 0020), so the start/stop routines are ours and the kernel runs the
 * kext's static constructors itself (OSRuntimeInitializeCPP,
 * third_party/xnu/libkern/c++/OSRuntime.cpp).  _kmod_info lands in __DATA, where OSKext fills
 * its address and size at boot when address is 0 (OSKext.cpp:2033); tools/prelink refuses a
 * kmod_info outside __DATA or with another address.
 */
#include <mach/mach_types.h>
#include <mach/kmod.h>

#ifndef __private_extern__
#define __private_extern__ __attribute__((visibility("hidden")))
#endif

/* Apple's kext template declares these for libkmod's c_start.c/c_stop.c, which is not linked
 * here; they stay zero so that nothing calls a null _realmain. */
kmod_start_func_t *_realmain = 0;
kmod_stop_func_t *_antimain = 0;
int _kext_apple_cc = __APPLE_CC__;

/* The IOSurface import door of DtvSurfaceOps.cpp: registers the surface ops with
 * the kernel when dtvgpu_import=1 is given, logs nothing and registers nothing
 * without it. */
extern int dtv_surface_ops_boot(void);

/* The lock of the GPIO words the Wi-Fi and Bluetooth drivers share (DtvRadioPins.h): made here,
 * once and before either driver has a thread, since nothing else in the kext runs single-threaded
 * before the matching.  Without it the Bluetooth driver refuses to start. */
extern int dtv_radio_pins_boot(void);

__private_extern__ kern_return_t
_start(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	(void)dtv_radio_pins_boot();
	(void)dtv_surface_ops_boot();
	return KERN_SUCCESS;
}

__private_extern__ kern_return_t
_stop(kmod_info_t *ki, void *data)
{
	(void)ki;
	(void)data;
	return KERN_SUCCESS;
}

KMOD_EXPLICIT_DECL(com.darwintv.driver.DtvGraphics, "1.0.0", _start, _stop);
