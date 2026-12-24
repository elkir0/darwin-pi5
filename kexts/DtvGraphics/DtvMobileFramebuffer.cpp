/*
 * DtvMobileFramebuffer: our display on the macOS route, a subclass of Apple's
 * IOMobileFramebufferLegacy (ADR 0018 point 2, built and prelinked per ADR 0020).
 *
 * Apple's com.apple.iokit.IOMobileGraphicsFamily (macOS 27.2.1's collection,
 * kc-vma2-27.2.1.bin) owns the user client, the swap queue and the notifications that
 * WindowServer talks to; a display is a subclass that supplies the pure virtuals,
 * AppleParavirtDisplay (com.apple.driver.AppleParavirtGPUIOGPUFamily) being the model.  The
 * parent's declaration is generated into build/kexts/gen/IOMobileFramebufferLegacy.h by
 * tools/kexthdr at build time and is never committed; the slot numbers below are the ones
 * that header carries (C++ convention, slot 0 = first word of the vtable), read in
 * kc-vma2-27.2.1.bin: IOMobileFramebufferLegacy has 483 slots there, its own from 275.
 *
 * This branch targets macOS 27.2.1's collection only; the macOS 13.5 kext (slot numbers and
 * offsets read in kc-vma2.bin) is frozen under the tag macos-13.5-frozen.
 *
 * The class adds no data member: the generated parent is padded to Apple's exact 0x1de0
 * bytes, so the state of the single display lives in the file-static below.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "IOMobileFramebufferLegacy.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMapTypes.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/proc.h>
#include <kern/clock.h>
#include <kern/thread_call.h>

#include "DtvEdidOps.h"
#include "DtvHdmiRange.h"
#include "DtvHvsScale.h"
#include "dtv_edid.h"
#include "dtv_fbdamage.h"
#include "dtv_fbring.h"
#include "dtv_ident.h"
#include "dtv_modes.h"
#include "DtvIOSurface.h" /* class IOSurface, declared with Apple's mangled names */

/* --- Apple types we call, declared minimally -------------------------------------------
 * class IOSurface lives in DtvIOSurface.h, shared with DtvSurfaceOps.cpp (the import door
 * of dtvgpu_import=1): no exported header declares IOSurface, and the family's non-virtual
 * helpers are not in the generated header, so they are declared there with Apple's mangled
 * symbol as the asm label (the same technique the generated header uses for the vtable
 * slots); the placer of tools/prelink binds the reference by that name, and every symbol
 * is N_EXT in kc-vma2-27.2.1.bin.  Field offsets are the ones read in kc-vma2-27.2.1.bin;
 * the method each one was read in is named next to it (the 13.5 study,
 * the lab notes (not published), gives the meaning of each field and
 * AppleParavirtDisplay's implementation of each slot).
 */

/* The swap request: accessed by offset only (kc-vma2-27.2.1.bin). */
struct IOMFBSwapIORequest;

/* IOMobileFramebufferLegacy::SwapInfoBlob, 0x30 bytes, unchanged in 27 (the 6-entry ring of
 * AppleParavirtDisplay::notify_swap_done_gated has a 0x30 stride, kc-vma2-27.2.1.bin):
 * { u32 id; u64 presentation_time; u64 0; u64 requested_time; u64 flags; u64 0 }, the five
 * u64 fields at +8. */
struct DtvSwapInfoBlob {
	uint32_t id;
	uint32_t pad;
	uint64_t fields[5];
};
static_assert(sizeof(DtvSwapInfoBlob) == 0x30,
    "DtvSwapInfoBlob is not the 0x30 bytes of IOMobileFramebufferLegacy::SwapInfoBlob");

/* Field offsets of IOMobileFramebufferLegacy (kc-vma2-27.2.1.bin). */
enum {
	/* IOMFBSwapIORequest* in flight, NULL = none: AppleParavirtDisplay::clean_queue_gated
	 * and ::swap_begin_gated, cleared by IOMobileFramebufferLegacy::swap_complete_gated(bool)
	 * (13.5: 0x1320). */
	kFB_CurrentSwap   = 0x1a40,
	/* The swap queue, a TAILQ head (tqh_first, tqh_last): AppleParavirtDisplay::
	 * swap_begin_gated's TAILQ_REMOVE; swap_complete_gated(bool) wakes &tqh_first
	 * (13.5: 0x1328 / 0x1330). */
	kFB_QueueFirst    = 0x1a48,
	kFB_QueueLast     = 0x1a50,
	/* The list of submitted swaps that wait for their client's signal before they are
	 * finalized, a TAILQ head on the same link as the swap queue: swap_queue_finalize_gated
	 * (0xfffffe00094dcb14) looks the request up there by ID, then queue_move_entry_gated
	 * (0xfffffe00094e275c) moves it to kFB_QueueFirst, at the tail, or at the head when the
	 * request's byte +0x634 has bit 0 set.  Read only, by dtvswapexact's measure. */
	kFB_PendingFirst  = 0x1a58,
	/* u32, the ID of the last swap swap_complete_gated(bool) completed (0xfffffe00094d8bac,
	 * stored when the swap's intent is 0 or 0xf).  swap_wait_gated (0xfffffe00094d94c4) reads it
	 * only in mode 0, when the swap waited for is the last completed one.  Read only. */
	kFB_LastCompleted = 0x1bfc,
	/* u32 display width / height: read by IOMobileFramebufferLegacy::display_width(),
	 * display_height() and get_display_size() (the inline copies in
	 * com.apple.driver.AppleParavirtGPUIOGPUFamily) and by swap_submit; written by the
	 * block of AppleParavirtDisplay::set_digital_out_mode (13.5: 0x1468 / 0x146c). */
	kFB_DisplayWidth  = 0x1bf0,
	kFB_DisplayHeight = 0x1bf4,
};
/* Other fields named in comments below (kc-vma2-27.2.1.bin): the digital-out (hot-plug)
 * state at 0x1dc0, written by IOMobileFramebufferLegacy::set_hotPlug_state_gated (the gated
 * half of hotPlug_notify) and read by get_digital_out_state_gated (13.5: 0x1630); the
 * provider as an AppleARMIODevice at 0x1b80, set by OSDynamicCast in
 * IOMobileFramebufferLegacy::start (13.5: 0x13f8); the IOCommandGate at 0x1b48. */

/* Field offsets of IOMFBSwapIORequest (kc-vma2-27.2.1.bin). */
enum {
	/* u64 requested presentation time and u32 flags, copied into the swap-info blob by
	 * AppleParavirtDisplay::notify_swap_done_gated (13.5: 0x2c8 / 0x308). */
	kSwap_RequestedTime = 0x390,
	kSwap_Flags         = 0x3d0,
	/* u32 swap ID, passed to notify_swap_done_gated by swap_complete_gated(bool), compared by
	 * swap_wait_gated and swap_queue_finalize_gated (13.5: 0x30c); read by dtvswapexact only. */
	kSwap_ID            = 0x3d4,
	/* u32 layer mask, bit i = layer i carries a surface: AppleParavirtDisplay::
	 * program_hardware_gated, IOMobileFramebufferLegacy::swap_complete_gated(bool)
	 * (13.5: 0x310). */
	kSwap_LayerMask     = 0x3d8,
	/* u32 intent: AppleParavirtDisplay::swap_begin_gated programs when (v | 8) == 8,
	 * notify_swap_done_gated refuses a non-zero one (13.5: 0x324). */
	kSwap_Intent        = 0x3ec,
	/* Layer i IOSurface* at 0xb80 + 8*i, retained, 4 layers: AppleParavirtDisplay::
	 * program_hardware_gated (layer 0 at 0xb80, the cursor layer 1 at 0xb88),
	 * swap_complete_gated(bool) (13.5: 0xa00). */
	kSwap_Surface0      = 0xb80,
	/* The cursor plane, layer 1: its IOSurface* at kSwap_Surface0 + 8, and where the surface's
	 * pixel (0, 0) goes on the panel, two unaligned s32 at +0x61 / +0x65 (layer 1's destination
	 * origin; the layers' destination rectangles are at +0x51 + 16 * i): AppleParavirtDisplay::
	 * program_hardware_gated(bool) tests bit 1 of the layer mask, loads ldur w2, [x8, #0x61] and
	 * ldur w3, [x8, #0x65] and calls program_hardware_cursor_gated(IOSurface*, int, int) with
	 * layer 1's surface; a NULL surface hides the cursor (kc-vma2-27.2.1.bin, 0xfffffe00086ab134,
	 * the same offsets yzddMr6's port reads in 27.0.1).  Read by dtvfbcursor only. */
	kSwap_Surface1      = 0xb88,
	kSwap_Layer0Dest    = 0x51, /* layer 0's: x, y, width, height */
	kSwap_Layer1X       = 0x61,
	kSwap_Layer1Y       = 0x65,
	/* TAILQ link on the swap queue (tqe_next, tqe_prev): AppleParavirtDisplay::
	 * swap_begin_gated's TAILQ_REMOVE (13.5: 0xad8 / 0xae0). */
	kSwap_TqeNext       = 0xd38,
	kSwap_TqePrev       = 0xd40,
};

/* Field offsets of IOMFBNotifyRequest, unchanged in 27 (AppleParavirtDisplay::
 * set_notify_tag_mask_gated and ::do_swap_info_notify_gated, IOMobileFramebufferLegacy::
 * add_notification_gated, kc-vma2-27.2.1.bin). */
enum {
	kNotify_AsyncReference = 0x18, /* OSAsyncReference64 for sendAsyncResult64WithOptions */
	kNotify_TagMask        = 0x78, /* u32 */
	kNotify_LastPresent    = 0x80, /* u64, the last presentation time sent */
};

/* Non-virtual members of the family the swap engine calls (N_EXT in
 * com.apple.iokit.IOMobileGraphicsFamily, kc-vma2-27.2.1.bin); the generated header carries
 * only the virtual slots, so these are declared as free functions with Apple's mangled name. */
extern "C" {
void dtv_update_swap_info_state_gated(IOMobileFramebufferLegacy *self, IOMFBSwapIORequest *req,
    uint32_t state) __asm__(
    "__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
void dtv_swap_info_notify_dispatch_gated(IOMobileFramebufferLegacy *self, DtvSwapInfoBlob *blob)
    __asm__("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
/* IOUserClient::sendAsyncResult64WithOptions is a protected static member, so it is
 * declared here as a free function with the kernel-exported symbol (nm on
 * kernel.variant-0130.unstripped): reference, result, args, numArgs, options. */
IOReturn dtv_send_async_result64_with_options(void *reference, IOReturn result,
    io_user_reference_t *args, uint32_t numArgs, uint32_t options) __asm__(
    "__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");
/* IOMobileFramebufferLegacy::add_notification and ::hotPlug_notify, called by their
 * exported names (N_EXT in kc-vma2-27.2.1.bin): a qualified virtual call would reference the
 * parent's vtable symbol instead of the method. */
uint64_t dtv_iomfb_add_notification(IOMobileFramebufferLegacy *self, uint64_t type, uint64_t req,
    uint64_t args) __asm__(
    "__ZN25IOMobileFramebufferLegacy16add_notificationE22IOMFB_NotificationTypeP18IOMFBNotifyRequestP22IOMFBNotifyRequestArgs");
uint64_t dtv_iomfb_hotPlug_notify(IOMobileFramebufferLegacy *self, uint64_t state) __asm__(
    "__ZN25IOMobileFramebufferLegacy14hotPlug_notifyEy");
/* IOMobileFramebufferLegacy::default_current_absolute_time(), which the inline
 * get_current_absolute_time() of AppleParavirtDisplay tail-calls (kc-vma2-27.2.1.bin); it is
 * mach_continuous_time() in 27, as in 13.5. */
uint64_t dtv_iomfb_default_current_absolute_time(void) __asm__(
	"__ZN25IOMobileFramebufferLegacy29default_current_absolute_timeEv");
/* The kernel's V3D service (third_party/xnu iokit/Kernel/arm/DtvV3D.cpp, exported to our
 * kext): a frame copied into the console's frame by the GPU's TFU instead of the processor,
 * behind the boot argument dtvfbgpu=1 of the kernel.  0 or a BSD errno.  May sleep. */
int dtv_v3d_present(IOMemoryDescriptor *src, uint64_t offset, uint32_t stride, uint32_t width,
    uint32_t height, uint64_t *clean_ns, uint64_t *wait_ns, uint64_t *copy_ns);
/* Wait for the GPU jobs queued by now that name src's memory (dtvgpu_queue=1; else 0 at
 * once): 0, or a BSD errno (ETIMEDOUT) when they have not ended in timeout_ms.  May sleep. */
int dtv_v3d_wait_surface(IOMemoryDescriptor *src, uint32_t timeout_ms);
/* The same copy into a buffer of ours instead of the console's frame (dtvfbring): the buffer is
 * made known once, for good, then named by its index.  With kPresentBeside the GPU's jobs run
 * beside the copy instead of after it.  0 or a BSD errno.  May sleep. */
int dtv_v3d_present_target(uint32_t index, IOMemoryDescriptor *dst, uint32_t stride,
    uint32_t width, uint32_t height);
int dtv_v3d_present_to(uint32_t index, uint32_t flags, IOMemoryDescriptor *src, uint64_t offset,
    uint32_t stride, uint32_t width, uint32_t height, uint64_t *clean_ns, uint64_t *wait_ns,
    uint64_t *copy_ns);
/* dtvfbdamage, as dtv_v3d_kernel.h and dtv_v3d_damage.h have them.  What the GPU's jobs queued by
 * now write in src since the last call for it, in texels, with the moves of its lock seed that the
 * GPU's driver made (bit i: the move to seed - i); known is 0 when it may be anything.  And the
 * copy of dtv_v3d_present_to of at most two rectangles of the frame, not of the rest. */
struct dtv_v3d_rect {
	uint32_t x0, y0, x1, y1;
};
struct dtv_v3d_damage {
	uint32_t known;
	struct dtv_v3d_rect rect;
	uint32_t seed;
	uint64_t seeds;
};
int dtv_v3d_take_damage(IOMemoryDescriptor *src, struct dtv_v3d_damage *out);
int dtv_v3d_present_part(uint32_t index, uint32_t flags, IOMemoryDescriptor *src, uint64_t offset,
    uint32_t stride, uint32_t width, uint32_t height, const struct dtv_v3d_rect *part,
    uint32_t parts, uint64_t *clean_ns, uint64_t *wait_ns, uint64_t *copy_ns);
}
enum { kPresentBeside = 1u };

class DtvMobileFramebuffer;
/* The retire timer's action (on the family's work loop) and the layer 0 present. */
void dtvRetireAction(OSObject *owner, IOTimerEventSource *sender);
void dtvPresent(IOSurface *surface);
/* dtvfbmodes: the HVS scaled to the size of the picture about to be presented. */
void dtvModesFollow(const uint8_t *req, IOSurface *surface);
/* Arm the retire timer for a frame whose swap was taken at takenAt. */
void dtvArmRetire(uint64_t takenAt);
/* dtvfbcost: ticks of mach_absolute_time() in microseconds, and the line. */
uint64_t dtvCostMicros(uint64_t ticks);
void dtvCostSay(void);
/* Announce the one 1280x800 mode and the display attributes (called from start_hardware). */
void dtvAnnounceDisplayMode(DtvMobileFramebuffer *display);
/* dtvfbmodes: the modes read from the boot arguments, a switch, and the test of the plane. */
void dtvModesStart(void);
void dtvUnderscanStart(DtvMobileFramebuffer *);
IOReturn dtvModesSwitchGated(OSObject *owner, void *mode, void *, void *, void *);
void dtvModesTestSchedule(DtvMobileFramebuffer *display);
void dtvModesStop(void);
/* dtvfbring: the buffers made at the start, a frame given to be copied into one, the screen back
 * on the console's frame, the display's stop. */
void dtvRingStart(DtvMobileFramebuffer *display);
bool dtvRingUsable(void);
void dtvRingGive(IOSurface *surface, IOMemoryDescriptor *desc, uint64_t offset, uint32_t stride,
    uint32_t width, uint32_t height);
void dtvRingToConsole(void);
void dtvRingStop(void);
/* The swap engine's pieces shared by both forms of swap_begin_gated, and dtvswapexact's. */
bool dtvCleanQueue(DtvMobileFramebuffer *self);
uint8_t *dtvTakeHead(DtvMobileFramebuffer *self);
uint64_t dtvSwapBeginExact(DtvMobileFramebuffer *self);
void dtvSwapNoteTaken(DtvMobileFramebuffer *self, const uint8_t *req);
void dtvSwapComplete(DtvMobileFramebuffer *self, const char *how);
/* dtvfbcursor: take layer 1's state from a swap, and put the cursor back on the console. */
bool dtvCursorNote(const uint8_t *req, uint32_t layerMask);
void dtvCursorShow(bool frameCopied, bool cursorChanged);

/* --- The IOAV element classes (com.apple.iokit.IOAVFamily), declared minimally -----------
 * No exported header declares them.  The enum names are [unknown] (L9b); only the values
 * matter.  Every function called below is N_EXT in kc-vma2-27.2.1.bin with the same mangled
 * name as in 13.5; declaring them as non-virtual members of our own declaration makes each
 * call a direct reference to Apple's mangled symbol (the placer binds it by name).  The
 * hidden layout fields, unchanged in 27: IOAVElement ID at +0x10 (u64) and Score at +0x18
 * (u32) (AppleParavirtDisplay's createColorElementWithDepthAndEDR and
 * createTimingElementWithDimensionsAndRate write both; createDisplayAttributes reads the
 * timing ID at +0x10 back for set_digital_out_mode); IOAVVideoTimingData is still 0x50
 * bytes with width +0x08, height +0x28 and refresh 16.16 at +0x38, each required non-zero
 * (IOAVVideoTimingElement::initWithData, identical in 13.5 and 27). */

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
	OSDictionary *copyProperties() const;
};

namespace {

/* The boot console's geometry, read in start() from the platform expert: what the loader
 * handed XNU in boot_args.Video (PE_current_console), under QEMU the simple-framebuffer
 * node of the tree the guest is given. */
PE_Video gConsoleVideo;
bool gHaveConsole;

/* The console frame mapped once in start_hardware() (the descriptor is kept retained
 * under the map), and the 16 ms retire timer of the swap engine. */
IOMemoryDescriptor *gConsoleDesc;
IOMemoryMap *gConsoleMap;
IOTimerEventSource *gRetireTimer;

/* The mode WindowServer composes at: the console's size, always, without dtvfbmodes=1.  Frames
 * are written to the top-left gActiveW x gActiveH of the console frame, at its own pitch. */
uint32_t gActiveW, gActiveH;

/* dtvfbmodes=1 (it needs dtvfbmode=1): several modes on one HDMI signal.  The table is
 * dtv_modes.c's; a mode smaller than the console is scaled to the panel by the HVS
 * (dtvHvsScale), and the console's own mode is the firmware's display list, untouched.
 *
 * Locking: the family's work loop.  Everything that presents (swap_begin_gated, the retire
 * timer, so dtvPresent and the cursor) runs with its gate held, and dtvPresent holds it until the
 * copy is done, the GPU's included.  A switch runs through IOWorkLoop::runAction, which takes the
 * same recursive gate: no frame is being copied while the mode changes, and no frame sees half
 * of a change.  It sleeps with the gate held, two frames as a rule and 200 ms at most. */
bool gModesOn;
struct dtv_modes gModes;
uint32_t gActiveID;
bool gModesTesting;              /* dtvfbmodes_test has the plane: WindowServer waits */
uint32_t gModesTestID;           /* dtvfbmodes_test=ID, 0 = no test */
thread_call_t gModesTestCall;
volatile bool gModesTestStop;
/* The rectangle of the panel macOS drew the last picture for (unaligned in the request), and the
 * size the HVS refused last. */
struct { int32_t x, y; uint32_t w, h; } gPictureRect;
uint32_t gRefusedW, gRefusedH;
/* dtvfbmodes=2, or dtvfbmodes=1 dtvunderscan=1: System Settings > Displays > Underscan slider. */
bool gUnderscanOn;
bool gUnderscanActive;
struct dtv_rect gUnderscanRect;
uint32_t gUnderscanSrcW, gUnderscanSrcH;
struct dtv_rect gUnderscanRefused;
uint32_t gUnderscanRefusedSrcW, gUnderscanRefusedSrcH;
uint32_t gUnderscanArmSeq;
bool gUnderscanLogPending;
enum { kModesTestAtMs = 60000, kModesTestHoldMs = 5000, kModesTestRestores = 3 };

/* The two power states registered with registerPowerDriver(), as APD does: off, on. */
IOPMPowerState gDtvPowerStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn,
	    0, 0, 0, 0, 0, 0, 0, 0 },
};

/* Present counters: the first presents are logged, then one line every 60, never every
 * frame; a pixel format we do not convert is logged once. */
uint32_t gPresents;
uint32_t gSwapsTaken; /* swaps taken off the queue by swap_begin_gated (diagnostic) */
bool gUnknownFormatLogged;

/* dtvquiet=1, read once in start_hardware, off by default: the swap and present lines keep
 * the first 8 and then the powers of two of their count (dtvFbQuietLine).  The kernel's own
 * lines are osfmk/kern/dtv_quiet.c's; the kext reads the argument itself and cannot include
 * the kernel's header. */
bool gFbQuiet;

/* dtvswapexact=N, read once in start_hardware (night lot A).  0, the default: the engine as it
 * was, no line more.  1: AppleParavirtDisplay's completion — a swap that presents nothing on
 * layer 0 completes at once and the next one is taken in the same call, the retire tick
 * completes only the swap it presented — and the measure below.  2: the engine as it was, with
 * the measure.  The measure's lines start "DtvMobileFramebuffer: swapexact" and are limited per
 * kind (dtvSwapLogDue).  Any other value is taken as 0. */
enum {
	kSwapExactComplete = 1u,
	kSwapExactMeasure  = 2u,
};
uint32_t gSwapExact;
uint8_t *gPresentedSwap;      /* the swap presented and waiting for its retire tick, or NULL */
uint32_t gPresentedID;
uint64_t gPresentedAt;        /* mach_absolute_time() of its present */
uint32_t gSwapBeginDepth;     /* re-entry guard of the exact swap_begin_gated loop */
uint32_t gLastCompletedSeen;  /* kFB_LastCompleted after our last swap_complete_gated */
bool gHaveLastCompleted;
uint32_t gWaitingID;          /* an older swap still waiting for its signal, 0 = none */
uint64_t gWaitingSince;
bool gBacklog;                /* two swaps or more were queued at the last take */
/* Per kind: how many times it happened, for dtvSwapLogDue. */
uint32_t gLogOvertake, gLogWaiting, gLogWaited, gLogBacklog, gLogBackward, gLogLateRetire,
    gLogRetireOther, gLogRetireGone, gLogReentry, gLogImmediate;

/* dtvfbcursor=1, read once in start_hardware (lot A, m27-mu-54): a hardware cursor plane.  We
 * publish CursorPlane = 1 as AppleParavirtDisplay does, a swap that carries only the cursor
 * completes at once (the dtvswapexact=1 loop), and the cursor image macOS hands us on layer 1
 * is blended at macOS's position onto the console frame, over the layer 0 copy; a cursor
 * change without a new layer 0 frame restores the pixels the cursor covered (save-under) and
 * blends it again, without recopying the frame.  Nothing else is drawn. */
bool gFbCursor;
enum { kCursorMax = 256 }; /* the largest cursor image kept, in pixels per side */
uint32_t *gCursorPixels;    /* kCursorMax x kCursorMax, premultiplied BGRA words */
uint32_t *gCursorSave;      /* the console pixels under the drawn cursor */
uint32_t gCursorW, gCursorH;
int32_t gCursorX, gCursorY;
bool gCursorVisible, gHaveCursorImage;
IOSurface *gCursorSurface; /* compared only, never dereferenced outside a swap */
uint32_t gCursorSurfaceID, gCursorLockSeed, gCursorUnlockSeed;
bool gCursorSaveValid;
uint32_t gCursorSaveX, gCursorSaveY, gCursorSaveW, gCursorSaveH;
uint32_t gCursorMoves, gLogCursorImage, gLogCursorHide, gLogCursorMoves, gLogCursorEarly;
bool gCursorFormatLogged;
bool gPresentCopied; /* the last dtvPresent rewrote the console frame (the cursor is gone) */

/* dtvfbcost=N: what a present costs, one line every N seconds while frames come (dtvCostSay).
 * Sums of mach_absolute_time() ticks since the last line; all of it on the family's work loop. */
uint32_t gFbCost;
/* Boot argument dtvfbpace=1: a frame's period runs from the end of the frame before (dtvArmRetire). */
bool gFbPace;
uint64_t gRetiredAt; /* mach_absolute_time() at which the last frame's swap completed */
uint32_t gCostPresents;    /* presents that copied */
uint64_t gCostSince;       /* when the last line was said */
uint64_t gCostMap;         /* prepare() and the map of the surface */
uint64_t gCostGrid;        /* the 1024 sampled pixels */
uint64_t gCostCopy;        /* the copy into the console frame */
uint64_t gCostUnmap;       /* the map's release and complete() */
uint64_t gCostHeld;        /* a frame's swap taken, to its completion */
uint64_t gCostAway;        /* that completion, to the next frame's swap taken */
uint32_t gCostAwayMax;     /* the longest of these, in microseconds */
uint64_t gFrameTakenAt;
uint64_t gFrameDoneAt;
uint32_t gCompletedLogged; /* completed swaps logged by dtvSwapComplete, at most 20 */

/* dtvfbgpu=1, read once in start_hardware: the GPU's TFU copies each BGRA frame of the
 * console's size into the console frame (the kernel's dtv_v3d_present), and the processor
 * does not.  Off by default; any other value is off.  A frame the GPU refuses or fails is
 * copied by the processor as before; after kFbGpuGiveUp failures in a row the GPU is left
 * alone for good (the kernel's GPU may be wedged: nothing is gained by trying 60 times a
 * second).  The cost line (dtvfbcost) tells the two apart at its end. */
enum { kFbGpuGiveUp = 8 };
uint32_t gFbGpu;            /* 1: on; 0: off (no argument, a bad one, or given up) */
bool gFbGpuArgSeen;         /* the argument said 1: the cost line keeps its GPU part */
uint32_t gGpuFailsInARow;   /* failures of dtv_v3d_present since the last success */
uint32_t gLogGpuFail;       /* failure lines said: the first of a run, then by decade */
uint32_t gLogGpuFirst;      /* the first GPU copies, one line each */
uint32_t gGpuPresents;      /* frames copied by the GPU */
/* dtvfbcost's GPU part: sums of nanoseconds over the frames the GPU copied since the
 * last line, and how many they were. */
uint64_t gCostGpuClean;
uint64_t gCostGpuWait;
uint64_t gCostGpuCopy;
uint32_t gCostGpuN;

/* dtvfbring=1|2, read once in start_hardware, off by default (it needs dtvfbgpu=1): the console's
 * mode is shown from three buffers of ours in turn instead of the console's frame.  A thread
 * copies a frame into a buffer the HVS neither scans nor has armed, draws the cursor on it, and
 * the HVS takes it at its next frame: nothing is written where the panel reads, and WindowServer
 * does not wait for the copy (dtv_fbring.h says why it may).  2: the GPU's jobs run beside the
 * copy too.  A smaller mode of dtvfbmodes, a frame the GPU cannot copy whole and any failure
 * go back to the console's frame, which is written as it always was.
 *
 * Locking: the family's gate, like all that presents.  The thread takes it to choose a buffer and
 * to show one, and copies without it: the frame's surface is retained and the buffer nobody's. */
enum { kRingBuffers = 3, kRingWaitsMax = 200, kRingBlackAfter = 3, kRingDrawMs = 10000 };
struct DtvRingFrame {
	IOSurface *surface;       /* retained and prepared until its copy is over */
	IOMemoryDescriptor *desc; /* its memory, retained */
	uint64_t offset;
	uint32_t stride, width, height;
	uint64_t givenAt;
	uint64_t number;          /* dtvfbdamage: the frame's, else 0 */
};
struct DtvRingStep { /* what the thread keeps from one hold of the gate to the next */
	DtvRingFrame frame;
	int buffer;          /* the one to copy into, -1: none is free yet */
	uint32_t waits;      /* milliseconds waited for one */
	int error;           /* the GPU's, a BSD errno */
	bool copied;         /* by the GPU, or by the processor after it */
	uint64_t clean, wait, copy; /* nanoseconds */
	bool drawn;          /* dtvfbdamage: the GPU's jobs in it had ended when its copy began */
	uint32_t rects;      /* the pieces to copy, 0: the buffer holds the frame */
	struct dtv_fbdamage_rect rect[DTV_FBDAMAGE_RECTS];
};
uint32_t gRingArg;
bool gRingOn;
IOBufferMemoryDescriptor *gRingMemory[kRingBuffers];
uint8_t *gRingBytes[kRingBuffers];
struct dtv_fbring gRing;
DtvRingFrame gRingFrame[DTV_FBRING_FRAMES];
thread_call_t gRingCall;
IOService *gRingService;    /* the framebuffer, for DtvShownSurfaces */
int gRingFront = -1;        /* the buffer shown or armed last, -1: the console's frame */
uint32_t gRingShown;        /* frames shown from the ring */
uint32_t gCostRingShown, gCostRingReplaced, gCostRingForgotten, gCostRingWaits;
uint32_t gCostRingEarly;    /* frames the GPU still drew when they were given */
uint32_t gLogRingLate;      /* frames given up on */
uint64_t gCostRingAge;      /* from given to armed */
/* Whether WindowServer keeps what dtv_fbring.h rests on: the surfaces of the last frames given,
 * only compared, and how many frames came in the surface of the frame just before (it would have
 * been drawn while it was shown, and copied), of two before, of three before, or in another. */
enum { kRingPast = 3 };
const void *gRingPast[kRingPast];
uint32_t gCostRingAgain[kRingPast + 1];
/* dtvfbdamage=1|2, read with dtvfbring, off by default: only the part of a frame that the buffer
 * does not hold yet is copied (dtv_fbdamage.h).  2: the buffer is then compared whole with the
 * frame, by the processor, which is slow: to prove it on the board, not for every day.  Under the
 * family's gate, but for the thread's copy, which has its rectangles in its step. */
uint32_t gFbDamage;
struct dtv_fbdamage gDamage;
uint32_t gDamageWrong;      /* the comparisons that found a difference */
uint64_t gCostPixels;       /* the pixels copied for the frames shown */

/* Q168: the last surface actually copied, with its ID, its lock/unlock seeds and the sum
 * of the 1024 sampled pixels — a present carrying all of them again is unchanged, so its
 * copy is skipped (gSkipped counts them).  The all-black state of the last measured
 * present, to log every black <-> non-black transition. */
uint32_t gSkipped;
IOSurface *gLastSurface;
uint32_t gLastSurfaceID;
uint32_t gLastLockSeed;
uint32_t gLastUnlockSeed;
uint32_t gLastSampleSum;
bool gHaveBlackState;
bool gLastAllBlack;

/* Q168: the last accessibility color matrix taken through slot 343 (swap_set_color_matrix),
 * kept as a display with no hardware matrix keeps it; the first one received is logged
 * once (gAccessibilityMatrixLogged), not on every call. */
bool gAccessibilityMatrixLogged;
uint64_t gAccessibilityMatrix[3][3];
uint64_t gAccessibilityFunction;
uint32_t gAccessibilityLayer;

/* The IOAV element objects of the announced mode (of each with dtvfbmodes=1), kept retained for
 * the display's lifetime as APD keeps them in its fields (L9b). */
IOAVVideoColorElement *gColorElement;
IOAVVideoTimingElement *gTimingElement[DTV_MODES_MAX];
OSArray *gColorObjs;

/* The EDID of our panel, published as IODisplayEDID with dtvfbuuid=2 (night lot A, Q182): an
 * EDID 1.4 base block, ours to choose, matching what the display service already announces —
 * vendor "DTV", product 1, serial 1, week 1 of 2026, digital 8 bits per colour, 29 x 18 cm,
 * gamma 2.2, sRGB primaries and default colour space, and one detailed timing, 1280x800 with
 * CVT reduced blanking (71.00 MHz, 1440 x 823 total, 59.91 Hz, hsync +, vsync -), then the name
 * "DarwinTV".  No extension block. */
constexpr uint8_t kDtvEdid[128] = {
	/* 0x00 header */
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
	/* 0x08 vendor "DTV" (5-bit letters, big-endian), product 1, serial 1 */
	0x12, 0x96, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
	/* 0x10 week 1, year 2026 (1990 + 36), version 1.4 */
	0x01, 0x24, 0x01, 0x04,
	/* 0x14 digital 8 bpc, 29 x 18 cm, gamma 2.2, features: sRGB default, preferred timing
	 * native */
	0xa0, 0x1d, 0x12, 0x78, 0x06,
	/* 0x19 chromaticity: R 0.64/0.33, G 0.30/0.60, B 0.15/0.06, W 0.3127/0.329 (10 bits) */
	0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54,
	/* 0x23 no established timings; 0x26 eight unused standard timings */
	0x00, 0x00, 0x00,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	/* 0x36 detailed timing: 7100 x 10 kHz; 1280 + 160 blank; 800 + 23 blank; h front 48, sync
	 * 32; v front 3, sync 6; 290 x 180 mm; digital separate sync, h+, v- */
	0xbc, 0x1b, 0x00, 0xa0, 0x50, 0x20, 0x17, 0x30, 0x30, 0x20, 0x36, 0x00,
	0x22, 0xb4, 0x10, 0x00, 0x00, 0x1a,
	/* 0x48 display product name "DarwinTV" */
	0x00, 0x00, 0x00, 0xfc, 0x00, 'D', 'a', 'r', 'w', 'i', 'n', 'T', 'V', 0x0a, 0x20, 0x20,
	0x20, 0x20,
	/* 0x5a, 0x6c two dummy descriptors */
	0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00,
	/* 0x7e no extension, 0x7f checksum */
	0x00, 0x38,
};

constexpr unsigned
dtvByteSum(const uint8_t *bytes, unsigned count)
{
	return count == 0 ? 0u : bytes[0] + dtvByteSum(bytes + 1, count - 1);
}
static_assert((dtvByteSum(kDtvEdid, sizeof(kDtvEdid)) & 0xffu) == 0,
    "the EDID's 128 bytes must sum to 0 modulo 256");

/* Small property helpers for the dictionaries announced on the display service. */
void
dtvDictSetString(OSDictionary *dict, const char *key, const char *value)
{
	OSString *s = OSString::withCString(value);
	if (s != nullptr) {
		dict->setObject(key, s);
		s->release();
	}
}

void
dtvDictSetNumber(OSDictionary *dict, const char *key, uint64_t value, unsigned int bits)
{
	OSNumber *n = OSNumber::withNumber(value, bits);
	if (n != nullptr) {
		dict->setObject(key, n);
		n->release();
	}
}

void
dtvDictSetBool(OSDictionary *dict, const char *key, bool value)
{
	dict->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse);
}

void
dtvSetNumberProp(IORegistryEntry *entry, const char *key, uint64_t value, unsigned int bits)
{
	OSNumber *n = OSNumber::withNumber(value, bits);
	if (n != nullptr) {
		entry->setProperty(key, n);
		n->release();
	}
}

/* Call counters of the slots the brief logs the first calls of. */
uint32_t gPureCalls[9];
uint32_t gSlotCalls[15];
enum {
	kPure318, kPure320, kPure361, kPure362, kPure428, kPure429, kPure462, kPure463, kPure470
};
enum {
	kSlot272, kSlot288, kSlot291, kSlot294, kSlot315, kSlot363, kSlot364, kSlot365, kSlot409,
	kSlot410, kSlot411, kSlot417, kSlot472, kSlot473, kSlot474
};

bool
noteCall(uint32_t *counter, uint32_t limit)
{
	return (*counter)++ < limit;
}

/* dtvswapexact's rate limit: the first 8 events of a kind, then the 16th, 32nd, 64th... */
bool
dtvSwapLogDue(uint32_t *counter)
{
	uint32_t n = ++*counter;
	return n <= 8 || (n & (n - 1)) == 0;
}

/* Wrap-safe order of two swap IDs (the family's counter wraps from UINT32_MAX to 1). */
bool
dtvSwapBefore(uint32_t a, uint32_t b)
{
	return (int32_t)(a - b) < 0;
}

uint32_t
dtvSwapID(const uint8_t *req)
{
	return *(const uint32_t *)(req + kSwap_ID);
}

uint64_t
dtvMsSince(uint64_t then)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - then, &ns);
	return ns / 1000000;
}

/* A TAILQ of swap requests (head at self + head, link at kSwap_TqeNext): how many entries
 * (at most 64 are walked), and the oldest ID among those older than `than` (0 when none). */
uint32_t
dtvSwapListOlder(const uint8_t *self, uint32_t head, uint32_t than, uint32_t *older,
    uint32_t *oldest)
{
	uint32_t count = 0;
	*older = 0;
	*oldest = 0;
	for (const uint8_t *it = *(uint8_t *const *)(self + head); it != nullptr && count < 64;
	    it = *(uint8_t *const *)(it + kSwap_TqeNext)) {
		uint32_t id = dtvSwapID(it);
		count++;
		if (dtvSwapBefore(id, than)) {
			if (*older == 0 || dtvSwapBefore(id, *oldest)) {
				*oldest = id;
			}
			(*older)++;
		}
	}
	return count;
}

/* Whether a TAILQ of swap requests holds the swap `id` (at most 64 entries are walked). */
bool
dtvSwapListHas(const uint8_t *self, uint32_t head, uint32_t id)
{
	uint32_t count = 0;
	for (const uint8_t *it = *(uint8_t *const *)(self + head); it != nullptr && count < 64;
	    it = *(uint8_t *const *)(it + kSwap_TqeNext), count++) {
		if (dtvSwapID(it) == id) {
			return true;
		}
	}
	return false;
}

/* The first 8 calls of a pure slot: the slot, Apple's name for it (kc-vma2-27.2.1.bin) and
 * the raw arguments the generic signature received in x1..x7. */
void
logPureCall(uint32_t index, unsigned slot, const char *appleName, uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	if (noteCall(&gPureCalls[index], 8)) {
		IOLog("DtvMobileFramebuffer: pure slot %u %s args %llx %llx %llx %llx %llx %llx %llx\n",
		    slot, appleName, (unsigned long long)a1, (unsigned long long)a2,
		    (unsigned long long)a3, (unsigned long long)a4, (unsigned long long)a5,
		    (unsigned long long)a6, (unsigned long long)a7);
	}
}

/* The first 4 calls of an overridden non-pure slot. */
void
logSlotCall(uint32_t index, unsigned slot, const char *appleName, uint64_t a1, uint64_t a2)
{
	if (noteCall(&gSlotCalls[index], 4)) {
		IOLog("DtvMobileFramebuffer: slot %u %s args %llx %llx\n",
		    slot, appleName, (unsigned long long)a1, (unsigned long long)a2);
	}
}

} /* anonymous namespace */

/* One of the slots whose Apple implementation is a *local* symbol (kc-vma2-27.2.1.bin): the
 * placer of tools/prelink binds only the kernel's exports and the closure's external symbols,
 * so a reference by name to such a local method is refused.  In 27 these are the inline
 * virtuals of Apple's IOMobileFramebuffer.h / IOMobileFramebufferLegacy.h: every kext that
 * emits the vtable carries its own local copy (IOMobileGraphicsFamily one, AppleParavirtDisplay
 * another, with the same code except slot 357, which APD's copy reaches through
 * default_current_absolute_time(), and slot 419, which APD overrides).  90 slots of the
 * generated header are local; five of them (272, 288, 363, 364, 365) have their own body
 * below, the 85 others are this stub: it logs its first 8 calls with the slot, Apple's name
 * and the raw arguments, and returns AppleParavirtDisplay's answer. */
#define DTV_LOCAL_SLOT(N) \
	uint64_t __kexthdr_slot_##N(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, \
	    uint64_t) APPLE_KEXT_OVERRIDE;

#define DTV_LOCAL_SLOT_RET(N, NAME, RET) \
uint64_t \
DtvMobileFramebuffer::__kexthdr_slot_##N(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, \
    uint64_t a5, uint64_t a6, uint64_t a7) \
{ \
	static uint32_t calls; \
	if (calls++ < 8) { \
		IOLog("DtvMobileFramebuffer: slot %u %s args %llx %llx %llx %llx %llx %llx %llx\n", \
		    N, NAME, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, \
		    (unsigned long long)a4, (unsigned long long)a5, (unsigned long long)a6, \
		    (unsigned long long)a7); \
	} \
	(void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7; \
	return (RET); \
}
/* AppleParavirtDisplay's own answer for each of these slots (its copy of the inline,
 * kc-vma2-27.2.1.bin): "this" where the body is a bare ret, which leaves x0 (this) in the
 * return register (the family reads some of them as booleans); kIOReturnUnsupported where
 * the body answers it without touching any buffer, so WindowServer does not parse zero bytes
 * as data. */
#define DTV_LOCAL_SLOT_IMPL(N, NAME) DTV_LOCAL_SLOT_RET(N, NAME, 0)
#define DTV_APD_RET ((uint64_t)(uintptr_t)this)
#define DTV_UNSUPPORTED ((uint64_t)0xe00002c7)

class DtvMobileFramebuffer : public IOMobileFramebufferLegacy
{
	OSDeclareDefaultStructors(DtvMobileFramebuffer);

public:
	/* The ten slots of the IOService range Apple's IOMobileFramebufferLegacy overrides
	 * (kc-vma2-27.2.1.bin, the root_overrides of the generated header, the same ten as in
	 * 13.5): tools/kexthdr check wants each of them ours.  Each override calls the parent's:
	 * under -fapple-kext a qualified virtual call loads the slot from Apple's
	 * IOMobileFramebufferLegacy vtable (__ZTV25IOMobileFramebufferLegacy), so it reaches
	 * Apple's method, as the qualified calls of the parent's placeholders below do. */
	void free() APPLE_KEXT_OVERRIDE;
	bool init(OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    IOUserClient **handler) APPLE_KEXT_OVERRIDE;
	IOReturn setPowerState(unsigned long powerStateOrdinal,
	    IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	/* The non-pure slots with a body of ours (kc-vma2-27.2.1.bin); the names are the
	 * generated header's.  272, 288 and 363-365 are local inlines (see DTV_LOCAL_SLOT);
	 * the others are exported methods AppleParavirtDisplay overrides, plus 315. */
	uint64_t __kexthdr_slot_272(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IOMobileFramebuffer::has_multiple_dcp(bool*, bool*) */
	uint64_t __kexthdr_slot_288(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* wait_for_start_complete() */
	uint64_t __kexthdr_slot_291(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* set_digital_out_mode(unsigned, unsigned) */
	uint64_t __kexthdr_slot_294(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* get_dot_pitch(unsigned*) */
	uint64_t __kexthdr_slot_315(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* add_notification(type, IOMFBNotifyRequest*, args*) */
	uint64_t __kexthdr_slot_343(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* swap_set_color_matrix(IOMFBColorFixedMatrix*, IOMFBColorMatrixFunction, unsigned) */
	uint64_t __kexthdr_slot_363(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* display_width() const */
	uint64_t __kexthdr_slot_364(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* display_height() const */
	uint64_t __kexthdr_slot_365(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* get_display_size(unsigned*, unsigned*) const */
	uint64_t __kexthdr_slot_409(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* start_hardware() */
	uint64_t __kexthdr_slot_410(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* stop_hardware_gated() */
	uint64_t __kexthdr_slot_411(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* swap_begin_gated() */
	uint64_t __kexthdr_slot_417(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* verify_swap(IOMFBSwapIORequest*) */
	uint64_t __kexthdr_slot_472(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* swap_layer_map(IOMFBSwapIORequest*, unsigned) */
	uint64_t __kexthdr_slot_473(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* surface_layer_map(DisplayedData*, unsigned, IOSurface*) */
	uint64_t __kexthdr_slot_474(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* surface_layer_unmap(DisplayedData*, unsigned) */

	/* The nine pure slots of IOMobileFramebufferLegacy (kc-vma2-27.2.1.bin); a subclass must
	 * implement every one of them.  13.5's 315, 317, 347, 348, 399, 400, 428, 429 and 435. */
	uint64_t __kexthdr_pure_318_set_notify_tag_mask_gated(uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_320_supported_frame_info(uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_361_factory_portal(uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_362_executeFactoryConfigurations_gated(uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_428_set_frame_info_notification_state_gated(uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_429_do_swap_info_notify_gated(uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_462_notify_swap_done_gated(uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_463_notify_crc_ready_gated(uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_470_are_timings_enabled(uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;

	/* The other 85 slots whose Apple implementation is local (see the macros above): the
	 * placer cannot bind them by name, so they are ours.  Apple's names, kc-vma2-27.2.1.bin;
	 * IOMobileFramebuffer:: or IOMobileFramebufferLegacy:: as the generated header says. */
	DTV_LOCAL_SLOT(273); /* IOMobileFramebuffer::get_dcp_rolename(char*, unsigned) */
	DTV_LOCAL_SLOT(274); /* IOMobileFramebuffer::supports_write_debug_info() */
	DTV_LOCAL_SLOT(319); /* IOMobileFramebuffer::resend_notify_tag_mask_gated() */
	DTV_LOCAL_SLOT(326); /* swap_cancel_all_get_current(unsigned*) */
	DTV_LOCAL_SLOT(327); /* swap_get_current(unsigned*) */
	DTV_LOCAL_SLOT(332); /* set_block(...) */
	DTV_LOCAL_SLOT(333); /* get_block(...) const */
	DTV_LOCAL_SLOT(334); /* abort_block(task*, unsigned) const */
	DTV_LOCAL_SLOT(335); /* get_buf_block(...) */
	DTV_LOCAL_SLOT(336); /* start_task(task*, unsigned, IOMFBBigBlock*) */
	DTV_LOCAL_SLOT(337); /* abort_task(task*, unsigned) */
	DTV_LOCAL_SLOT(338); /* check_task_status(task*, unsigned, IOMFBBigBlock*) */
	DTV_LOCAL_SLOT(339); /* get_block_size(task*, unsigned, unsigned*) */
	DTV_LOCAL_SLOT(340); /* create_gain_map(...) */
	DTV_LOCAL_SLOT(341); /* IOMobileFramebuffer::set_gain_map_cap_buffer(...) */
	DTV_LOCAL_SLOT(342); /* IOMobileFramebuffer::create_lpr_metadata(...) */
	DTV_LOCAL_SLOT(357); /* get_current_absolute_time() const */
	DTV_LOCAL_SLOT(358); /* IOMobileFramebuffer::get_lpr_frame_timestamp() */
	DTV_LOCAL_SLOT(366); /* get_link_quality() */
	DTV_LOCAL_SLOT(367); /* IOMobileFramebuffer::protection_bits() */
	DTV_LOCAL_SLOT(368); /* IOMobileFramebuffer::check_drm(IOSurface*) */
	DTV_LOCAL_SLOT(369); /* IOMobileFramebuffer::global_index() const */
	DTV_LOCAL_SLOT(370); /* IOMobileFramebuffer::get_second_external_state() */
	DTV_LOCAL_SLOT(371); /* IOMobileFramebuffer::get_clamshell_state(bool) */
	DTV_LOCAL_SLOT(372); /* IOMobileFramebuffer::set_clamshell_state(unsigned) */
	DTV_LOCAL_SLOT(373); /* IOMobileFramebuffer::get_ap_shared_disp_state() */
	DTV_LOCAL_SLOT(374); /* IOMobileFramebuffer::get_ap_soft_power_state() */
	DTV_LOCAL_SLOT(375); /* IOMobileFramebuffer::set_power_on_pending() */
	DTV_LOCAL_SLOT(376); /* IOMobileFramebuffer::is_power_on_pending() */
	DTV_LOCAL_SLOT(377); /* IOMobileFramebuffer::ap_power_debug_trace(...) */
	DTV_LOCAL_SLOT(378); /* IOMobileFramebuffer::get_ap_power_debug_trace(...) const */
	DTV_LOCAL_SLOT(379); /* initIOAVHandlerInternalDisplay() */
	DTV_LOCAL_SLOT(380); /* getDisplayedDataAP() const */
	DTV_LOCAL_SLOT(381); /* is_dual_pipe_config() */
	DTV_LOCAL_SLOT(385); /* need_swap_notify() */
	DTV_LOCAL_SLOT(386); /* getTiledDisplayInfo(IOMFB_TiledDisplayInfo*) */
	DTV_LOCAL_SLOT(387); /* flush_rtps() const */
	DTV_LOCAL_SLOT(388); /* aot_enabled() */
	DTV_LOCAL_SLOT(389); /* vmaod_enabled() */
	DTV_LOCAL_SLOT(390); /* in_sleep_media(bool) */
	DTV_LOCAL_SLOT(391); /* on_swap_queued() */
	DTV_LOCAL_SLOT(392); /* delete_gain_map(unsigned) */
	DTV_LOCAL_SLOT(393); /* flush_cached_state() */
	DTV_LOCAL_SLOT(394); /* set_corner_temps_gated(int const*) */
	DTV_LOCAL_SLOT(395); /* set_postblend_scale_gated(int) */
	DTV_LOCAL_SLOT(396); /* set_color_filter_scale_gated(int) */
	DTV_LOCAL_SLOT(397); /* set_brightness_gated(int) */
	DTV_LOCAL_SLOT(398); /* set_thermal_throttle_cap_gated(unsigned) */
	DTV_LOCAL_SLOT(399); /* update_bic_gated() */
	DTV_LOCAL_SLOT(400); /* update_lac_gated() */
	DTV_LOCAL_SLOT(401); /* reset_lah_gated() */
	DTV_LOCAL_SLOT(402); /* reset_vsh_comp() */
	DTV_LOCAL_SLOT(403); /* test_control_gated(unsigned long long const*, unsigned) */
	DTV_LOCAL_SLOT(404); /* disable_calibration_gated(bool) */
	DTV_LOCAL_SLOT(405); /* absolute_time_to_ns(unsigned long long, unsigned long long*) const */
	DTV_LOCAL_SLOT(406); /* ns_to_absolute_time(unsigned long long, unsigned long long*) const */
	DTV_LOCAL_SLOT(407); /* presentation_time_feedback(double) */
	DTV_LOCAL_SLOT(415); /* swap_begin_async_gated() */
	DTV_LOCAL_SLOT(419); /* do_power_state_change_gated() */
	DTV_LOCAL_SLOT(424); /* system_will_sleep() */
	DTV_LOCAL_SLOT(426); /* printDisplayRegs() */
	DTV_LOCAL_SLOT(430); /* do_crc_notify(SwapInfoBlob*) */
	DTV_LOCAL_SLOT(441); /* isEdgeAlphaEnabled_gated(__VideoDestEdgeAlpha const*) const */
	DTV_LOCAL_SLOT(442); /* recordQoSStats(IOMFBSwapInfo*) */
	DTV_LOCAL_SLOT(443); /* computeCanPowerGateDCS(IOMFBSwapIORequest*) */
	DTV_LOCAL_SLOT(445); /* isReplaying() const */
	DTV_LOCAL_SLOT(446); /* idlePowerGatingSequenceStartedOrEnded_gated() */
	DTV_LOCAL_SLOT(448); /* display_edr_factor_changed(float) */
	DTV_LOCAL_SLOT(449); /* set_adaptive_sync_params(unsigned, unsigned, bool) */
	DTV_LOCAL_SLOT(450); /* set_external_genlock_gated(bool, unsigned) */
	DTV_LOCAL_SLOT(451); /* set_temperature_compensation_state_gated(bool) */
	DTV_LOCAL_SLOT(452); /* set_daemon_state_gated(bool) */
	DTV_LOCAL_SLOT(453); /* set_od_threshold_gated(int) */
	DTV_LOCAL_SLOT(454); /* set_vsh_phase_gated(IOMFB_VSH_Phase_Type, u64, IOMFB_VSH_Forced_Event_Type) */
	DTV_LOCAL_SLOT(455); /* reset_core_analytics_data_gated(IOMFBCoreAnalyticsDataType) */
	DTV_LOCAL_SLOT(456); /* set_aot_1Hz_optimization_features_gated(...) */
	DTV_LOCAL_SLOT(457); /* is_ready_to_notify_power_on() const */
	DTV_LOCAL_SLOT(461); /* finfo_support_io_shared_queue() */
	DTV_LOCAL_SLOT(466); /* keep_swaps_on_disconnect() */
	DTV_LOCAL_SLOT(467); /* computeAndVerifyFinalSubtitleRegions_gated(IOMFBSwapIORequest*) */
	DTV_LOCAL_SLOT(475); /* handle_slp_media_brightness_update() */
	DTV_LOCAL_SLOT(476); /* trigger_fdr_loader() */
	DTV_LOCAL_SLOT(477); /* set_profile() */
	DTV_LOCAL_SLOT(478); /* prepare_dcp_power_change(bool) */
	DTV_LOCAL_SLOT(480); /* trigger_pswap_dependent_thread() */
};

OSDefineMetaClassAndStructors(DtvMobileFramebuffer, IOMobileFramebufferLegacy);

/* --- the ten root slots ---------------------------------------------------------------- */

void
DtvMobileFramebuffer::free()
{
	IOMobileFramebufferLegacy::free();
}

bool
DtvMobileFramebuffer::init(OSDictionary *properties)
{
	return IOMobileFramebufferLegacy::init(properties);
}

IOReturn
DtvMobileFramebuffer::setProperties(OSObject *properties)
{
	return IOMobileFramebufferLegacy::setProperties(properties);
}

void
DtvMobileFramebuffer::systemWillShutdown(IOOptionBits specifier)
{
	IOMobileFramebufferLegacy::systemWillShutdown(specifier);
}

IOService *
DtvMobileFramebuffer::probe(IOService *provider, SInt32 *score)
{
	return IOMobileFramebufferLegacy::probe(provider, score);
}

bool
DtvMobileFramebuffer::start(IOService *provider)
{
	IOLog("DtvMobileFramebuffer: start\n");
	PE_Video video = {};
	/* The boot console's geometry (PE_Video: v_width, v_height, v_rowBytes, v_baseAddr,
	 * v_depth), as XNU's own console takes it. */
	IOReturn consoleResult = IOService::getPlatform()->getConsoleInfo(&video);
	if (consoleResult == kIOReturnSuccess) {
		gConsoleVideo = video;
		gHaveConsole = true;
	}
	IOLog("DtvMobileFramebuffer: console %lu x %lu, rowBytes %lu, base %#lx, depth %lu "
	    "(getConsoleInfo %#x)\n", video.v_width, video.v_height, video.v_rowBytes,
	    video.v_baseAddr, video.v_depth, consoleResult);
	bool started = IOMobileFramebufferLegacy::start(provider);
	IOLog("DtvMobileFramebuffer: IOMobileFramebufferLegacy::start %d\n", started);
	return started;
}

void
DtvMobileFramebuffer::stop(IOService *provider)
{
	IOMobileFramebufferLegacy::stop(provider);
}

IOWorkLoop *
DtvMobileFramebuffer::getWorkLoop() const
{
	return IOMobileFramebufferLegacy::getWorkLoop();
}

IOReturn
DtvMobileFramebuffer::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    IOUserClient **handler)
{
	char processName[256];
	proc_selfname(processName, sizeof(processName));
	IOLog("DtvMobileFramebuffer: newUserClient type %u pid %d (%s)\n",
	    type, proc_selfpid(), processName);
	IOReturn result = IOMobileFramebufferLegacy::newUserClient(owningTask, securityID, type,
	    handler);
	IOLog("DtvMobileFramebuffer: newUserClient type %u -> %#x\n", type, result);
	return result;
}

IOReturn
DtvMobileFramebuffer::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	return IOMobileFramebufferLegacy::setPowerState(powerStateOrdinal, whatDevice);
}

/* --- the non-pure slots with a body of ours ---------------------------------------------- */

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_272(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 272, IOMobileFramebuffer::has_multiple_dcp(bool*, bool*) (kc-vma2-27.2.1.bin; the
	 * inline is a bare ret, 13.5's slot 272): we answer "no" in both. */
	logSlotCall(kSlot272, 272, "has_multiple_dcp", a1, a2);
	if (a1) {
		*(bool *)a1 = false;
	}
	if (a2) {
		*(bool *)a2 = false;
	}
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_288(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 288, IOMobileFramebufferLegacy::wait_for_start_complete() (kc-vma2-27.2.1.bin,
	 * the inline answers 0; 13.5's slot 286) */
	logSlotCall(kSlot288, 288, "wait_for_start_complete", a1, a2);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_291(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 291, IOMobileFramebufferLegacy::set_digital_out_mode(timing, color)
	 * (kc-vma2-27.2.1.bin; 13.5's slot 289): the base answers kIOReturnUnsupported (L9b).
	 * We announce exactly one mode in start_hardware (timing ID 0, colour ID 0), so accept
	 * (0, 0) and refuse the rest as APD does with an unknown ID (0xe00002bc).  APD 27's
	 * createDisplayAttributes calls this slot with the IDs it gave its own elements; the IDs
	 * are only keys, so ours stay 0.  With dtvfbmodes=1 there are several timings. */
	logSlotCall(kSlot291, 291, "set_digital_out_mode", a1, a2);
	if (gModesOn) {
		/* dtvfbmodes=1: the mode of that timing ID, switched under the family's gate. */
		const struct dtv_mode *mode = dtv_modes_asked(&gModes, a1, a2);
		if (mode == nullptr) {
			IOLog("dtvfbmodes: set_digital_out_mode(%#llx, %#llx): no such mode\n",
			    (unsigned long long)a1, (unsigned long long)a2);
			return 0xe00002bc;
		}
		IOWorkLoop *loop = getWorkLoop();
		if (loop == nullptr) {
			return (uint64_t)(uint32_t)kIOReturnNotReady;
		}
		return (uint64_t)(uint32_t)loop->runAction(&dtvModesSwitchGated, this,
		    const_cast<struct dtv_mode *>(mode));
	}
	if (a1 == 0 && a2 == 0) {
		return 0;
	}
	return 0xe00002bc;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_294(uint64_t a1, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 294, IOMobileFramebufferLegacy::get_dot_pitch(unsigned*) (kc-vma2-27.2.1.bin;
	 * 13.5's slot 292) */
	logSlotCall(kSlot294, 294, "get_dot_pitch", a1, 0);
	if (a1) {
		/* 1280 pixels over an 11.3-inch panel (L9b): 1280 / 11.3 = 113. */
		*(unsigned *)a1 = 113;
	}
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_315(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 315, IOMobileFramebufferLegacy::add_notification(type, req, args)
	 * (kc-vma2-27.2.1.bin; 13.5's slot 312): the base registers the request; registering a
	 * type-0 notification does not replay the hot-plug state (L9b section 3; 27's
	 * add_notification_gated has no type-0 case either), so replay it here so a late client
	 * gets it. */
	logSlotCall(kSlot315, 315, "add_notification", a1, a2);
	uint64_t result = dtv_iomfb_add_notification(this, a1, a2, a3);
	if (a1 == 0 && result == 0) {
		/* IOMobileFramebufferLegacy::hotPlug_notify(1), by its exported name. */
		dtv_iomfb_hotPlug_notify(this, 1);
	}
	return result;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_343(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 343, IOMobileFramebufferLegacy::swap_set_color_matrix(IOMFBColorFixedMatrix*,
	 * IOMFBColorMatrixFunction, unsigned) (kc-vma2-27.2.1.bin): the base answers
	 * kIOReturnUnsupported unconditionally, and that is what WindowServer retries at
	 * ~50 Hz once the session is open — "IOMFB was not able to set accessibility matrix",
	 * 41 967 lines of m27-mu-33.harvest/log.txt from 18:28.  The user client's
	 * s_swap_set_color_matrix (selector 0x45) calls this slot with the matrix pointer
	 * (request+8, or NULL when the request's first byte has bit 0 set), the function and
	 * the layer read at +0x80/+0x84 of the 0x88-byte request.  AppleParavirtDisplay
	 * overrides this slot and answers kIOReturnSuccess after handing the matrix to the
	 * host GPU (kc-vma2-27.2.1.bin); a display with no hardware matrix keeps the matrix
	 * and answers success as well.  We keep the last matrix and answer kIOReturnSuccess;
	 * one IOLog on the first matrix received. */
	if (a1 != 0) {
		if (!gAccessibilityMatrixLogged) {
			gAccessibilityMatrixLogged = true;
			IOLog("DtvMobileFramebuffer: slot 343 swap_set_color_matrix: first matrix %p "
			    "function %#llx layer %u, kept (no hardware matrix)\n",
			    (void *)a1, (unsigned long long)a2, (unsigned)a3);
		}
		memcpy(gAccessibilityMatrix, (const void *)a1, sizeof(gAccessibilityMatrix));
		gAccessibilityFunction = a2;
		gAccessibilityLayer = (uint32_t)a3;
	}
	return 0; /* kIOReturnSuccess, as AppleParavirtDisplay answers */
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_363(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 363, IOMobileFramebufferLegacy::display_width() const (kc-vma2-27.2.1.bin, the
	 * inline reads kFB_DisplayWidth; 13.5's slot 349) */
	logSlotCall(kSlot363, 363, "display_width", a1, a2);
	return gHaveConsole ? gActiveW : 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_364(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 364, IOMobileFramebufferLegacy::display_height() const (kc-vma2-27.2.1.bin, the
	 * inline reads kFB_DisplayHeight; 13.5's slot 350) */
	logSlotCall(kSlot364, 364, "display_height", a1, a2);
	return gHaveConsole ? gActiveH : 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_365(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 365, IOMobileFramebufferLegacy::get_display_size(unsigned*, unsigned*) const
	 * (kc-vma2-27.2.1.bin, the inline stores both fields, NULL-checked; 13.5's slot 351) */
	logSlotCall(kSlot365, 365, "get_display_size", a1, a2);
	if (a1) {
		*(unsigned *)a1 = gHaveConsole ? (unsigned)gActiveW : 0;
	}
	if (a2) {
		*(unsigned *)a2 = gHaveConsole ? (unsigned)gActiveH : 0;
	}
	return 0;
}

/* Parsed EDID block 0 for dtvfbident=1: file-static to keep the ~2 KiB struct off the kernel
 * stack during start_hardware(). */
static struct dtv_edid_info gIdentEdid;

/* Announce one 1280x800 60 Hz mode on the display service, as AppleParavirtDisplay's
 * createDisplayAttributes() does (L9b section 4; in 27 the same keys, set as properties
 * before hotPlug_notify(1)): the properties are set on the service itself with setProperty,
 * so they exist when WindowServer matches.  Called at the end of start_hardware, before
 * registerService(). */
void
dtvAnnounceDisplayMode(DtvMobileFramebuffer *self)
{
	/* dtvfbmode=1: the mode of the signal the firmware drives, the console's geometry (1920x1080
	 * on the bench, the EDID's preferred mode, m27-hw-92), and the size the EDID gives, 60x34 cm,
	 * instead of the 1280x800 panel of 29x18 cm announced since the first desktop. */
	uint32_t modeW = 1280, modeH = 800, sizeW = 29, sizeH = 18;
	int fbmode = 0;

	if (PE_parse_boot_argn("dtvfbmode", &fbmode, sizeof(fbmode)) && fbmode == 1 && gHaveConsole &&
	    gConsoleVideo.v_width != 0 && gConsoleVideo.v_height != 0) {
		modeW = (uint32_t)gConsoleVideo.v_width;
		modeH = (uint32_t)gConsoleVideo.v_height;
		sizeW = 60;
		sizeH = 34;
	}
	/* dtvfbpid=1 (night lot A, Q182): the ProductID of a built-in panel in the form SkyLight
	 * 27.x decodes — a 64-bit number whose low byte is 'A' and whose next bytes are the ASCII
	 * decimal digits, little-endian; a plain number falls back to "Using Gestalt Model ID"
	 * (yzddMr6's OnePlus Pad port, NativeGopDisplay.cpp and board-header.py, BSD-2-Clause-Patent:
	 * the idea, the code is ours).  "A1" keeps our product number 1. */
	uint32_t fbpid = 0;
	bool fbpidOn = PE_parse_boot_argn("dtvfbpid", &fbpid, sizeof(fbpid)) && fbpid == 1;
	/* dtvfbident=1: read EDID block 0 before registerService() so macOS gets the monitor's own
	 * maker, product, serial, name, size and colours; absent or 0 keeps today's values bit for
	 * bit. */
	int fbident = 0;
	bool fbidentOn = PE_parse_boot_argn("dtvfbident", &fbident, sizeof(fbident)) && fbident == 1;
	const struct dtv_edid_info *edidPtr = nullptr;
	if (fbidentOn) {
		uint8_t raw[DTV_EDID_BLOCK_BYTES];
		size_t rawLen = 0u;
		int rc = dtv_edid_read(dtvEdidOps(), nullptr, raw, sizeof(raw), &rawLen);
		if (rc != DTV_EDID_OK || rawLen < DTV_EDID_BLOCK_BYTES) {
			IOLog("DtvMobileFramebuffer: dtvfbident=1: no EDID (rc %d), keeping defaults\n",
			    rc);
		} else if (!dtv_edid_parse(raw, rawLen, &gIdentEdid)) {
			IOLog("DtvMobileFramebuffer: dtvfbident=1: EDID refused (header %s, checksum %s), "
			    "keeping defaults\n", gIdentEdid.header_ok ? "ok" : "BAD",
			    gIdentEdid.checksum_ok[0] ? "ok" : "BAD");
		} else {
			edidPtr = &gIdentEdid;
		}
	}
	struct dtv_display_ident ident;
	dtv_ident_choose(&ident, edidPtr, fbidentOn, fbpidOn, sizeW, sizeH);
	sizeW = ident.width_cm;
	sizeH = ident.height_cm;
	/* DisplayAttributes, APD's keys with our values (L9b): product, sRGB chromaticity in
	 * 16.16 fixed point, size in cm (29x18, a 13.3-inch 16:10 panel), native format and
	 * precise aspect ratio 1280*65536/800 = 104857. */
	OSDictionary *attrs = OSDictionary::withCapacity(12);
	if (attrs != nullptr) {
		OSDictionary *product = OSDictionary::withCapacity(8);
		if (product != nullptr) {
			dtvDictSetString(product, "ManufacturerID", ident.manufacturer);
			if (ident.has_legacy_manufacturer_id) {
				dtvDictSetNumber(product, "LegacyManufacturerID",
				    ident.legacy_manufacturer_id, 32);
			}
			/* A non-zero product and serial (ours to choose, not a hardware
			 * fact): with 0/0 WindowServer named the display "Unknown" and
			 * MenuBarAgent refused every Control Center item with "Unknown
			 * Display ID" (desk lot D, m27-mu-37). */
			dtvDictSetNumber(product, "ProductID", ident.product_id, ident.product_id_bits);
			if (fbpidOn) {
				IOLog("DtvMobileFramebuffer: ProductAttributes ProductID %#llx (\"A1\", "
				    "64 bits, dtvfbpid=1)\n", (unsigned long long)ident.product_id);
			}
			dtvDictSetNumber(product, "SerialNumber", ident.serial_number, 32);
			if (ident.has_alphanumeric_serial) {
				dtvDictSetString(product, "AlphanumericSerialNumber",
				    ident.alphanumeric_serial);
			}
			dtvDictSetString(product, "ProductName", ident.product_name);
			dtvDictSetNumber(product, "WeekOfManufacture", ident.week_of_manufacture, 32);
			dtvDictSetNumber(product, "YearOfManufacture", ident.year_of_manufacture, 32);
			attrs->setObject("ProductAttributes", product);
			product->release();
		}
		OSDictionary *chroma = OSDictionary::withCapacity(4);
		if (chroma != nullptr) {
			const struct {
				const char *key;
				struct dtv_ident_point pt;
			} points[4] = {
				{ "Red", ident.red },
				{ "Green", ident.green },
				{ "Blue", ident.blue },
				{ "DefaultWhitePoint", ident.white },
			};
			for (unsigned i = 0; i < 4; i++) {
				OSDictionary *p = OSDictionary::withCapacity(3);
				if (p != nullptr) {
					dtvDictSetNumber(p, "X", points[i].pt.x, 32);
					dtvDictSetNumber(p, "Y", points[i].pt.y, 32);
					dtvDictSetNumber(p, "Gamma", points[i].pt.gamma, 32);
					chroma->setObject(points[i].key, p);
					p->release();
				}
			}
			attrs->setObject("Chromaticity", chroma);
			chroma->release();
		}
		if (ident.publish_top_white_point) {
			OSDictionary *wp = OSDictionary::withCapacity(3);
			if (wp != nullptr) {
				dtvDictSetNumber(wp, "X", ident.white.x, 32);
				dtvDictSetNumber(wp, "Y", ident.white.y, 32);
				dtvDictSetNumber(wp, "Gamma", ident.white.gamma, 32);
				attrs->setObject("DefaultWhitePoint", wp);
				wp->release();
			}
		}
		dtvDictSetBool(attrs, "SupportsStandby", true);
		dtvDictSetBool(attrs, "DefaultColorSpaceIsSRGB", ident.default_color_space_is_srgb);
		dtvDictSetNumber(attrs, "ContinuousFrequencySupport", 3, 32);
		dtvDictSetNumber(attrs, "MaxHorizontalImageSize", sizeW, 32);
		dtvDictSetNumber(attrs, "MaxVerticalImageSize", sizeH, 32);
		dtvDictSetNumber(attrs, "NativeFormatHorizontalPixels", modeW, 32);
		dtvDictSetNumber(attrs, "NativeFormatVerticalPixels", modeH, 32);
		dtvDictSetNumber(attrs, "PreciseAspectRatio", (uint32_t)(((uint64_t)modeW << 16) / modeH), 32);
		self->setProperty("DisplayAttributes", attrs);
		attrs->release();
	}
	if (ident.from_edid) {
		IOLog("DtvMobileFramebuffer: dtvfbident=1: %s (0x%04x) product %#llx (%u-bit) "
		    "name \"%s\" week %u year %u %ux%u cm chroma=%s srgb=%s\n",
		    ident.manufacturer, ident.legacy_manufacturer_id,
		    (unsigned long long)ident.product_id, ident.product_id_bits,
		    ident.product_name, ident.week_of_manufacture, ident.year_of_manufacture,
		    ident.width_cm, ident.height_cm,
		    ident.chromaticity_from_edid ? "edid" : "srgb",
		    ident.default_color_space_is_srgb ? "yes" : "no");
	}
	/* Transport. */
	OSDictionary *transport = OSDictionary::withCapacity(2);
	if (transport != nullptr) {
		dtvDictSetString(transport, "Upstream", "Other");
		dtvDictSetString(transport, "Downstream", "Other");
		self->setProperty("Transport", transport);
		transport->release();
	}
	/* The colour element: standard type 2, 8 bits per component, RGB encoding 0, SDR, EOTF 0,
	 * no DSC, as APD's 8-bit element (createColorElementWithDepthAndEDR, kc-vma2-27.2.1.bin),
	 * ID 0, Score 1 (L9b).  Colorimetry stays 0xa ("sRGB", matching DefaultColorSpaceIsSRGB):
	 * APD 27 passes 0x10 ("Default RGB") where APD 13.5 passed 0xa, but the enum is not
	 * renumbered (IOAVVideoColorimetryString's table is the same in both collections), so 0xa
	 * keeps its 13.5 meaning. */
	IOAVVideoColorElement *c = IOAVVideoColorElement::withCapabilities(
	    (IOAVStandardType)2, 8, (IOAVVideoPixelEncoding)0, (IOAVVideoColorDynamicRange)0,
	    (IOAVVideoColorEOTF)0, (IOAVVideoColorimetry)0xa, false, nullptr, nullptr, nullptr,
	    nullptr);
	if (c == nullptr) {
		IOLog("DtvMobileFramebuffer: IOAVVideoColorElement::withCapabilities failed\n");
		return;
	}
	*(uint64_t *)((uint8_t *)c + 0x10) = 0; /* IOAVElement ID */
	*(uint32_t *)((uint8_t *)c + 0x18) = 1; /* Score */
	gColorElement = c;
	gColorObjs = OSArray::withCapacity(1);
	if (gColorObjs != nullptr) {
		gColorObjs->setObject(0, c);
	}
	OSDictionary *cprops = c->copyProperties();
	OSArray *colorElements = OSArray::withCapacity(1);
	if (colorElements != nullptr) {
		if (cprops != nullptr) {
			colorElements->setObject(0, cprops);
			cprops->release();
		}
		self->setProperty("ColorElements", colorElements);
		colorElements->release();
	} else if (cprops != nullptr) {
		cprops->release();
	}
	/* The timing element: one mode, 1280x800 @ 60 Hz, standard type 2, timing standard 4, as
	 * APD's createTimingElementWithDimensionsAndRate (kc-vma2-27.2.1.bin).  The 0x50-byte
	 * timing data is zeroed (0x60 here); width +0x08, height +0x28, refresh 16.16 +0x38, and,
	 * new in APD 27 (APD 13.5 left it 0), height x refresh at +0x18 (the line rate, in the
	 * refresh's 16.16 unit: 800 x 60 << 16 fits in 32 bits).  With dtvfbmodes=1, one such
	 * element for each mode of the table, the console's first, its ID 0 and its Score the
	 * highest. */
	uint32_t modeCount = gModesOn ? gModes.count : 1;
	OSArray *timingElements = OSArray::withCapacity(modeCount);
	for (uint32_t i = 0; i < modeCount; i++) {
		struct dtv_mode mode = { 0, modeW, modeH, 1 };
		if (gModesOn) {
			mode = gModes.mode[i];
		}
		uint8_t data[0x60] = {};
		*(uint32_t *)(data + 0x08) = mode.width;
		*(uint32_t *)(data + 0x18) = mode.height * (60u << 16);
		*(uint32_t *)(data + 0x28) = mode.height;
		*(uint32_t *)(data + 0x38) = 60u << 16;
		if (gUnderscanOn) {
			/* After Project Malum, docs/OVERSCAN.md, MIT: field 76 (0x4c) of the 0x50-byte
			 * IOAVVideoTimingData is 1 (overscan), so IOAVVideoTimingElement publishes
			 * IsOverscanned and System Settings > Displays shows the Underscan slider. */
			*(uint32_t *)(data + 0x4c) = 1u;
		}
		IOAVVideoTimingElement *t = IOAVVideoTimingElement::withData(
		    (const IOAVVideoTimingData *)data, (IOAVStandardType)2, (IOAVVideoTimingStandard)4);
		if (t == nullptr) {
			IOLog("DtvMobileFramebuffer: IOAVVideoTimingElement::withData failed\n");
			if (i != 0) {
				continue; /* one mode less; the console's is there */
			}
			if (timingElements != nullptr) {
				timingElements->release();
			}
			return;
		}
		*(uint64_t *)((uint8_t *)t + 0x10) = mode.id; /* ID */
		*(uint32_t *)((uint8_t *)t + 0x18) = mode.score; /* Score */
		t->setColorElements(gColorObjs); /* must come before copyProperties (L9b) */
		gTimingElement[i] = t;
		OSDictionary *tprops = t->copyProperties();
		if (tprops != nullptr) {
			if (timingElements != nullptr) {
				timingElements->setObject(tprops);
			}
			tprops->release();
		}
	}
	if (timingElements != nullptr) {
		self->setProperty("TimingElements", timingElements);
		timingElements->release();
	}
	/* The mode properties: DisplayWidth / DisplayHeight 32-bit, DPTimingModeId 64-bit. */
	dtvSetNumberProp(self, "DisplayWidth", modeW, 32);
	dtvSetNumberProp(self, "DisplayHeight", modeH, 32);
	dtvSetNumberProp(self, "DPTimingModeId", 0, 64);
	IOLog("DtvMobileFramebuffer: announced mode %ux%u@60, %ux%u cm (ColorElements, TimingElements, "
	    "DisplayAttributes, Transport set)\n", modeW, modeH, sizeW, sizeH);
	/* The display's identity, with dtvfbuuid=1 (desk lot D, m27-mu-40).  WindowServer asks the
	 * framebuffer for IOMFBUUID when it opens it and, when the property is absent, CoreAnimation
	 * gives the display a uuid of its own (8859EB0C-36F6-F4E0-AFA3-E966A6EEC245 in every boot from
	 * m27-mu-28 to m27-mu-40, whatever ProductAttributes say), which MenuBarAgent then refuses
	 * with "Unknown Display ID" for every Control Center item.  Publishing it here gives every
	 * consumer one identity.  The value is ours and must never change: a persisted per-display
	 * layout is keyed by it. */
	uint32_t fbuuid = 0;
	bool haveFbuuid = PE_parse_boot_argn("dtvfbuuid", &fbuuid, sizeof(fbuuid));
	/* dtvfbuuid=XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX (m27-hw-8): that identity, as a string, and no
	 * EDID.  SkyLight gives the same display another uuid than CoreAnimation, from its attributes:
	 * -[NSScreen _UUIDString] is E1B1AA43-6A8A-285C-48B0-B9BD9DAB9A9E in MenuBarAgent (m27-hw-5,
	 * dtvscreenprobe), whose table of displays it keys, and the items of Control Center come with
	 * CoreAnimation's.  CoreAnimation takes what is published here: with SkyLight's value the two
	 * are one. */
	char given[40] = {};
	if (PE_parse_boot_arg_str("dtvfbuuid", given, sizeof(given)) && strlen(given) == 36) {
		bool good = true;
		for (unsigned i = 0; i < 36; i++) {
			bool dash = i == 8 || i == 13 || i == 18 || i == 23;
			bool hex = (given[i] >= '0' && given[i] <= '9') || (given[i] >= 'A' && given[i] <= 'F');
			good = good && (dash ? given[i] == '-' : hex);
		}
		if (good) {
			self->setProperty("IOMFBUUID", given);
		}
		IOLog("DtvMobileFramebuffer: display identity IOMFBUUID %s %s (dtvfbuuid)\n", given,
		    good ? "(36-character string)" : "refused: not an upper-case uuid");
	} else if (haveFbuuid && fbuuid == 2) {
		/* dtvfbuuid=2 (night lot A, Q182): the same identity as a 36-character string, the
		 * form Cam396's ProjectMalum publishes (malum-kext/iomfb_pi5.cpp, MIT, Cam396), with
		 * the 128-byte EDID of our panel beside it (dtvfbuuid=1's 16-byte data disabled the
		 * panel in m27-mu-48). */
		self->setProperty("IOMFBUUID", "D77D15B0-0001-4000-8000-000000000001");
		OSData *edid = OSData::withBytes(kDtvEdid, sizeof(kDtvEdid));
		if (edid != nullptr) {
			self->setProperty("IODisplayEDID", edid);
			edid->release();
		}
		IOLog("DtvMobileFramebuffer: display identity IOMFBUUID D77D15B0-0001-4000-8000-000000000001"
		    " (36-character string) and IODisplayEDID (128 bytes, DTV product 1, 1280x800, "
		    "checksum %#x) (dtvfbuuid=2)\n", kDtvEdid[127]);
	} else if (haveFbuuid && fbuuid != 0) {
		static const uint8_t identity[16] = {
			0xd7, 0x7d, 0x15, 0xb0, 0x00, 0x01, 0x40, 0x00,
			0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, /* d77d15b0-0001-4000-8000-000000000001 */
		};
		OSData *uuid = OSData::withBytes(identity, sizeof(identity));
		if (uuid != nullptr) {
			self->setProperty("IOMFBUUID", uuid);
			uuid->release();
		}
		IOLog("DtvMobileFramebuffer: display identity IOMFBUUID d77d15b0-0001-4000-8000-000000000001"
		    " (16 bytes, dtvfbuuid=1)\n");
	} else if (gUnderscanOn) {
		/* An external display needs an identity: at its start SkyLight asks it for its uniqueId, which
		 * CoreAnimation takes from IOMFBUUID, and treats one that has none as unplugged (m27-hw-215:
		 * "Display 1 setEnabled:0", a virtual display instead and no desktop; m27-hw-216, with it:
		 * the desktop). */
		self->setProperty("IOMFBUUID", "D77D15B0-0001-4000-8000-000000000001");
		IOLog("DtvMobileFramebuffer: display identity IOMFBUUID D77D15B0-0001-4000-8000-000000000001"
		    " (36-character string, dtvunderscan=1)\n");
	}
	/* The container CoreBrightness matches a display by, the same value as a string, apart
	 * (dtvfbcontainer=1): with both properties m27-mu-44/45 had the panel disabled
	 * ("Display 1 setEnabled:0") and a 1920x1080 virtual display instead (desk-d §10). */
	uint32_t fbcontainer = 0;
	if (PE_parse_boot_argn("dtvfbcontainer", &fbcontainer, sizeof(fbcontainer)) && fbcontainer != 0) {
		self->setProperty("DisplayContainerID", "D77D15B0-0001-4000-8000-000000000001");
		IOLog("DtvMobileFramebuffer: DisplayContainerID D77D15B0-0001-4000-8000-000000000001 set"
		    " (dtvfbcontainer=1)\n");
	}
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_409(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 409, IOMobileFramebufferLegacy::start_hardware() (kc-vma2-27.2.1.bin; 13.5's slot
	 * 381): IOMobileFramebufferLegacy::start() still fails ("start_hardware failed") unless
	 * it returns true.  Ours maps the boot console's frame once and starts the swap engine's
	 * retire timer, then joins the power tree like AppleParavirtDisplay::start_hardware's
	 * gated block (27: setupSharedState, the 16 ms timer, PMinit, joinPMtree through
	 * this+0x1b80, registerPowerDriver with two states). */
	logSlotCall(kSlot409, 409, "start_hardware", a1, a2);
	/* The console under QEMU is guest RAM reached through getConsoleInfo() (m5-v22e:
	 * 1280x800, v_rowBytes 5120, 32 bpp); v_baseAddr reads 0x2bf000001 there, so mask the
	 * low bits before using it as a physical address (the frame is page aligned). */
	PE_Video video = {};
	IOReturn consoleResult = IOService::getPlatform()->getConsoleInfo(&video);
	if (consoleResult == kIOReturnSuccess) {
		gConsoleVideo = video;
		gHaveConsole = true;
	}
	IOPhysicalAddress frameBase = (IOPhysicalAddress)(video.v_baseAddr & ~0xfffULL);
	IOByteCount frameLength = (IOByteCount)video.v_rowBytes * (IOByteCount)video.v_height;
	IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(frameBase, frameLength,
	    kIODirectionInOut);
	if (desc != nullptr) {
		gConsoleMap = desc->map(); /* the frame, mapped once */
		if (gConsoleMap != nullptr) {
			gConsoleDesc = desc; /* the map keeps the descriptor alive under it */
		} else {
			desc->release();
		}
	}
	IOLog("DtvMobileFramebuffer: start_hardware console %lu x %lu rowBytes %lu base %#lx, map "
	    "%p length %llu (getConsoleInfo %#x)\n", video.v_width, video.v_height,
	    video.v_rowBytes, (unsigned long)frameBase,
	    gConsoleMap != nullptr ? (void *)gConsoleMap->getAddress() : nullptr,
	    gConsoleMap != nullptr ? (unsigned long long)gConsoleMap->getSize() : 0,
	    consoleResult);
	/* The console geometry where the base reads it (APD's set_digital_out_mode block writes
	 * these, kc-vma2-27.2.1.bin; the family's swap_submit reads them too). */
	*(uint32_t *)((uint8_t *)this + kFB_DisplayWidth) = (uint32_t)video.v_width;
	*(uint32_t *)((uint8_t *)this + kFB_DisplayHeight) = (uint32_t)video.v_height;
	gActiveW = (uint32_t)video.v_width;
	gActiveH = (uint32_t)video.v_height;
	/* dtvswapexact (night lot A), off by default: 1 aligns the completion on APD's, 2 only
	 * measures; any other value leaves the engine as it was. */
	uint32_t swapExact = 0;
	if (PE_parse_boot_argn("dtvswapexact", &swapExact, sizeof(swapExact))
	    && (swapExact == kSwapExactComplete || swapExact == kSwapExactMeasure)) {
		gSwapExact = swapExact;
		IOLog("DtvMobileFramebuffer: dtvswapexact=%u: %s; \"swapexact\" lines measure the "
		    "swap queue\n", swapExact, swapExact == kSwapExactComplete
		    ? "a swap that presents nothing on layer 0 completes at once, as AppleParavirtDisplay's"
		    : "the swap engine as it was");
	}
	/* dtvfbcost=N (1 to 60), off by default: what a present costs, every N seconds (dtvCostSay). */
	uint32_t fbcost = 0;
	uint32_t pace = 0;
	if (PE_parse_boot_argn("dtvfbpace", &pace, sizeof(pace)) && pace == 1) {
		gFbPace = true;
		IOLog("DtvMobileFramebuffer: dtvfbpace=1: a frame's period runs from the end of the last one\n");
	}
	if (PE_parse_boot_argn("dtvfbcost", &fbcost, sizeof(fbcost)) && fbcost >= 1 && fbcost <= 60) {
		gFbCost = fbcost;
		IOLog("DtvMobileFramebuffer: dtvfbcost=%u: a line of what a present costs every %u s\n",
		    fbcost, fbcost);
	}
	/* dtvquiet=1, off by default: the swap and present lines keep the first 8 and then the
	 * powers of two of their count (dtvFbQuietLine). */
	uint32_t fbquiet = 0;
	if (PE_parse_boot_argn("dtvquiet", &fbquiet, sizeof(fbquiet)) && fbquiet != 0) {
		gFbQuiet = true;
		IOLog("DtvMobileFramebuffer: dtvquiet=1: swap and present lines keep the first 8, "
		      "then the powers of two\n");
	}
	/* dtvfbgpu=1, off by default: the GPU's TFU (the kernel's V3D service) copies each BGRA
	 * frame of the console's size into the console frame.  Nothing is started here: the
	 * kernel's service is up already (dtvgpu=1) or answers an errno, and the processor
	 * copies.  The line says which, once; a bad value is off. */
	uint32_t fbgpu = 0;
	if (PE_parse_boot_argn("dtvfbgpu", &fbgpu, sizeof(fbgpu)) && fbgpu == 1) {
		gFbGpu = 1;
		gFbGpuArgSeen = true;
	}
	gGpuFailsInARow = 0;
	gLogGpuFail = gLogGpuFirst = 0;
	gGpuPresents = 0;
	gCostGpuClean = gCostGpuWait = gCostGpuCopy = 0;
	gCostGpuN = 0;
	IOLog("DtvMobileFramebuffer: dtvfbgpu=%s: %s\n", gFbGpuArgSeen ? "1" : "off",
	    gFbGpu != 0 ? "a BGRA frame of the console's size is copied to the console frame by "
	    "the GPU's TFU (dtv_v3d_present), the others by the processor" :
	    PE_parse_boot_argn("dtvfbgpu", &fbgpu, sizeof(fbgpu)) ?
	    "only 1 turns it on, the processor copies" :
	    "the processor copies (dtvfbgpu=1 to have the GPU's TFU do it)");
	/* dtvfbcursor=1 (lot A, m27-mu-54), off by default: a hardware cursor plane on layer 1.
	 * CursorPlane = 1 (32-bit) is what AppleParavirtDisplay publishes and what QuartzCore reads
	 * for its hardware cursor; the two buffers are the cursor image and its save-under. */
	uint32_t fbcursor = 0;
	if (PE_parse_boot_argn("dtvfbcursor", &fbcursor, sizeof(fbcursor)) && fbcursor == 1
	    && gCursorPixels == nullptr) {
		size_t bytes = (size_t)kCursorMax * kCursorMax * sizeof(uint32_t);
		gCursorPixels = (uint32_t *)IOMalloc(bytes);
		gCursorSave = (uint32_t *)IOMalloc(bytes);
		if (gCursorPixels != nullptr && gCursorSave != nullptr) {
			gFbCursor = true;
			dtvSetNumberProp(this, "CursorPlane", 1, 32);
		} else {
			if (gCursorPixels != nullptr) {
				IOFree(gCursorPixels, bytes);
			}
			if (gCursorSave != nullptr) {
				IOFree(gCursorSave, bytes);
			}
			gCursorPixels = nullptr;
			gCursorSave = nullptr;
		}
		IOLog("DtvMobileFramebuffer: dtvfbcursor=1: %s\n", gFbCursor
		    ? "cursor plane on layer 1 (CursorPlane 1), cursor-only swaps complete at once, the "
		      "cursor image is blended at macOS's position over the console frame"
		    : "no memory for the cursor buffers, cursor plane off");
	}
	/* One composited layer beside the cursor's. Without this QuartzCore gives a film that nothing
	 * covers to a plane of the display (layer 2, m27-hw-189: "swap layers 0x5 surface0 no"), and
	 * this driver shows layer 0 and the cursor: the film played and nobody saw it. */
	if (OSDictionary *layers = OSDictionary::withCapacity(2)) {
		dtvDictSetNumber(layers, "MaxNumLayers", 1, 32);
		dtvDictSetNumber(layers, "FullFrameRequired", 0, 32);
		setProperty("IOMFBNumLayers", layers);
		layers->release();
	}
	/* The retire timer of the swap engine: 16 ms on the family's work loop, the classic
	 * timerEventSource(OSObject*, Action) form (APD's choice is the block form). */
	gRetireTimer = IOTimerEventSource::timerEventSource(this, &dtvRetireAction);
	if (gRetireTimer != nullptr) {
		getWorkLoop()->addEventSource(gRetireTimer);
		gRetireTimer->enable();
	}
	/* Power, as APD's start_hardware: PMinit, join the tree and register the two states.
	 * APD joins through its AppleARMIODevice (this+0x1b80 in 27, 0x13f8 in 13.5), NULL for
	 * us, so we join through our provider, the accelerator. */
	PMinit();
	IOService *provider = getProvider();
	if (provider != nullptr) {
		provider->joinPMtree(this);
	}
	registerPowerDriver(this, gDtvPowerStates, 2);
	/* Announce the one 1280x800 mode (DisplayAttributes, Transport, ColorElements,
	 * TimingElements, DisplayWidth/Height, DPTimingModeId) and hot-plug the display, as
	 * APD's createDisplayAttributes() then hotPlug_notify(1) (slot 382) do: this runs before
	 * registerService(), so the properties exist when WindowServer matches, and
	 * hotPlug_notify writes this+0x1dc0 = 1, which get_digital_out_state (292) returns. */
	dtvHdmiRangeStart();
	dtvModesStart();
	dtvUnderscanStart(this);
	dtvRingStart(this);
	dtvAnnounceDisplayMode(this);
	dtv_iomfb_hotPlug_notify(this, 1); /* IOMobileFramebufferLegacy::hotPlug_notify(1) */
	dtvModesTestSchedule(this);
	return 1;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_410(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 410, IOMobileFramebufferLegacy::stop_hardware_gated() (kc-vma2-27.2.1.bin; 13.5's
	 * slot 382) */
	logSlotCall(kSlot410, 410, "stop_hardware_gated", a1, a2);
	if (gRetireTimer != nullptr) {
		gRetireTimer->cancelTimeout();
		gRetireTimer->disable();
		getWorkLoop()->removeEventSource(gRetireTimer);
		gRetireTimer->release();
		gRetireTimer = nullptr;
	}
	gPresentedSwap = nullptr;
	dtvRingStop();
	dtvModesStop();
	if (gConsoleMap != nullptr) {
		gConsoleMap->release();
		gConsoleMap = nullptr;
	}
	if (gConsoleDesc != nullptr) {
		gConsoleDesc->release();
		gConsoleDesc = nullptr;
	}
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_411(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 411, IOMobileFramebufferLegacy::swap_begin_gated() (kc-vma2-27.2.1.bin; 13.5's
	 * slot 383): the base is empty, the subclass takes the queue head and presents.
	 * AppleParavirtDisplay's structure (unchanged in 27: clean_queue_gated, then
	 * update_swap_info_state_gated(req, 2), TAILQ_REMOVE, the intent test, then
	 * program_hardware_gated or dropSwap_gated) with the host GPU + fence interrupt replaced
	 * by our CPU copy + the 16 ms retire timer (section 5).  Always on the family's work
	 * loop. */
	logSlotCall(kSlot411, 411, "swap_begin_gated", a1, a2);
	if (gSwapExact == kSwapExactComplete || gFbCursor) {
		/* dtvfbcursor=1 takes the same loop: a cursor-only swap completes at once, as on
		 * AppleParavirtDisplay, whose cursor path submits no frame. */
		return dtvSwapBeginExact(this);
	}
	uint8_t *self = (uint8_t *)this;
	/* One swap in flight: APD's clean_queue_gated() refuses while kFB_CurrentSwap is set.
	 * The retire timer armed for it stays armed: it completes that swap, then calls us again
	 * for the next one.  The family calls us from swap_queue_finalize_gated for every swap
	 * WindowServer queues; cancelling the timer here left the swap in flight for ever
	 * whenever the next one was queued within 16 ms, the current swap stayed set and
	 * SkyLight's watchdog found the display "stuck after 10 s of unreadiness" (m5-v24k,
	 * m5-v24m). */
	if (*(void **)(self + kFB_CurrentSwap) != nullptr) {
		return 0;
	}
	if (!dtvCleanQueue(this)) {
		return 0;
	}
	uint8_t *req = dtvTakeHead(this);
	if (req == nullptr) {
		return 0;
	}
	if (gSwapExact != 0) {
		dtvSwapNoteTaken(this, req);
	}
	/* The intent test: APD programs when (v | 8) == 8, otherwise drops the swap (which
	 * completes it and clears the current swap), then takes the next one. */
	uint32_t intent = *(uint32_t *)(req + kSwap_Intent);
	if ((intent | 8) != 8) {
		/* dropSwap_gated(req, false), slot 434 */
		IOMobileFramebufferLegacy::__kexthdr_slot_434((uint64_t)req, 0, 0, 0, 0, 0, 0);
		return __kexthdr_slot_411(0, 0, 0, 0, 0, 0, 0);
	}
	/* Present layer 0 into the console frame. */
	uint32_t layerMask = *(uint32_t *)(req + kSwap_LayerMask);
	IOSurface *surface = *(IOSurface **)(req + kSwap_Surface0);
	uint64_t takenAt = mach_absolute_time();
	if ((layerMask & 1) != 0 && surface != nullptr) {
		dtvModesFollow(req, surface);
		dtvPresent(surface);
	}
	if (gSwapExact != 0) {
		gPresentedSwap = req; /* the swap the retire tick will complete, for the measure */
		gPresentedID = dtvSwapID(req);
		gPresentedAt = mach_absolute_time();
	}
	dtvArmRetire(takenAt);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_417(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 417, IOMobileFramebufferLegacy::verify_swap(IOMFBSwapIORequest*)
	 * (kc-vma2-27.2.1.bin; 13.5's slot 389): the base returns false, so a subclass that does
	 * not override it has every swap aborted (m5-v22e).  We accept every swap, as APD 27. */
	logSlotCall(kSlot417, 417, "verify_swap", a1, a2);
	return 1;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_472(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 472, IOMobileFramebufferLegacy::swap_layer_map(req, layer) (kc-vma2-27.2.1.bin;
	 * 13.5's slot 437): the base maps the layer's surface for DMA; we read the surface
	 * through its own memory descriptor in present() instead, so no mapping here (APD 27
	 * answers 0 too). */
	logSlotCall(kSlot472, 472, "swap_layer_map", a1, a2);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_473(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 473, IOMobileFramebufferLegacy::surface_layer_map(DisplayedData*, unsigned,
	 * IOSurface*) (kc-vma2-27.2.1.bin; 13.5's slot 438): no DMA mapping, as
	 * AppleParavirtDisplay. */
	logSlotCall(kSlot473, 473, "surface_layer_map", a1, a2);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_slot_474(uint64_t a1, uint64_t a2, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 474, IOMobileFramebufferLegacy::surface_layer_unmap(DisplayedData*, unsigned)
	 * (kc-vma2-27.2.1.bin; 13.5's slot 439): nothing to unmap, as AppleParavirtDisplay. */
	logSlotCall(kSlot474, 474, "surface_layer_unmap", a1, a2);
	return 0;
}

/* --- the retire timer and the present ---------------------------------------------------- */

/* The retire timer's action, on the family's work loop (section 5): retire the swap in
 * flight, then take the next one. */
void
dtvRetireAction(OSObject *owner, IOTimerEventSource * /*sender*/)
{
	DtvMobileFramebuffer *self = static_cast<DtvMobileFramebuffer *>(owner);
	uint8_t *bytes = (uint8_t *)self;
	uint8_t *cur = *(uint8_t **)(bytes + kFB_CurrentSwap);
	if (cur != nullptr && !dtv_fbring_may_complete(&gRing)) {
		/* dtvfbring: the frame before this one is still being copied, and WindowServer may
		 * draw in its surface once this swap completes. */
		gRetireTimer->setTimeoutUS(500);
		return;
	}
	if (gSwapExact != 0) {
		/* dtvswapexact's checks of the tick: the swap in the slot is the one taken for it,
		 * and how late the tick came (16 ms asked; the family's work loop under TCG). */
		if (cur != nullptr && (cur != gPresentedSwap || dtvSwapID(cur) != gPresentedID)) {
			if (dtvSwapLogDue(&gLogRetireOther)) {
				IOLog("DtvMobileFramebuffer: swapexact retire: the current swap %u is not the "
				    "swap %u taken for this tick; completed all the same (event %u)\n",
				    dtvSwapID(cur), gPresentedID, gLogRetireOther);
			}
		} else if (cur != nullptr) {
			uint64_t ms = dtvMsSince(gPresentedAt);
			if (ms >= 250 && dtvSwapLogDue(&gLogLateRetire)) {
				IOLog("DtvMobileFramebuffer: swapexact swap %u retired %llu ms after it was "
				    "taken (16 ms asked) (event %u)\n", gPresentedID, (unsigned long long)ms,
				    gLogLateRetire);
			}
		} else if (gPresentedSwap != nullptr && dtvSwapLogDue(&gLogRetireGone)) {
			IOLog("DtvMobileFramebuffer: swapexact retire: swap %u left the slot before its "
			    "tick (dropped or aborted by the family) (event %u)\n", gPresentedID,
			    gLogRetireGone);
		}
		gPresentedSwap = nullptr;
	}
	if (cur != nullptr) {
		dtvSwapComplete(self, "at its retire tick");
	}
	self->__kexthdr_slot_411(0, 0, 0, 0, 0, 0, 0);
}

/* --- the swap queue, shared by both forms of swap_begin_gated ----------------------------- */

/* The four drops of the family, as APD's clean_queue_gated() calls them, through the parent's
 * slots (we do not override them): dropObsoleteSwaps_gated (433) first, a non-zero return
 * refuses; then dropNoOpSwaps_gated (435), dropAbortedSwaps_gated(false) (431, a bool argument
 * new in 27, APD passes false) and dropDummySwaps_gated (436).  False when there is nothing to
 * take. */
bool
dtvCleanQueue(DtvMobileFramebuffer *self)
{
	uint8_t *bytes = (uint8_t *)self;
	if (*(void **)(bytes + kFB_QueueFirst) == nullptr) {
		return false;
	}
	if (self->IOMobileFramebufferLegacy::__kexthdr_slot_433(0, 0, 0, 0, 0, 0, 0) != 0) {
		return false;
	}
	self->IOMobileFramebufferLegacy::__kexthdr_slot_435(0, 0, 0, 0, 0, 0, 0);
	self->IOMobileFramebufferLegacy::__kexthdr_slot_431(0 /* false */, 0, 0, 0, 0, 0, 0);
	self->IOMobileFramebufferLegacy::__kexthdr_slot_436(0, 0, 0, 0, 0, 0, 0);
	return true;
}

/* The cadence of the swap and present lines under dtvquiet=1 (gFbQuiet): the first 8, then
 * the powers of two of the count — the same rule as the kernel's dtv_quiet_cadence
 * (osfmk/kern/dtv_quiet.h), repeated here because the kext cannot include that header. */
static bool dtvFbQuietLine(uint32_t n)
{
	return n <= 8u || (n & (n - 1u)) == 0u;
}

/* Take the queue's head as the current swap, as APD's swap_begin_gated: set kFB_CurrentSwap,
 * update_swap_info_state_gated(req, 2), TAILQ_REMOVE; NULL when the queue is empty. */
uint8_t *
dtvTakeHead(DtvMobileFramebuffer *self)
{
	uint8_t *bytes = (uint8_t *)self;
	uint8_t *req = *(uint8_t **)(bytes + kFB_QueueFirst);
	if (req == nullptr) {
		return nullptr;
	}
	*(void **)(bytes + kFB_CurrentSwap) = req;
	dtv_update_swap_info_state_gated(self, (IOMFBSwapIORequest *)req, 2);
	/* TAILQ_REMOVE (BSD <sys/queue.h>) with the link at req + kSwap_TqeNext / kSwap_TqePrev
	 * and the head at this + kFB_QueueFirst / kFB_QueueLast: tqe_prev and tqh_last are the
	 * ADDRESS of the previous next pointer (&tqh_first for the first element), not the
	 * previous element.  (APD 27 uses the checked form, which panics on a corrupt link.) */
	uint8_t *next = *(uint8_t **)(req + kSwap_TqeNext);
	uint8_t **prevp = *(uint8_t ***)(req + kSwap_TqePrev);
	if (next != nullptr) {
		*(uint8_t ***)(next + kSwap_TqePrev) = prevp;
	} else {
		*(uint8_t ***)(bytes + kFB_QueueLast) = prevp;
	}
	if (prevp != nullptr) {
		*prevp = next;
	}
	*(uint8_t **)(req + kSwap_TqeNext) = nullptr;
	*(uint8_t ***)(req + kSwap_TqePrev) = nullptr;
	uint32_t taken = ++gSwapsTaken;
	if (gFbQuiet ? dtvFbQuietLine(taken) : (taken <= 24 || taken % 60 == 0)) {
		IOLog("DtvMobileFramebuffer: swap #%u intent %#x layers %#x surface0 %s\n", taken,
		    *(uint32_t *)(req + kSwap_Intent), *(uint32_t *)(req + kSwap_LayerMask),
		    *(void **)(req + kSwap_Surface0) != nullptr ? "yes" : "no");
	}
	return req;
}

/* IOMobileFramebufferLegacy::swap_complete_gated() (slot 416, not overridden), which is
 * swap_complete_gated(true) in 27: notifies (notify_swap_done_gated, slot 462), releases the
 * request and its surfaces, records its ID at kFB_LastCompleted, clears the current swap and
 * wakes the queue's sleepers.  dtvswapexact: one line when the last completed ID goes back,
 * i.e. a swap completed after a newer one (OnePlus 8521b563's question; harmless here, as
 * swap_wait_gated answers by looking the swap up, see the night lot A report). */
void
dtvSwapComplete(DtvMobileFramebuffer *self, const char *how)
{
	const uint8_t *done = *(uint8_t *const *)((const uint8_t *)self + kFB_CurrentSwap);
	bool ofFrame = done != nullptr && (*(const uint32_t *)(done + kSwap_LayerMask) & 1) != 0
	    && *(IOSurface *const *)(done + kSwap_Surface0) != nullptr; /* and not the cursor's alone */

	/* dtvswapexact or dtvfbcursor: one line for each of the first 20 completed swaps, with
	 * what the swap carried and how it completed (m27-mu-56 showed no swap after #2). */
	if (gSwapExact != 0 || gFbCursor) {
		const uint8_t *cur = *(uint8_t *const *)((const uint8_t *)self + kFB_CurrentSwap);
		if (cur != nullptr && gCompletedLogged < 20) {
			gCompletedLogged++;
			uint32_t mask = *(const uint32_t *)(cur + kSwap_LayerMask);
			bool frame = (mask & 1) != 0 && *(IOSurface *const *)(cur + kSwap_Surface0) != nullptr;
			bool cursor = (mask & 2) != 0;
			IOLog("DtvMobileFramebuffer: swap %u (layers %#x, %s) completed %s (%u of the first 20)\n",
			    dtvSwapID(cur), mask, frame ? (cursor ? "frame + cursor" : "frame")
			    : (cursor ? "cursor only" : "nothing on layers 0-1"), how, gCompletedLogged);
		}
	}
	self->IOMobileFramebufferLegacy::__kexthdr_slot_416(0, 0, 0, 0, 0, 0, 0);
	if (ofFrame) {
		gRetiredAt = mach_absolute_time();
	}
	if (gFrameTakenAt != 0) { /* dtvfbcost: the frame in the slot is done with */
		gFrameDoneAt = mach_absolute_time();
		gCostHeld += gFrameDoneAt - gFrameTakenAt;
		gFrameTakenAt = 0;
	}
	if (gSwapExact == 0) {
		return;
	}
	uint32_t last = *(const uint32_t *)((const uint8_t *)self + kFB_LastCompleted);
	if (gHaveLastCompleted && dtvSwapBefore(last, gLastCompletedSeen)
	    && dtvSwapLogDue(&gLogBackward)) {
		IOLog("DtvMobileFramebuffer: swapexact completion went back from swap %u to swap %u: "
		    "a newer swap completed first (event %u)\n", gLastCompletedSeen, last, gLogBackward);
	}
	gLastCompletedSeen = last;
	gHaveLastCompleted = true;
}

/* dtvswapexact's measure of a swap just taken (both values): queued swaps older than it (the
 * family inserts some swaps at the head, queue_move_entry_gated), the backlog left behind it,
 * and an older swap still waiting for its client's signal in kFB_PendingFirst — how long it
 * waits is measured from the first take that saw it (a lower bound) to its own take, or to the
 * take that finds it gone.  One line per state change, limited by dtvSwapLogDue. */
void
dtvSwapNoteTaken(DtvMobileFramebuffer *self, const uint8_t *req)
{
	const uint8_t *bytes = (const uint8_t *)self;
	uint32_t id = dtvSwapID(req);
	uint32_t layers = *(const uint32_t *)(req + kSwap_LayerMask);
	uint32_t older = 0;
	uint32_t oldest = 0;
	uint32_t queued = dtvSwapListOlder(bytes, kFB_QueueFirst, id, &older, &oldest);
	if (older != 0 && dtvSwapLogDue(&gLogOvertake)) {
		IOLog("DtvMobileFramebuffer: swapexact swap %u (layers %#x) taken ahead of %u older "
		    "queued swap(s), the oldest %u (event %u)\n", id, layers, older, oldest, gLogOvertake);
	}
	bool backlog = queued != 0;
	if (backlog != gBacklog) {
		gBacklog = backlog;
		if (dtvSwapLogDue(&gLogBacklog)) {
			IOLog("DtvMobileFramebuffer: swapexact backlog %s: %u swap(s) still queued after "
			    "taking swap %u (event %u)\n", backlog ? "on" : "off", queued, id, gLogBacklog);
		}
	}
	if (gWaitingID != 0) {
		bool pendingStill = dtvSwapListHas(bytes, kFB_PendingFirst, gWaitingID)
		    || dtvSwapListHas(bytes, kFB_QueueFirst, gWaitingID);
		if (id == gWaitingID || !pendingStill) {
			if (dtvSwapLogDue(&gLogWaited)) {
				IOLog("DtvMobileFramebuffer: swapexact swap %u waited at least %llu ms for its "
				    "signal behind newer swaps, then was %s (event %u)\n", gWaitingID,
				    (unsigned long long)dtvMsSince(gWaitingSince),
				    id == gWaitingID ? "taken" : "dropped or aborted", gLogWaited);
			}
			gWaitingID = 0;
		}
	}
	uint32_t pendingOlder = 0;
	uint32_t pendingOldest = 0;
	uint32_t pending = dtvSwapListOlder(bytes, kFB_PendingFirst, id, &pendingOlder,
	    &pendingOldest);
	if (gWaitingID == 0 && pendingOlder != 0) {
		gWaitingID = pendingOldest;
		gWaitingSince = mach_absolute_time();
		if (dtvSwapLogDue(&gLogWaiting)) {
			IOLog("DtvMobileFramebuffer: swapexact swap %u (layers %#x) taken while the older "
			    "swap %u still waits for its signal (%u submitted, unsignalled) (event %u)\n", id,
			    layers, pendingOldest, pending, gLogWaiting);
		}
	}
}

/* dtvswapexact=1: swap_begin_gated as AppleParavirtDisplay's (L9a study, unchanged in 27):
 * while the queue gives a swap, take it; a swap whose intent refuses it is dropped; a swap with
 * a layer 0 surface is presented and keeps the slot until the 16 ms retire tick; a swap that
 * presents nothing on layer 0 (a cursor-only swap) completes at once — APD's
 * program_hardware_gated submits nothing for it and calls swap_complete_gated straight away —
 * and the next one is taken in the same call.  The loop is bounded; a call that comes back
 * into it (from inside swap_complete_gated) returns, and the outer loop goes on. */
uint64_t
dtvSwapBeginExact(DtvMobileFramebuffer *self)
{
	uint8_t *bytes = (uint8_t *)self;
	if (gSwapBeginDepth != 0) {
		if (dtvSwapLogDue(&gLogReentry)) {
			IOLog("DtvMobileFramebuffer: swapexact swap_begin_gated re-entered from its own "
			    "loop; the loop takes the next swap (event %u)\n", gLogReentry);
		}
		return 0;
	}
	gSwapBeginDepth++;
	for (uint32_t round = 0; round < 32; round++) {
		uint8_t *cur = *(uint8_t **)(bytes + kFB_CurrentSwap);
		uint8_t *head = *(uint8_t **)(bytes + kFB_QueueFirst);
		if (cur != nullptr && gFbCursor && cur == gPresentedSwap && head != nullptr
		    && (*(uint32_t *)(head + kSwap_LayerMask) & 1) == 0
		    && dtv_fbring_may_complete(&gRing)) {
			/* dtvfbcursor: a cursor-only swap waits behind the frame in the slot, whose
			 * pixels are already on the console (dtvPresent copies at take) or on their
			 * way to a buffer (dtvfbring): that frame completes now instead of at its
			 * tick, which under TCG comes seconds late, so the cursor swap is not held. */
			if (dtvSwapLogDue(&gLogCursorEarly)) {
				IOLog("DtvMobileFramebuffer: cursor swap %u waits behind presented swap %u: "
				    "that one completes early (event %u)\n", dtvSwapID(head), dtvSwapID(cur),
				    gLogCursorEarly);
			}
			gPresentedSwap = nullptr;
			dtvSwapComplete(self, "early (a cursor swap waits behind it)");
			continue;
		}
		if (cur != nullptr || !dtvCleanQueue(self)) {
			break;
		}
		uint8_t *req = dtvTakeHead(self);
		if (req == nullptr) {
			break;
		}
		dtvSwapNoteTaken(self, req);
		if ((*(uint32_t *)(req + kSwap_Intent) | 8) != 8) {
			/* dropSwap_gated(req, false), slot 434: completes it and clears the slot */
			self->IOMobileFramebufferLegacy::__kexthdr_slot_434((uint64_t)req, 0, 0, 0, 0, 0, 0);
			continue;
		}
		uint32_t layerMask = *(uint32_t *)(req + kSwap_LayerMask);
		IOSurface *surface = *(IOSurface **)(req + kSwap_Surface0);
		if ((layerMask & 1) != 0 && surface != nullptr) {
			dtvModesFollow(req, surface); /* before the cursor, placed in the picture */
		}
		bool cursorChanged = gFbCursor && dtvCursorNote(req, layerMask);
		if ((layerMask & 1) != 0 && surface != nullptr) {
			uint64_t takenAt = mach_absolute_time();
			if (gFbCost != 0) {
				gFrameTakenAt = takenAt;
				if (gFrameDoneAt != 0) {
					uint64_t away = gFrameTakenAt - gFrameDoneAt;
					uint64_t us = dtvCostMicros(away);

					gCostAway += away;
					if (us > gCostAwayMax) {
						gCostAwayMax = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
					}
				}
			}
			dtvPresent(surface);
			if (gFbCursor) {
				dtvCursorShow(gPresentCopied, cursorChanged);
			}
			gPresentedSwap = req;
			gPresentedID = dtvSwapID(req);
			gPresentedAt = mach_absolute_time();
			dtvArmRetire(takenAt);
			break;
		}
		if (cursorChanged) {
			dtvCursorShow(false, true); /* the cursor moved or changed: no frame recopied */
		}
		if (dtvSwapLogDue(&gLogImmediate)) {
			IOLog("DtvMobileFramebuffer: swapexact swap %u (layers %#x) presents nothing on "
			    "layer 0: completed at once (event %u)\n", dtvSwapID(req), layerMask,
			    gLogImmediate);
		}
		dtvSwapComplete(self, "at once (nothing on layer 0)");
	}
	/* Swaps left queued with the slot free (the bound, or dropObsoleteSwaps_gated refusing):
	 * the tick comes back for them.  A presented swap's tick is never re-armed here, which
	 * would push its completion back (m5-v24k). */
	if (*(void **)(bytes + kFB_CurrentSwap) == nullptr && *(void **)(bytes + kFB_QueueFirst) != nullptr
	    && gRetireTimer != nullptr) {
		gRetireTimer->setTimeoutMS(16);
	}
	gSwapBeginDepth--;
	return 0;
}

uint64_t
dtvCostMicros(uint64_t ticks)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000;
}

/* dtvfbcost: the line, as means over the presents since the last one.  Its times are the
 * kernel's: the serial log dates a line by when it came out, which is up to minutes later. */
void
dtvCostSay(void)
{
	uint64_t now = mach_absolute_time();
	uint64_t us = dtvCostMicros(now - gCostSince);
	uint32_t n = gCostPresents;

	if (gCostSince != 0 && us < (uint64_t)gFbCost * 1000000ull) {
		return;
	}
	if (gCostSince != 0 && n != 0) {
		/* dtvfbgpu: the GPU's part, at the END of the line (a script reading the line from
		 * its start finds what it always found): of the n presents, gCostGpuN went by the
		 * GPU, and their clean, their wait for the GPU's lock and the TFU's copy are means
		 * over those, which the kernel gives in nanoseconds, not in ticks.  Only while the
		 * argument was given and a frame went by the GPU. */
		char gpu[96];
		if (gFbGpuArgSeen && gCostGpuN != 0) {
			snprintf(gpu, sizeof(gpu), " gpu %u: clean %llu us wait %llu us copy %llu us",
			    gCostGpuN, (unsigned long long)(gCostGpuClean / 1000 / gCostGpuN),
			    (unsigned long long)(gCostGpuWait / 1000 / gCostGpuN),
			    (unsigned long long)(gCostGpuCopy / 1000 / gCostGpuN));
		} else {
			gpu[0] = '\0';
		}
		/* dtvfbdamage: how much of a frame its copy took, in the mean of the ring's. */
		char share[24] = "";
		uint64_t whole = (uint64_t)gCostRingShown * gDamage.width * gDamage.height;
		if (gFbDamage != 0 && whole != 0) {
			uint64_t tenths = gCostPixels * 1000 / whole;
			snprintf(share, sizeof(share), " share %llu.%llu%%",
			    (unsigned long long)(tenths / 10), (unsigned long long)(tenths % 10));
		}
		IOLog("DtvMobileFramebuffer: cost over %llu ms: %u presents, each map %llu us grid %llu "
		    "us copy %llu us unmap %llu us; swap held %llu us, then %llu us to the next frame "
		    "(longest %u us)%s%s\n", (unsigned long long)(us / 1000), n,
		    (unsigned long long)(dtvCostMicros(gCostMap) / n),
		    (unsigned long long)(dtvCostMicros(gCostGrid) / n),
		    (unsigned long long)(dtvCostMicros(gCostCopy) / n),
		    (unsigned long long)(dtvCostMicros(gCostUnmap) / n),
		    (unsigned long long)(dtvCostMicros(gCostHeld) / n),
		    (unsigned long long)(dtvCostMicros(gCostAway) / n), gCostAwayMax, gpu, share);
		/* dtvfbring, a line of its own (the log cuts a longer one): the frames shown, those a
		 * newer one or a change of mode put aside, the milliseconds waited for a free buffer,
		 * a frame's way from its swap to the HVS, and the surfaces they came in. */
		if (gCostRingShown != 0) {
			IOLog("DtvMobileFramebuffer: ring: %u shown, %u given early, %u replaced, %u forgotten, %u ms for a "
			    "buffer, armed after %llu us; surface of 1 before %u, 2 before %u, 3 before %u, "
			    "other %u\n", gCostRingShown, gCostRingEarly, gCostRingReplaced, gCostRingForgotten,
			    gCostRingWaits,
			    (unsigned long long)(dtvCostMicros(gCostRingAge) / gCostRingShown),
			    gCostRingAgain[0], gCostRingAgain[1], gCostRingAgain[2],
			    gCostRingAgain[kRingPast]);
		}
		/* dtvfbdamage: the frames given whose damage was known, and why it was not for the
		 * others; then the same of the copies. */
		if (gFbDamage != 0) {
			const uint32_t *f = gDamage.frames;
			const uint32_t *c = gDamage.copies;
			IOLog("DtvMobileFramebuffer: damage: known for %u frames, not by the driver for %u, "
			    "new surface %u, processor %u; copies of it %u, whole for a new buffer %u, an old "
			    "one %u; %u wrong\n", f[DTV_FBDAMAGE_PART], f[DTV_FBDAMAGE_DRIVER],
			    f[DTV_FBDAMAGE_SURFACE], f[DTV_FBDAMAGE_WRITTEN], c[DTV_FBDAMAGE_PART],
			    c[DTV_FBDAMAGE_BUFFER], c[DTV_FBDAMAGE_OLD], gDamageWrong);
		}
	}
	gCostSince = now;
	gCostPresents = 0;
	gCostMap = gCostGrid = gCostCopy = gCostUnmap = gCostHeld = gCostAway = 0;
	gCostAwayMax = 0;
	gCostGpuClean = gCostGpuWait = gCostGpuCopy = 0;
	gCostGpuN = 0;
	gCostRingEarly = 0;
	gCostRingShown = gCostRingReplaced = gCostRingForgotten = gCostRingWaits = 0;
	gCostRingAge = 0;
	bzero(gCostRingAgain, sizeof(gCostRingAgain));
	gCostPixels = 0;
	bzero(gDamage.frames, sizeof(gDamage.frames));
	bzero(gDamage.copies, sizeof(gDamage.copies));
}

/* One frame's swap per 1/60 s, which paces WindowServer like a vsync.  The period runs from the
 * moment the swap was taken: the copy of the frame is part of it.  Armed after the copy for a
 * whole period, the timer held each swap 27 ms on the Pi 5, 10 of them the copy (m27-desk-17).
 *
 * dtvfbpace=1: from the end of the frame before, if that is sooner.  WindowServer starts its next
 * frame at the end of the last one, so a frame that took it 15 ms to draw is due as soon as it is
 * copied; held a whole period more, it made 23 images a second of a window that is moved. */
void
dtvArmRetire(uint64_t takenAt)
{
	const uint64_t period = 16667; /* microseconds */
	if (gFbPace && gRetiredAt != 0 && gRetiredAt < takenAt) {
		takenAt = gRetiredAt;
	}
	uint64_t spent = dtvCostMicros(mach_absolute_time() - takenAt);

	if (gRetireTimer != nullptr) {
		gRetireTimer->setTimeoutUS(spent < period - 500 ? (uint32_t)(period - spent) : 500);
	}
}

/* Copy layer 0's IOSurface into the console frame (section 5).  Q168: every logged
 * present also measures the surface — its ID, its lock/unlock seeds and the non-black
 * pixels of a 32x32 grid sampled over the copied zone — and a present whose surface,
 * seeds and sampled pixels are those of the last copy skips the copy. */
void
dtvPresent(IOSurface *surface)
{
	gPresentCopied = false; /* set below once the console frame has been rewritten */
	/* Reject tiled or multi-plane surfaces. */
	if (surface->isTiled() || surface->getPlaneCount() > 1) {
		return;
	}
	uint32_t format = surface->getPixelFormat();
	size_t surfaceWidth = surface->getWidth();
	size_t surfaceHeight = surface->getHeight();
	size_t surfaceBytesPerRow = surface->getBytesPerRow();
	size_t surfaceBaseOffset = surface->getBaseOffset();
	uint32_t surfaceID = surface->getSurfaceID();
	uint32_t lockSeed = surface->getLockSeed();
	uint32_t unlockSeed = surface->getUnlockSeed();
	uint32_t count = ++gPresents;
	if (!gHaveConsole || gConsoleMap == nullptr) {
		return;
	}
	/* Clipped to the active mode, which is never larger than the console: a late frame of the
	 * mode just left (dtvfbmodes=1) shows its top-left corner until the next one, and nothing
	 * is written outside of what the panel shows. */
	uint64_t copyWidth = surfaceWidth < gActiveW ? surfaceWidth : gActiveW;
	uint64_t copyHeight = surfaceHeight < gActiveH ? surfaceHeight : gActiveH;
	if (copyWidth == 0 || copyHeight == 0) {
		return;
	}
	uint64_t bytesPerRow = surfaceBytesPerRow;
	uint64_t baseOffset = surfaceBaseOffset;
	uint64_t tStart = mach_absolute_time();
	/* Wire the surface for CPU access around a read-only map of its memory descriptor. */
	surface->prepare();
	IOMemoryDescriptor *desc = surface->getMemoryDescriptor();
	/* A frame the GPU still draws (the Metal driver's dtvmetal_early=1 swaps it once it is submitted): the
	 * ring's thread waits for it, not this gate.  Its pixels say nothing yet, so it is never "the same". */
	if (desc != nullptr && dtvRingUsable() && format == 0x42475241u /* 'BGRA' */ &&
	    surfaceWidth >= gActiveW && surfaceHeight >= gActiveH &&
	    baseOffset + (copyHeight - 1) * bytesPerRow + 4 * copyWidth <= (uint64_t)desc->getLength() &&
	    dtv_v3d_wait_surface(desc, 0) != 0) {
		gLastSurface = nullptr;
		dtvRingGive(surface, desc, baseOffset, (uint32_t)bytesPerRow, (uint32_t)copyWidth,
		    (uint32_t)copyHeight);
		gCostRingEarly++;
		if (gFbCost != 0) {
			gCostPresents++;
			gCostCopy += mach_absolute_time() - tStart;
			dtvCostSay();
		}
		return;
	}
	IOMemoryMap *map = desc != nullptr ? desc->map(kIOMapReadOnly) : nullptr;
	if (map == nullptr) {
		surface->complete();
		return;
	}
	uint64_t mapLength = map->getSize();
	if (baseOffset + (copyHeight - 1) * bytesPerRow + 4 * copyWidth > mapLength) {
		IOLog("DtvMobileFramebuffer: present #%u out of bounds: %llu + %llu*%llu + %llu > "
		    "%llu\n", count, (unsigned long long)baseOffset,
		    (unsigned long long)(copyHeight - 1), (unsigned long long)bytesPerRow,
		    (unsigned long long)(4 * copyWidth), (unsigned long long)mapLength);
		map->release();
		surface->complete();
		return;
	}
	/* The samples and the processor's copy read what the GPU drew: its queued jobs first
	 * (dtvgpu_queue=1).  Not ended in 100 ms, the frame is shown as it is. */
	(void)dtv_v3d_wait_surface(desc, 100);
	uint64_t tMapped = mach_absolute_time();
	const uint8_t *src = (const uint8_t *)map->getAddress() + baseOffset;
	uint8_t *dst = (uint8_t *)gConsoleMap->getAddress();
	uint64_t dstRowBytes = gConsoleVideo.v_rowBytes;
	/* Q168 measure: 1024 pixels on a regular 32x32 grid of the copied zone; a pixel is
	 * non-black when its RGB is not zero, alpha ignored ('l10r' keeps its alpha in the
	 * top two bits).  The first non-black pixel is the sample, the sum of the 1024 words
	 * joins the unchanged test below. */
	uint32_t rgbMask = format == 0x6c313072u /* 'l10r' */ ? 0x3fffffffu : 0x00ffffffu;
	uint32_t nonblack = 0;
	uint32_t sample = 0;
	bool haveSample = false;
	uint32_t sampleSum = 0;
	for (uint64_t gy = 0; gy < 32; gy++) {
		uint64_t y = gy * copyHeight / 32;
		for (uint64_t gx = 0; gx < 32; gx++) {
			uint64_t x = gx * copyWidth / 32;
			uint32_t p = *(const uint32_t *)(src + y * bytesPerRow + 4 * x);
			if ((p & rgbMask) != 0) {
				nonblack++;
				if (!haveSample) {
					haveSample = true;
					if (format == 0x6c313072u) {
						sample = (((p >> 22) & 0xffu) << 16)
						    | (((p >> 12) & 0xffu) << 8) | ((p >> 2) & 0xffu);
					} else {
						sample = p & 0x00ffffffu;
					}
				}
			}
			sampleSum = sampleSum * 31u + p;
		}
	}
	bool allBlack = nonblack == 0;
	/* The usual cadence, plus every present whose content flips between all black and
	 * not all black; under dtvquiet=1 the first 8 and then the powers of two. */
	if (gFbQuiet ? dtvFbQuietLine(count)
		     : (count <= 8 || count % 60 == 0 ||
			(gHaveBlackState && allBlack != gLastAllBlack))) {
		IOLog("DtvMobileFramebuffer: present #%u surface %u seed %u/%u format %#x %llux%llu "
		    "bytesPerRow %llu offset %llu nonblack %u/1024 sample 0x%06x skipped %u\n",
		    count, surfaceID, lockSeed, unlockSeed, format,
		    (unsigned long long)surfaceWidth, (unsigned long long)surfaceHeight,
		    (unsigned long long)surfaceBytesPerRow, (unsigned long long)surfaceBaseOffset,
		    nonblack, sample, gSkipped);
	}
	gLastAllBlack = allBlack;
	gHaveBlackState = true;
	/* Q168: skip the copy when this present is the last copied one — same surface
	 * pointer and ID, same lock/unlock seeds, same 1024 sampled pixels. */
	if (surface == gLastSurface && surfaceID == gLastSurfaceID && lockSeed == gLastLockSeed
	    && unlockSeed == gLastUnlockSeed && sampleSum == gLastSampleSum) {
		gSkipped++;
		map->release();
		surface->complete();
		return;
	}
	gLastSurface = surface;
	gLastSurfaceID = surfaceID;
	gLastLockSeed = lockSeed;
	gLastUnlockSeed = unlockSeed;
	gLastSampleSum = sampleSum;
	uint64_t tGrid = mach_absolute_time();
	/* dtvfbgpu=1: a BGRA frame of exactly the active mode's size, copied by the GPU's TFU: the
	 * kernel takes any size up to the console's and writes it to the console frame's top-left at
	 * the console's own pitch (DtvV3D::present), which is where a smaller mode goes.  The
	 * kernel takes the surface's descriptor, not the map, and holds the surface wired for
	 * its call: so the map, which only the sampling above needed, is released first, and the
	 * copy runs without a kernel mapping of the 8 MB.  (A surface of another size than the mode,
	 * or of another format, keeps the processor's copy below: the kernel copies a whole
	 * frame from its first texel.) */
	if (dtvRingUsable() && format == 0x42475241u /* 'BGRA' */ && surfaceWidth >= gActiveW &&
	    surfaceHeight >= gActiveH) {
		/* dtvfbring: the thread copies it, shows it and lets go of the surface. */
		map->release();
		dtvRingGive(surface, desc, baseOffset, (uint32_t)bytesPerRow, (uint32_t)copyWidth,
		    (uint32_t)copyHeight);
		if (gFbCost != 0) {
			gCostPresents++;
			gCostMap += tMapped - tStart;
			gCostGrid += tGrid - tMapped;
			gCostCopy += mach_absolute_time() - tGrid;
			dtvCostSay();
		}
		return;
	}
	bool gpuDone = false;
	int gpuErr = 0;
	uint64_t gpuClean = 0, gpuWait = 0, gpuCopy = 0;
	if (gFbGpu != 0 && format == 0x42475241u /* 'BGRA' */ &&
	    surfaceWidth >= gActiveW && surfaceHeight >= gActiveH) {
		map->release();
		map = nullptr;
		gpuErr = dtv_v3d_present(desc, baseOffset, (uint32_t)bytesPerRow,
		    (uint32_t)copyWidth, (uint32_t)copyHeight, &gpuClean, &gpuWait, &gpuCopy);
		gpuDone = gpuErr == 0;
		if (gpuDone) {
			gPresentCopied = true;
			gGpuPresents++;
			gGpuFailsInARow = 0;
			gCostGpuClean += gpuClean;
			gCostGpuWait += gpuWait;
			gCostGpuCopy += gpuCopy;
			gCostGpuN++;
			if (gLogGpuFirst < 8) {
				gLogGpuFirst++;
				IOLog("DtvMobileFramebuffer: present #%u copied by the GPU's TFU: %ux%u "
				    "stride %llu, clean %llu us wait %llu us copy %llu us (of %u)\n", count,
				    (uint32_t)copyWidth, (uint32_t)copyHeight,
				    (unsigned long long)bytesPerRow,
				    (unsigned long long)(gpuClean / 1000),
				    (unsigned long long)(gpuWait / 1000),
				    (unsigned long long)(gpuCopy / 1000), gLogGpuFirst);
			}
		} else {
			/* A line at the first failure of a run, then one by decade of failures in all
			 * (a run ends at the give-up, so a decade is runs that began again), and one at
			 * the give-up: the frame is the processor's from then on. */
			gGpuFailsInARow++;
			uint32_t n = ++gLogGpuFail;
			if (gGpuFailsInARow == 1 || n == 10 || n == 100 || n == 1000 || n == 10000 ||
			    gGpuFailsInARow == kFbGpuGiveUp) {
				IOLog("DtvMobileFramebuffer: present #%u: the GPU's TFU refused or failed "
				    "(%d), the processor copies; %u in a row, %u in all%s\n", count, gpuErr,
				    gGpuFailsInARow, n,
				    gGpuFailsInARow >= kFbGpuGiveUp ? ", the GPU is left alone for good" : "");
			}
			if (gGpuFailsInARow >= kFbGpuGiveUp) {
				gFbGpu = 0; /* for good: gFbGpuArgSeen keeps the argument's memory */
			}
		}
	}
	if (!gpuDone && format == 0x42475241u /* 'BGRA' */) {
		/* BGRA bytes are the console's XRGB8888 little-endian word: memcpy per row. */
		if (map == nullptr) {
			/* The GPU failed: the surface is remapped for the processor's copy. */
			map = desc->map(kIOMapReadOnly);
			if (map == nullptr) {
				surface->complete();
				return;
			}
			src = (const uint8_t *)map->getAddress() + baseOffset;
		}
		for (uint64_t row = 0; row < copyHeight; row++) {
			memcpy(dst + row * dstRowBytes, src + row * bytesPerRow, (size_t)copyWidth * 4);
		}
		gPresentCopied = true;
	} else if (format == 0x6c313072u /* 'l10r', ARGB2101010 LE */) {
		/* To XRGB8888: r bits 20-29, g bits 10-19, b bits 0-9, each >> 2. */
		for (uint64_t row = 0; row < copyHeight; row++) {
			const uint32_t *s = (const uint32_t *)(src + row * bytesPerRow);
			uint32_t *d = (uint32_t *)(dst + row * dstRowBytes);
			for (uint64_t x = 0; x < copyWidth; x++) {
				uint32_t p = s[x];
				uint32_t r = (p >> 20) & 0x3ff;
				uint32_t g = (p >> 10) & 0x3ff;
				uint32_t b = p & 0x3ff;
				d[x] = ((r >> 2) << 16) | ((g >> 2) << 8) | (b >> 2);
			}
		}
		gPresentCopied = true;
	} else {
		if (!gUnknownFormatLogged) {
			gUnknownFormatLogged = true;
			IOLog("DtvMobileFramebuffer: present format %#x not converted, skipped\n", format);
		}
	}
	uint64_t tCopied = mach_absolute_time();
	if (gPresentCopied) {
		dtvRingToConsole(); /* the frame is there: the panel too */
	}
	if (map != nullptr) {
		map->release();
	}
	surface->complete();
	if (gFbCost != 0) {
		gCostPresents++;
		gCostMap += tMapped - tStart;
		gCostGrid += tGrid - tMapped;
		gCostCopy += tCopied - tGrid;
		gCostUnmap += mach_absolute_time() - tCopied;
		dtvCostSay();
	}
}

/* --- dtvfbcursor: the cursor plane -------------------------------------------------------- */

/* Copy the cursor image of layer 1's surface into gCursorPixels (premultiplied BGRA, at most
 * kCursorMax per side), the way dtvPresent reads layer 0: wired around a read-only map of the
 * surface's own memory descriptor.  False when the surface cannot be read. */
bool
dtvCursorReadImage(IOSurface *surface)
{
	if (surface->isTiled() || surface->getPlaneCount() > 1) {
		return false;
	}
	uint32_t format = surface->getPixelFormat();
	if (format != 0x42475241u /* 'BGRA' */) {
		if (!gCursorFormatLogged) {
			gCursorFormatLogged = true;
			IOLog("DtvMobileFramebuffer: cursor surface format %#x not drawn (BGRA only)\n",
			    format);
		}
		return false;
	}
	size_t width = surface->getWidth();
	size_t height = surface->getHeight();
	size_t bytesPerRow = surface->getBytesPerRow();
	size_t baseOffset = surface->getBaseOffset();
	uint32_t w = width < kCursorMax ? (uint32_t)width : (uint32_t)kCursorMax;
	uint32_t h = height < kCursorMax ? (uint32_t)height : (uint32_t)kCursorMax;
	if (w == 0 || h == 0) {
		return false;
	}
	surface->prepare();
	IOMemoryDescriptor *desc = surface->getMemoryDescriptor();
	IOMemoryMap *map = desc != nullptr ? desc->map(kIOMapReadOnly) : nullptr;
	if (map == nullptr) {
		surface->complete();
		return false;
	}
	bool ok = baseOffset + (uint64_t)(h - 1) * bytesPerRow + 4ull * w <= map->getSize();
	if (ok) {
		const uint8_t *src = (const uint8_t *)map->getAddress() + baseOffset;
		for (uint32_t row = 0; row < h; row++) {
			memcpy(gCursorPixels + (size_t)row * kCursorMax, src + (size_t)row * bytesPerRow,
			    (size_t)w * 4);
		}
		gCursorW = w;
		gCursorH = h;
	}
	map->release();
	surface->complete();
	if (ok && dtvSwapLogDue(&gLogCursorImage)) {
		IOLog("DtvMobileFramebuffer: cursor surface %u set %llux%llu (drawn %ux%u) bytesPerRow "
		    "%llu (event %u)\n", surface->getSurfaceID(), (unsigned long long)width,
		    (unsigned long long)height, w, h, (unsigned long long)bytesPerRow, gLogCursorImage);
	}
	return ok;
}

/* Layer 1 of a swap, the cursor plane: a surface shows the cursor (its image is read again
 * only when the surface, its ID or its lock/unlock seeds changed), at the origin macOS gives;
 * no surface hides it.  A swap whose mask leaves bit 1 clear does not touch the cursor.  True
 * when what is on screen must change. */
bool
dtvCursorNote(const uint8_t *req, uint32_t layerMask)
{
	if ((layerMask & 2) == 0 || gCursorPixels == nullptr) {
		return false;
	}
	IOSurface *surface = *(IOSurface *const *)(req + kSwap_Surface1);
	if (surface == nullptr) {
		bool was = gCursorVisible;
		gCursorVisible = false;
		if (was && dtvSwapLogDue(&gLogCursorHide)) {
			IOLog("DtvMobileFramebuffer: cursor hidden (layer 1 without a surface) (event %u)\n",
			    gLogCursorHide);
		}
		return was;
	}
	int32_t x = 0;
	int32_t y = 0;
	memcpy(&x, req + kSwap_Layer1X, sizeof(x));
	memcpy(&y, req + kSwap_Layer1Y, sizeof(y));
	if (gUnderscanActive) {
		/* WindowServer gives layer 1's origin in panel pixels for scaled modes (m27-hw-108);
		 * we assume it reports the same panel coordinates when the Underscan slider is in
		 * use, mapped into the underscan rectangle on the panel (to be checked on the
		 * board).  The cursor is blended into the picture, so the HVS scales both together. */
		x = dtv_modes_to_picture(x, (int32_t)gUnderscanRect.x, gUnderscanRect.width, gActiveW);
		y = dtv_modes_to_picture(y, (int32_t)gUnderscanRect.y, gUnderscanRect.height, gActiveH);
	} else if (gActiveW != (uint32_t)gConsoleVideo.v_width ||
	    gActiveH != (uint32_t)gConsoleVideo.v_height) {
		/* The origin is the panel's; the image is drawn in the picture, which the HVS scales,
		 * the cursor with it. */
		x = dtv_modes_to_picture(x, gPictureRect.x, gPictureRect.w, gActiveW);
		y = dtv_modes_to_picture(y, gPictureRect.y, gPictureRect.h, gActiveH);
	}
	uint32_t id = surface->getSurfaceID();
	uint32_t lockSeed = surface->getLockSeed();
	uint32_t unlockSeed = surface->getUnlockSeed();
	bool imageChanged = !gHaveCursorImage || surface != gCursorSurface || id != gCursorSurfaceID
	    || lockSeed != gCursorLockSeed || unlockSeed != gCursorUnlockSeed;
	if (imageChanged) {
		gHaveCursorImage = dtvCursorReadImage(surface);
		gCursorSurface = surface;
		gCursorSurfaceID = id;
		gCursorLockSeed = lockSeed;
		gCursorUnlockSeed = unlockSeed;
	}
	bool moved = x != gCursorX || y != gCursorY;
	if (moved) {
		gCursorMoves++;
		if (dtvSwapLogDue(&gLogCursorMoves)) {
			IOLog("DtvMobileFramebuffer: cursor at (%d, %d), %u position update(s)\n", x, y,
			    gCursorMoves);
		}
	}
	bool was = gCursorVisible;
	gCursorX = x;
	gCursorY = y;
	gCursorVisible = gHaveCursorImage;
	return imageChanged || moved || was != gCursorVisible;
}

/* The frame the panel shows, or shows next: the console's, or a buffer of dtvfbring's, which has
 * the console's size and pitch. */
static uint8_t *
dtvShownFrame(void)
{
	return gRingFront >= 0 ? gRingBytes[gRingFront] : (uint8_t *)gConsoleMap->getAddress();
}

/* What the cursor covers of that frame, for the next copy into its buffer. */
static void
dtvCursorCovers(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	const struct dtv_fbdamage_rect rect = { x0, y0, x1, y1 };

	if (gRingFront >= 0) {
		dtv_fbdamage_cursor(&gDamage, (uint32_t)gRingFront, &rect);
	}
}

/* Put back the pixels the drawn cursor covered. */
void
dtvCursorErase(void)
{
	if (!gCursorSaveValid || gConsoleMap == nullptr) {
		gCursorSaveValid = false;
		return;
	}
	uint8_t *dst = dtvShownFrame();
	uint64_t rowBytes = gConsoleVideo.v_rowBytes;
	for (uint32_t row = 0; row < gCursorSaveH; row++) {
		/* One aligned 32-bit store per pixel through a volatile pointer, never memcpy: the
		 * console is mapped as device memory, where memcpy's wide accesses at a pixel offset
		 * that is not 16-byte aligned take an alignment fault (m27-mu-56: "Unaligned kernel
		 * data abort", esr 0x96000021, in memcpy called from the save-under copy). */
		volatile uint32_t *d = (volatile uint32_t *)(dst + (uint64_t)(gCursorSaveY + row) * rowBytes)
		    + gCursorSaveX;
		const uint32_t *s = gCursorSave + (size_t)row * kCursorMax;
		for (uint32_t col = 0; col < gCursorSaveW; col++) {
			d[col] = s[col];
		}
	}
	gCursorSaveValid = false;
	dtvCursorCovers(0, 0, 0, 0);
}

/* Blend the cursor image over the console at macOS's position, clipped to the mode, keeping
 * the pixels it covers: premultiplied source over, d = s + d * (255 - a) / 255 per channel. */
void
dtvCursorDraw(void)
{
	if (!gCursorVisible || !gHaveCursorImage || gConsoleMap == nullptr || !gHaveConsole) {
		return;
	}
	int64_t x0 = gCursorX < 0 ? 0 : gCursorX;
	int64_t y0 = gCursorY < 0 ? 0 : gCursorY;
	int64_t x1 = (int64_t)gCursorX + gCursorW;
	int64_t y1 = (int64_t)gCursorY + gCursorH;
	if (x1 > (int64_t)gActiveW) {
		x1 = (int64_t)gActiveW;
	}
	if (y1 > (int64_t)gActiveH) {
		y1 = (int64_t)gActiveH;
	}
	if (x0 >= x1 || y0 >= y1) {
		return;
	}
	uint8_t *dst = dtvShownFrame();
	uint64_t rowBytes = gConsoleVideo.v_rowBytes;
	gCursorSaveX = (uint32_t)x0;
	gCursorSaveY = (uint32_t)y0;
	gCursorSaveW = (uint32_t)(x1 - x0);
	gCursorSaveH = (uint32_t)(y1 - y0);
	for (uint32_t row = 0; row < gCursorSaveH; row++) {
		/* Device memory: aligned 32-bit loads and stores only (see dtvCursorErase). */
		volatile uint32_t *d = (volatile uint32_t *)(dst + (uint64_t)(y0 + row) * rowBytes) + x0;
		const uint32_t *s = gCursorPixels + (size_t)(y0 + row - gCursorY) * kCursorMax
		    + (x0 - gCursorX);
		uint32_t *save = gCursorSave + (size_t)row * kCursorMax;
		for (uint32_t col = 0; col < gCursorSaveW; col++) {
			uint32_t q = d[col];
			save[col] = q;
			uint32_t p = s[col];
			uint32_t a = p >> 24;
			if (a == 0) {
				continue;
			}
			if (a == 255) {
				d[col] = p & 0x00ffffffu;
				continue;
			}
			uint32_t out = 0;
			for (unsigned shift = 0; shift < 24; shift += 8) {
				uint32_t c = ((p >> shift) & 0xffu) + (((q >> shift) & 0xffu) * (255u - a)) / 255u;
				out |= (c > 255u ? 255u : c) << shift;
			}
			d[col] = out;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory"); /* out of the write buffers, to the panel */
	gCursorSaveValid = true;
	dtvCursorCovers((uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1);
}

/* After a swap: a rewritten frame has no cursor on it any more (draw it again over the new
 * pixels); a cursor change on an unchanged frame puts the old pixels back first. */
void
dtvCursorShow(bool frameCopied, bool cursorChanged)
{
	if (frameCopied) {
		gCursorSaveValid = false;
		dtvCursorDraw();
	} else if (cursorChanged) {
		dtvCursorErase();
		dtvCursorDraw();
	}
}

/* --- dtvfbmodes: several modes on one signal ---------------------------------------------- */

/* The modes, before they are announced.  dtvfbmodes=1 (or 2, with the Underscan slider) without
 * dtvfbmode=1 changes nothing: the mode announced then is not the console's, and there is nothing
 * to scale from. */
void
dtvModesStart(void)
{
	uint32_t modes = 0;
	int fbmode = 0;

	if (!PE_parse_boot_argn("dtvfbmodes", &modes, sizeof(modes)) ||
	    (modes != 1 && modes != 2)) {
		return;
	}
	if (!PE_parse_boot_argn("dtvfbmode", &fbmode, sizeof(fbmode)) || fbmode != 1 || !gHaveConsole ||
	    gConsoleMap == nullptr) {
		IOLog("dtvfbmodes: off: it needs dtvfbmode=1 and the console's frame\n");
		return;
	}
	dtv_modes_build(&gModes, (uint32_t)gConsoleVideo.v_width, (uint32_t)gConsoleVideo.v_height);
	if (gModes.count == 0) {
		return;
	}
	gActiveID = DTV_MODES_NATIVE_ID;
	gModesOn = true;
	for (uint32_t i = 0; i < gModes.count; i++) {
		IOLog("dtvfbmodes: mode ID %u: %ux%u%s\n", gModes.mode[i].id, gModes.mode[i].width,
		    gModes.mode[i].height, i == 0 ? ", the console's" : ", scaled by the HVS");
	}
}

/* dtvunderscan=1, or dtvfbmodes=2 without dtvunderscan=0 (off by default): mark every timing element
 * overscanned and the display external, so that macOS shows the Underscan slider and obeys it, and
 * follow its centred destination rectangle with the HVS scaler.  dtvAnnounceDisplayMode() gives the
 * display its identity.  Needs the modes: without them, log once and change nothing. */
void
dtvUnderscanStart(DtvMobileFramebuffer *self)
{
	uint32_t modes = 0;
	uint32_t underscan;

	/* The two in one argument: the everyday boot line has no room for another. */
	(void)PE_parse_boot_argn("dtvfbmodes", &modes, sizeof(modes));
	underscan = modes == 2 ? 1 : 0;
	(void)PE_parse_boot_argn("dtvunderscan", &underscan, sizeof(underscan));
	if (underscan != 1) {
		return;
	}
	if (!gModesOn) {
		IOLog("dtvunderscan: off: it needs dtvfbmodes=1\n");
		return;
	}
	gUnderscanOn = true;
	/* Without it WindowServer takes the display for a built-in panel, saves the slider's value and
	 * never insets the picture (m27-hw-212): QuartzCore 27.2.1 insets an external display alone
	 * (CA::WindowServer::Display::update_geometry). */
	self->setProperty("external", true);
	IOLog("dtvunderscan: on (timing elements marked overscanned, the display external)\n");
}

static bool
dtvUnderscanSameRect(const struct dtv_rect *a, const struct dtv_rect *b)
{
	return a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height;
}

static void
dtvUnderscanReset(void)
{
	gUnderscanActive = false;
	gUnderscanRect = {};
	gUnderscanSrcW = gUnderscanSrcH = 0;
	gUnderscanRefused = {};
	gUnderscanRefusedSrcW = gUnderscanRefusedSrcH = 0;
	gUnderscanArmSeq = 0;
	gUnderscanLogPending = false;
}

static void
dtvUnderscanSay(const char *what, uint32_t srcW, uint32_t srcH, const struct dtv_hvs_scale *r)
{
	if (r->result == DTV_HVS_SCALE_REFUSED) {
		IOLog("dtvunderscan: %s: %ux%u: REFUSED, nothing written: %s\n", what, srcW, srcH,
		    r->why != nullptr ? r->why : "?");
		return;
	}
	IOLog("dtvunderscan: %s: %ux%u shown %ux%u at %u,%u: ch%u list 0x%03x -> 0x%03x, LACT "
	    "0x%03x, FRCNT %u -> %u, CTRL1 %#x -> %#x: %s%s\n", what, srcW, srcH, r->place.width,
	    r->place.height, r->place.x, r->place.y, r->channel, r->from, r->arm.list, r->arm.lact,
	    r->frcnt, r->arm.frcnt1, r->ctrl1_was, r->ctrl1, r->arm.taken ? "taken" : "not taken",
	    !r->rolled_back ? "" : r->back.taken ? ", the list before it is back"
	                                         : ", the list before it is armed again, not seen back");
}

/* One line of what the HVS was asked, and what it did. */
static void
dtvModesSay(const char *what, const struct dtv_mode *mode, const struct dtv_hvs_scale *r)
{
	if (r->result == DTV_HVS_SCALE_REFUSED) {
		IOLog("dtvfbmodes: %s: ID %u, %ux%u: REFUSED, nothing written: %s\n", what, mode->id,
		    mode->width, mode->height, r->why != nullptr ? r->why : "?");
		return;
	}
	IOLog("dtvfbmodes: %s: ID %u, %ux%u shown %ux%u at %u,%u: ch%u list 0x%03x -> 0x%03x, LACT "
	    "0x%03x, FRCNT %u -> %u, CTRL1 %#x -> %#x: %s%s\n", what, mode->id, mode->width,
	    mode->height, r->place.width, r->place.height, r->place.x, r->place.y, r->channel, r->from,
	    r->arm.list, r->arm.lact, r->frcnt, r->arm.frcnt1, r->ctrl1_was, r->ctrl1,
	    r->arm.taken ? "taken" : "not taken",
	    !r->rolled_back ? "" : r->back.taken ? ", the list before it is back"
	                                         : ", the list before it is armed again, not seen back");
}

/* The HVS on a mode: the firmware's own list for the console's, a scaled plane for the others. */
static enum dtv_hvs_scale_result
dtvModesArm(const char *what, const struct dtv_mode *mode)
{
	struct dtv_hvs_scale r;
	bool native = mode->id == DTV_MODES_NATIVE_ID;
	enum dtv_hvs_scale_result result = dtvHvsScale(&r,
	    (uint64_t)(gConsoleVideo.v_baseAddr & ~0xfffULL), (uint32_t)gConsoleVideo.v_rowBytes,
	    native ? 0 : mode->width, native ? 0 : mode->height);

	dtvModesSay(what, mode, &r);
	return result;
}

/* The console's frame, whole, to black.  Aligned 32-bit stores, never memset: it is mapped as
 * device memory (dtvCursorErase). */
static void
dtvConsoleBlack(void)
{
	uint8_t *dst = (uint8_t *)gConsoleMap->getAddress();
	for (uint32_t y = 0; y < (uint32_t)gConsoleVideo.v_height; y++) {
		volatile uint32_t *row = (volatile uint32_t *)(dst + (uint64_t)y * gConsoleVideo.v_rowBytes);
		for (uint32_t x = 0; x < (uint32_t)gConsoleVideo.v_width; x++) {
			row[x] = 0;
		}
	}
}

/* The mode the HVS now shows: frames go to its rectangle from now on. */
static void
dtvModesActive(const struct dtv_mode *mode)
{
	dtvUnderscanReset();
	gActiveID = mode->id;
	gActiveW = mode->width;
	gActiveH = mode->height;
	/* The whole frame to black: what the mode before left would show scaled wrongly now, or
	 * around the picture at the next switch. */
	dtvConsoleBlack();
	/* The HVS scans the console's frame now: no frame on its way to the ring is shown. */
	dtv_fbring_forget(&gRing);
	dtv_fbdamage_break(&gDamage);
	gRingFront = -1;
	/* The next frame is copied whatever it holds, and the cursor has no pixels to put back. */
	gLastSurface = nullptr;
	gCursorSaveValid = false;
}

/* Follow an underscan destination rectangle for a swap of srcW x srcH.  Returns true when the
 * swap is handled as underscan (already active, refused, or newly armed); false when the
 * rectangle equals the mode's own aspect-fitted placement so the normal mode path runs. */
static bool
dtvUnderscanFollow(uint32_t srcW, uint32_t srcH, const struct dtv_rect *rect)
{
	struct dtv_hvs_place nat = {};

	if (dtv_hvs_place(&nat, srcW, srcH, (uint32_t)gConsoleVideo.v_width,
	    (uint32_t)gConsoleVideo.v_height) &&
	    nat.x == rect->x && nat.y == rect->y && nat.width == rect->width &&
	    nat.height == rect->height) {
		return false;
	}
	if (gUnderscanActive && srcW == gUnderscanSrcW && srcH == gUnderscanSrcH &&
	    dtvUnderscanSameRect(&gUnderscanRect, rect)) {
		if (gUnderscanLogPending) {
			IOLog("dtvunderscan: settled %ux%u in %ux%u at %u,%u (%u steps)\n", srcW, srcH,
			    rect->width, rect->height, rect->x, rect->y, gUnderscanArmSeq);
			gUnderscanLogPending = false;
		}
		gUnderscanArmSeq = 0;
		return true;
	}
	if (srcW == gUnderscanRefusedSrcW && srcH == gUnderscanRefusedSrcH &&
	    dtvUnderscanSameRect(&gUnderscanRefused, rect)) {
		return true;
	}
	struct dtv_hvs_place dst = { rect->x, rect->y, rect->width, rect->height };
	struct dtv_hvs_scale r;
	enum dtv_hvs_scale_result result = dtvHvsScaleRect(&r,
	    (uint64_t)(gConsoleVideo.v_baseAddr & ~0xfffULL), (uint32_t)gConsoleVideo.v_rowBytes,
	    srcW, srcH, &dst);
	if (result != DTV_HVS_SCALE_OK) {
		dtvUnderscanSay("underscan", srcW, srcH, &r);
		gUnderscanRefused = *rect;
		gUnderscanRefusedSrcW = srcW;
		gUnderscanRefusedSrcH = srcH;
		return true;
	}
	/* The slider moved: the same picture, already in the console's frame, in another rectangle. */
	const bool moved = gUnderscanActive && srcW == gUnderscanSrcW && srcH == gUnderscanSrcH;
	gUnderscanRefused = {};
	gUnderscanRefusedSrcW = gUnderscanRefusedSrcH = 0;
	gRefusedW = gRefusedH = 0;
	gUnderscanActive = true;
	gUnderscanRect = *rect;
	gUnderscanSrcW = srcW;
	gUnderscanSrcH = srcH;
	gActiveW = srcW;
	gActiveH = srcH;
	gActiveID = UINT32_MAX;
	for (uint32_t i = 0; i < gModes.count; i++) {
		if (gModes.mode[i].width == srcW && gModes.mode[i].height == srcH) {
			gActiveID = gModes.mode[i].id;
		}
	}
	if (!moved) {
		/* The HVS scans the console's frame from now on, as for a mode (dtvModesActive). */
		dtvConsoleBlack();
		dtv_fbring_forget(&gRing);
		dtv_fbdamage_break(&gDamage);
		gRingFront = -1;
		gLastSurface = nullptr;
		gCursorSaveValid = false;
	}
	if (gUnderscanArmSeq == 0) {
		dtvUnderscanSay("underscan", srcW, srcH, &r);
		gUnderscanLogPending = false;
	} else {
		gUnderscanLogPending = true;
	}
	gUnderscanArmSeq++;
	return true;
}

/* Before a frame is copied: the HVS scaled to the picture macOS drew, whatever it asked for
 * (dtv_modes_picture).  The gate is held, as for all that presents.  A size the HVS refused is not
 * tried again until another one came. */
void
dtvModesFollow(const uint8_t *req, IOSurface *surface)
{
	uint64_t width = 0;
	uint64_t height = 0;

	if (!gModesOn || gModesTesting) {
		return;
	}
	memcpy(&gPictureRect, req + kSwap_Layer0Dest, sizeof(gPictureRect));
	if (gUnderscanOn) {
		struct dtv_rect rect = {};
		uint64_t sw = surface->getWidth();
		uint64_t sh = surface->getHeight();

		if (dtv_modes_underscan(sw, sh, gActiveW, gActiveH, (uint32_t)gConsoleVideo.v_width,
		    (uint32_t)gConsoleVideo.v_height, gPictureRect.x, gPictureRect.y, gPictureRect.w,
		    gPictureRect.h, &rect) && dtvUnderscanFollow((uint32_t)sw, (uint32_t)sh, &rect)) {
			return;
		}
	}
	dtv_modes_picture(surface->getWidth(), surface->getHeight(), gPictureRect.w, gPictureRect.h,
	    &width, &height);
	if (!dtv_modes_fits(width, height, gConsoleVideo.v_width, gConsoleVideo.v_height)) {
		return;
	}
	struct dtv_mode mode = { UINT32_MAX, (uint32_t)width, (uint32_t)height, 0 };
	if ((!gUnderscanActive && mode.width == gActiveW && mode.height == gActiveH) ||
	    (mode.width == gRefusedW && mode.height == gRefusedH)) {
		return;
	}
	for (uint32_t i = 0; i < gModes.count; i++) {
		if (gModes.mode[i].width == mode.width && gModes.mode[i].height == mode.height) {
			mode.id = gModes.mode[i].id;
		}
	}
	IOLog("dtvfbmodes: macOS draws %ux%u in a surface of %ux%u, for %ux%u at %d,%d\n", mode.width,
	    mode.height, (uint32_t)surface->getWidth(), (uint32_t)surface->getHeight(), gPictureRect.w, gPictureRect.h, gPictureRect.x, gPictureRect.y);
	enum dtv_hvs_scale_result result = dtvModesArm("picture", &mode);
	if (result == DTV_HVS_SCALE_REFUSED ||
	    (result == DTV_HVS_SCALE_NOT_TAKEN && mode.id != DTV_MODES_NATIVE_ID)) {
		gRefusedW = mode.width;
		gRefusedH = mode.height;
		return;
	}
	gRefusedW = gRefusedH = 0;
	dtvModesActive(&mode);
}

/* A switch of mode, on the family's work loop with its gate held (see gModesOn): the HVS first,
 * for a list it does not take leaves everything as it was, and WindowServer is told so. */
IOReturn
dtvModesSwitchGated(OSObject *owner, void *arg, void *, void *, void *)
{
	DtvMobileFramebuffer *self = static_cast<DtvMobileFramebuffer *>(owner);
	const struct dtv_mode *mode = static_cast<const struct dtv_mode *>(arg);

	if (gConsoleMap == nullptr) {
		return kIOReturnNotReady;
	}
	if (gModesTesting) {
		IOLog("dtvfbmodes: ID %u asked while dtvfbmodes_test has the plane: refused\n", mode->id);
		return kIOReturnBusy;
	}
	if (mode->id == gActiveID && !gUnderscanActive) {
		return kIOReturnSuccess; /* WindowServer sets the mode it finds, at its start */
	}
	enum dtv_hvs_scale_result result = dtvModesArm("switch", mode);
	/* The firmware's list stays armed even when it was not seen taken in time, so the console's
	 * mode is then the right answer all the same. */
	if (result == DTV_HVS_SCALE_REFUSED ||
	    (result == DTV_HVS_SCALE_NOT_TAKEN && mode->id != DTV_MODES_NATIVE_ID)) {
		return kIOReturnIOError;
	}
	dtvModesActive(mode);
	*(uint32_t *)((uint8_t *)self + kFB_DisplayWidth) = mode->width;
	*(uint32_t *)((uint8_t *)self + kFB_DisplayHeight) = mode->height;
	dtvSetNumberProp(self, "DisplayWidth", mode->width, 32);
	dtvSetNumberProp(self, "DisplayHeight", mode->height, 32);
	dtvSetNumberProp(self, "DPTimingModeId", mode->id, 64);
	return kIOReturnSuccess;
}

/* dtvfbmodes_test, both halves with the gate held: the plane of one mode armed over whatever the
 * frame holds, and the firmware's list again.  Nothing WindowServer reads changes. */
static IOReturn
dtvModesTestBeginGated(OSObject *, void *arg, void *, void *, void *)
{
	const struct dtv_mode *mode = static_cast<const struct dtv_mode *>(arg);

	if (gModesTestStop || gConsoleMap == nullptr || gActiveID != DTV_MODES_NATIVE_ID ||
	    gUnderscanActive) {
		IOLog("dtvfbmodes: test: not run: the display is stopped or not in the console's mode\n");
		return kIOReturnNotReady;
	}
	if (dtvModesArm("test", mode) != DTV_HVS_SCALE_OK) {
		return kIOReturnIOError;
	}
	dtv_fbring_forget(&gRing); /* frames go to the console's until the test ends */
	dtv_fbdamage_break(&gDamage);
	gRingFront = -1;
	gModesTesting = true;
	return kIOReturnSuccess;
}

static IOReturn
dtvModesTestEndGated(OSObject *, void *, void *, void *, void *)
{
	enum dtv_hvs_scale_result result = DTV_HVS_SCALE_REFUSED;

	if (!gModesTesting) {
		return kIOReturnSuccess; /* dtvModesStop put the firmware's list back */
	}
	for (uint32_t i = 0; i < kModesTestRestores && result != DTV_HVS_SCALE_OK; i++) {
		result = dtvModesArm("test: restore", &gModes.mode[0]);
	}
	gModesTesting = false;
	return kIOReturnSuccess;
}

static void
dtvModesTestRun(thread_call_param_t param0, thread_call_param_t)
{
	DtvMobileFramebuffer *self = static_cast<DtvMobileFramebuffer *>(param0);
	const struct dtv_mode *mode = dtv_modes_find(&gModes, gModesTestID);
	IOWorkLoop *loop = self->getWorkLoop();

	if (mode != nullptr && loop != nullptr &&
	    loop->runAction(&dtvModesTestBeginGated, self, const_cast<struct dtv_mode *>(mode)) ==
	    kIOReturnSuccess) {
		IOSleep(kModesTestHoldMs); /* without the gate: frames go on */
		loop->runAction(&dtvModesTestEndGated, self);
	}
	self->release(); /* dtvModesTestSchedule's */
}

/* dtvfbmodes_test=ID: the scaled plane of that mode for 5 s, 60 s after the start, with no
 * request of WindowServer's, so that the plane is proved apart from macOS. */
void
dtvModesTestSchedule(DtvMobileFramebuffer *self)
{
	uint32_t id = 0;
	uint64_t deadline = 0;

	if (!gModesOn || !PE_parse_boot_argn("dtvfbmodes_test", &id, sizeof(id))) {
		return;
	}
	if (id == DTV_MODES_NATIVE_ID || dtv_modes_find(&gModes, id) == nullptr) {
		IOLog("dtvfbmodes: test: ID %u is not a scaled mode: no test\n", id);
		return;
	}
	gModesTestID = id;
	gModesTestStop = false;
	if (gModesTestCall == nullptr) {
		gModesTestCall = thread_call_allocate(&dtvModesTestRun, self);
	}
	if (gModesTestCall == nullptr) {
		IOLog("dtvfbmodes: test: no thread call: no test\n");
		return;
	}
	IOLog("dtvfbmodes: test: ID %u in %u s, for %u s\n", id, kModesTestAtMs / 1000,
	    kModesTestHoldMs / 1000);
	self->retain();
	clock_interval_to_deadline(kModesTestAtMs, kMillisecondScale, &deadline);
	if (thread_call_enter_delayed(gModesTestCall, deadline)) {
		self->release(); /* it was pending already, with its own reference */
	}
}

/* The display stops (stop_hardware_gated, the gate held): the firmware's list again. */
void
dtvModesStop(void)
{
	gModesTestStop = true;
	if (gModesOn && (gActiveID != DTV_MODES_NATIVE_ID || gModesTesting || gUnderscanActive)) {
		(void)dtvModesArm("stop", &gModes.mode[0]);
	}
	gModesTesting = false;
	dtvUnderscanReset();
}

/* --- dtvfbring: three buffers and a flip --------------------------------------------------- */

/* The frame's surface let go: what dtvPresent and dtvRingGive took of it. */
static void
dtvRingLetGo(DtvRingFrame *frame)
{
	frame->desc->release();
	frame->surface->complete();
	frame->surface->release();
	frame->surface = nullptr;
}

/* dtvfbdamage: the number of a frame about to be given to the ring, and what is written in its
 * surface since the last time.  Now, not when its copy begins: a job for a later frame may be in
 * the surface by then, and its damage would be taken with this one's and be missing from its own.
 * The kernel counts a job from the moment it is queued, so nothing is waited for here: the frame
 * may still be drawn, and only has to be before it is copied. */
static uint64_t
dtvDamageGive(IOSurface *surface, IOMemoryDescriptor *desc)
{
	/* (before the kernel is asked, in this order: dtv_fbdamage_give) */
	uint32_t lockSeed = surface->getLockSeed();
	uint32_t unlockSeed = surface->getUnlockSeed();
	struct dtv_v3d_damage damage = {};
	struct dtv_fbdamage_written written = {};
	struct dtv_fbdamage_surface given = {};

	if (gFbDamage == 0) {
		return 0;
	}
	given.object = (uint64_t)(uintptr_t)surface;
	given.id = surface->getSurfaceID();
	given.width = (uint32_t)surface->getWidth();
	given.height = (uint32_t)surface->getHeight();
	given.stride = (uint32_t)surface->getBytesPerRow();
	given.format = surface->getPixelFormat();
	given.offset = surface->getBaseOffset();
	if (dtv_v3d_take_damage(desc, &damage) == 0 && damage.known != 0) {
		written.known = true;
		written.rect = { damage.rect.x0, damage.rect.y0, damage.rect.x1, damage.rect.y1 };
		written.seed = damage.seed;
		written.seeds = damage.seeds;
	}
	return dtv_fbdamage_give(&gDamage, &given, lockSeed, unlockSeed, &written);
}

/* Whether a frame goes to the ring: in the console's own mode, and not under dtvfbmodes_test or
 * dtvunderscan, whose scaled lists scan the console's frame. */
bool
dtvRingUsable(void)
{
	return gRingOn && !gModesTesting && !gUnderscanActive &&
	    gActiveW == (uint32_t)gConsoleVideo.v_width &&
	    gActiveH == (uint32_t)gConsoleVideo.v_height;
}

/* DtvShownSurfaces: the last surfaces the ring was given.  The Metal driver swaps these before they are drawn, and
 * no other (dtvmetal_early).  One that is gone stays in it until as many others came: should its number go to a
 * surface of the same program that somebody else reads, that one could be read before it is drawn. */
static void
dtvRingSayShown(uint32_t surfaceID)
{
	static uint32_t shown[kRingPast];

	for (uint32_t i = 0; i < kRingPast; i++) {
		if (shown[i] == surfaceID) {
			return;
		}
	}
	for (uint32_t i = kRingPast - 1; i > 0; i--) {
		shown[i] = shown[i - 1];
	}
	shown[0] = surfaceID;
	if (gRingService != nullptr) {
		gRingService->setProperty("DtvShownSurfaces", shown, sizeof(shown));
	}
}

/* A frame for the thread: retained here, prepared by the caller, let go when its copy is over. */
void
dtvRingGive(IOSurface *surface, IOMemoryDescriptor *desc, uint64_t offset, uint32_t stride,
    uint32_t width, uint32_t height)
{
	uint64_t number = dtvDamageGive(surface, desc);
	bool replaced = false;
	bool wake = false;
	uint32_t place = dtv_fbring_put(&gRing, &replaced, &wake);
	uint32_t past = 0;

	while (past < kRingPast && gRingPast[past] != surface) {
		past++;
	}
	gCostRingAgain[past]++;
	if (past == kRingPast) {
		dtvRingSayShown(surface->getSurfaceID());
	}
	for (uint32_t i = kRingPast - 1; i > 0; i--) {
		gRingPast[i] = gRingPast[i - 1];
	}
	gRingPast[0] = surface;
	if (replaced) {
		dtvRingLetGo(&gRingFrame[place]);
		gCostRingReplaced++;
	}
	surface->retain();
	desc->retain();
	gRingFrame[place] = { surface, desc, offset, stride, width, height, mach_absolute_time(),
	    number };
	if (wake) {
		thread_call_enter(gRingCall);
	}
}

/* The panel back on the console's frame, whose pixels are the ones to see. */
void
dtvRingToConsole(void)
{
	dtv_fbring_forget(&gRing); /* one still on its way is older than those */
	dtv_fbdamage_break(&gDamage);
	if (gRingFront < 0) {
		return;
	}
	gRingFront = -1;
	gCursorSaveValid = false; /* its pixels are the buffer's */
	dtvHvsRingHome();
}

/* A picture of the panel's size, a word at a time: the kernel's memcpy may fault on memory mapped
 * write-combined or as a device's (dtvCursorErase). */
static void
dtvRingCopyWords(uint8_t *dst, const uint8_t *src, uint32_t stride, uint32_t width, uint32_t height)
{
	for (uint32_t y = 0; y < height; y++) {
		volatile uint32_t *to = (volatile uint32_t *)(dst + (uint64_t)y * gConsoleVideo.v_rowBytes);
		const volatile uint32_t *from = (const volatile uint32_t *)(src + (uint64_t)y * stride);
		for (uint32_t x = 0; x < width; x++) {
			to[x] = from[x];
		}
	}
}

/* No more ring: every frame goes to the console's from the next one on.  buffer: the newest whole
 * picture, or -1; the console gets it, for WindowServer may send no other frame for minutes. */
static void
dtvRingGiveUp(const char *why, int error, int buffer)
{
	IOLog("DtvMobileFramebuffer: dtvfbring: off: %s (%d), after %u frames: the console's frame "
	    "again\n", why, error, gRingShown);
	gRingOn = false;
	if (buffer >= 0) {
		dtvRingCopyWords((uint8_t *)gConsoleMap->getAddress(), gRingBytes[buffer],
		    (uint32_t)gConsoleVideo.v_rowBytes, (uint32_t)gConsoleVideo.v_width,
		    (uint32_t)gConsoleVideo.v_height);
	}
	dtvRingToConsole();
	gLastSurface = nullptr; /* the next frame is copied, whatever it holds */
}

/* The gate held: the next frame to copy and a buffer for it. */
static IOReturn
dtvRingTakeGated(OSObject *, void *arg, void *, void *, void *)
{
	DtvRingStep *step = static_cast<DtvRingStep *>(arg);
	uint32_t place = 0;

	if (!dtv_fbring_take(&gRing, &place)) {
		return kIOReturnNotReady;
	}
	step->frame = gRingFrame[place];
	step->buffer = gRingOn ? dtvHvsRingFree() : -1;
	if (step->buffer >= 0 && gFbDamage != 0) {
		step->rects = dtv_fbdamage_begin(&gDamage, (uint32_t)step->buffer, step->frame.number,
		    step->rect);
	}
	return kIOReturnSuccess;
}

/* The gate held: the frame copied is shown, with the cursor where it is now. */
static IOReturn
dtvRingShowGated(OSObject *, void *arg, void *, void *, void *)
{
	DtvRingStep *step = static_cast<DtvRingStep *>(arg);
	bool show = dtv_fbring_done(&gRing);

	dtvRingLetGo(&step->frame);
	gCostRingWaits += step->waits;
	/* Shown or not.  A frame copied while it was drawn is not known to be there whole: the next
	 * one in this buffer is copied whole. */
	if (step->copied && step->drawn) {
		dtv_fbdamage_filled(&gDamage, (uint32_t)step->buffer, step->frame.number);
	}
	if (!show || !dtvRingUsable()) {
		gCostRingForgotten++;
		return kIOReturnSuccess;
	}
	if (!step->copied) {
		dtvRingGiveUp(step->buffer < 0 ? "no buffer came free" : "no copy", step->error,
		    gRingFront);
		return kIOReturnSuccess;
	}
	int before = gRingFront;
	gRingFront = step->buffer;
	gCursorSaveValid = false;
	dtvCursorDraw();
	__asm__ volatile("dsb sy" ::: "memory"); /* every pixel, before the HVS may read */
	if (!dtvHvsRingArm((uint32_t)step->buffer)) {
		gRingFront = before;
		dtvRingGiveUp("the HVS runs a list that is not ours", 0, step->buffer);
		return kIOReturnSuccess;
	}
	gCostRingAge += mach_absolute_time() - step->frame.givenAt;
	gCostRingShown++;
	gCostPixels += step->error != 0 ? (uint64_t)gDamage.width * gDamage.height
	    : dtv_fbdamage_area(&step->rect[0]) + dtv_fbdamage_area(&step->rect[1]);
	if (step->error == 0) {
		gGpuPresents++;
		gCostGpuClean += step->clean;
		gCostGpuWait += step->wait;
		gCostGpuCopy += step->copy;
		gCostGpuN++;
	}
	if (++gRingShown == kRingBlackAfter) {
		dtvConsoleBlack(); /* no longer scanned: what the boot left is not shown again */
	}
	return kIOReturnSuccess;
}

/* The processor's copy, when the GPU's failed: the bounds are dtvPresent's. */
static bool
dtvRingCopyByProcessor(const DtvRingFrame *frame, uint8_t *dst)
{
	IOMemoryMap *map = frame->desc->map(kIOMapReadOnly);

	if (map == nullptr) {
		return false;
	}
	dtvRingCopyWords(dst, (const uint8_t *)map->getAddress() + frame->offset, frame->stride,
	    frame->width, frame->height);
	map->release();
	return true;
}

/* The GPU's copy of the frame into its buffer: of what the buffer has not, or of all of it. */
static int
dtvRingCopyByGpu(DtvRingStep *step, bool whole)
{
	const DtvRingFrame *frame = &step->frame;
	const uint32_t flags = gRingArg == 2 ? kPresentBeside : 0;
	struct dtv_v3d_rect part[DTV_FBDAMAGE_RECTS];

	if (whole) {
		return dtv_v3d_present_to((uint32_t)step->buffer, flags, frame->desc, frame->offset,
		    frame->stride, frame->width, frame->height, &step->clean, &step->wait, &step->copy);
	}
	if (step->rects == 0) {
		return 0;
	}
	for (uint32_t i = 0; i < DTV_FBDAMAGE_RECTS; i++) {
		part[i] = { step->rect[i].x0, step->rect[i].y0, step->rect[i].x1, step->rect[i].y1 };
	}
	return dtv_v3d_present_part((uint32_t)step->buffer, flags, frame->desc, frame->offset,
	    frame->stride, frame->width, frame->height, part, DTV_FBDAMAGE_RECTS, &step->clean,
	    &step->wait, &step->copy);
}

/* dtvfbdamage=2: whether the buffer is the frame, every pixel, before a cursor is drawn on it.  The
 * first difference is said: 8 of them, then one by power of ten.  (A surface that is drawn again
 * while it is compared, which WindowServer should not do, would be one too.) */
static bool
dtvDamageRight(const DtvRingStep *step)
{
	const DtvRingFrame *frame = &step->frame;
	const struct dtv_fbdamage_rect *r = step->rect;
	IOMemoryMap *map = frame->desc->map(kIOMapReadOnly);
	uint32_t wrong = 0, atX = 0, atY = 0, has = 0, wants = 0;

	if (map == nullptr) {
		return true; /* (not known) */
	}
	for (uint32_t y = 0; y < frame->height; y++) {
		/* a word at a time (dtvRingCopyWords); the panel shows no alpha */
		const volatile uint32_t *to = (const volatile uint32_t *)(gRingBytes[step->buffer] +
		    (uint64_t)y * gConsoleVideo.v_rowBytes);
		const volatile uint32_t *from = (const volatile uint32_t *)(
		    (const uint8_t *)map->getAddress() + frame->offset + (uint64_t)y * frame->stride);
		for (uint32_t x = 0; x < frame->width; x++) {
			uint32_t a = to[x], b = from[x];
			if (((a ^ b) & 0x00ffffffu) != 0 && wrong++ == 0) {
				atX = x;
				atY = y;
				has = a;
				wants = b;
			}
		}
	}
	map->release();
	if (wrong == 0) {
		return true;
	}
	uint32_t n = ++gDamageWrong;
	if (n <= 8 || n == 10 || n == 100 || n == 1000 || n == 10000) {
		IOLog("DtvMobileFramebuffer: dtvfbdamage=2: frame %llu in buffer %d: %u pixels wrong, the "
		    "first at %u,%u: %#x for %#x; copied %u,%u..%u,%u and %u,%u..%u,%u (%u in all)\n",
		    (unsigned long long)frame->number, step->buffer, wrong, atX, atY, has, wants, r[0].x0,
		    r[0].y0, r[0].x1, r[0].y1, r[1].x0, r[1].y0, r[1].x1, r[1].y1, n);
	}
	return false;
}

/* The thread: one frame after the other, until there is none. */
static void
dtvRingRun(thread_call_param_t param0, thread_call_param_t)
{
	DtvMobileFramebuffer *self = static_cast<DtvMobileFramebuffer *>(param0);
	IOWorkLoop *loop = self->getWorkLoop();
	DtvRingStep step = {};

	while (loop->runAction(&dtvRingTakeGated, self, &step) == kIOReturnSuccess) {
		if (step.buffer < 0 && gRingOn && step.waits < kRingWaitsMax) {
			step.waits++; /* the HVS takes the one armed at its next frame */
			IOSleep(1);
			continue;
		}
		if (step.buffer >= 0) {
			/* what the GPU still has to draw in it (dtvPresent); past ten seconds, as it is */
			step.drawn = dtv_v3d_wait_surface(step.frame.desc, kRingDrawMs) == 0;
			if (!step.drawn) {
				uint32_t n = ++gLogRingLate;
				if (n <= 8 || n == 100 || n == 1000 || n == 10000) {
					IOLog("DtvMobileFramebuffer: dtvfbring: a frame was not drawn in %u "
					    "ms, shown as it is (%u in all)\n", (uint32_t)kRingDrawMs, n);
				}
			}
			step.error = dtvRingCopyByGpu(&step, gFbDamage == 0);
			if (step.error == 0 && gFbDamage == 2 && step.drawn && !dtvDamageRight(&step)) {
				step.error = dtvRingCopyByGpu(&step, true); /* the next copy starts right */
			}
			step.copied = step.error == 0 ||
			    dtvRingCopyByProcessor(&step.frame, gRingBytes[step.buffer]);
			if (step.error != 0) {
				uint32_t n = ++gLogGpuFail;
				if (n <= 8 || n == 100 || n == 1000 || n == 10000) {
					IOLog("DtvMobileFramebuffer: dtvfbring: the GPU refused or failed "
					    "(%d), the processor copies (%u in all)\n", step.error, n);
				}
			}
		}
		loop->runAction(&dtvRingShowGated, self, &step);
		step = {};
	}
}

/* The buffers, one piece each and write-combined, for the GPU to write and the HVS to scan:
 * neither is coherent with the processor's caches (DtvHvs::makeBuffer has the reasons). */
static const char *
dtvRingMakeBuffers(uint64_t *phys)
{
	uint32_t pitch = (uint32_t)gConsoleVideo.v_rowBytes;
	uint32_t width = (uint32_t)gConsoleVideo.v_width;
	uint32_t height = (uint32_t)gConsoleVideo.v_height;
	mach_vm_size_t bytes = round_page((mach_vm_size_t)pitch * height);

	for (uint32_t i = 0; i < kRingBuffers; i++) {
		IOByteCount length = 0;
		IOMemoryMap *map = nullptr; /* kept, like the buffer */

		/* Both HVS6 (PTR0[7:0]:PTR1) and V3D 7.1 MMU PTEs take 40-bit physical addresses. */
		const mach_vm_address_t kHvsAddrLimit = 0x10000000000ull; /* 40-bit: 1 TiB */
		gRingMemory[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
		    kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone | kIOMapWriteCombineCache,
		    bytes, kHvsAddrLimit - 1ull);
		if (gRingMemory[i] == nullptr) {
			return "no memory for a buffer";
		}
		phys[i] = gRingMemory[i]->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
		map = gRingMemory[i]->map(kIOMapWriteCombineCache);
		if (phys[i] == 0 || map == nullptr || length < bytes ||
		    phys[i] + bytes > kHvsAddrLimit) {
			return "a buffer is not one piece";
		}
		gRingBytes[i] = (uint8_t *)map->getAddress();
		for (mach_vm_size_t word = 0; word < bytes / 4; word++) {
			((volatile uint32_t *)gRingBytes[i])[word] = 0;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	for (uint32_t i = 0; i < kRingBuffers; i++) {
		if (dtv_v3d_present_target(i, gRingMemory[i], pitch, width, height) != 0) {
			return "the GPU does not take a buffer";
		}
	}
	return nullptr;
}

/* In start_hardware.  A panic does nothing of it: the kernel writes no text on the console's frame
 * once WindowServer draws, so the last picture stays, as without the ring (m27-hw-167). */
void
dtvRingStart(DtvMobileFramebuffer *self)
{
	uint64_t phys[kRingBuffers] = {};
	const char *why = nullptr;

	if (!PE_parse_boot_argn("dtvfbring", &gRingArg, sizeof(gRingArg)) || gRingArg < 1 ||
	    gRingArg > 2 || gRingOn) {
		return;
	}
	if (!PE_parse_boot_argn("dtvfbdamage", &gFbDamage, sizeof(gFbDamage)) || gFbDamage > 2) {
		gFbDamage = 0;
	}
	dtv_fbdamage_init(&gDamage, (uint32_t)gConsoleVideo.v_width, (uint32_t)gConsoleVideo.v_height);
	if (gFbGpu == 0 || !gHaveConsole || gConsoleMap == nullptr) {
		why = "it needs dtvfbgpu=1 and the console's frame";
	} else if (gRingCall == nullptr &&
	    (gRingCall = thread_call_allocate(&dtvRingRun, self)) == nullptr) {
		why = "no thread";
	} else if (gRingMemory[0] != nullptr) {
		why = "its buffers were made once already"; /* the GPU keeps them for good */
	} else {
		why = dtvRingMakeBuffers(phys);
	}
	if (why == nullptr) {
		why = dtvHvsRingSet((uint64_t)(gConsoleVideo.v_baseAddr & ~0xfffULL),
		    (uint32_t)gConsoleVideo.v_rowBytes, phys, kRingBuffers);
	}
	if (why != nullptr) {
		gFbDamage = 0;
		IOLog("DtvMobileFramebuffer: dtvfbring=%u: off: %s\n", gRingArg, why);
		return;
	}
	gRingService = self;
	gRingOn = true;
	IOLog("DtvMobileFramebuffer: dtvfbring=%u: frames are copied to three buffers in turn (%#llx "
	    "%#llx %#llx) and flipped to%s\n", gRingArg, phys[0], phys[1], phys[2],
	    gRingArg == 2 ? ", beside the GPU's jobs" : "");
	if (gFbDamage != 0) {
		IOLog("DtvMobileFramebuffer: dtvfbdamage=%u: only what changed is copied%s\n", gFbDamage,
		    gFbDamage == 2 ? ", and each buffer compared with its frame (slow)" : "");
	}
}

/* The display stops (the gate held): the thread, which may wait for the gate now, finds no ring and
 * lets its frames go.  The buffers stay: the GPU knows them for good. */
void
dtvRingStop(void)
{
	gRingOn = false;
	dtvRingToConsole();
}

/* --- the nine pure slots ------------------------------------------------------------------ */

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_318_set_notify_tag_mask_gated(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 318, AppleParavirtDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType,
	 * IOMFBNotifyRequest*, unsigned) (kc-vma2-27.2.1.bin, the same body as 13.5's slot 315):
	 * for type 3 (frame info) it stores the tag mask at request + 0x78 and answers 0,
	 * otherwise kIOReturnBadArgument.  do_swap_info_notify_gated (429) sends one argument per
	 * set bit of that mask; with the mask left 0 only two arguments went out, IOKit then
	 * calls the client's callback with the two values in place of (args, count), and
	 * IOMobileFramebuffer's FrameInfoNotifyFunc dereferenced a null "args" (m5-v22q). */
	logPureCall(kPure318, 318, "set_notify_tag_mask_gated", a1, a2, a3, a4, a5, a6, a7);
	if ((uint32_t)a1 != 3) {
		return 0xe00002c2; /* kIOReturnBadArgument */
	}
	if (a2 != 0) {
		*(uint32_t *)((uint8_t *)a2 + kNotify_TagMask) = (uint32_t)a3;
	}
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_320_supported_frame_info(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 320, AppleParavirtDisplay::supported_frame_info(unsigned index, unsigned* count,
	 * char (*)[64] name, unsigned* extra) (kc-vma2-27.2.1.bin; 13.5's slot 317).  27 adds the
	 * fourth argument, an out value IOMobileFramebufferUserClient::supported_frame_info
	 * copies to user space and keeps.  The design change of 27: APD 13.5 named five frame-info
	 * fields ("Presentation_time", "Presentation_delta", "Requested_presentation", "Flags",
	 * "CA_mode"); APD 27 answers kIOReturnUnsupported for every index without touching an
	 * output, and the family's inline finfo_support_io_shared_queue() (461) answers true, which
	 * makes add_notification_gated register a frame-info (type 3) request without its async
	 * reference.  Frame-info notifications are therefore off on Apple's 27 paravirtual
	 * display, and ours follows it: offering the five names would invite WindowServer to
	 * subscribe to notifications that cannot reach it. */
	logPureCall(kPure320, 320, "supported_frame_info", a1, a2, a3, a4, a5, a6, a7);
	return 0xe00002c7; /* kIOReturnUnsupported, as APD 27 answers */
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_361_factory_portal(uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 361, AppleParavirtDisplay::factory_portal(void*, task*) (kc-vma2-27.2.1.bin;
	 * 13.5's slot 347) */
	logPureCall(kPure361, 361, "factory_portal", a1, a2, a3, a4, a5, a6, a7);
	/* kIOReturnUnsupported, as AppleParavirtDisplay answers (kc-vma2-27.2.1.bin) */
	return 0xe00002c7;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_362_executeFactoryConfigurations_gated(uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 362, AppleParavirtDisplay::executeFactoryConfigurations_gated()
	 * (kc-vma2-27.2.1.bin; 13.5's slot 348) */
	logPureCall(kPure362, 362, "executeFactoryConfigurations_gated", a1, a2, a3, a4, a5, a6, a7);
	/* kIOReturnUnsupported, as AppleParavirtDisplay answers (kc-vma2-27.2.1.bin) */
	return 0xe00002c7;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_428_set_frame_info_notification_state_gated(uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 428, AppleParavirtDisplay::set_frame_info_notification_state_gated(
	 * IOMFBNotifyRequest*, bool) (kc-vma2-27.2.1.bin, a bare ret; 13.5's slot 399) */
	logPureCall(kPure428, 428, "set_frame_info_notification_state_gated", a1, a2, a3, a4, a5,
	    a6, a7);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_429_do_swap_info_notify_gated(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 429, AppleParavirtDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest*,
	 * SwapInfoBlob const*) (kc-vma2-27.2.1.bin, the same body as 13.5's slot 400): args[0] is
	 * the request's tag mask (+0x78), args[1] the blob's swap ID, then one argument per set
	 * bit 0..4 of the mask over the blob's five u64 fields (bit 1 sends field 0 minus the
	 * request's last presentation time at +0x80); when mask bit 31 is set each value is split
	 * into two 32-bit arguments; at most 12.  The request's last presentation time is then
	 * updated to field 0 and the result is sent through the reference at +0x18 with CanDrop.
	 * (A frame-info request registered without an async reference, see slot 320, has a null
	 * reply port there, and sendAsyncResult64WithOptions does nothing for it.) */
	logPureCall(kPure429, 429, "do_swap_info_notify_gated", a1, a2, a3, a4, a5, a6, a7);
	uint8_t *nreq = (uint8_t *)a1;
	const DtvSwapInfoBlob *blob = (const DtvSwapInfoBlob *)a2;
	if (nreq == nullptr || blob == nullptr) {
		return 0;
	}
	uint32_t mask = *(uint32_t *)(nreq + kNotify_TagMask);
	const uint64_t *fields = blob->fields;
	io_user_reference_t args[12];
	uint32_t n = 0;
	args[n++] = mask;
	args[n++] = blob->id;
	for (uint32_t i = 0; i < 5 && n < 12; i++) {
		if (((mask >> i) & 1) != 0) {
			uint64_t v = (i == 1) ? fields[0] - *(uint64_t *)(nreq + kNotify_LastPresent)
			                      : fields[i];
			if ((mask & 0x80000000u) != 0) {
				args[n++] = (uint32_t)v;
				if (n < 12) {
					args[n++] = (uint32_t)(v >> 32);
				}
			} else {
				args[n++] = v;
			}
		}
	}
	*(uint64_t *)(nreq + kNotify_LastPresent) = fields[0];
	dtv_send_async_result64_with_options(nreq + kNotify_AsyncReference, 0, args, n,
	    1 /* CanDrop */);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_462_notify_swap_done_gated(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 462, AppleParavirtDisplay::notify_swap_done_gated(unsigned, SwapInfoBlob*,
	 * unsigned*, unsigned) (kc-vma2-27.2.1.bin, the same body as 13.5's slot 428): refuses
	 * (kIOReturnUnsupported) when the swap in flight has a non-zero intent, else builds the
	 * 0x30-byte blob { id, presentation_time, 0, requested_time (req + 0x390), flags (u32 at
	 * req + 0x3d0), 0 } and calls swap_info_notify_dispatch_gated(), returning 0.  APD carries
	 * this[0x108] (its last VBL, which it never updates) as the presentation time and keeps a
	 * 6-entry ring (this + 0x1de8, indices at 0x1de0 / 0x1de4, in the base's tail padding);
	 * we carry mach_absolute_time() and dispatch one blob straight away. */
	logPureCall(kPure462, 462, "notify_swap_done_gated", a1, a2, a3, a4, a5, a6, a7);
	uint8_t *self = (uint8_t *)this;
	uint8_t *cur = *(uint8_t **)(self + kFB_CurrentSwap);
	if (cur != nullptr && *(uint32_t *)(cur + kSwap_Intent) != 0) {
		return 0xe00002c7; /* kIOReturnUnsupported, as APD refuses */
	}
	DtvSwapInfoBlob blob = {};
	blob.id = (uint32_t)a1;
	blob.fields[0] = mach_absolute_time(); /* presentation time */
	blob.fields[1] = 0;
	blob.fields[2] = cur != nullptr ? *(uint64_t *)(cur + kSwap_RequestedTime) : 0;
	blob.fields[3] = cur != nullptr ? *(uint32_t *)(cur + kSwap_Flags) : 0;
	blob.fields[4] = 0;
	dtv_swap_info_notify_dispatch_gated(this, &blob);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_463_notify_crc_ready_gated(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 463, AppleParavirtDisplay::notify_crc_ready_gated(unsigned) (kc-vma2-27.2.1.bin, a
	 * bare ret; 13.5's slot 429) */
	logPureCall(kPure463, 463, "notify_crc_ready_gated", a1, a2, a3, a4, a5, a6, a7);
	return 0;
}

uint64_t
DtvMobileFramebuffer::__kexthdr_pure_470_are_timings_enabled(uint64_t a1, uint64_t a2,
    uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7)
{
	/* slot 470, AppleParavirtDisplay::are_timings_enabled() const (kc-vma2-27.2.1.bin, answers
	 * false; 13.5's slot 435, an unnamed local function there that answered 0 as well) */
	logPureCall(kPure470, 470, "are_timings_enabled", a1, a2, a3, a4, a5, a6, a7);
	return 0;
}

/* --- the slots local to Apple's kext (the macros above) -----------------------------------
 * AppleParavirtDisplay's answers, read in its copies of the inlines (kc-vma2-27.2.1.bin). */

DTV_LOCAL_SLOT_RET(273, "get_dcp_rolename", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(274, "supports_write_debug_info", 1);
DTV_LOCAL_SLOT_IMPL(319, "resend_notify_tag_mask_gated");
DTV_LOCAL_SLOT_RET(326, "swap_cancel_all_get_current", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(327, "swap_get_current", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(332, "set_block", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(333, "get_block", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(334, "abort_block", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(335, "get_buf_block", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(336, "start_task", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(337, "abort_task", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(338, "check_task_status", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(339, "get_block_size", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(340, "create_gain_map", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(341, "set_gain_map_cap_buffer", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(342, "create_lpr_metadata", DTV_UNSUPPORTED);
/* get_current_absolute_time: APD's copy tail-calls default_current_absolute_time()
 * (mach_continuous_time); the family reads it as its clock (swap_queue, swap_wait_gated,
 * the swap expiration timer). */
DTV_LOCAL_SLOT_RET(357, "get_current_absolute_time", dtv_iomfb_default_current_absolute_time());
DTV_LOCAL_SLOT_IMPL(358, "get_lpr_frame_timestamp");
DTV_LOCAL_SLOT_RET(366, "get_link_quality", 0x80000000);
DTV_LOCAL_SLOT_RET(367, "protection_bits", 7);
DTV_LOCAL_SLOT_RET(368, "check_drm", 1);
DTV_LOCAL_SLOT_RET(369, "global_index", 0x11);
DTV_LOCAL_SLOT_IMPL(370, "get_second_external_state");
DTV_LOCAL_SLOT_IMPL(371, "get_clamshell_state");
DTV_LOCAL_SLOT_IMPL(372, "set_clamshell_state");
DTV_LOCAL_SLOT_IMPL(373, "get_ap_shared_disp_state");
DTV_LOCAL_SLOT_IMPL(374, "get_ap_soft_power_state");
DTV_LOCAL_SLOT_IMPL(375, "set_power_on_pending");
DTV_LOCAL_SLOT_IMPL(376, "is_power_on_pending");
DTV_LOCAL_SLOT_RET(377, "ap_power_debug_trace", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(378, "get_ap_power_debug_trace", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_IMPL(379, "initIOAVHandlerInternalDisplay");
/* getDisplayedDataAP() const, new in 27: the inline answers this + 0x1498, a structure inside
 * the base object (the family dereferences the result). */
DTV_LOCAL_SLOT_RET(380, "getDisplayedDataAP", (uint64_t)(uintptr_t)this + 0x1498);
DTV_LOCAL_SLOT_IMPL(381, "is_dual_pipe_config");
DTV_LOCAL_SLOT_RET(385, "need_swap_notify", DTV_APD_RET);
DTV_LOCAL_SLOT_IMPL(386, "getTiledDisplayInfo");
DTV_LOCAL_SLOT_RET(387, "flush_rtps", 1);
DTV_LOCAL_SLOT_IMPL(388, "aot_enabled");
DTV_LOCAL_SLOT_IMPL(389, "vmaod_enabled");
DTV_LOCAL_SLOT_IMPL(390, "in_sleep_media");
DTV_LOCAL_SLOT_RET(391, "on_swap_queued", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(392, "delete_gain_map", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(393, "flush_cached_state", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(394, "set_corner_temps_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(395, "set_postblend_scale_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(396, "set_color_filter_scale_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(397, "set_brightness_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(398, "set_thermal_throttle_cap_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(399, "update_bic_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(400, "update_lac_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(401, "reset_lah_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(402, "reset_vsh_comp", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(403, "test_control_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(404, "disable_calibration_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(405, "absolute_time_to_ns", (absolutetime_to_nanoseconds(a1, (uint64_t *)a2), (uint64_t)0));
DTV_LOCAL_SLOT_RET(406, "ns_to_absolute_time", (nanoseconds_to_absolutetime(a1, (uint64_t *)a2), (uint64_t)0));
DTV_LOCAL_SLOT_RET(407, "presentation_time_feedback", DTV_APD_RET);
/* swap_begin_async_gated: the inline tail-calls swap_begin_gated() (411), ours too (the
 * 13.5 stub answered 0; nothing in the 27 family calls this slot through the vtable). */
DTV_LOCAL_SLOT_RET(415, "swap_begin_async_gated", __kexthdr_slot_411(0, 0, 0, 0, 0, 0, 0));
/* do_power_state_change_gated: APD overrides it with its host-GPU power path; the base's
 * inline answers 0, and so do we. */
DTV_LOCAL_SLOT_IMPL(419, "do_power_state_change_gated");
DTV_LOCAL_SLOT_IMPL(424, "system_will_sleep");
DTV_LOCAL_SLOT_RET(426, "printDisplayRegs", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(430, "do_crc_notify", DTV_APD_RET);
DTV_LOCAL_SLOT_IMPL(441, "isEdgeAlphaEnabled_gated");
DTV_LOCAL_SLOT_RET(442, "recordQoSStats", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(443, "computeCanPowerGateDCS", DTV_APD_RET);
DTV_LOCAL_SLOT_IMPL(445, "isReplaying");
DTV_LOCAL_SLOT_IMPL(446, "idlePowerGatingSequenceStartedOrEnded_gated");
DTV_LOCAL_SLOT_RET(448, "display_edr_factor_changed", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(449, "set_adaptive_sync_params", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(450, "set_external_genlock_gated", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(451, "set_temperature_compensation_state_gated", DTV_APD_RET);
DTV_LOCAL_SLOT_IMPL(452, "set_daemon_state_gated");
DTV_LOCAL_SLOT_RET(453, "set_od_threshold_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(454, "set_vsh_phase_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(455, "reset_core_analytics_data_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(456, "set_aot_1Hz_optimization_features_gated", DTV_UNSUPPORTED);
DTV_LOCAL_SLOT_RET(457, "is_ready_to_notify_power_on", 1);
/* finfo_support_io_shared_queue: true, as the inline (see slot 320 for what it changes). */
DTV_LOCAL_SLOT_RET(461, "finfo_support_io_shared_queue", 1);
DTV_LOCAL_SLOT_IMPL(466, "keep_swaps_on_disconnect");
DTV_LOCAL_SLOT_RET(467, "computeAndVerifyFinalSubtitleRegions_gated", 1);
DTV_LOCAL_SLOT_IMPL(475, "handle_slp_media_brightness_update");
DTV_LOCAL_SLOT_RET(476, "trigger_fdr_loader", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(477, "set_profile", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(478, "prepare_dcp_power_change", DTV_APD_RET);
DTV_LOCAL_SLOT_RET(480, "trigger_pswap_dependent_thread", DTV_APD_RET);

#undef DTV_LOCAL_SLOT
#undef DTV_LOCAL_SLOT_RET
#undef DTV_LOCAL_SLOT_IMPL
#undef DTV_APD_RET
#undef DTV_UNSUPPORTED
