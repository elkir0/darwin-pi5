/*
 * DtvScreenApple.h: what the second screen uses of Apple's display family and of the kernel's GPU
 * service, declared minimally.
 *
 * The offsets, the mangled names and the meaning of each are DtvMobileFramebuffer.cpp's, which says
 * where in kc-vma2-27.2.1.bin each one was read; tests/test_dtv_screen.py checks that the two files
 * say the same.  Only the power fields are new here, with where they were read.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DTV_SCREEN_APPLE_H
#define DTV_SCREEN_APPLE_H

#include "IOMobileFramebufferLegacy.h" /* generated: build/kexts/gen */

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <stdint.h>

struct IOMFBSwapIORequest; /* by offset only */

struct DtvScreenSwapInfo { /* IOMobileFramebufferLegacy::SwapInfoBlob */
	uint32_t id;
	uint32_t pad;
	uint64_t fields[5];
};
static_assert(sizeof(DtvScreenSwapInfo) == 0x30, "SwapInfoBlob is 0x30 bytes");

/* Fields of IOMobileFramebufferLegacy. */
enum {
	kFB_CurrentSwap = 0x1a40,
	kFB_QueueFirst = 0x1a48,
	kFB_QueueLast = 0x1a50,
	kFB_DisplayWidth = 0x1bf0,
	kFB_DisplayHeight = 0x1bf4,
	/* Four u32: the system's power state (set_power_state_gated), the one programs ask for
	 * (set_api_power_state_gated), and two that say the hardware is on.
	 * AppleParavirtDisplay::start_hardware() writes 1 in all four (0xfffffe00086a8d20), and
	 * its do_power_state_change_gated() takes the display for on when the first two are
	 * not 0 (0xfffffe00086ab030). */
	kFB_PowerSystem = 0x1c0c,
	kFB_PowerAsked = 0x1c10,
	kFB_PowerOn = 0x1c14,
	kFB_PowerOn2 = 0x1c18,
	/* One byte: programs may change the power.  IOMobileFramebufferUserClient::
	 * request_power_change() answers kIOReturnUnsupported without it (0xfffffe00094cb580);
	 * AppleParavirtDisplay's start_hardware() sets it (0xfffffe00086a8e6c). */
	kFB_PowerByPrograms = 0x8c,
};

/* Fields of IOMFBSwapIORequest. */
enum {
	kSwap_RequestedTime = 0x390,
	kSwap_Flags = 0x3d0,
	kSwap_LayerMask = 0x3d8,
	kSwap_Intent = 0x3ec,
	kSwap_Surface0 = 0xb80,
	kSwap_Surface1 = 0xb88,
	kSwap_Layer0Dest = 0x51,
	kSwap_Layer1X = 0x61,
	kSwap_Layer1Y = 0x65,
	kSwap_TqeNext = 0xd38,
	kSwap_TqePrev = 0xd40,
};

/* Fields of IOMFBNotifyRequest. */
enum {
	kNotify_AsyncReference = 0x18,
	kNotify_TagMask = 0x78,
	kNotify_LastPresent = 0x80,
};

extern "C" {
void dtv_screen_swap_state(IOMobileFramebufferLegacy *self, IOMFBSwapIORequest *req,
			   uint32_t state) __asm__(
    "__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
void dtv_screen_swap_info(IOMobileFramebufferLegacy *self, DtvScreenSwapInfo *blob) __asm__(
    "__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
IOReturn dtv_screen_send_async(void *reference, IOReturn result, io_user_reference_t *args,
			       uint32_t numArgs, uint32_t options) __asm__(
    "__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
uint64_t dtv_screen_add_notification(IOMobileFramebufferLegacy *self, uint64_t type, uint64_t req,
				     uint64_t args) __asm__(
    "__ZN25IOMobileFramebufferLegacy16add_notificationE22IOMFB_NotificationTypeP18IOMFBNotifyRequestP22IOMFBNotifyRequestArgs");
uint64_t dtv_screen_hotplug(IOMobileFramebufferLegacy *self, uint64_t state) __asm__(
    "__ZN25IOMobileFramebufferLegacy14hotPlug_notifyEy");
uint64_t dtv_screen_absolute_time(void) __asm__(
    "__ZN25IOMobileFramebufferLegacy29default_current_absolute_timeEv");

/* The kernel's V3D service (third_party/xnu iokit/Kernel/arm/dtv_v3d_kernel.h).  Indices 0 to 2
 * are the first display's. */
int dtv_v3d_wait_surface(IOMemoryDescriptor *src, uint32_t timeout_ms);
int dtv_v3d_present_target(uint32_t index, IOMemoryDescriptor *dst, uint32_t stride,
    uint32_t width, uint32_t height);
int dtv_v3d_present_to(uint32_t index, uint32_t flags, IOMemoryDescriptor *src, uint64_t offset,
    uint32_t stride, uint32_t width, uint32_t height, uint64_t *clean_ns, uint64_t *wait_ns,
    uint64_t *copy_ns);
}
enum {
	kScreenFirstTarget = 3u, /* of DTV_V3D_PRESENT_TARGETS */
	kScreenBeside = 1u,	 /* DTV_V3D_PRESENT_BESIDE: the GPU's jobs run beside the copy */
};

/* com.apple.iokit.IOAVFamily. */
enum IOAVStandardType : int;
enum IOAVVideoPixelEncoding : int;
enum IOAVVideoColorDynamicRange : int;
enum IOAVVideoColorEOTF : int;
enum IOAVVideoColorimetry : int;
enum IOAVVideoTimingStandard : int;
struct IOAVVideoTimingData;
class OSSet;

class IOAVVideoColorElement : public OSObject {
public:
	static IOAVVideoColorElement *withCapabilities(IOAVStandardType, unsigned int,
	    IOAVVideoPixelEncoding, IOAVVideoColorDynamicRange, IOAVVideoColorEOTF,
	    IOAVVideoColorimetry, bool, const OSDictionary *, const OSDictionary *,
	    const OSDictionary *, const OSSet *);
	OSDictionary *copyProperties() const;
};

class IOAVVideoTimingElement : public OSObject {
public:
	static IOAVVideoTimingElement *withData(const IOAVVideoTimingData *, IOAVStandardType,
	    IOAVVideoTimingStandard);
	void setColorElements(OSArray *);
	void setIsPreferred(bool);
	OSDictionary *copyProperties() const;
};

enum { kAV_ElementID = 0x10, kAV_ElementScore = 0x18 }; /* fields of IOAVElement: u64, u32 */

/* The home-built kernel's (libkern/c++/OSMetaClass.cpp): a published instance goes to the end of those
 * its class keeps.  DtvScreen.cpp, firstDisplayFirst(), says why. */
extern "C" void dtv_metaclass_instance_last(const OSObject *instance);

#endif /* DTV_SCREEN_APPLE_H */
