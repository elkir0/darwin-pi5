/*
 * DtvHdmiAudio: a test tone out of the BCM2712's HDMI audio, the shell of the core
 * dtv_hdmiaudio.c (see that file for the hardware sequence and its sources, and kexts/README.md
 * for how a driver is made here).  After Pectin drivers/audio/ (MIT, commit 3c57ff2); none of
 * its hooks of Apple's kernel binary is ported.
 *
 * Off by default: without the boot argument dtvhdmiaudio= this start() logs nothing and returns
 * false.  dtvhdmiaudio=1 probes only: both ports' link checks, the PHY/RM words, the TMDS clock
 * and the N/CTS a 48 kHz stream would use, the MAI and DMA registers as they are -- nothing is
 * written.  dtvhdmiaudio=2 also plays a 1 kHz sine (stereo, 48 kHz, 16-bit, amplitude 3277,
 * -20 dBFS) for dtvhdmiaudio_secs= seconds (default 60), then stops and restores what the
 * firmware had.  While it plays, one line is logged a second, each beginning "DtvHdmiAudio: ".
 *
 * dtvhdmiaudio=3 ("feed") brings the audio block up exactly as mode 2 does -- same start
 * sequence, link checks, InfoFrame, N/CTS -- but arms no DMA (its DREQ does not come,
 * m27-hw-93) and plays nothing by itself: it publishes a user client (DtvHdmiAudioUserClient,
 * below) whose clientMemoryForType(0) is a ring shared with the Core Audio plug-in
 * tools/audio/hdmi (dtv_hdmiaudio_ring.h).  The plug-in's external method 0 starts a feed: a
 * time-constraint thread writes the ring's frames to the MAI FIFO as IEC 60958 subframes until
 * the FIFO is full, silence when the ring is empty, and sleeps between bursts so no core is
 * pinned (unlike experiment 4's tight loop, m27-hw-96).  A plain thread call did it first and
 * came too late for the 0.5 ms FIFO: 41,000 to 47,800 frames a second (m27-hw-99).  Method 1,
 * or the client closing, stops it.
 * Modes 1 and 2 are unchanged.
 *
 * Nothing of this file waits in start(): the work runs on a thread call.  The blocks the core
 * names are mapped for good with dtv_platform_map (DtvPlatform.h: Device-nGnRE memory), for
 * BOTH ports, because which port carries the picture is not known until the link checks are
 * read.  The ring and its DMA control block are ONE physically contiguous buffer below 4 GiB
 * (IOBufferMemoryDescriptor, as DtvHvs.cpp and DtvNVMe.cpp allocate DMA memory).  The DMA40
 * masters use the CPU physical address of RAM directly (Pectin platform/dma.hpp: there is no
 * RP1-style dma_offset on the SoC) -- that is logged, not assumed further.  The buffer is
 * ordinary cached memory: once it is filled, prepare(kIODirectionOut) cleans the CPU caches
 * before the DMA reads it, and complete() follows the stop.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 */
#include "DtvPlatform.h"
#include "dtv_hdmiaudio.h"
#include "dtv_hdmiaudio_ring.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeysPrivate.h> /* the family's locking keys */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>

/* The blocks' CPU physical addresses: the SoC's peripherals at 0x10_00000000 + the device
 * tree's address (Pectin hdmi_audio_bcm2712.cpp:15-21; bcm2712-rpi-5-b.dtb). */
static const uint64_t kHdmiPhys[2] = {0x107c701400ull, 0x107c706400ull};
static const uint64_t kPhyPhys[2] = {0x107c701d00ull, 0x107c706d00ull};
static const uint64_t kRmPhys[2] = {0x107c702000ull, 0x107c707000ull};
static const uint64_t kPacketPhys[2] = {0x107c703800ull, 0x107c708800ull};
static const uint64_t kMaiPhys[2] = {0x107c720010ull, 0x107c720030ull};
static const uint64_t kDvpPhys = 0x107c700000ull; /* shared by the two ports */
static const uint64_t kDmaPhys = 0x1000010a00ull; /* DMA40 channel 10, shared (DT: dma@10600) */
static const uint64_t kHvsPhys = 0x107c580000ull; /* the HVS version register (DtvHvs.cpp) */

/* The map sizes (Pectin hdmi_audio_bcm2712.cpp:267-271). */
enum {
	kHdmiLen = 0x200,
	kPhyLen = 0x58,
	kRmLen = 0x20,
	kPacketLen = 0xb4,
	kMaiLen = 0x14,
	kDvpLen = 0x0c,
	kDmaLen = 0x100,
	kHvsLen = 0x1000,
};

/* The dmas words of the two HDMI ports in the firmware's device tree (hdmi@7c701400 and
 * hdmi@7c706400): the DREQ is the low 5 bits, 10 for HDMI0 and 17 for HDMI1. */
static const uint32_t kDmas[2] = {0x41fa000au, 0x41fa0011u};

/* The tone: one period of 1 kHz at 48 kHz, 48 samples, amplitude 3277 (-20 dBFS).  The ring
 * holds 256 periods exactly, so the loop is seamless. */
static const int16_t kTone[48] = {
    0,	   428,	  848,	 1254,	1638,  1995,  2317,  2600,  2838,  3028,  3165,	 3249,
    3277,  3249,  3165,	 3028,	2838,  2600,  2317,  1995,  1638,  1254,  848,	 428,
    0,	   -428,  -848,	 -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249,
    -3277, -3249, -3165, -3028, -2838, -2600, -2317, -1995, -1639, -1254, -848,	 -428,
};

/* The shell's cadence.  The position is polled faster than a second -- at 48 kHz the
 * 12288-frame ring wraps 3.9 times a second, so a once-a-second read alone would alias -- and
 * one line is logged a second, with the frames accumulated over the polls (mod the ring each
 * poll), about 48,000. */
enum {
	kPollMs = 20,
	kLogEveryMs = 1000,
	kDefaultSecs = 60,
	kRateHz = 48000,
	/* The feed's cadence (mode 3).  The MAI FIFO holds about 0.5 ms of audio (m27-hw-95: 48
	 * words drained within 2 ms), so a burst every 150 us keeps it from running dry, and each
	 * wake writes at most kFeedBurstFrames frames before sleeping. */
	kFeedIntervalUs = 150,
	kFeedComputeUs = 50,	 /* the time constraint: this much work ... */
	kFeedConstraintUs = 150, /* ... done within this much of the wake */
	kFeedBurstFrames = 512, /* bounded by the FIFO: writing stops when it is full */
};

static uint32_t dtvHdmiAudioNowMs()
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

class DtvHdmiAudio : public IOService
{
	OSDeclareDefaultStructors(DtvHdmiAudio);

	thread_call_t fTick = nullptr;
	volatile bool fStopping = false;
	volatile void *fRegs[2][DTV_HDMIAUDIO_BLK_COUNT] = {};
	volatile void *fHvs = nullptr;
	struct dtv_hdmiaudio_state fAudio = {};
	bool fInited = false;	 /* the core accepted the config */
	bool fBroughtUp = false; /* the first tick ran */
	bool fPlaying = false;
	bool fPrepared = false; /* the ring's caches were cleaned for the DMA */
	uint32_t fMode = 0;
	uint32_t fSecs = kDefaultSecs;
	uint32_t fPort = 0;
	IOBufferMemoryDescriptor *fBuffer = nullptr;
	uint32_t *fRing = nullptr;
	uint64_t fRingPhys = 0;
	uint32_t fStartMs = 0;
	uint32_t fLastLogMs = 0;
	uint32_t fPrevPos = 0;
	uint32_t fAccum = 0;
	uint32_t fStalled = 0; /* logs in a row with no frame: 1 dump, 2 DVP gate, 3 old MAI_THR layout */
	/* Mode 3, the feed: the ring shared with the plug-in, and the feed's own state. */
	IOBufferMemoryDescriptor *fShare = nullptr;
	struct dtv_hdmiaudio_ring_header *fShareHeader = nullptr;
	volatile bool fFeeding = false;
	volatile bool fFeederAlive = false; /* the feeder thread runs; cleared as it leaves */
	uint32_t fFeedFrame = 0;	    /* the channel-status frame counter of the feed */
	bool fFeedWasEmpty = false;
	/* Written by the feeder, taken and cleared by the log's thread call once a second: the
	 * feeder logs nothing itself, a line on the serial console takes longer than the FIFO. */
	uint32_t fFedFrames = 0;     /* frames taken from the ring */
	uint32_t fSilenceFrames = 0; /* frames fed as silence (the ring was empty) */
	uint32_t fUnderruns = 0;     /* empty rings seen, counted on the transition */
	uint32_t fDryWakes = 0;	     /* wakes that found the MAI FIFO empty: a gap in the sound */
	uint32_t fLongestUs = 0;     /* the longest time between two bursts */

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static uint32_t rd32(void *ctx, uint32_t port, uint32_t blk, uint32_t off);
	static void wr32(void *ctx, uint32_t port, uint32_t blk, uint32_t off, uint32_t val);
	static void delayUs(void *ctx, uint32_t us);
	static void logCore(void *ctx, const char *fmt, ...);
	void bringUp();
	void bringUpFeed(uint32_t hvs);
	bool mapBlocks();
	bool makeRing();
	bool makeSharedRing();
	bool fillRing();
	void poll();
	static void feederEntry(void *param, wait_result_t result);
	void feeder();
	void feedBurst();
	void feedLog(const char *what);
	void finish();
	void releaseRing();
	void releaseSharedRing();
	void arm(uint32_t ms);
	void tick();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;

	/* For DtvHdmiAudioUserClient, below. */
	bool feedReady();
	bool feedStart();
	void feedStop();
	IOBufferMemoryDescriptor *sharedRing();
};

/* The door of tools/audio/hdmi into the feed mode: IOService's default newUserClient
 * instantiates it on IOServiceOpen (the personality's IOUserClientClass, set again in
 * start()), and its start() refuses the open unless the driver is in mode 3 with the audio
 * block up -- the plug-in then falls back to silence, as the null device. */
class DtvHdmiAudioUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(DtvHdmiAudioUserClient);

	DtvHdmiAudio *fOwner = nullptr; /* retained */

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
				     IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
				IOExternalMethodDispatch *dispatch, OSObject *target,
				void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvHdmiAudio, IOService);
OSDefineMetaClassAndStructors(DtvHdmiAudioUserClient, IOUserClient);

/* --- The ops the core sees ------------------------------------------------------------------ */

uint32_t DtvHdmiAudio::rd32(void *ctx, uint32_t port, uint32_t blk, uint32_t off)
{
	DtvHdmiAudio *self = static_cast<DtvHdmiAudio *>(ctx);
	volatile uint32_t *regs;

	if (port > 1u || blk >= DTV_HDMIAUDIO_BLK_COUNT) {
		return 0xffffffffu;
	}
	regs = static_cast<volatile uint32_t *>(self->fRegs[port][blk]);
	if (regs == nullptr) {
		return 0xffffffffu; /* not mapped: the core reads that as an absent block */
	}
	return regs[off / 4u];
}

void DtvHdmiAudio::wr32(void *ctx, uint32_t port, uint32_t blk, uint32_t off, uint32_t val)
{
	DtvHdmiAudio *self = static_cast<DtvHdmiAudio *>(ctx);
	volatile uint32_t *regs;

	if (port > 1u || blk >= DTV_HDMIAUDIO_BLK_COUNT) {
		return;
	}
	regs = static_cast<volatile uint32_t *>(self->fRegs[port][blk]);
	if (regs == nullptr) {
		return;
	}
	regs[off / 4u] = val;
}

void DtvHdmiAudio::delayUs(void *ctx, uint32_t us)
{
	(void)ctx;
	/* Pectin's wait_bits: a busy wait under a millisecond, a sleep above it. */
	if (us >= 1000u) {
		IOSleep(us / 1000u);
	} else {
		IODelay(us);
	}
}

/* The core's lines, each already beginning with "DtvHdmiAudio: ". */
void DtvHdmiAudio::logCore(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

/* --- The mappings ---------------------------------------------------------------------------- */

bool DtvHdmiAudio::mapBlocks()
{
	volatile void *dvp;
	volatile void *dma;
	uint32_t port;
	uint32_t blk;

	/* Both ports, because which one carries the picture is not known until the link checks
	 * are read; the DVP clock and the DMA channel are shared, mapped once. */
	dvp = dtv_platform_map(kDvpPhys, kDvpLen);
	dma = dtv_platform_map(kDmaPhys, kDmaLen);
	for (port = 0u; port < 2u; port++) {
		fRegs[port][DTV_HDMIAUDIO_BLK_HDMI] = dtv_platform_map(kHdmiPhys[port], kHdmiLen);
		fRegs[port][DTV_HDMIAUDIO_BLK_PHY] = dtv_platform_map(kPhyPhys[port], kPhyLen);
		fRegs[port][DTV_HDMIAUDIO_BLK_RM] = dtv_platform_map(kRmPhys[port], kRmLen);
		fRegs[port][DTV_HDMIAUDIO_BLK_PACKET] =
		    dtv_platform_map(kPacketPhys[port], kPacketLen);
		fRegs[port][DTV_HDMIAUDIO_BLK_MAI] = dtv_platform_map(kMaiPhys[port], kMaiLen);
		fRegs[port][DTV_HDMIAUDIO_BLK_DVP] = dvp;
		fRegs[port][DTV_HDMIAUDIO_BLK_DMA] = dma;
	}
	fHvs = dtv_platform_map(kHvsPhys, kHvsLen);
	for (port = 0u; port < 2u; port++) {
		for (blk = 0u; blk < DTV_HDMIAUDIO_BLK_COUNT; blk++) {
			if (fRegs[port][blk] == nullptr) {
				return false;
			}
		}
	}
	return fHvs != nullptr;
}

/* --- The ring -------------------------------------------------------------------------------- */

bool DtvHdmiAudio::makeRing()
{
	IOByteCount segLen = 0;
	mach_vm_size_t bytes = (mach_vm_size_t)DTV_HDMIAUDIO_DMA_BYTES + 32u;
	addr64_t phys;

	bytes = (bytes + 4095u) & ~(mach_vm_size_t)4095u;
	/* One physically contiguous buffer below 4 GiB for the ring and the control block, as
	 * DtvHvs.cpp and DtvNVMe.cpp allocate DMA memory -- but cached, so that prepare() can
	 * clean it (those drivers use write-combined memory and need no cleaning). */
	fBuffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryHostPhysicallyContiguous |
		kIOMemoryMapperNone,
	    bytes, (mach_vm_address_t)0xffffffffull);
	if (fBuffer == nullptr) {
		IOLog("DtvHdmiAudio: no contiguous buffer of %llu bytes below 4 GiB: off\n",
		      (unsigned long long)bytes);
		return false;
	}
	phys = fBuffer->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	fRing = static_cast<uint32_t *>(fBuffer->getBytesNoCopy());
	if (phys == 0u || fRing == nullptr || segLen < bytes || phys + bytes > 0x100000000ull ||
	    (phys & 0xfffu) != 0u) {
		IOLog("DtvHdmiAudio: the buffer is not one piece below 4 GiB (0x%llx, %llu "
		      "bytes): off\n",
		      (unsigned long long)phys, (unsigned long long)segLen);
		releaseRing();
		return false;
	}
	fRingPhys = phys;
	/* The DMA40 masters use the CPU physical address of RAM directly (Pectin
	 * platform/dma.hpp): logged, not assumed further. */
	IOLog("DtvHdmiAudio: ring at CPU physical 0x%llx (%u bytes), control block at 0x%llx, "
	      "MAI FIFO at 0x%llx, DREQ %u\n",
	      (unsigned long long)fRingPhys, (uint32_t)DTV_HDMIAUDIO_DMA_BYTES,
	      (unsigned long long)(fRingPhys + DTV_HDMIAUDIO_DMA_BYTES),
	      (unsigned long long)(kMaiPhys[fPort] + 0x0cu), dtv_hdmiaudio_dreq(kDmas[fPort]));
	return true;
}

bool DtvHdmiAudio::fillRing()
{
	const struct dtv_hdmiaudio_rate *rate = dtv_hdmiaudio_rate(kRateHz);
	struct dtv_hdmiaudio_dma_cb cb;
	uint64_t fifo = kMaiPhys[fPort] + 0x0cu; /* MAI+0x0c: the DMA destination */
	uint32_t dreq = dtv_hdmiaudio_dreq(kDmas[fPort]);
	uint32_t i;

	if (rate == NULL || fRing == nullptr) {
		return false;
	}
	/* The sine on both channels, as IEC 60958 subframes; the frame index runs over the whole
	 * ring, so the channel-status blocks and the tone both loop seamlessly. */
	for (i = 0u; i < DTV_HDMIAUDIO_RING_FRAMES; i++) {
		int16_t sample = kTone[i % 48u];

		fRing[2u * i] = dtv_hdmiaudio_subframe(sample, i, 0u, rate->iec_code);
		fRing[2u * i + 1u] = dtv_hdmiaudio_subframe(sample, i, 1u, rate->iec_code);
	}
	/* The control block, immediately after the ring, pointing at itself. */
	if (!dtv_hdmiaudio_dma_cb(&cb, fRingPhys, fRingPhys + DTV_HDMIAUDIO_DMA_BYTES, fifo,
				  dreq)) {
		IOLog("DtvHdmiAudio: the control block is refused (ring 0x%llx, fifo 0x%llx, "
		      "dreq %u)\n",
		      (unsigned long long)fRingPhys, (unsigned long long)fifo, dreq);
		return false;
	}
	memcpy(fRing + DTV_HDMIAUDIO_DMA_BYTES / 4u, &cb, sizeof(cb));
	/* Clean the CPU caches before the DMA reads the ring and the block: the buffer is cached
	 * memory, not the write-combined kind DtvNVMe.cpp uses. */
	if (fBuffer->prepare(kIODirectionOut) != kIOReturnSuccess) {
		IOLog("DtvHdmiAudio: the ring's caches could not be cleaned: off\n");
		return false;
	}
	/* prepare() pins the pages; the clean to the point of coherency is asked explicitly, as the
	 * DMA40 does not snoop the CPU's caches (Pectin reads its ring through an uncached alias). */
	fBuffer->performOperation(kIOMemoryIncoherentIOStore, 0, fBuffer->getLength());
	__asm__ volatile("dsb sy" ::: "memory");
	fPrepared = true;
	return true;
}

void DtvHdmiAudio::releaseRing()
{
	if (fInited && fAudio.dma_stuck) {
		/* The DMA channel may still read the ring: it stays pinned for the boot (Pectin's
		 * g_dma_stuck). */
		IOLog("DtvHdmiAudio: the DMA is stuck: the ring stays pinned\n");
		return;
	}
	if (fPrepared && fBuffer != nullptr) {
		fBuffer->complete(kIODirectionOut);
		fPrepared = false;
	}
	if (fBuffer != nullptr) {
		fBuffer->release();
		fBuffer = nullptr;
	}
	fRing = nullptr;
	fRingPhys = 0u;
}

/* Mode 3's ring: ordinary cached memory the user client maps into the plug-in's task
 * (kIOMemoryKernelUserShared).  Kernel and user mappings of the same pages are coherent, so
 * unlike the DMA ring there is nothing to clean. */
bool DtvHdmiAudio::makeSharedRing()
{
	mach_vm_size_t bytes = (mach_vm_size_t)DTV_HDMIAUDIO_RING_BYTES(DTV_HDMIAUDIO_FEED_FRAMES);

	fShare = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, (vm_size_t)bytes);
	if (fShare == nullptr) {
		IOLog("DtvHdmiAudio: no shared ring of %llu bytes: off\n",
		      (unsigned long long)bytes);
		return false;
	}
	fShareHeader =
	    static_cast<struct dtv_hdmiaudio_ring_header *>(fShare->getBytesNoCopy());
	if (fShareHeader == nullptr) {
		IOLog("DtvHdmiAudio: the shared ring has no kernel address: off\n");
		releaseSharedRing();
		return false;
	}
	dtv_hdmiaudio_ring_init(fShareHeader, DTV_HDMIAUDIO_FEED_FRAMES);
	IOLog("DtvHdmiAudio: the shared ring: %u stereo frames (%u bytes) for the plug-in\n",
	      (uint32_t)DTV_HDMIAUDIO_FEED_FRAMES, (uint32_t)bytes);
	return true;
}

void DtvHdmiAudio::releaseSharedRing()
{
	if (fShare != nullptr) {
		fShare->release();
		fShare = nullptr;
	}
	fShareHeader = nullptr;
}

/* --- The thread call ------------------------------------------------------------------------- */

void DtvHdmiAudio::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvHdmiAudio *>(param0)->tick();
}

void DtvHdmiAudio::arm(uint32_t ms)
{
	uint64_t deadline = 0;

	clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
	thread_call_enter_delayed(fTick, deadline);
}

void DtvHdmiAudio::bringUp()
{
	static const struct dtv_hdmiaudio_ops kOps = {rd32, wr32, delayUs, logCore};
	struct dtv_hdmiaudio_config cfg = {};
	uint32_t hvs;
	int port;
	int rc;

	fStartMs = dtvHdmiAudioNowMs();
	if (!mapBlocks()) {
		IOLog("DtvHdmiAudio: a register block could not be mapped: off\n");
		return;
	}
	/* The HVS revision byte chooses the MAI thresholds (study 1.3); Pectin takes it from its
	 * display init, we read the HVS's own version register, as DtvHvs.cpp does. */
	hvs = *(static_cast<volatile uint32_t *>(fHvs)) & 0xffu;
	if (hvs != 0x53u && hvs != 0x54u) {
		IOLog("DtvHdmiAudio: the HVS revision byte is 0x%02x, neither 0x53 nor 0x54: off\n",
		      hvs);
		return;
	}
	IOLog("DtvHdmiAudio: dtvhdmiaudio=%u: HVS revision 0x%02x\n", fMode, hvs);
	port = dtv_hdmiaudio_probe(&kOps, this, kRateHz);
	if (port < 0) {
		return; /* the probe logged both ports; there is nothing to do */
	}
	fPort = (uint32_t)port;
	if (fMode < 2u) {
		IOLog("DtvHdmiAudio: probe only: nothing was written\n");
		return;
	}
	if (fMode == 3u) {
		bringUpFeed(hvs);
		return;
	}
	if (!makeRing()) {
		return;
	}
	cfg.dmas = kDmas[fPort];
	cfg.hvs_version = hvs;
	cfg.ring_phys = fRingPhys;
	rc = dtv_hdmiaudio_init(&fAudio, &kOps, this, &cfg);
	if (rc != 0) {
		IOLog("DtvHdmiAudio: the config is refused (errno %d): off\n", -rc);
		releaseRing();
		return;
	}
	fInited = true;
	if (!fillRing()) {
		releaseRing();
		return;
	}
	rc = dtv_hdmiaudio_start(&fAudio, fPort, kRateHz);
	if (rc != 0) {
		IOLog("DtvHdmiAudio: the start failed (errno %d): nothing plays\n", -rc);
		releaseRing();
		return;
	}
	fPlaying = true;
	fPrevPos = 0u;
	fAccum = 0u;
	fLastLogMs = fStartMs;
	IOLog("DtvHdmiAudio: playing the tone for %u s\n", fSecs);
	arm(kPollMs);
}

/* Mode 3 ("feed"): the same start sequence as mode 2 -- the core's dtv_hdmiaudio_start with
 * DTV_HDMIAUDIO_CFG_FEED, which stops before the DMA arm -- but no tone and no poll: the audio
 * block stays up until stop(), and the user client's method 0 arms the feed. */
void DtvHdmiAudio::bringUpFeed(uint32_t hvs)
{
	static const struct dtv_hdmiaudio_ops kOps = {rd32, wr32, delayUs, logCore};
	struct dtv_hdmiaudio_config cfg = {};
	int rc;

	if (!makeSharedRing()) {
		return;
	}
	cfg.dmas = kDmas[fPort];
	cfg.hvs_version = hvs;
	cfg.ring_phys = 0u; /* no DMA ring: the processor feeds the FIFO */
	cfg.flags = DTV_HDMIAUDIO_CFG_FEED;
	rc = dtv_hdmiaudio_init(&fAudio, &kOps, this, &cfg);
	if (rc != 0) {
		IOLog("DtvHdmiAudio: the config is refused (errno %d): off\n", -rc);
		releaseSharedRing();
		return;
	}
	fInited = true;
	rc = dtv_hdmiaudio_start(&fAudio, fPort, kRateHz);
	if (rc != 0) {
		IOLog("DtvHdmiAudio: the start failed (errno %d): off\n", -rc);
		fInited = false; /* the start undid its own writes */
		releaseSharedRing();
		return;
	}
	IOLog("DtvHdmiAudio: feed mode: the audio block is up, the DMA idle; "
	      "the plug-in opens the user client\n");
	/* published, so that IOServiceMatching("DtvHdmiAudio") finds it (m27-hw-98: it did not) */
	registerService();
}

void DtvHdmiAudio::poll()
{
	uint32_t now = dtvHdmiAudioNowMs();
	uint32_t src = rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, DTV_HDMIAUDIO_DMA_SRC);
	uint32_t srci = rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, DTV_HDMIAUDIO_DMA_SRCINFO);
	uint32_t mai = rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL);
	int pos = dtv_hdmiaudio_position(fRingPhys, src, srci);

	if (pos >= 0) {
		uint32_t p = (uint32_t)pos;

		/* The frames advanced since the last poll, mod the ring. */
		fAccum +=
		    (p >= fPrevPos) ? (p - fPrevPos) : (DTV_HDMIAUDIO_RING_FRAMES - fPrevPos + p);
		fPrevPos = p;
	}
	if (now - fLastLogMs >= (uint32_t)kLogEveryMs) {
		IOLog("DtvHdmiAudio: src=0x%llx frames=+%u mai_ctl=0x%08x\n",
		      (unsigned long long)(src | ((uint64_t)(srci & 0xffu) << 32)), fAccum, mai);
		/* m27-hw-93: the DMA read ahead 64 frames and the MAI FIFO stayed empty, asking for
		 * nothing. When no frame moves: the registers once, then two experiments, each
		 * logged, one a second -- the DVP audio gate opened if it reads closed, then the MAI
		 * thresholds in the layout of the steppings before D0 (Linux vc4_hdmi.c). */
		fStalled = (fAccum == 0u) ? fStalled + 1u : 0u;
		if (fStalled == 1u) {
			IOLog("DtvHdmiAudio: stalled: DMA cs=%08x cb=%08x dbg=%08x ti=%08x src=%08x srci=%08x dst=%08x dsti=%08x len=%08x next=%08x\n",
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x00), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x04),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x0c), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x10),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x14), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x18),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x1c), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x20),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x24), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x28));
			IOLog("DtvHdmiAudio: stalled: MAI ctl=%08x thr=%08x fmt=%08x smp=%08x; HDMI a4=%08x a8=%08x c0=%08x c4=%08x cc=%08x d0=%08x d4=%08x; DVP 00=%08x 04=%08x 08=%08x 0c=%08x\n",
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x00), rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x04),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x08), rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x10),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xa4), rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xa8),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xc0), rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xc4),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xcc), rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xd0),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_HDMI, 0xd4), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DVP, 0x00),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DVP, 0x04), rd32(this, fPort, DTV_HDMIAUDIO_BLK_DVP, 0x08),
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_DVP, 0x0c));
		} else if (fStalled == 2u) {
			uint32_t gate = rd32(this, fPort, DTV_HDMIAUDIO_BLK_DVP, 0x08);
			uint32_t bit = 1u << (3u + fPort);

			IOLog("DtvHdmiAudio: experiment 1: DVP gate 0x%08x, bit %u %s\n", gate, 3u + fPort,
			      (gate & bit) ? "set (closed): cleared" : "clear (open): left");
			if (gate & bit) {
				wr32(this, fPort, DTV_HDMIAUDIO_BLK_DVP, 0x08, gate & ~bit);
			}
		} else if (fStalled == 3u) {
			uint32_t thr = (0x10u << 24) | (0x10u << 16) | (0x1cu << 8) | 0x1cu;

			IOLog("DtvHdmiAudio: experiment 2: MAI_THR 0x%08x -> 0x%08x (the layout before D0)\n",
			      rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x04), thr);
			wr32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x04, thr);
		} else if (fStalled == 4u) {
			/* experiment 3: the DMA paused, 48 words of the ring written to the MAI's
			 * FIFO by the processor; the FIFO read at once, after 2 ms and after 20 ms.
			 * Emptying at 48 kHz means the MAI consumes and only its DREQ is missing;
			 * staying full means the MAI takes nothing (its clock, or the HDMI core). */
			uint32_t cs = rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x00);
			uint32_t c0, c1, c2;

			wr32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x00, cs & ~1u);
			for (unsigned i = 0; i < 48u; i++) {
				wr32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x0c, fRing[i]);
			}
			c0 = rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x00);
			IODelay(2000);
			c1 = rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x00);
			IODelay(18000);
			c2 = rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x00);
			IOLog("DtvHdmiAudio: experiment 3: DMA cs 0x%08x paused; 48 words written by the CPU: MAI ctl "
			      "0x%08x, after 2 ms 0x%08x, after 20 ms 0x%08x (EMPTY 0x400, FULL 0x800, BUSY 0x4000)\n",
			      cs, c0, c1, c2);
			wr32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x00, cs);
		} else if (fStalled == 5u) {
			/* experiment 4 (m27-hw-95 showed the MAI drains a FIFO the processor fills):
			 * the DMA paused, the processor itself feeds the ring's tone to the FIFO for
			 * 30 s, whenever it is not full -- one core busy, the sound on HDMI. */
			uint32_t cs = rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x00);
			const uint32_t words = DTV_HDMIAUDIO_DMA_BYTES / 4u;
			uint32_t t0 = dtvHdmiAudioNowMs(), i = 0, full = 0;
			uint64_t n = 0;

			wr32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, 0x00, cs & ~1u);
			IOLog("DtvHdmiAudio: experiment 4: the processor feeds the MAI for 30 s\n");
			while (dtvHdmiAudioNowMs() - t0 < 30000u) {
				if (rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x00) & 0x800u) {
					full++;
					continue;
				}
				wr32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x0c, fRing[i]);
				i = (i + 1u) % words;
				n++;
			}
			IOLog("DtvHdmiAudio: experiment 4: %llu words in 30 s, %llu frames a second, the FIFO full %u times; MAI ctl 0x%08x\n",
			      n, n / 60u, full, rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, 0x00));
		}
		fAccum = 0u;
		fLastLogMs = now;
	}
	if (now - fStartMs >= fSecs * 1000u) {
		finish();
		return;
	}
	arm(kPollMs);
}

void DtvHdmiAudio::finish()
{
	int rc = dtv_hdmiaudio_stop(&fAudio);

	fPlaying = false;
	IOLog("DtvHdmiAudio: stopped after %u s (errno %d)\n", fSecs, -rc);
	releaseRing();
}

/* --- The feed (mode 3) ------------------------------------------------------------------------ */

bool DtvHdmiAudio::feedReady()
{
	return fMode == 3u && fInited && fShare != nullptr;
}

IOBufferMemoryDescriptor *DtvHdmiAudio::sharedRing()
{
	return fShare;
}

bool DtvHdmiAudio::feedStart()
{
	thread_t thread = THREAD_NULL;

	if (!feedReady() || fStopping) {
		return false;
	}
	if (fFeeding) {
		return true; /* one ring, one feeder: a second opener shares the feed */
	}
	fFeedFrame = 0u;
	fFeedWasEmpty = false;
	fFedFrames = 0u;
	fSilenceFrames = 0u;
	fUnderruns = 0u;
	fDryWakes = 0u;
	fLongestUs = 0u;
	fShareHeader->playing = 1u;
	IOLog("DtvHdmiAudio: feeding the MAI FIFO from the shared ring\n");
	/* Both flags before the thread exists: feedStop() must not miss one about to run. */
	fFeeding = true;
	fFeederAlive = true;
	if (kernel_thread_start(feederEntry, this, &thread) != KERN_SUCCESS) {
		fFeederAlive = false;
		fFeeding = false;
		fShareHeader->playing = 0u;
		IOLog("DtvHdmiAudio: the feeder thread does not start\n");
		return false;
	}
	thread_set_thread_name(thread, "dtv_hdmiaudio");
	thread_deallocate(thread);
	arm(kLogEveryMs);
	return true;
}

/* Returns once the feeder has left: the ring and the registers are then nobody's. */
void DtvHdmiAudio::feedStop()
{
	bool was = fFeeding;

	fFeeding = false;
	while (fFeederAlive) {
		IOSleep(1); /* it leaves within one kFeedIntervalUs */
	}
	if (!was) {
		return;
	}
	if (fShareHeader != nullptr) {
		fShareHeader->playing = 0u;
	}
	feedLog("feeding stopped");
}

void DtvHdmiAudio::feedLog(const char *what)
{
	uint32_t fed = __atomic_exchange_n(&fFedFrames, 0u, __ATOMIC_RELAXED);
	uint32_t silence = __atomic_exchange_n(&fSilenceFrames, 0u, __ATOMIC_RELAXED);
	uint32_t underruns = __atomic_exchange_n(&fUnderruns, 0u, __ATOMIC_RELAXED);
	uint32_t dry = __atomic_exchange_n(&fDryWakes, 0u, __ATOMIC_RELAXED);
	uint32_t longest = __atomic_exchange_n(&fLongestUs, 0u, __ATOMIC_RELAXED);

	IOLog("DtvHdmiAudio: %s: %u frames from the ring, %u silence, %u underruns; "
	      "%u wakes on an empty FIFO, longest gap %u us\n",
	      what, fed, silence, underruns, dry, longest);
}

void DtvHdmiAudio::feederEntry(void *param, wait_result_t)
{
	static_cast<DtvHdmiAudio *>(param)->feeder();
	(void)thread_terminate(current_thread());
}

/* The feeder: fill the FIFO, sleep kFeedIntervalUs, again.  A time-constraint thread, so that
 * its wake is neither coalesced with other timers nor queued behind the desktop's threads. */
void DtvHdmiAudio::feeder()
{
	thread_time_constraint_policy_data_t policy = {};
	uint64_t period = 0, compute = 0, constraint = 0, last = 0;
	kern_return_t kr;

	clock_interval_to_absolutetime_interval(kFeedIntervalUs, kMicrosecondScale, &period);
	clock_interval_to_absolutetime_interval(kFeedComputeUs, kMicrosecondScale, &compute);
	clock_interval_to_absolutetime_interval(kFeedConstraintUs, kMicrosecondScale, &constraint);
	policy.period = (uint32_t)period;
	policy.computation = (uint32_t)compute;
	policy.constraint = (uint32_t)constraint;
	policy.preemptible = TRUE;
	kr = thread_policy_set(current_thread(), THREAD_TIME_CONSTRAINT_POLICY,
			       (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	if (kr != KERN_SUCCESS) {
		IOLog("DtvHdmiAudio: the feeder has no time constraint (%d)\n", (int)kr);
	}
	while (fFeeding && !fStopping) {
		uint64_t now = mach_absolute_time();
		uint64_t gap = 0;

		if (last != 0u) {
			absolutetime_to_nanoseconds(now - last, &gap);
			gap /= 1000u;
			if (gap > fLongestUs) {
				fLongestUs = (uint32_t)gap;
			}
			if ((rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL) &
			     DTV_HDMIAUDIO_MAI_EMPTY) != 0u) {
				(void)__atomic_fetch_add(&fDryWakes, 1u, __ATOMIC_RELAXED);
			}
		}
		last = now;
		feedBurst();
		(void)assert_wait_deadline((event_t)&fFeedFrame, THREAD_UNINT, now + period);
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	__atomic_store_n(&fFeederAlive, false, __ATOMIC_RELEASE); /* the last touch of this */
}

/* Write while the MAI FIFO takes words. */
void DtvHdmiAudio::feedBurst()
{
	const uint8_t iec_code = fAudio.rate->iec_code;
	uint32_t fed = 0u, silence = 0u;

	while (fed + silence < kFeedBurstFrames &&
	       (rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL) &
		DTV_HDMIAUDIO_MAI_FULL) == 0u) {
		int16_t frame[2] = {0, 0};
		uint32_t fc = fFeedFrame++;

		if (dtv_hdmiaudio_ring_get(fShareHeader, DTV_HDMIAUDIO_FEED_FRAMES, frame)) {
			fed++;
			fFeedWasEmpty = false;
		} else {
			silence++;
			if (!fFeedWasEmpty) {
				(void)__atomic_fetch_add(&fUnderruns, 1u, __ATOMIC_RELAXED);
				fFeedWasEmpty = true;
			}
		}
		wr32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_DATA,
		     dtv_hdmiaudio_subframe(frame[0], fc, 0u, iec_code));
		wr32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_DATA,
		     dtv_hdmiaudio_subframe(frame[1], fc, 1u, iec_code));
	}
	(void)__atomic_fetch_add(&fFedFrames, fed, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&fSilenceFrames, silence, __ATOMIC_RELAXED);
}

void DtvHdmiAudio::tick()
{
	if (fStopping) {
		return;
	}
	if (!fBroughtUp) {
		fBroughtUp = true;
		bringUp();
	}
	if (fFeeding) {
		feedLog("feed");
		arm(kLogEveryMs);
		return;
	}
	if (fPlaying) {
		poll();
	}
}

/* --- start, stop, shutdown ------------------------------------------------------------------- */

bool DtvHdmiAudio::start(IOService *provider)
{
	int on = 0;
	int secs = 0;

	/* OFF BY DEFAULT: without dtvhdmiaudio= nothing is logged and start() fails, as a driver
	 * that has no device here would. */
	if (!PE_parse_boot_argn("dtvhdmiaudio", &on, sizeof(on)) || on == 0) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fMode = (uint32_t)on;
	if (fMode != 1u && fMode != 2u && fMode != 3u) {
		IOLog("DtvHdmiAudio: dtvhdmiaudio=%d is no mode: probing only\n", on);
		fMode = 1u;
	}
	if (fMode == 3u) {
		/* The user client class, so the default newUserClient finds it even if the
		 * personality's property did not reach the registry entry (as DtvSMC does). */
		setProperty("IOUserClientClass", "DtvHdmiAudioUserClient");
	}
	if (PE_parse_boot_argn("dtvhdmiaudio_secs", &secs, sizeof(secs)) && secs > 0) {
		fSecs = (uint32_t)secs;
	}
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("DtvHdmiAudio: no thread call: off\n");
		return false;
	}
	/* The firmware calls and the waits block (DtvPlatform.h), so the work runs on the thread
	 * call, not in this matching thread. */
	thread_call_enter(fTick);
	return true;
}

void DtvHdmiAudio::stop(IOService *provider)
{
	fStopping = true;
	feedStop();
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	if (fInited) {
		(void)dtv_hdmiaudio_stop(&fAudio);
		fPlaying = false;
		releaseRing();
	}
	releaseSharedRing();
	IOService::stop(provider);
}

void DtvHdmiAudio::free(void)
{
	if (fTick != nullptr) {
		(void)thread_call_free(fTick);
		fTick = nullptr;
	}
	if (fBuffer != nullptr) {
		releaseRing();
	}
	releaseSharedRing();
	IOService::free();
}

void DtvHdmiAudio::systemWillShutdown(IOOptionBits specifier)
{
	/* The system powers off: the self-looping DMA must not run into it, and the feeder must
	 * not write the FIFO into it. */
	feedStop();
	if (fInited) {
		fInited = false; /* no feed starts after this */
		(void)dtv_hdmiaudio_stop(&fAudio);
		fPlaying = false;
	}
	IOService::systemWillShutdown(specifier);
}

/* --- DtvHdmiAudioUserClient -------------------------------------------------------------------- */

/* The same locking as DtvWiFiUserClient and DtvSMCUserClient: one call at a time on one
 * connection.  The open itself is the gate: only a driver in mode 3 with the audio block up
 * accepts a client, so a plug-in that opens in any other mode fails here and stays silent. */
bool DtvHdmiAudioUserClient::start(IOService *provider)
{
	DtvHdmiAudio *owner = OSDynamicCast(DtvHdmiAudio, provider);

	if (owner == nullptr || !owner->feedReady()) {
		return false;
	}
	if (!IOUserClient::start(provider)) {
		return false;
	}
	owner->retain();
	fOwner = owner;
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	return true;
}

void DtvHdmiAudioUserClient::free(void)
{
	OSSafeReleaseNULL(fOwner);
	IOUserClient::free();
}

IOReturn DtvHdmiAudioUserClient::clientClose(void)
{
	if (fOwner != nullptr) {
		fOwner->feedStop();
	}
	terminate();
	return kIOReturnSuccess;
}

/* Type 0 is the shared ring (dtv_hdmiaudio_ring.h): the header and its frames, mapped into
 * the client's task.  The reference handed out here is the one the map holds until it is
 * destroyed. */
IOReturn DtvHdmiAudioUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
						     IOMemoryDescriptor **memory)
{
	IOBufferMemoryDescriptor *ring;

	if (fOwner == nullptr || isInactive()) {
		return kIOReturnNotAttached;
	}
	if (type != 0u || options == nullptr || memory == nullptr) {
		return kIOReturnBadArgument;
	}
	ring = fOwner->sharedRing();
	if (ring == nullptr) {
		return kIOReturnNotReady;
	}
	ring->retain();
	*options = 0;
	*memory = ring;
	return kIOReturnSuccess;
}

/* Selector 0 starts the feed, 1 stops it; both are scalar calls (IOConnectCallScalarMethod).
 * Closing the connection stops it too (clientClose). */
IOReturn DtvHdmiAudioUserClient::externalMethod(uint32_t selector,
						IOExternalMethodArguments *arguments,
						IOExternalMethodDispatch *, OSObject *, void *)
{
	if (arguments == nullptr || fOwner == nullptr || isInactive()) {
		return kIOReturnNotAttached;
	}
	switch (selector) {
	case 0u:
		return fOwner->feedStart() ? kIOReturnSuccess : kIOReturnNotReady;
	case 1u:
		fOwner->feedStop();
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}
