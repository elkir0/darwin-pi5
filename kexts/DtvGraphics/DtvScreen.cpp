/*
 * DtvScreen: a second screen for macOS, on the HDMI port that does not show the console's frame,
 * its signal ours from the pixels to the wires (dtvscreen2=1|2, off without it).  This file is the
 * port's owner: the shell of the cores dtv_kms.c (the hardware), dtv_timings.c (the EDID) and
 * dtv_screen.c (what comes next), the buffers, and the one thread that does all the work.  The
 * display that macOS sees is DtvScreenFramebuffer; DtvScreen.h says who calls what, and under
 * which lock.  kexts/README.md has the whole of it.
 *
 * Without the boot argument start() logs nothing and returns false, and nothing else of these files
 * runs.  With it, start() only makes the thread: the matching thread, which also brings the root
 * disk, waits for nothing.  The thread waits for the first display to have started, so that
 * neither its buffers nor its place before WindowServer are taken from it; then each step that
 * fails says so in one line and leaves the second screen out, the first one as it was.
 *
 * After Pectin (MIT, Copyright (c) 2026 pectin contributors), read at 8faf196, and Project Malum's
 * port of it (MIT, 9e7ee66), drivers/display/display_bcm2712.cpp: the framebuffer that is there
 * before any monitor, the node that makes IOMobileFramebuffer.framework count it, the three
 * buffers taken early, the order at a hot plug.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is
 * empty (ADR 0020).
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvScreen.h"
#include "DtvHdmiPorts.h"
#include "DtvPlatform.h"
#include "dtv_clock.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

OSDefineMetaClassAndStructors(DtvScreen, IOService);

enum {
	kPollMs = 1000,	    /* the hot-plug line, once a second */
	kFirstPollMs = 100, /* but for its first two readings */
	kFirstDisplayS = 60,
	kPublishedS = 10,
	kAskMs = 8000, /* under the 10 s after which SkyLight finds a display stuck */
	kEndMs = 2000,
};

/* The largest picture first: what the buffers are made for, and so the largest signal offered.  A
 * smaller size is for a machine that has not that much memory in one piece. */
static const struct {
	uint32_t width, height;
} kDtvScreenSizes[] = {{3840, 2160}, {2560, 1600}, {1920, 1200}, {1920, 1080}};

/* The VideoCore firmware's tag that turns a clock on: {id, state}; Pectin sends it after each rate
 * (drivers/display/checked_clocks.hpp).  The others are dtv_clock.h's. */
static const uint32_t kDtvTagSetClockState = 0x00038001u;

/* The registers of both ports, mapped once and for good (dtv_platform_map has no way back); the
 * shared ones are there twice. */
static volatile void *gBank[2][DTV_KMS_BANKS];
static uint32_t gBankBytes[2][DTV_KMS_BANKS];
static int gConsolePort = -1; /* once found */
static volatile UInt32 gClocksTaken;

/* --- The log and the time ------------------------------------------------------------------ */

static void dtvScreenLine(const char *fmt, va_list ap)
{
	static const char core[] = "dtvkms: ";
	char line[320];
	const char *text = line;
	size_t length;

	vsnprintf(line, sizeof(line), fmt, ap);
	length = strlen(line);
	while (length != 0 && line[length - 1] == '\n') {
		line[--length] = '\0';
	}
	if (strncmp(line, core, sizeof(core) - 1) == 0) {
		text += sizeof(core) - 1;
	}
	IOLog("dtv screen2: %s\n", text);
}

void dtvScreenLog(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	dtvScreenLine(fmt, ap);
	va_end(ap);
}

uint64_t dtvScreenMicros(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

bool dtvScreenLogDue(uint32_t *count)
{
	uint32_t n = ++*count;

	return n <= 8 || n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000;
}

/* --- What the core reaches the board with --------------------------------------------------- */

static bool mapBanks(uint32_t port)
{
	for (uint32_t bank = 0; bank < DTV_KMS_BANKS; bank++) {
		uint64_t phys = 0;
		uint32_t bytes = 0;

		if (gBank[port][bank] != nullptr ||
		    !dtv_kms_bank_at((enum dtv_kms_bank)bank, port, &phys, &bytes)) {
			continue;
		}
		gBankBytes[port][bank] = bytes;
		gBank[port][bank] = dtv_platform_map(phys, bytes);
		if (gBank[port][bank] == nullptr) {
			return false;
		}
	}
	return true;
}

static volatile uint32_t *reg(const void *ctx, enum dtv_kms_bank bank, uint32_t off)
{
	const uint32_t port = static_cast<const DtvScreenRegs *>(ctx)->port;

	if (bank >= DTV_KMS_BANKS || gBank[port][bank] == nullptr ||
	    off + 4u > gBankBytes[port][bank]) {
		return nullptr;
	}
	return static_cast<volatile uint32_t *>(gBank[port][bank]) + off / 4u;
}

static uint32_t rd32(void *ctx, enum dtv_kms_bank bank, uint32_t off)
{
	volatile uint32_t *at = reg(ctx, bank, off);

	return at != nullptr ? *at : 0xffffffffu;
}

static void wr32(void *ctx, enum dtv_kms_bank bank, uint32_t off, uint32_t val)
{
	volatile uint32_t *at = reg(ctx, bank, off);

	if (at != nullptr) {
		/* In order with what was written before and after (DtvHvs::wr32). */
		__asm__ volatile("dmb oshst" ::: "memory");
		*at = val;
		__asm__ volatile("dmb oshst" ::: "memory");
	}
}

static void barrier(void *)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static void delayUs(void *, uint32_t us)
{
	if (us > 100u) {
		IOSleep((us + 999u) / 1000u);
	} else {
		IODelay(us);
	}
}

static uint64_t nowUs(void *)
{
	return dtvScreenMicros();
}

static uint32_t clockAsk(uint32_t tag, uint32_t id)
{
	uint32_t value[2] = {id, 0u};

	return dtv_platform_fw_property(tag, value, sizeof(value)) == 0 ? value[1] : 0u;
}

static uint32_t clockGet(void *, uint32_t id)
{
	return clockAsk(DTV_CLOCK_TAG_GET_CLOCK_RATE, id);
}

static uint32_t clockMax(void *, uint32_t id)
{
	return clockAsk(DTV_CLOCK_TAG_GET_MAX_CLOCK_RATE, id);
}

static int clockSet(void *, uint32_t id, uint32_t hz)
{
	uint32_t rate[3] = {id, hz, 0u};
	uint32_t state[2] = {id, 1u};
	int rc = dtv_platform_fw_property(DTV_CLOCK_TAG_SET_CLOCK_RATE, rate, sizeof(rate));

	if (rc == 0 && rate[1] == 0u) {
		rc = -DTV_KMS_EIO; /* the firmware answers 0 for a clock it does not set */
	}
	return rc != 0 ? rc : dtv_platform_fw_property(kDtvTagSetClockState, state, sizeof(state));
}

static void logCore(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void logCore(void *ctx, const char *fmt, ...)
{
	va_list ap;

	if (static_cast<const DtvScreenRegs *>(ctx)->quiet) {
		return;
	}
	va_start(ap, fmt);
	dtvScreenLine(fmt, ap);
	va_end(ap);
}

static const struct dtv_kms_ops kDtvScreenOps = {
    rd32, wr32, barrier, delayUs, nowUs, clockGet, clockMax, clockSet, logCore,
};

/* --- What the two ports' drivers share (DtvHdmiPorts.h) --------------------------------------- */

/* The console's frame, or 0. */
static uint64_t consoleFrame(void)
{
	PE_Video video = {};

	if (IOService::getPlatform()->getConsoleInfo(&video) != kIOReturnSuccess) {
		return 0;
	}
	return (uint64_t)video.v_baseAddr & ~0xfffull;
}

int dtvHdmiConsolePort(void)
{
	uint32_t arg = 0;

	if (gConsolePort >= 0 || !PE_parse_boot_argn("dtvscreen2", &arg, sizeof(arg)) || arg < 1 ||
	    arg > 2) {
		return gConsolePort;
	}
	dtvHdmiClocksTake(); /* for the maps: two drivers may be here at once */
	for (uint32_t port = 0; port < 2; port++) {
		struct DtvScreenRegs regs = {port, true};
		struct dtv_kms look = {};

		/* (it writes nothing: EBUSY is the console's) */
		if (mapBanks(port) && dtv_kms_init(&look, &kDtvScreenOps, &regs, port,
						   consoleFrame()) == DTV_KMS_EBUSY) {
			gConsolePort = (int)port;
		}
	}
	dtvHdmiClocksGive();
	return gConsolePort;
}

void dtvHdmiClocksTake(void)
{
	while (!OSCompareAndSwap(0, 1, &gClocksTaken)) {
		IOSleep(1);
	}
}

void dtvHdmiClocksGive(void)
{
	(void)OSCompareAndSwap(1, 0, &gClocksTaken);
}

/* --- The service ---------------------------------------------------------------------------- */

bool DtvScreen::start(IOService *provider)
{
	thread_t thread = nullptr;
	uint32_t arg = 0;

	if (!PE_parse_boot_argn("dtvscreen2", &arg, sizeof(arg)) || arg < 1 || arg > 2) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fArg = arg;
	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		return false;
	}
	dtv_screen_init(&fState, arg == 2);
	fRunning = true;
	retain(); /* the thread's */
	if (kernel_thread_start(threadEntry, this, &thread) != KERN_SUCCESS) {
		dtvScreenLog("off: no thread");
		fRunning = false;
		release();
		return false;
	}
	thread_deallocate(thread);
	registerService();
	return true;
}

/* Nothing of ours is ever unloaded; a stop leaves the port dark all the same. */
void DtvScreen::stop(IOService *provider)
{
	endSignal();
	IOLockLock(fLock);
	fQuit = true;
	fWake = true;
	IOLockWakeup(fLock, &fWake, false);
	while (fRunning) {
		IOLockSleep(fLock, &fState, THREAD_UNINT);
	}
	IOLockUnlock(fLock);
	IOService::stop(provider);
}

void DtvScreen::free(void)
{
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

/* --- From the framebuffer -------------------------------------------------------------------- */

void DtvScreen::wake(void)
{
	IOLockLock(fLock);
	fWake = true;
	IOLockWakeup(fLock, &fWake, false);
	IOLockUnlock(fLock);
}

IOReturn DtvScreen::ask(uint32_t id)
{
	IOReturn result = kIOReturnSuccess;
	uint64_t deadline = 0;
	bool granted = false, late = false;

	clock_interval_to_deadline(kAskMs, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	switch (dtv_screen_ask(&fState, id)) {
	case DTV_SCREEN_ASK_DONE:
		break;
	case DTV_SCREEN_ASK_REFUSED:
		result = kIOReturnError; /* as AppleParavirtDisplay for an ID it does not know */
		break;
	case DTV_SCREEN_ASK_BUSY:
		result = kIOReturnBusy;
		break;
	case DTV_SCREEN_ASK_WAIT:
		fWake = true;
		IOLockWakeup(fLock, &fWake, false);
		while (!dtv_screen_answer(&fState, &granted)) {
			if (late) {
				dtv_screen_ask_over(&fState);
				break;
			}
			late = IOLockSleepDeadline(fLock, &fState, deadline, THREAD_UNINT) ==
			       THREAD_TIMED_OUT;
		}
		result = granted ? kIOReturnSuccess : kIOReturnIOError;
		break;
	}
	IOLockUnlock(fLock);
	return result;
}

void DtvScreen::power(bool on)
{
	IOLockLock(fLock);
	dtv_screen_power(&fState, on);
	fWake = true;
	IOLockWakeup(fLock, &fWake, false);
	IOLockWakeup(fLock, &fState, false); /* an asking may be over */
	IOLockUnlock(fLock);
}

void DtvScreen::endSignal(void)
{
	uint64_t deadline = 0;

	clock_interval_to_deadline(kEndMs, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	dtv_screen_end(&fState);
	fWake = true;
	IOLockWakeup(fLock, &fWake, false);
	while (fRunning && !fState.ended) {
		if (IOLockSleepDeadline(fLock, &fState, deadline, THREAD_UNINT) ==
		    THREAD_TIMED_OUT) {
			break;
		}
	}
	IOLockUnlock(fLock);
}

int DtvScreen::freeBuffer(void) const
{
	uint32_t i = dtv_kms_free(&fKms);

	return i < DTV_KMS_BUFFERS ? (int)i : -1;
}

bool DtvScreen::arm(uint32_t i)
{
	return dtv_kms_arm(&fKms, i);
}

bool DtvScreen::keeps(void)
{
	bool keeps;

	IOLockLock(fLock);
	keeps = dtv_screen_keeps(&fState);
	IOLockUnlock(fLock);
	return keeps;
}

void DtvScreen::lost(const char *why)
{
	uint32_t before = dtv_kms_beam(&fKms);

	IOSleep(50);
	dtvScreenLog("the signal is taken for dead: %s; the frame counter went from %u to %u in 50 ms",
		     why, before, dtv_kms_beam(&fKms));
	dtv_kms_report(&fKms);
	IOLockLock(fLock);
	dtv_screen_lost(&fState);
	IOLockWakeup(fLock, &fState, false);
	IOLockUnlock(fLock);
}

/* The top left of a buffer to black, by words: the kernel's memset may fault on memory that is
 * mapped write-combined (DtvMobileFramebuffer.cpp, dtvCursorErase). */
void DtvScreen::black(uint32_t i, uint32_t width, uint32_t height)
{
	for (uint32_t y = 0; y < height; y++) {
		volatile uint64_t *row = (volatile uint64_t *)(fBytes[i] + (uint64_t)y * fPitch);

		for (uint32_t x = 0; x < (width + 1) / 2; x++) {
			row[x] = 0; /* (the pitch is a multiple of 64 bytes) */
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* --- Bringing it up ---------------------------------------------------------------------- */

/*
 * The port that does not show the console's frame, and only if the other one does: a console that
 * is on neither (the first display shows its own buffers already) would leave nothing to tell them
 * apart, and the first display's port must never be touched.  dtv_kms_init writes nothing.
 */
const char *DtvScreen::takePort(void)
{
	const int console = dtvHdmiConsolePort();
	uint32_t split = 0;

	if (gBank[0][DTV_KMS_HVS] == nullptr || gBank[1][DTV_KMS_HVS] == nullptr) {
		return "the registers cannot be mapped";
	}
	if (console < 0) {
		return "the console's frame is on neither port";
	}
	fRegs.port = (uint32_t)console ^ 1u;
	if (dtv_kms_init(&fKms, &kDtvScreenOps, &fRegs, fRegs.port, consoleFrame()) != DTV_KMS_OK) {
		return "the port is refused";
	}
	fKms.blind = fArg == 2;
	(void)PE_parse_boot_argn("dtvscreen2_cob", &split, sizeof(split));
	fKms.allow_cob_split = split == 1;
	setProperty("Port", fRegs.port, 32);
	dtvScreenLog("dtvscreen2=%u: HDMI%u is ours%s, HDMI%d shows the console", fArg, fRegs.port,
		     fKms.foreign ? " (the firmware runs something on it)" : "", console);
	if (fKms.allow_cob_split) {
		dtvScreenLog("dtvscreen2_cob=1: the HVS's line buffer may be shared out anew under the "
			     "first screen, whose picture may break up");
	}
	return nullptr;
}

void DtvScreen::dropBuffers(void)
{
	for (uint32_t i = 0; i < DTV_KMS_BUFFERS; i++) {
		if (fMap[i] != nullptr) {
			fMap[i]->release();
			fMap[i] = nullptr;
		}
		if (fMemory[i] != nullptr) {
			fMemory[i]->release();
			fMemory[i] = nullptr;
		}
		fBytes[i] = nullptr;
	}
}

/* Three buffers, one piece each and write-combined, for the GPU to write and the HVS to scan:
 * neither is coherent with the processor's caches (DtvMobileFramebuffer.cpp, dtvRingMakeBuffers). */
bool DtvScreen::makeBuffers(uint32_t width, uint32_t height)
{
	const mach_vm_address_t limit = 0x10000000000ull; /* the HVS and the GPU take 40 bits */
	const mach_vm_size_t bytes = round_page((mach_vm_size_t)width * 4 * height);

	for (uint32_t i = 0; i < DTV_KMS_BUFFERS; i++) {
		IOByteCount length = 0;

		fMemory[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		    kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
			kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone |
			kIOMapWriteCombineCache,
		    bytes, limit - 1);
		if (fMemory[i] == nullptr) {
			dropBuffers();
			return false;
		}
		fPhys[i] = fMemory[i]->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
		fMap[i] = fMemory[i]->map(kIOMapWriteCombineCache);
		if (fPhys[i] == 0 || fMap[i] == nullptr || length < bytes ||
		    fPhys[i] + bytes > limit) {
			dropBuffers();
			return false;
		}
		fBytes[i] = (uint8_t *)fMap[i]->getAddress();
	}
	fPitch = width * 4;
	fWidest = width;
	fTallest = height;
	for (uint32_t i = 0; i < DTV_KMS_BUFFERS; i++) {
		black(i, width, height);
	}
	return true;
}

const char *DtvScreen::findBuffers(void)
{
	const size_t sizes = sizeof(kDtvScreenSizes) / sizeof(kDtvScreenSizes[0]);

	for (size_t i = 0; i < sizes; i++) {
		if (makeBuffers(kDtvScreenSizes[i].width, kDtvScreenSizes[i].height)) {
			giveToGpu();
			dtvScreenLog("3 buffers of %ux%u, %u MB in all, at %#llx %#llx %#llx%s", fWidest,
				     fTallest, fPitch * fTallest / 1000000u * DTV_KMS_BUFFERS, fPhys[0],
				     fPhys[1], fPhys[2],
				     i == 0 ? "" : ": no memory for more, larger signals are not offered");
			return nullptr;
		}
	}
	return "no memory in one piece for three buffers of 1920x1080";
}

/* The GPU knows them for good, so they are never given back. */
void DtvScreen::giveToGpu(void)
{
	int rc = 0;

	for (uint32_t i = 0; i < DTV_KMS_BUFFERS && rc == 0; i++) {
		rc = dtv_v3d_present_target(kScreenFirstTarget + i, fMemory[i], fPitch, fWidest,
					    fTallest);
	}
	fGpu = rc == 0;
	if (rc != 0) {
		dtvScreenLog("the GPU does not take the buffers (%d): the processor copies the frames",
			     rc);
	}
}

/*
 * The display, before any monitor is known.  IOMobileFramebuffer.framework counts the children of
 * /arm-io whose device_type is "display-subsystem" (the first display's, in the tree the loader
 * gives) or "ext-display-subsystem", and waits for as many framebuffers: the node goes with the
 * service, and WindowServer must find both as it starts (Pectin, publish_secondary_display_node).
 */
bool DtvScreen::publish(void)
{
	static const char type[] = "ext-display-subsystem";
	IORegistryEntry *parent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry *node =
	    OSDynamicCast(IORegistryEntry, OSMetaClass::allocClassWithName("IORegistryEntry"));
	OSData *data = OSData::withBytes(type, sizeof(type));
	bool counted = false;

	if (parent != nullptr && node != nullptr && data != nullptr && node->init()) {
		node->setProperty("device_type", data);
		node->setName("disp-hdmi-secondary", gIODTPlane);
		counted = node->attachToParent(parent, gIODTPlane);
	}
	if (counted) {
		/* Until a monitor says better: the signals of every monitor, on a display that is
		 * not there, as Pectin's port that waits. */
		(void)dtv_timings_read(nullptr, 0, &fAll);
		dtv_screen_offer(&fOffer, &fAll, fWidest, fTallest);
		fFramebuffer = DtvScreenFramebuffer::make(this, &fOffer);
		if (fFramebuffer == nullptr) {
			node->detachFromParent(parent, gIODTPlane);
		}
	} else {
		dtvScreenLog("no node under /arm-io for a second display");
	}
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(node); /* the plane holds it */
	OSSafeReleaseNULL(parent);
	return fFramebuffer != nullptr;
}

/*
 * The first display stays the main one.  macOS takes for the main display the first it is given, and
 * the kernel gives the services that were there before the program asked the last one first
 * (IOServiceUserNotification::copyNextObject takes from the end of the set): ours, come after,
 * took the menus, the Dock and the login window with it, to a port that may have no monitor
 * (m27-hw-291).  So the first display is put again at the end of what its class keeps, once ours is
 * published, and before WindowServer asks.  A program that is there already has them in the order
 * they came, which is the right one.
 */
static void firstDisplayFirst(IOService *first)
{
	OSDictionary *match = IOService::serviceMatching("DtvScreenFramebuffer");
	IOService *ours = match == nullptr
			      ? nullptr
			      : IOService::waitForMatchingService(match, kPublishedS * 1000000000ull);

	OSSafeReleaseNULL(match);
	if (ours == nullptr) {
		dtvScreenLog("not published in %u s: macOS may take it for the main display",
			     (unsigned)kPublishedS);
		return;
	}
	ours->release();
	dtv_metaclass_instance_last(first);
}

const char *DtvScreen::bringUp(void)
{
	OSDictionary *match = serviceMatching("DtvMobileFramebuffer");
	IOService *first = match == nullptr
			       ? nullptr
			       : waitForMatchingService(match, kFirstDisplayS * 1000000000ull);
	const char *why;

	OSSafeReleaseNULL(match);
	if (first == nullptr) {
		return "the first display did not start in a minute";
	}
	why = takePort();
	if (why == nullptr) {
		why = findBuffers();
	}
	if (why == nullptr && !publish()) {
		why = "no framebuffer for macOS";
	}
	if (why == nullptr) {
		firstDisplayFirst(first);
	}
	first->release();
	return why;
}

/* --- The steps ------------------------------------------------------------------------------- */

/* A port that does not go dark may still read the buffers: they stay, and nothing is written there
 * again, for no step of dtv_screen.h comes after that one but to tell macOS. */
bool DtvScreen::dark(void)
{
	int rc = dtv_kms_stop(&fKms);

	if (rc == DTV_KMS_OK) {
		return true;
	}
	dtvScreenLog("given up for this boot: the port did not go dark (%d), its buffers are left to it",
		     rc);
	IOLockLock(fLock);
	dtv_screen_give_up(&fState);
	IOLockUnlock(fLock);
	return false;
}

enum dtv_screen_lit DtvScreen::startSignal(const struct dtv_timing *timing, uint32_t width,
					   uint32_t height)
{
	enum dtv_screen_lit how;
	int rc;

	dtvHdmiClocksTake();
	rc = dtv_kms_start(&fKms, timing, &fAll.sink, fPhys, DTV_KMS_BUFFERS, fPitch, width, height);
	dtvHdmiClocksGive();
	if (!fReported) {
		dtv_kms_report(&fKms); /* the first start: light() has the registers before it */
		fReported = true;
	}
	how = dtv_screen_lit_of(rc);
	if (how == DTV_SCREEN_LIT) {
		fScanW = width;
		fScanH = height;
		return how;
	}
	dtvScreenLog("signal %ux%u at %u.%03u Hz, picture %ux%u: not lit (%d)%s", timing->width,
		     timing->height, timing->millihertz / 1000u, timing->millihertz % 1000u, width,
		     height, rc,
		     how == DTV_SCREEN_NEVER  ? ": given up for this boot"
		     : how == DTV_SCREEN_AWAY ? ": the monitor went"
					      : "");
	return how;
}

/* The same signal, for a picture of another size.  A failure that ends the port ends it here; after
 * the others the caller has a dark port, and what to show. */
enum dtv_screen_lit DtvScreen::scan(uint32_t width, uint32_t height)
{
	enum dtv_screen_lit how = startSignal(&fSignal, width, height);

	if (how == DTV_SCREEN_NEVER) {
		IOLockLock(fLock);
		dtv_screen_give_up(&fState);
		IOLockUnlock(fLock);
	}
	return how;
}

void DtvScreen::readMonitor(void)
{
	const struct dtv_timing *first;
	bool ok = true, taken;
	int blocks = 0;

	IOLockLock(fLock);
	bool monitor = dtv_screen_wanted(&fState) == DTV_SCREEN_MONITOR;
	IOLockUnlock(fLock);
	if (monitor) {
		blocks = dtv_kms_edid(&fKms, fEdid, DTV_EDID_MAX_BLOCKS);
		ok = blocks > 0;
	}
	size_t bytes = blocks > 0 ? (size_t)blocks * DTV_EDID_BLOCK_BYTES : 0;
	bool good = dtv_timings_read(bytes != 0 ? fEdid : nullptr, bytes, &fAll);
	fHasInfo = good && dtv_edid_parse(fEdid, bytes, &fInfo);
	dtv_screen_offer(&fOffer, &fAll, fWidest, fTallest);
	first = dtv_timings_best(&fOffer, UINT32_MAX, fPitch * fTallest);

	IOLockLock(fLock);
	taken = dtv_screen_read_done(&fState, ok, &fOffer, first != nullptr ? first->id : 0u);
	IOLockUnlock(fLock);
	if (!taken) {
		dtvScreenLog("no EDID yet (%d): read again in a second", blocks);
		return;
	}
	/* (never the monitor's serial number) */
	dtvScreenLog("%s: %s \"%s\", %ux%u mm, %s, %u signals of %u, first %ux%u at %u.%03u Hz",
		     !monitor ? "no monitor, lit all the same (dtvscreen2=2)"
		     : good   ? "monitor"
			      : "monitor without a good EDID, the signals of every monitor",
		     fHasInfo ? fInfo.manufacturer : "?",
		     fHasInfo && fInfo.name_present ? fInfo.name : "", fAll.sink.width_mm,
		     fAll.sink.height_mm, fAll.sink.hdmi ? "HDMI" : "DVI", fOffer.count, fAll.count,
		     first != nullptr ? first->width : 0u, first != nullptr ? first->height : 0u,
		     first != nullptr ? first->millihertz / 1000u : 0u,
		     first != nullptr ? first->millihertz % 1000u : 0u);
}

/* The signal on, black.  The frames given while it was dark are shown after it, unless they were
 * drawn for another signal. */
void DtvScreen::light(uint32_t id)
{
	const struct dtv_timing *timing = dtv_timings_find(&fOffer, id);
	enum dtv_screen_lit how = DTV_SCREEN_REFUSED;

	if (timing != nullptr) {
		if (!fReported) {
			dtv_kms_report(&fKms); /* as the firmware left them */
		}
		fFramebuffer->rest(fSignal.id != id);
		/* Buffer 0 may be on the screen.  What the firmware shows is none of ours: the start
		 * ends it itself. */
		if (!fKms.foreign && !dark()) {
			return;
		}
		black(0, timing->width, timing->height);
		how = startSignal(timing, timing->width, timing->height);
	}
	if (how == DTV_SCREEN_LIT) {
		char text[40];

		fSignal = *timing;
		fFramebuffer->modeIs(timing);
		snprintf(text, sizeof(text), "%ux%u@%u.%03u", timing->width, timing->height,
			 timing->millihertz / 1000u, timing->millihertz % 1000u);
		setProperty("Signal", text);
		dtvScreenLog("lit: %ux%u at %u.%03u Hz, id %#x", timing->width, timing->height,
			     timing->millihertz / 1000u, timing->millihertz % 1000u, id);
	}
	IOLockLock(fLock);
	dtv_screen_light_done(&fState, id, how);
	if (fState.failed) {
		dtvScreenLog("no signal goes: the port is left until it is plugged again or woken");
	}
	IOLockWakeup(fLock, &fState, false);
	IOLockUnlock(fLock);
}

/* What macOS reads first, then the state, then the word: it may ask for a mode at once. */
void DtvScreen::tell(uint32_t id)
{
	fFramebuffer->announce(&fOffer, fHasInfo ? &fInfo : nullptr, dtv_timings_find(&fOffer, id));
	IOLockLock(fLock);
	dtv_screen_told(&fState, id);
	IOLockUnlock(fLock);
	fFramebuffer->tellPresence(true);
	dtvScreenLog("macOS is told: a display, %u signals, on id %#x", fOffer.count, id);
}

void DtvScreen::gone(void)
{
	fFramebuffer->tellPresence(false);
	fFramebuffer->rest(true);
	(void)dark();
	removeProperty("Signal");
	dtvScreenLog("macOS is told: no display");
	IOLockLock(fLock);
	dtv_screen_done(&fState, DTV_SCREEN_GONE);
	IOLockWakeup(fLock, &fState, false);
	IOLockUnlock(fLock);
}

bool DtvScreen::step(void)
{
	enum dtv_screen_step step;
	uint32_t id;

	IOLockLock(fLock);
	step = dtv_screen_next(&fState);
	id = step == DTV_SCREEN_LIGHT || fState.lit == 0u ? fState.target : fState.lit;
	IOLockUnlock(fLock);
	switch (step) {
	case DTV_SCREEN_WAIT:
		return false;
	case DTV_SCREEN_READ:
		readMonitor();
		break;
	case DTV_SCREEN_LIGHT:
		light(id);
		break;
	case DTV_SCREEN_TELL:
		tell(id);
		break;
	case DTV_SCREEN_GONE:
		gone();
		break;
	case DTV_SCREEN_DARK:
	case DTV_SCREEN_END:
		fFramebuffer->rest(false); /* a frame may be there for a wake that just came */
		(void)dark();
		dtvScreenLog("dark: %s", step == DTV_SCREEN_END ? "the machine stops"
								: "the display sleeps");
		IOLockLock(fLock);
		dtv_screen_done(&fState, step);
		IOLockWakeup(fLock, &fState, false);
		IOLockUnlock(fLock);
		break;
	}
	return true;
}

/* --- The thread ------------------------------------------------------------------------------ */

void DtvScreen::threadEntry(void *self, wait_result_t)
{
	DtvScreen *screen = static_cast<DtvScreen *>(self);

	screen->work();
	IOLockLock(screen->fLock);
	screen->fRunning = false;
	IOLockWakeup(screen->fLock, &screen->fState, false);
	IOLockUnlock(screen->fLock);
	screen->release();
	(void)thread_terminate(current_thread());
}

void DtvScreen::work(void)
{
	const char *why = bringUp();
	uint64_t pollAt = 0;

	if (why != nullptr) {
		dtvScreenLog("off: %s", why);
		return;
	}
	for (;;) {
		uint64_t now = dtvScreenMicros();
		uint64_t deadline = 0;
		bool quit;

		if (now >= pollAt) {
			bool connected = dtv_kms_connected(&fKms);

			IOLockLock(fLock);
			dtv_screen_reading(&fState, connected);
			pollAt = now + 1000ull * (fState.settled ? kPollMs : kFirstPollMs);
			IOLockUnlock(fLock);
			fFramebuffer->sayCost();
		}
		while (step()) {
		}
		if (fFramebuffer->showNext()) {
			continue; /* one frame, then a look at the rest */
		}
		now = dtvScreenMicros();
		clock_interval_to_deadline(pollAt > now ? (uint32_t)(pollAt - now) : 1u,
					   kMicrosecondScale, &deadline);
		IOLockLock(fLock);
		if (!fWake) {
			(void)IOLockSleepDeadline(fLock, &fWake, deadline, THREAD_UNINT);
		}
		fWake = false;
		quit = fQuit;
		IOLockUnlock(fLock);
		if (quit) {
			return;
		}
	}
}
