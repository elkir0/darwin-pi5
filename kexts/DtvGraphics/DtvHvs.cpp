/*
 * DtvHvs: the HVS (Hardware Video Scaler) of BCM2712 read, and one page flip proved, the shell
 * of the core dtv_hvs.c (see that file for the registers, the display list and their sources,
 * and kexts/README.md for how a driver is made here).  After Pectin 3c57ff2 (MIT).
 *
 * Off by default: without the boot argument dtvhvs= this start() logs nothing and returns
 * false.  dtvhvs=1 maps the registers and logs the snapshot of every channel once, then every
 * ten seconds for a minute.  dtvhvs=2 does that too, and thirty seconds after the start proves
 * one flip: a buffer of the plane's size is filled with the frame on screen and a bright band
 * is painted across its top, the core copies the firmware's display list and points the copy at
 * the buffer, the HVS takes it at its next frame, the band is left on screen for three
 * seconds, and the firmware's list is armed again.
 *
 * Nothing of this file waits in start(): the work runs on a thread call.  The HVS's registers
 * are mapped uncached, like any device's; the frame is copied a word at a time through a
 * volatile pointer, for the console frame is mapped as device memory, where memcpy's wide
 * accesses at a pixel offset that is not 16-byte aligned take an alignment fault
 * (DtvMobileFramebuffer.cpp, m27-mu-56).
 *
 * dtvHvsScale(), at the end, is another door to the same core, for DtvMobileFramebuffer's
 * dtvfbmodes=1: it needs neither this service nor dtvhvs=.  The ring of screen buffers under it
 * (dtvHvsRingSet() and its four companions, DtvHvsScale.h) is a third: each buffer's list is
 * written once, and a flip is one write of the list pointer.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 */
#include "DtvHvsScale.h"
#include "DtvPlatform.h"
#include "dtv_hvs.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

/* The SoC's peripherals, and the HVS in them (DtvPowerButton.cpp has the same base). */
static const uint64_t kDtvSocBase = 0x1000000000ull;

/* What the shell does, and when (the brief). */
enum {
	kDtvHvsSnapshotEveryMs = 10000, /* a snapshot of every channel every 10 s */
	kDtvHvsSnapshots = 7,		/* at 0, 10, ... 60 s */
	kDtvHvsFlipAtMs = 30000,	/* the flip 30 s after the start */
	kDtvHvsHoldMs = 3000,		/* the band on screen for 3 s */
	kDtvHvsBandPx = 64,		/* the band is 64 pixels high */
	kDtvHvsWaitMs = 100,		/* at most this long for each arm */
	kDtvHvsMaxPlanePx = 4096,	/* a plane larger than this is not copied */
};

/* One user of the channel's list pointer at a time: the flip of dtvhvs=2 or dtvHvsScale(). */
static volatile UInt32 gDtvHvsBusy;

class DtvHvs : public IOService
{
	OSDeclareDefaultStructors(DtvHvs);

	thread_call_t fTick = nullptr;
	volatile bool fStopping = false;
	volatile void *fRegs = nullptr;		     /* the HVS's registers, mapped once */
	IOBufferMemoryDescriptor *fBuffer = nullptr; /* the frame of ours, for the flip */
	IOMemoryMap *fBufferMap = nullptr;
	IOMemoryDescriptor *fFrameDesc = nullptr; /* the firmware's frame, to copy it */
	IOMemoryMap *fFrameMap = nullptr;
	uint64_t fBufferPhys = 0;
	uint32_t fStartMs = 0;	 /* when the first tick ran */
	uint32_t fSnapshots = 0; /* the snapshots logged so far */
	bool fFlipped = false;	 /* the flip ran, or was refused: once */
	uint32_t fMode = DTV_HVS_MODE_OFF;

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static uint32_t rd32(void *ctx, uint32_t off);
	static void wr32(void *ctx, uint32_t off, uint32_t val);
	static void delayMs(void *ctx, uint32_t ms);
	static uint32_t nowMs(void *ctx);
	static void logCore(void *ctx, const char *fmt, ...);
	void bringUp();
	void snapshotAll(uint32_t layout);
	bool findPlane(uint32_t layout, struct dtv_hvs_snapshot *s);
	bool makeBuffer(const struct dtv_hvs_snapshot *s);
	void flip(uint32_t layout, const struct dtv_hvs_snapshot *s);
	void releaseBuffer();
	void tick();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvHvs, IOService);

/* --- The ops the core sees ------------------------------------------------------------------ */

uint32_t DtvHvs::rd32(void *ctx, uint32_t off)
{
	DtvHvs *self = static_cast<DtvHvs *>(ctx);

	if (self->fRegs == nullptr || off >= DTV_HVS_LEN) {
		return 0xffffffffu; /* not mapped: the core reads that as an absent block */
	}
	return *(static_cast<volatile uint32_t *>(self->fRegs) + off / 4u);
}

void DtvHvs::wr32(void *ctx, uint32_t off, uint32_t val)
{
	DtvHvs *self = static_cast<DtvHvs *>(ctx);

	if (self->fRegs == nullptr || off >= DTV_HVS_LEN) {
		return;
	}
	/* The words of a list are written in order and the list pointer last: each write is
	 * ordered before the next, and the arm before anything that follows it (Pectin's dsb
	 * sy before its own arm, display_bcm2712.cpp:226). */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(static_cast<volatile uint32_t *>(self->fRegs) + off / 4u) = val;
	__asm__ volatile("dmb oshst" ::: "memory");
}

void DtvHvs::delayMs(void *ctx, uint32_t ms)
{
	(void)ctx;
	IOSleep(ms);
}

uint32_t DtvHvs::nowMs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

/* The core's lines, each already beginning with "dtvhvs: ". */
void DtvHvs::logCore(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* The shell's own lines about the flip. */
static void dtvHvsLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void dtvHvsLog(const char *fmt, ...)
{
	va_list ap;
	char line[256];

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* --- The thread call ------------------------------------------------------------------------ */

void DtvHvs::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvHvs *>(param0)->tick();
}

/* The first tick: map the HVS, and say what it is. */
void DtvHvs::bringUp()
{
	static const struct dtv_hvs_ops kOps = {rd32, wr32, delayMs, nowMs, logCore};
	uint32_t layout;

	fStartMs = nowMs(this);
	/* The registers, mapped for good: Device-nGnRE memory, uncacheable (DtvPlatform.h).
	 * Registers and the list memory, no buffer: a register write reaches the device. */
	fRegs = dtv_platform_map(kDtvSocBase + DTV_HVS_BASE, DTV_HVS_LEN);
	if (fRegs == nullptr) {
		IOLog("dtvhvs: the HVS at %#llx could not be mapped: off\n",
		      (unsigned long long)(kDtvSocBase + DTV_HVS_BASE));
		return;
	}
	layout = dtv_hvs_identify(&kOps, this);
	if (layout == 0u) {
		IOLog("dtvhvs: the HVS is of neither layout (version register %#x): off\n",
		      rd32(this, 0x00u));
		return;
	}
	IOLog("dtvhvs: dtvhvs=%u: the HVS at %#llx, layout %s, version register %#x\n", fMode,
	      (unsigned long long)(kDtvSocBase + DTV_HVS_BASE),
	      layout == DTV_HVS_ID_D0 ? "D0" : "C0", rd32(this, 0x00u));
	/* The first snapshot, at 0 s: the brief's "once", and the first of the seven. */
	IOLog("dtvhvs: t+0 s: snapshot 1 of %u\n", kDtvHvsSnapshots);
	snapshotAll(layout);
	fSnapshots = 1u;
}

/* --- The snapshots ------------------------------------------------------------------------- */

/* Every channel, one line each.  A channel whose registers did not answer is said so. */
void DtvHvs::snapshotAll(uint32_t layout)
{
	static const struct dtv_hvs_ops kOps = {rd32, wr32, delayMs, nowMs, logCore};
	struct dtv_hvs_snapshot s = {};
	uint32_t channel;

	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		if (!dtv_hvs_snapshot(&s, &kOps, this, layout, channel)) {
			IOLog("dtvhvs: ch%u: its registers did not answer\n", channel);
			continue;
		}
		dtv_hvs_format(&kOps, this, &s);
		/* The raw words of the list the channel runs, for the first snapshot only: the flip
		 * refused the firmware's list on the board (m27-hw-71), and these say why. */
		if (fSnapshots == 0u && s.ch.enabled && s.ch.readable) {
			uint32_t w[16];

			for (uint32_t i = 0u; i < 16u; i++) {
				w[i] = rd32(this, DTV_HVS_DLIST +
						      ((s.ch.list + i) % DTV_HVS_DLIST_WORDS) * 4u);
			}
			IOLog("dtvhvs: ch%u list 0x%03x: %08x %08x %08x %08x %08x %08x %08x %08x "
			      "%08x %08x "
			      "%08x %08x %08x %08x %08x %08x\n",
			      channel, s.ch.list, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
			      w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
		}
	}
}

/*
 * The channel to flip: the one whose first plane is the console frame.  The boot console's
 * geometry and base are the platform expert's (PE_Video, what the loader handed XNU in
 * boot_args.Video): the frame DtvMobileFramebuffer draws into, and the one the firmware's
 * display list scans.  Pectin finds its channel the same way, by the plane's address
 * (display_bcm2712.cpp:253-293); HDMI0 is channel 0 on BCM2712 (P/: 2040), but that is not
 * assumed.  *s receives the snapshot of that channel.
 */
bool DtvHvs::findPlane(uint32_t layout, struct dtv_hvs_snapshot *s)
{
	static const struct dtv_hvs_ops kOps = {rd32, wr32, delayMs, nowMs, logCore};
	PE_Video video = {};
	uint64_t frame;
	uint32_t channel;

	if (IOService::getPlatform()->getConsoleInfo(&video) != kIOReturnSuccess) {
		IOLog("dtvhvs: flip: the console's geometry is unknown: nothing is written\n");
		return false;
	}
	/* As DtvMobileFramebuffer takes it: the base, page aligned (v_baseAddr reads
	 * 0x2bf000001 under QEMU: the low bits are not part of the address). */
	frame = (uint64_t)(video.v_baseAddr & ~0xfffull);
	if (frame == 0u) {
		IOLog("dtvhvs: flip: the console has no frame: nothing is written\n");
		return false;
	}
	for (channel = 0u; channel < DTV_HVS_CHANNELS; channel++) {
		if (!dtv_hvs_snapshot(s, &kOps, this, layout, channel) || !s->plane.ok) {
			continue;
		}
		if (s->plane.address != frame) {
			IOLog("dtvhvs: flip: ch%u scans 0x%llx, not the console frame 0x%llx\n",
			      channel, (unsigned long long)s->plane.address,
			      (unsigned long long)frame);
			continue;
		}
		if (s->plane.width > kDtvHvsMaxPlanePx || s->plane.height > kDtvHvsMaxPlanePx) {
			IOLog("dtvhvs: flip: ch%u's plane is %ux%u, larger than %u: nothing is "
			      "written\n",
			      channel, s->plane.width, s->plane.height, kDtvHvsMaxPlanePx);
			return false;
		}
		return true;
	}
	IOLog("dtvhvs: flip: no channel scans the console frame 0x%llx: nothing is written\n",
	      (unsigned long long)frame);
	return false;
}

/*
 * The frame of ours: the plane's size, physically contiguous, below 4 GiB, write-combined -- the
 * choice DtvEthernet.cpp and DtvNVMe.cpp make for memory a bus master reads on this board, where
 * the masters are not coherent with the CPU's caches.  kIOMapInhibitCache (Device memory) is not
 * used: it faults on the kernel's memset (DC ZVA) on this board (DtvEthernet.cpp, the mailbox
 * buffer of logs/uart_20261208-022028.log), so the buffer is filled a word at a time below.
 *
 * The address the HVS is given is the CPU physical address itself: the HVS is on the SoC, with
 * no dma_offset to add (that offset is RP1's, behind PCIe).  Pectin's scanout buffer is the same
 * (platform/bcm2712/dma.hpp: getPhysicalSegment, and that address in the display list).
 */
bool DtvHvs::makeBuffer(const struct dtv_hvs_snapshot *s)
{
	IOByteCount segLen = 0;
	mach_vm_size_t bytes;
	addr64_t phys;

	if (fBufferPhys != 0u) {
		return true; /* made once, and whole */
	}
	/* The plane's rows, each its pitch: the HVS reads pitch bytes a row, height rows. */
	bytes = (mach_vm_size_t)s->plane.pitch * (mach_vm_size_t)s->plane.height;
	if (bytes == 0u || bytes > 64u * 1024u * 1024u) {
		IOLog("dtvhvs: flip: the plane is %u bytes (%u x %u): not copied\n",
		      (uint32_t)bytes, s->plane.pitch, s->plane.height);
		return false;
	}
	/* HVS6 takes 40-bit physical addresses (PTR0[7:0] << 32 | PTR1) on both C0 and D0. */
	const mach_vm_address_t kHvsAddrLimit = 0x10000000000ull; /* 40-bit: 1 TiB */
	bytes = (bytes + 4095u) & ~(mach_vm_size_t)4095u;
	fBuffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryHostPhysicallyContiguous |
		kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    bytes, kHvsAddrLimit - 1ull);
	if (fBuffer == nullptr) {
		IOLog("dtvhvs: flip: a contiguous buffer of %llu bytes below 1 TiB could not be "
		      "allocated: nothing is written\n",
		      (unsigned long long)bytes);
		return false;
	}
	phys = fBuffer->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	fBufferMap = fBuffer->map(kIOMapWriteCombineCache);
	if (phys == 0u || fBufferMap == nullptr || segLen < bytes ||
	    phys + bytes > kHvsAddrLimit) {
		IOLog("dtvhvs: flip: the buffer is not one piece below 1 TiB (0x%llx, %llu "
		      "bytes): nothing is written\n",
		      (unsigned long long)phys, (unsigned long long)segLen);
		/* Nothing half-made is kept: a wired contiguous buffer is not left behind by a
		 * flip that did not happen, and a later call finds no buffer, not a broken one. */
		releaseBuffer();
		return false;
	}
	fBufferPhys = phys;
	return true;
}

/*
 * Fill the buffer with the frame on screen, a word at a time, and paint a bright band across its
 * top.  Both frames are mapped write-combined or as device memory, where the kernel's memcpy and
 * memset take an alignment fault at an offset that is not 16-byte aligned
 * (DtvMobileFramebuffer.cpp, m27-mu-56): one aligned 32-bit word a store, through volatile.
 * The band is opaque white in the plane's own format, XRGB8888 little-endian (docs/facts.md: a
 * pixel is a word A R G B, and 0xff0000ff is seen blue).
 */
static void dtvHvsFillFrame(volatile uint32_t *dst, const volatile uint32_t *src, uint32_t width,
			    uint32_t height, uint32_t pitch)
{
	uint32_t words = pitch / 4u;
	uint32_t x, y;

	for (y = 0u; y < height; y++) {
		for (x = 0u; x < words; x++) {
			dst[(size_t)y * words + x] = src[(size_t)y * words + x];
		}
	}
	/* The band: the top 64 rows, over the whole width of the plane. */
	for (y = 0u; y < kDtvHvsBandPx && y < height; y++) {
		for (x = 0u; x < width; x++) {
			dst[(size_t)y * words + x] = 0xffffffffu;
		}
	}
}

/* --- The flip -------------------------------------------------------------------------------- */

/* The band stays on screen: the core calls this between its two arms, with the core's own
 * context (this object), not a structure of the hold's -- read as one, its first word gave a
 * sleep of 142,844,664 ms on the board (m27-hw-74), and the firmware's list never came back. */
static void dtvHvsHoldOurs(void *ctx)
{
	(void)ctx;
	dtvHvsLog("dtvhvs: flip: ours is armed: holding for %u ms\n", kDtvHvsHoldMs);
	IOSleep(kDtvHvsHoldMs);
}

/*
 * The proof: the frame on screen into the buffer of ours, the band across its top, then the
 * core's flip -- the firmware's list copied, the copy pointing at the buffer, armed and taken,
 * held for three seconds, and the firmware's list armed again.  Every step is logged; a refusal
 * says why, and has written nothing (dtv_hvs.c).
 *
 * The buffer and the frame's mapping are kept from the first flip on, and released in free():
 * the flip runs once, and a wired contiguous buffer is not allocated and freed on a thread call
 * for nothing.
 */
void DtvHvs::flip(uint32_t layout, const struct dtv_hvs_snapshot *s)
{
	static const struct dtv_hvs_ops kOps = {rd32, wr32, delayMs, nowMs, logCore};
	struct dtv_hvs_flip fl = {};
	volatile uint32_t *ours;
	const volatile uint32_t *theirs;
	PE_Video video = {};
	IOByteCount frameBytes;
	IOPhysicalAddress frame;

	if (!makeBuffer(s)) {
		return;
	}
	/* The firmware's frame, to copy it: mapped as the console is. */
	if (IOService::getPlatform()->getConsoleInfo(&video) != kIOReturnSuccess) {
		IOLog("dtvhvs: flip: the console's geometry is unknown: nothing is written\n");
		return;
	}
	frame = (IOPhysicalAddress)(video.v_baseAddr & ~0xfffull);
	frameBytes = (IOByteCount)video.v_rowBytes * (IOByteCount)video.v_height;
	/* Only what the buffer holds is read from the frame: the plane's rows, each its pitch. */
	if (frameBytes < (IOByteCount)s->plane.pitch * s->plane.height) {
		IOLog("dtvhvs: flip: the console frame is %llu bytes, the plane %u x %u: nothing "
		      "is written\n",
		      (unsigned long long)frameBytes, s->plane.pitch, s->plane.height);
		return;
	}
	fFrameDesc = IOMemoryDescriptor::withPhysicalAddress(frame, frameBytes, kIODirectionIn);
	if (fFrameDesc != nullptr) {
		/* Read only: the frame is the firmware's, and nothing here writes it. */
		fFrameMap = fFrameDesc->map(kIOMapReadOnly);
	}
	if (fFrameMap == nullptr) {
		IOLog("dtvhvs: flip: the console frame at %#llx could not be mapped: nothing is "
		      "written\n",
		      (unsigned long long)frame);
		return;
	}
	theirs = reinterpret_cast<const volatile uint32_t *>(fFrameMap->getAddress());
	ours = reinterpret_cast<volatile uint32_t *>(fBufferMap->getAddress());

	dtvHvsLog("dtvhvs: flip: the buffer of ours at 0x%llx: the frame of ch%u (%ux%u, pitch "
		  "%u) copied into it, a %u-pixel white band across its top\n",
		  (unsigned long long)fBufferPhys, s->channel, s->plane.width, s->plane.height,
		  s->plane.pitch, kDtvHvsBandPx);
	dtvHvsFillFrame(ours, theirs, s->plane.width, s->plane.height, s->plane.pitch);
	__asm__ volatile("dsb sy" ::: "memory"); /* the words are written before the arm */

	dtv_hvs_flip_test(&fl, &kOps, this, layout, s->channel, fBufferPhys, dtvHvsHoldOurs,
			  kDtvHvsWaitMs);

	if (fl.result == DTV_HVS_FLIP_REFUSED) {
		dtvHvsLog("dtvhvs: flip: REFUSED, nothing written: %s\n", fl.why);
		return;
	}
	/* What each arm saw. */
	dtvHvsLog("dtvhvs: flip: armed list 0x%03x (%u words), FRCNT %u -> %u, LACT 0x%03x: "
		  "%s\n",
		  fl.ours.list, fl.words, fl.ours.frcnt0, fl.ours.frcnt1, fl.ours.lact,
		  fl.ours.taken ? "taken"
				: (fl.ours.stepped ? "the counter stepped, but the HVS kept "
						     "another list"
						   : "the counter never stepped"));
	dtvHvsLog("dtvhvs: flip: back to the firmware's list 0x%03x, FRCNT %u -> %u, LACT "
		  "0x%03x: %s\n",
		  fl.back.list, fl.back.frcnt0, fl.back.frcnt1, fl.back.lact,
		  fl.back.taken ? "taken"
				: (fl.back.stepped ? "the counter stepped, but the HVS kept "
						     "another list"
						   : "the counter never stepped"));
	dtvHvsLog("dtvhvs: flip: %s\n",
		  fl.result == DTV_HVS_FLIP_OK ? "PROVED: ours was taken, and the firmware's again"
		  : fl.result == DTV_HVS_FLIP_NOT_TAKEN
		      ? "NOT PROVED: ours was never taken; the "
			"firmware's list is armed again"
		      : "NOT RESTORED: ours was taken and the firmware's list "
			"was not taken back; it stays armed");
}

/* --- The thread call's work ----------------------------------------------------------------- */

/*
 * A snapshot at 0 s, then every ten seconds through 60 s, and the flip once, thirty seconds in --
 * by then the snapshots have shown whether the channel is stable.  Each tick schedules the next
 * for the earliest event still to come, so the flip falls at 30 s and not at the next multiple of
 * ten; with nothing left to do, no tick is scheduled at all (in mode 1 the flip is not an event).
 */
void DtvHvs::tick()
{
	static const struct dtv_hvs_ops kOps = {rd32, wr32, delayMs, nowMs, logCore};
	struct dtv_hvs_snapshot s = {};
	uint32_t layout, elapsed, next_ms;

	if (fStopping) {
		return;
	}
	/* The first tick brings the HVS up (it maps the registers and takes snapshot 1); it was
	 * never called on the board's first run (m27-hw-70: not one line), which no host test of
	 * the core could see. */
	if (fSnapshots == 0u && fRegs == nullptr) {
		bringUp();
	}
	if (fRegs == nullptr) {
		return;
	}
	layout = dtv_hvs_identify(&kOps, this);
	if (layout == 0u) {
		return; /* bringUp said so */
	}
	elapsed = nowMs(this) - fStartMs;

	/* A snapshot is due: at 10, 20, ... 60 s. */
	if (fSnapshots < kDtvHvsSnapshots && elapsed >= fSnapshots * kDtvHvsSnapshotEveryMs) {
		IOLog("dtvhvs: t+%u s: snapshot %u of %u\n", elapsed / 1000u, fSnapshots + 1u,
		      kDtvHvsSnapshots);
		snapshotAll(layout);
		fSnapshots++;
	}

	/* The flip, once, 30 s after the start, in mode 2. */
	if (!fFlipped && fMode == DTV_HVS_MODE_FLIP && elapsed >= kDtvHvsFlipAtMs) {
		fFlipped = true;
		if (!OSCompareAndSwap(0u, 1u, &gDtvHvsBusy)) {
			IOLog("dtvhvs: flip: dtvfbmodes is arming a list: not now, nothing is "
			      "written\n");
		} else {
			if (findPlane(layout, &s)) {
				flip(layout, &s);
			}
			(void)OSCompareAndSwap(1u, 0u, &gDtvHvsBusy);
		}
	}
	if (fStopping) {
		return; /* the flip's hold was long: stop() may have come in it */
	}

	/* What is still to come: the next snapshot, the flip, whichever is first. */
	next_ms = 0u;
	if (fSnapshots < kDtvHvsSnapshots) {
		next_ms = fSnapshots * kDtvHvsSnapshotEveryMs;
	}
	if (!fFlipped && fMode == DTV_HVS_MODE_FLIP &&
	    (next_ms == 0u || kDtvHvsFlipAtMs < next_ms)) {
		next_ms = kDtvHvsFlipAtMs;
	}
	if (next_ms == 0u) {
		IOLog("dtvhvs: done: %u snapshots, %s\n", fSnapshots,
		      fMode == DTV_HVS_MODE_FLIP ? "the flip ran" : "no flip asked (dtvhvs=1)");
		return;
	}
	/* Never in the past: an event whose time came during this tick waits for the next
	 * tick, a second from now at most. */
	{
		uint64_t deadline = 0;
		uint32_t wait_ms = next_ms > elapsed ? next_ms - elapsed : 1000u;

		clock_interval_to_deadline(wait_ms, kMillisecondScale, &deadline);
		/* The return says whether the call was already pending, not a failure. */
		(void)thread_call_enter_delayed(fTick, deadline);
	}
}

/* --- start, stop, free ---------------------------------------------------------------------- */

bool DtvHvs::start(IOService *provider)
{
	char arg[16] = {};

	/* OFF BY DEFAULT: without dtvhvs= nothing is logged and start() fails, as a driver that
	 * has no device here would. */
	if (!PE_parse_boot_arg_str("dtvhvs", arg, sizeof(arg))) {
		return false;
	}
	/* dtvhvs=1 reads, dtvhvs=2 reads and flips; anything else is off. */
	if (strcmp(arg, "1") == 0) {
		fMode = DTV_HVS_MODE_READ;
	} else if (strcmp(arg, "2") == 0) {
		fMode = DTV_HVS_MODE_FLIP;
	} else {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("dtvhvs: no thread call: off\n");
		return false;
	}
	thread_call_enter(fTick);
	return true;
}

void DtvHvs::stop(IOService *provider)
{
	fStopping = true;
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	IOService::stop(provider);
}

/* Let the frame's mapping and the buffer go: from free(), and from a buffer that could not be
 * made whole.  Idempotent. */
void DtvHvs::releaseBuffer()
{
	if (fFrameMap != nullptr) {
		fFrameMap->release();
		fFrameMap = nullptr;
	}
	if (fFrameDesc != nullptr) {
		fFrameDesc->release();
		fFrameDesc = nullptr;
	}
	if (fBufferMap != nullptr) {
		fBufferMap->release();
		fBufferMap = nullptr;
	}
	if (fBuffer != nullptr) {
		fBuffer->release();
		fBuffer = nullptr;
	}
	fBufferPhys = 0u;
}

void DtvHvs::free()
{
	if (fTick != nullptr) {
		thread_call_free(fTick);
		fTick = nullptr;
	}
	releaseBuffer();
	IOService::free();
}

/* --- The scaled picture and the ring (dtvfbmodes=1, DtvHvsScale.h) ---------------------------- */

/* The registers, mapped at the first call that may sleep, and for good (there is no unmap,
 * DtvPlatform.h), and what the core keeps between two calls.  gScaler is written under
 * gDtvHvsBusy only. */
static volatile uint32_t *gScaleRegs;
static struct dtv_hvs_scaler gScaler;

static uint32_t dtvHvsScaleRd32(void *ctx, uint32_t off)
{
	(void)ctx;
	return off < DTV_HVS_LEN ? gScaleRegs[off / 4u] : 0xffffffffu;
}

static void dtvHvsScaleWr32(void *ctx, uint32_t off, uint32_t val)
{
	(void)ctx;
	if (off >= DTV_HVS_LEN) {
		return;
	}
	/* Ordered as DtvHvs::wr32: the list's words before the arm, the arm before what follows. */
	__asm__ volatile("dmb oshst" ::: "memory");
	gScaleRegs[off / 4u] = val;
	__asm__ volatile("dmb oshst" ::: "memory");
}

static void dtvHvsScaleDelayMs(void *ctx, uint32_t ms)
{
	(void)ctx;
	IOSleep(ms);
}

static uint32_t dtvHvsScaleNowMs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

/* dtv_hvs_scale() logs nothing itself: its caller says one line of what it returns. */
static void dtvHvsScaleLog(void *ctx, const char *fmt, ...)
{
	(void)ctx;
	(void)fmt;
}

static const struct dtv_hvs_ops kScaleOps = {dtvHvsScaleRd32, dtvHvsScaleWr32, dtvHvsScaleDelayMs,
					     dtvHvsScaleNowMs, dtvHvsScaleLog};

/* The HVS's registers, mapped once: nullptr when the block did not map.  May sleep. */
static volatile uint32_t *dtvHvsRegs(void)
{
	if (gScaleRegs == nullptr) {
		gScaleRegs = static_cast<volatile uint32_t *>(
		    dtv_platform_map(kDtvSocBase + DTV_HVS_BASE, DTV_HVS_LEN));
	}
	return gScaleRegs;
}

enum dtv_hvs_scale_result dtvHvsScaleRect(struct dtv_hvs_scale *out, uint64_t frame, uint32_t pitch,
					  uint32_t width, uint32_t height,
					  const struct dtv_hvs_place *dst)
{
	memset(out, 0, sizeof(*out));
	out->result = DTV_HVS_SCALE_REFUSED;
	if (!OSCompareAndSwap(0u, 1u, &gDtvHvsBusy)) {
		out->why = "the flip of dtvhvs=2 is running";
		return out->result;
	}
	if (dtvHvsRegs() == nullptr) {
		out->why = "the HVS could not be mapped";
	} else {
		(void)dtv_hvs_scale_rect(out, &gScaler, &kScaleOps, nullptr, frame, pitch, width,
					 height, dst, kDtvHvsWaitMs);
	}
	(void)OSCompareAndSwap(1u, 0u, &gDtvHvsBusy);
	return out->result;
}

enum dtv_hvs_scale_result dtvHvsScale(struct dtv_hvs_scale *out, uint64_t frame, uint32_t pitch,
				      uint32_t width, uint32_t height)
{
	return dtvHvsScaleRect(out, frame, pitch, width, height, nullptr);
}

const char *dtvHvsRingSet(uint64_t frame, uint32_t pitch, const uint64_t *address, uint32_t count)
{
	char arg[16] = {};
	const char *why;

	if (!OSCompareAndSwap(0u, 1u, &gDtvHvsBusy)) {
		return "another caller holds the channel's list pointer";
	}
	if (PE_parse_boot_arg_str("dtvhvs", arg, sizeof(arg)) && strcmp(arg, "2") == 0) {
		/* The flip test arms lists of its own, and takes the channel from the ring: its
		 * lists would then be built from one the firmware has left. */
		why = "dtvhvs=2 proves its flip, and arms lists of its own";
	} else if (dtvHvsRegs() == nullptr) {
		why = "the HVS could not be mapped";
	} else {
		why = dtv_hvs_ring_set(&gScaler, &kScaleOps, nullptr, frame, pitch, address, count);
	}
	(void)OSCompareAndSwap(1u, 0u, &gDtvHvsBusy);
	return why;
}

/* A buffer of the ring as its callers number them: -1 for the core's none. */
static int dtvHvsRingIndex(uint32_t i)
{
	return i == DTV_HVS_RING_NONE ? -1 : (int)i;
}

/*
 * The ring between two frames.  None takes gDtvHvsBusy, sleeps or logs.  The caller serializes
 * them with dtvHvsScale() and dtvHvsRingSet(), and so keeps them from the flip test of dtvhvs=2,
 * which arms lists of its own under that lock.  With no registers mapped there is no ring.
 */
int dtvHvsRingFree(void)
{
	if (gScaleRegs == nullptr) {
		return -1;
	}
	return dtvHvsRingIndex(dtv_hvs_ring_free(&gScaler, &kScaleOps, nullptr));
}

int dtvHvsRingRunning(void)
{
	if (gScaleRegs == nullptr) {
		return -1;
	}
	return dtvHvsRingIndex(dtv_hvs_ring_running(&gScaler, &kScaleOps, nullptr));
}

bool dtvHvsRingArm(uint32_t index)
{
	return gScaleRegs != nullptr && dtv_hvs_ring_arm(&gScaler, &kScaleOps, nullptr, index);
}

void dtvHvsRingHome(void)
{
	if (gScaleRegs != nullptr) {
		dtv_hvs_ring_home(&gScaler, &kScaleOps, nullptr);
	}
}
