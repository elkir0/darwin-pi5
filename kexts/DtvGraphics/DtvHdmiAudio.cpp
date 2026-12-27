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
 * dtvhdmiaudio=3 ("feed") brings the audio block up exactly as mode 2 does and plays silence:
 * the DMA loops over its ring for as long as the block is up.  It publishes a user client
 * (DtvHdmiAudioUserClient, below) whose clientMemoryForType(0) is a ring shared with the Core
 * Audio plug-in tools/audio/hdmi (dtv_hdmiaudio_ring.h).  The plug-in's external method 0
 * starts a feed: a thread that every 4 ms turns the shared ring's frames into IEC 60958
 * subframes ahead of the DMA, and what the DMA has read into silence again
 * (dtv_hdmiaudio_feed_step).  Method 1, or the client closing, stops it.
 * dtvhdmiaudio_feed=1 is the feed of before the DMA worked: the DMA stays idle and the
 * processor writes the MAI FIFO itself, every 150 us because it holds 0.5 ms; a plain thread
 * call came too late for that (m27-hw-99).
 * Modes 1 and 2 are unchanged.
 *
 * Nothing of this file waits in start(): the work runs on a thread call.  The blocks the core
 * names are mapped for good with dtv_platform_map (DtvPlatform.h: Device-nGnRE memory), for
 * BOTH ports, because which port carries the picture is not known until the link checks are
 * read.  The ring and its DMA control block are ONE physically contiguous buffer below 4 GiB
 * (IOBufferMemoryDescriptor, as DtvHvs.cpp and DtvNVMe.cpp allocate DMA memory).  The DMA40
 * masters use the CPU physical address of RAM directly (Pectin platform/dma.hpp: there is no
 * RP1-style dma_offset on the SoC) -- that is logged, not assumed further.  The DMA40 does not
 * snoop the CPU's caches, so the buffer is write-combined memory, as DtvNVMe.cpp's queues are:
 * a barrier after the writes is all the feed needs.
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 */
#include "DtvHdmiPorts.h"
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
	/* The same through the DMA: a step every 4 ms, 192 frames, against the 240 a frame is at
	 * least written ahead and the 256 ms of a turn of the ring. */
	kDmaFeedIntervalUs = 4000,
	kDmaFeedComputeUs = 300,
	kDmaFeedConstraintUs = 2000,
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
	uint32_t fMode = 0;
	uint32_t fSecs = kDefaultSecs;
	uint32_t fPort = 0;
	uint32_t fDmas = 0u; /* the port's dmas word on this stepping: its DREQ */
	IOBufferMemoryDescriptor *fBuffer = nullptr;
	uint32_t *fRing = nullptr;
	uint64_t fRingPhys = 0;
	uint32_t fStartMs = 0;
	uint32_t fLastLogMs = 0;
	uint32_t fPrevPos = 0;
	uint32_t fAccum = 0;
	uint32_t fStalled = 0; /* logs in a row with no frame: the first says the registers */
	/* Mode 3, the feed: the ring shared with the plug-in, and the feed's own state. */
	IOBufferMemoryDescriptor *fShare = nullptr;
	struct dtv_hdmiaudio_ring_header *fShareHeader = nullptr;
	bool fFeedByCpu = false; /* dtvhdmiaudio_feed=1: the processor writes the FIFO, no DMA */
	struct dtv_hdmiaudio_feed fFeed = {}; /* the feeder's, through the DMA */
	uint32_t fFeedLostPos = 0; /* steps that found the DMA outside of the ring */
	uint32_t fFeedBackPos = 0; /* ... or a little behind where it was */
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
	uint32_t fPlayedFrames = 0;  /* frames the DMA read */
	uint32_t fBusyUs = 0;	     /* the time spent feeding */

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
	bool fillControlBlock();
	void poll();
	static void feederEntry(void *param, wait_result_t result);
	void feeder();
	void feedBurst();
	void feedStep();
	uint32_t dmaPosition(uint32_t last);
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
	mach_vm_size_t bytes = (mach_vm_size_t)DTV_HDMIAUDIO_DMA_BYTES + sizeof(struct dtv_hdmiaudio_dma_cb);
	addr64_t phys;

	bytes = (bytes + 4095u) & ~(mach_vm_size_t)4095u;
	/*
	 * One physically contiguous, write-combined buffer below 64 GiB (matching DMA40's
	 * 36-bit/40-bit ram_limit in dtv_hdmiaudio_dma_cb), aligned to 128 KiB (next power of two
	 * above bytes = 98336 B -> 112 KiB) so the ring can never straddle a 4 GiB boundary on
	 * 8 GB or 16 GB boards.
	 */
	const mach_vm_address_t kDma40Limit = 0x1000000000ull; /* 64 GiB */
	const mach_vm_address_t kRingAlign = 0x20000ull;       /* 128 KiB >= bytes */
	fBuffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryHostPhysicallyContiguous |
		kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    bytes, (kDma40Limit - 1ull) & ~(kRingAlign - 1ull));
	if (fBuffer == nullptr) {
		IOLog("DtvHdmiAudio: no contiguous buffer of %llu bytes below 64 GiB: off\n",
		      (unsigned long long)bytes);
		return false;
	}
	phys = fBuffer->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	fRing = static_cast<uint32_t *>(fBuffer->getBytesNoCopy());
	if (phys == 0u || fRing == nullptr || segLen < bytes || phys + bytes > kDma40Limit ||
	    (phys & 0xfffu) != 0u ||
	    ((phys + DTV_HDMIAUDIO_DMA_BYTES - 1u) >> 32) != (phys >> 32)) {
		IOLog("DtvHdmiAudio: the buffer is not one piece inside one 4 GiB bank below "
		      "64 GiB (0x%llx, %llu bytes): off\n",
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
	      (unsigned long long)(kMaiPhys[fPort] + 0x0cu), dtv_hdmiaudio_dreq(fDmas));
	return true;
}

bool DtvHdmiAudio::fillRing()
{
	const struct dtv_hdmiaudio_rate *rate = dtv_hdmiaudio_rate(kRateHz);
	uint32_t ramp = 0u;
	uint32_t i;

	if (rate == NULL || fRing == nullptr) {
		return false;
	}
	(void)PE_parse_boot_argn("dtvhdmiaudio_ramp", &ramp, sizeof(ramp));
	/* The sine on both channels, as IEC 60958 subframes; the frame index runs over the whole
	 * ring, so the channel-status blocks and the tone both loop seamlessly. */
	for (i = 0u; i < DTV_HDMIAUDIO_RING_FRAMES; i++) {
		int16_t sample = kTone[i % 48u];
		/* dtvhdmiaudio_ramp=1: the right channel counts the ring's frames, so that a
		 * recording shows every frame lost or read twice; a tone hides whole periods. */
		int16_t right = ramp != 0u ? (int16_t)((int32_t)i - (int32_t)(DTV_HDMIAUDIO_RING_FRAMES / 2u))
					   : sample;

		fRing[2u * i] = dtv_hdmiaudio_subframe(sample, i, 0u, rate->iec_code);
		fRing[2u * i + 1u] = dtv_hdmiaudio_subframe(right, i, 1u, rate->iec_code);
	}
	return fillControlBlock();
}

bool DtvHdmiAudio::fillControlBlock()
{
	struct dtv_hdmiaudio_dma_cb cb;
	uint64_t fifo = kMaiPhys[fPort] + 0x0cu; /* MAI+0x0c: the DMA destination */
	uint32_t dreq = dtv_hdmiaudio_dreq(fDmas);

	/* The control block, immediately after the ring, pointing at itself. */
	if (!dtv_hdmiaudio_dma_cb(&cb, fRingPhys, fRingPhys + DTV_HDMIAUDIO_DMA_BYTES, fifo,
				  dreq)) {
		IOLog("DtvHdmiAudio: the control block is refused (ring 0x%llx, fifo 0x%llx, "
		      "dreq %u)\n",
		      (unsigned long long)fRingPhys, (unsigned long long)fifo, dreq);
		return false;
	}
	memcpy(fRing + DTV_HDMIAUDIO_DMA_BYTES / 4u, &cb, sizeof(cb));
	__asm__ volatile("dsb sy" ::: "memory"); /* the DMA reads it all from now on */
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
	port = dtv_hdmiaudio_probe(&kOps, this, kRateHz, dtvHdmiConsolePort());
	if (port < 0) {
		return; /* the probe logged both ports; there is nothing to do */
	}
	fPort = (uint32_t)port;
	fDmas = dtv_hdmiaudio_dmas(fPort, hvs);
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
	cfg.dmas = fDmas;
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
	dtvHdmiClocksTake();
	rc = dtv_hdmiaudio_start(&fAudio, fPort, kRateHz);
	dtvHdmiClocksGive();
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

/* Mode 3 ("feed"): the same start sequence as mode 2, over a silent ring, and no poll: the
 * audio block and the DMA run until stop(), and the user client's method 0 starts the feed.
 * With dtvhdmiaudio_feed=1, DTV_HDMIAUDIO_CFG_FEED stops the sequence before the DMA's arm. */
void DtvHdmiAudio::bringUpFeed(uint32_t hvs)
{
	static const struct dtv_hdmiaudio_ops kOps = {rd32, wr32, delayUs, logCore};
	struct dtv_hdmiaudio_config cfg = {};
	const struct dtv_hdmiaudio_rate *rate = dtv_hdmiaudio_rate(kRateHz);
	uint32_t feed = 0u;
	int rc;

	(void)PE_parse_boot_argn("dtvhdmiaudio_feed", &feed, sizeof(feed));
	fFeedByCpu = feed == 1u;
	if (rate == NULL || !makeSharedRing()) {
		return;
	}
	if (!fFeedByCpu) {
		if (!makeRing()) {
			releaseSharedRing();
			return;
		}
		dtv_hdmiaudio_feed_silence(fRing, rate->iec_code);
		if (!fillControlBlock()) {
			releaseRing();
			releaseSharedRing();
			return;
		}
	}
	cfg.dmas = fDmas;
	cfg.hvs_version = hvs;
	cfg.ring_phys = fRingPhys; /* 0 when the processor feeds the FIFO */
	cfg.flags = fFeedByCpu ? DTV_HDMIAUDIO_CFG_FEED : 0u;
	rc = dtv_hdmiaudio_init(&fAudio, &kOps, this, &cfg);
	if (rc != 0) {
		IOLog("DtvHdmiAudio: the config is refused (errno %d): off\n", -rc);
		releaseRing();
		releaseSharedRing();
		return;
	}
	fInited = true;
	dtvHdmiClocksTake();
	rc = dtv_hdmiaudio_start(&fAudio, fPort, kRateHz);
	dtvHdmiClocksGive();
	if (rc != 0) {
		IOLog("DtvHdmiAudio: the start failed (errno %d): off\n", -rc);
		releaseRing(); /* it keeps the ring when the DMA is stuck */
		fInited = false; /* the start undid its own writes */
		releaseSharedRing();
		return;
	}
	IOLog("DtvHdmiAudio: feed mode: the audio block is up, %s; "
	      "the plug-in opens the user client\n",
	      fFeedByCpu ? "the DMA idle, the processor feeds the FIFO" : "the DMA plays silence");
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
		/* No frame moved: the registers, once (m27-hw-93, the DREQ of another stepping). */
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
	int rc;

	dtvHdmiClocksTake();
	rc = dtv_hdmiaudio_stop(&fAudio);
	dtvHdmiClocksGive();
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
	fPlayedFrames = 0u;
	fBusyUs = 0u;
	fShareHeader->playing = 1u;
	IOLog("DtvHdmiAudio: feeding %s from the shared ring\n",
	      fFeedByCpu ? "the MAI FIFO" : "the DMA's ring");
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
		IOSleep(1); /* it leaves within one interval */
	}
	if (!was) {
		return;
	}
	if (fShareHeader != nullptr) {
		fShareHeader->playing = 0u;
	}
	if (!fFeedByCpu && fRing != nullptr) {
		/* The DMA goes on: what is left of the sound must not come round again. */
		dtv_hdmiaudio_feed_silence(fRing, fAudio.rate->iec_code);
		__asm__ volatile("dsb sy" ::: "memory");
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

	uint32_t played = __atomic_exchange_n(&fPlayedFrames, 0u, __ATOMIC_RELAXED);
	uint32_t busy = __atomic_exchange_n(&fBusyUs, 0u, __ATOMIC_RELAXED);

	if (fFeedByCpu) {
		IOLog("DtvHdmiAudio: %s: %u frames from the ring, %u silence, %u underruns; "
		      "%u wakes on an empty FIFO, longest gap %u us, busy %u us\n",
		      what, fed, silence, underruns, dry, longest, busy);
		return;
	}
	IOLog("DtvHdmiAudio: %s: DMA +%u frames, %u from the ring, %u silence, %u underruns; "
	      "longest gap %u us, busy %u us; positions behind %u, outside %u since the start\n",
	      what, played, fed, silence, underruns, longest, busy, fFeedBackPos, fFeedLostPos);
}

void DtvHdmiAudio::feederEntry(void *param, wait_result_t)
{
	static_cast<DtvHdmiAudio *>(param)->feeder();
	(void)thread_terminate(current_thread());
}

/* The feeder: one step, a sleep, again.  A time-constraint thread, so that its wake is neither
 * coalesced with other timers nor queued behind the desktop's threads. */
void DtvHdmiAudio::feeder()
{
	thread_time_constraint_policy_data_t policy = {};
	uint64_t period = 0, compute = 0, constraint = 0, last = 0;
	kern_return_t kr;

	clock_interval_to_absolutetime_interval(fFeedByCpu ? kFeedIntervalUs : kDmaFeedIntervalUs,
						kMicrosecondScale, &period);
	clock_interval_to_absolutetime_interval(fFeedByCpu ? kFeedComputeUs : kDmaFeedComputeUs,
						kMicrosecondScale, &compute);
	clock_interval_to_absolutetime_interval(
	    fFeedByCpu ? kFeedConstraintUs : kDmaFeedConstraintUs, kMicrosecondScale, &constraint);
	policy.period = (uint32_t)period;
	policy.computation = (uint32_t)compute;
	policy.constraint = (uint32_t)constraint;
	policy.preemptible = TRUE;
	kr = thread_policy_set(current_thread(), THREAD_TIME_CONSTRAINT_POLICY,
			       (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	if (kr != KERN_SUCCESS) {
		IOLog("DtvHdmiAudio: the feeder has no time constraint (%d)\n", (int)kr);
	}
	if (!fFeedByCpu) {
		dtv_hdmiaudio_feed_begin(&fFeed, dmaPosition(0u));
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
			if (fFeedByCpu &&
			    (rd32(this, fPort, DTV_HDMIAUDIO_BLK_MAI, DTV_HDMIAUDIO_MAI_CTL) &
			     DTV_HDMIAUDIO_MAI_EMPTY) != 0u) {
				(void)__atomic_fetch_add(&fDryWakes, 1u, __ATOMIC_RELAXED);
			}
		}
		last = now;
		if (fFeedByCpu) {
			feedBurst();
		} else {
			feedStep();
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - now, &gap);
		(void)__atomic_fetch_add(&fBusyUs, (uint32_t)(gap / 1000u), __ATOMIC_RELAXED);
		(void)assert_wait_deadline((event_t)&fFeedFrame, THREAD_UNINT, now + period);
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	__atomic_store_n(&fFeederAlive, false, __ATOMIC_RELEASE); /* the last touch of this */
}

/* The frame the DMA is at, or `last` when its address is not in the ring (never seen). */
uint32_t DtvHdmiAudio::dmaPosition(uint32_t last)
{
	int pos = dtv_hdmiaudio_position(
	    fRingPhys, rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, DTV_HDMIAUDIO_DMA_SRC),
	    rd32(this, fPort, DTV_HDMIAUDIO_BLK_DMA, DTV_HDMIAUDIO_DMA_SRCINFO));

	if (pos < 0) {
		fFeedLostPos++;
		return last;
	}
	return (uint32_t)pos;
}

/* One step of the feed through the DMA. */
void DtvHdmiAudio::feedStep()
{
	struct dtv_hdmiaudio_feed_step step;

	dtv_hdmiaudio_feed_step(&fFeed, &step, fRing, fShareHeader, DTV_HDMIAUDIO_FEED_FRAMES,
				dmaPosition((uint32_t)(fFeed.played % DTV_HDMIAUDIO_RING_FRAMES)),
				fAudio.rate->iec_code);
	__asm__ volatile("dsb sy" ::: "memory"); /* out of the write buffers, to the DMA */
	fFeedBackPos += step.back ? 1u : 0u;
	(void)__atomic_fetch_add(&fPlayedFrames, step.advance, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&fFedFrames, step.fed, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&fSilenceFrames, step.silence, __ATOMIC_RELAXED);
	(void)__atomic_fetch_add(&fUnderruns, step.underrun ? 1u : 0u, __ATOMIC_RELAXED);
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
		dtvHdmiClocksTake();
		(void)dtv_hdmiaudio_stop(&fAudio);
		dtvHdmiClocksGive();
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
		dtvHdmiClocksTake();
		(void)dtv_hdmiaudio_stop(&fAudio);
		dtvHdmiClocksGive();
		fPlaying = false;
	}
	IOService::systemWillShutdown(specifier);
}

/* --- DtvHdmiAudioUserClient -------------------------------------------------------------------- */

/* The same locking as DtvWiFiUserClient and AppleSMCClient: one call at a time on one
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
