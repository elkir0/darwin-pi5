/*
 * DtvEthernet: the Raspberry Pi 5's Ethernet — RP1's Cadence GEM with the Broadcom
 * BCM54213PE PHY behind it — as an IOEthernetController of Apple's IONetworkingFamily, so
 * that the family attaches an IOEthernetInterface and the BSD stack runs over it.
 *
 * The device logic is the core kexts/DtvGraphics/dtv_gem.c (see dtv_gem.h for the contract,
 * the register map and the sources: Project Malum's eth_rp1_macb.cpp, eth_tx.hpp and
 * link_state.hpp at 95b707d, MIT, for the register values and sequences tried on the board;
 * raspberrypi/linux rpi-6.18.y, GPL-2.0, read only; the device trees of the same tree).
 * This class is its shell, the IOKit object that gives the core what DtvPlatform.h promises
 * and owns its thread, on the model of DtvWiFi.cpp and DtvNullEthernet.cpp:
 *
 *   - the GEM's registers at RP1 offset 0x100000 and RP1's clock block at 0x18000, mapped
 *     for good with dtv_platform_map (Device-nGnRE), the RP1 coordinates and the DMA offset
 *     from dtv_platform_rp1, the interrupt RP1 vector 6 (Ethernet, level-triggered) through
 *     dtv_platform_rp1_irq, and the board's MAC from the firmware's property call 0x00010003;
 *   - the rings and their buffers in physically contiguous, write-combined memory
 *     (IOBufferMemoryDescriptor::inTaskWithPhysicalMask), the same choice DtvXHCI.cpp makes
 *     on the same bus: RP1's bus masters are not coherent with the CPU's caches, and a
 *     write-combined mapping needs no cache maintenance — the core's clean and invalidate
 *     are barriers here (see opClean/opInvalidate);
 *   - one thread of the core's own: start() never waits for the device (it runs in the
 *     matching thread that also brings the root disk); the halt of a controller the
 *     firmware may have left running, the PHY, the rings and the link polls all run on the
 *     thread.  The interface is registered in start() at once, with IOBuiltin and
 *     IOMACAddress in DtvNullEthernet's order, so that WindowServer's wait for a built-in
 *     Ethernet interface with a MAC address ends even when the GEM never comes up; the link
 *     is reported later, when the core's poll sees it change;
 *   - the data path: received frames are copied into mbufs (dtv_mbuf.h)
 *     and queued to the interface with inputPacket's queue option, then flushed with
 *     flushInputQueue outside the transmit lock and never from the hard interrupt; sent
 *     frames are flattened from their mbuf chain into one staging buffer and handed to the
 *     core, which copies them into its fixed transmit buffers.  Zero copy would replace
 *     both copies (dtv_gem.h marks the places);
 *   - every frame, in and out, passes the network guard dtv_netguard_verdict (dtv_netguard.h)
 *     before it moves; refused frames are freed and counted (total and per verdict), logged by
 *     decade.  The mode comes from dtvnet_open=0|1|2 (DtvEthArg.h: 0 local, 1 open, 2 web;
 *     absent or any other value is 0).
 *
 * OFF BY DEFAULT: without the boot argument dtveth=1 this start() logs nothing and returns
 * false, and DtvNullEthernet starts instead (DtvEthArg.h: the two classes share the one
 * reading, so that two IOEthernetControllers are never both en0).  A malformed dtveth is
 * off.  With dtveth=1 but no RP1 (QEMU), the interface is still registered, without a link.
 *
 * Concurrency, and where such shells fail:
 *   - outputPacket (slot 273) can be called from several stack threads at once, and the
 *     core's transmit state is plain words: fTxLock serializes dtv_gem_output against
 *     dtv_gem_poll, which only the driver thread runs.  The one family call made while
 *     fTxLock is held is inputPacket with the queue option, which by the family's own
 *     documentation only appends to the interface's input queue and does not enter the
 *     stack; the stack entry (flushInputQueue) happens with fTxLock released, so a
 *     synchronous outputPacket callback from the stack (an ARP reply, say) cannot deadlock
 *     against the poll.
 *   - every mbuf is freed exactly once, on every path, through the family's freePacket
 *     (slot 303): after dtv_gem_output has copied the frame out of it, on a refused frame,
 *     on a bad length, on a closed interface.
 *   - a full transmit ring is not stalled (kIOReturnOutputStall would need the queue
 *     restarted later, and no output queue object exists here): the frame is dropped,
 *     counted and logged by decade, and the stack retries on its own timers.
 *   - the race of a frame that arrives between the thread's last look at a ring and the
 *     unmask is closed by the core (dtv_gem.h: unmask, re-read the status, read pending)
 *     and by this shell's order: rearm the RP1 vector, declare the wait, THEN test the wake
 *     flag — a handler that ran in between has set the flag or ended the wait, and the thread
 *     does not sleep through it.  tests/gem_host.c proves the core's half
 *     (scenario_unmask_race).
 *
 * Apple's IOEthernetController and IONetworkInterface are declared by the headers
 * tools/kexthdr generates into build/kexts/gen/ at build time (ADR 0020); the slot numbers
 * below are the ones those headers carry, read in macOS 27.2.1's collection
 * kc-vma2-27.2.1.bin.  This branch targets that collection only.  IONetworkMedium and
 * IOEthernetAddress are declared minimally below, with Apple's mangled symbols as asm
 * labels, as DtvNullEthernet.cpp does: no exported header declares them.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "DtvEthArg.h"
#include "DtvPlatform.h"
#include "IOEthernetController.h"
#include "IOEthernetInterface.h"
#include "dtv_gem.h"
#include "dtv_mbuf.h"
#include "dtv_netguard.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>

/* --- The board, as the device trees name it ---------------------------------------------------
 * raspberrypi/linux rpi-6.18.y, arch/arm64/boot/dts/broadcom/rp1.dtsi (GPL-2.0, read for the
 * facts only): rp1_eth is ethernet@100000, reg <0xc0 0x40100000 0x0 0x4000> (lines 999-1000),
 * interrupts = <RP1_INT_ETH IRQ_TYPE_LEVEL_HIGH> (line 1004; RP1_INT_ETH is 6,
 * include/dt-bindings/mfd/rp1.h), phy-mode = "rgmii-id" (line 1010); rp1_clocks is
 * clocks@18000, reg <0xc0 0x40018000 0x0 0x10038> (lines 24-27), and RP1_CLK_ETH is assigned
 * 125000000 Hz, its parent RP1_PLL_SYS_SEC (lines 35, 49-50).  bcm2712-rpi-5-b.dts lines
 * 199-210: the PHY is ethernet-phy@1 (MDIO address 1) and its reset is RP1 GPIO 32, active
 * low, 5 ms. */
static const uint64_t kDtvGemRp1Offset = 0x100000ULL; /* the GEM's node, from RP1's peripherals */
static const uint64_t kDtvClkRp1Offset = 0x18000ULL;  /* RP1's clock block */
static const uint32_t kDtvRp1IrqEth = 6u;	     /* RP1_INT_ETH */
static const uint32_t kDtvTagBoardMac = 0x00010003u;  /* the firmware's MAC property (6 bytes) */
static const uint32_t kDtvClkParentHz = 125000000u;   /* RP1_CLK_ETH's assigned rate */

/* How long stop() and systemWillShutdown() wait for the thread to have stopped the core. */
static const uint32_t kDtvStopMs = 3000;

/* The staging buffer of the transmit path: the longest frame the core accepts
 * (DTV_GEM_MAX_FRAME_BYTES, 1522 — the MTU, the header and two VLAN tags, FCS excluded).
 * A chain that does not fit is refused whole, not truncated: jumbo frames are refused. */
static const uint32_t kDtvMaxFrameBytes = DTV_GEM_MAX_FRAME_BYTES;

/* --- Apple types we call, declared minimally -------------------------------------------------
 * The same declarations DtvNullEthernet.cpp carries (one parser, one address type, one
 * medium class, shared by the two Ethernet classes of this kext): no exported header declares
 * the family's IONetworkMedium or IOEthernetAddress, so they are declared here with Apple's
 * mangled symbol as the asm label; the placer of tools/prelink binds the reference by that
 * name.  Both symbols are N_EXT in kc-vma2-27.2.1.bin's com.apple.iokit.IONetworkingFamily. */

struct IOEthernetAddress {
	uint8_t bytes[6]; /* kIOEthernetAddressSize */
};

class IONetworkMedium : public OSObject {
public:
	static IONetworkMedium *medium(uint32_t type, uint64_t speed, uint32_t flags, uint32_t index,
	    const char *name) __asm__("__ZN15IONetworkMedium6mediumEjyjjPKc");
	static bool addMedium(OSDictionary *dict, const IONetworkMedium *medium)
	    __asm__("__ZN15IONetworkMedium9addMediumEP12OSDictionaryPKS_");
};

/* Medium types and link status bits, the IFM_* values of <net/if_media.h> (xnu
 * bsd/net/if_media.h) the family's kIOMedium* and kIONetworkLink* constants alias
 * (IONetworkMedium.h of IONetworkingFamily): IFM_ETHER 0x20, IFM_AUTO 0, IFM_10_T 3,
 * IFM_100_TX 6, IFM_1000_T 16, IFM_FDX 0x00100000, IFM_HDX 0x00200000, IFM_AVALID 1,
 * IFM_ACTIVE 2. */
enum {
	kDtvMediumAuto	 = 0x00000020, /* IFM_AUTO | IFM_ETHER */
	kDtvMedium10Half = 0x00000023, /* IFM_10_T | IFM_ETHER */
	kDtvMedium10Full = 0x00100023, /* ... | IFM_FDX */
	kDtvMedium100Half = 0x00000026, /* IFM_100_TX | IFM_ETHER */
	kDtvMedium100Full = 0x00100026,
	kDtvMedium1000Half = 0x00000030, /* IFM_1000_T | IFM_ETHER */
	kDtvMedium1000Full = 0x00100030,
	kDtvLinkValid	 = 0x00000001, /* IFM_AVALID, kIONetworkLinkValid */
	kDtvLinkActive	 = 0x00000002, /* IFM_ACTIVE, kIONetworkLinkActive */
	/* IONetworkInterface::inputPacket's kInputOptionQueuePacket (IONetworkInterface.h of
	 * IONetworkingFamily): enqueue the packet on the interface's input queue instead of
	 * entering the stack at once; flushInputQueue submits the queue later. */
	kDtvInputQueuePacket = 0x00000001,
	/* The family's outputPacket return codes (IOOutputQueue.h): kIOReturnOutputSuccess,
	 * kIOReturnOutputDropped, and kIOReturnOutputStall, which is not used here (see the
	 * header). */
	kDtvOutputSuccess = 0x00000000,
	kDtvOutputDropped = 0x00000001,
	/* kIONetworkFeatureNoBSDWait: IONetworkController::start begins with
	 * `if (!(getFeatures() & 1)) waitForService(resourceMatching("IOBSD"))` (DtvNullEthernet
	 * cpp, read in kc-vma2-27.2.1.bin).  Matched on IOResources, that wait runs in the
	 * matching thread that must also bring the root disk: the boot would stop at
	 * "cannot mount root, errno = 19" (m27-b62). */
	kDtvFeatureNoBSDWait = 0x00000001,
};

class DtvEthernet : public IOEthernetController
{
	OSDeclareDefaultStructors(DtvEthernet);

	/* The core's state, zeroed before dtv_gem_init (its contract), and what the shell knows
	 * of it.  fCoreRunning and fOpenWanted are under fTxLock. */
	struct dtv_gem fCore = {};
	bool fCoreRunning = false; /* the queues are started */
	bool fOpenWanted = false;  /* the family enabled the interface */

	/* The board. */
	struct dtv_platform_rp1 fRp1 = {};
	volatile void *fGemRegs = nullptr; /* RP1 + 0x100000, mapped for good */
	volatile void *fClkRegs = nullptr; /* RP1 + 0x18000, mapped for good */
	bool fIrqRegistered = false;

	/* The DMA blocks the core asked for, each with its descriptor, so that dma_free can
	 * release it (the core frees by address). */
	IOBufferMemoryDescriptor *fDmaMd[8] = {};
	void *fDmaVa[8] = {};
	uint32_t fDmaCount = 0;
	IOLock *fDmaLock = nullptr;

	/* The transmit path.  fTxLock serializes dtv_gem_output (any stack thread) against
	 * dtv_gem_poll (the driver thread); fTxStaging holds one flattened frame under it. */
	IOLock *fTxLock = nullptr;
	uint8_t *fTxStaging = nullptr;

	/* The thread and its event. */
	IOLock *fLock = nullptr;
	volatile bool fStopping = false;
	volatile bool fThreadRunning = false;
	volatile bool fWake = false; /* the interrupt or the stop */

	/* The family. */
	IONetworkInterface *fInterface = nullptr;
	volatile bool fInterfaceReady = false; /* registered: the input queue may be flushed */
	IOWorkLoop *fWorkLoop = nullptr;
	IOEthernetAddress fAddress = {{0x02, 0x44, 0x54, 0x56, 0x00, 0x01}};
	IONetworkMedium *fMedia[7] = {}; /* auto, then 10/100/1000 each half and full duplex */
	bool fInputQueued = false;	/* the driver thread's own: a frame waits in the input queue */

	/* The network guard and the drop counters, each logged by decade. */
	int fGuardMode = DTV_NETGUARD_MODE_LOCAL;
	uint64_t fGuardDropRx = 0;
	uint64_t fGuardDropTx = 0;
	uint64_t fGuardDropRxByVerdict[DTV_NETGUARD_VERDICT_COUNT] = {};
	uint64_t fGuardDropTxByVerdict[DTV_NETGUARD_VERDICT_COUNT] = {};
	uint64_t fTxDropped = 0;
	uint64_t fRxNoMbuf = 0;

	static void threadEntry(void *argument, wait_result_t waitResult);
	static void interruptHandler(void *context, uint32_t vec);
	void run();
	bool stopThread();
	void reportLink(const struct dtv_gem_link *link);
	IONetworkMedium *mediumFor(enum dtv_gem_speed speed, bool fullDuplex) const;
	void countDecade(uint64_t *counter, const char *what);
	void countGuardDrop(uint64_t *total, uint64_t byVerdict[DTV_NETGUARD_VERDICT_COUNT],
	    int verdict, const char *dir);

	/* The ops of the core. */
	static uint32_t opRd32(void *ctx, uint32_t off);
	static void opWr32(void *ctx, uint32_t off, uint32_t val);
	static uint32_t opClkRd32(void *ctx, uint32_t off);
	static void opClkWr32(void *ctx, uint32_t off, uint32_t val);
	static void *opDmaAlloc(void *ctx, size_t size, size_t align, uint64_t *bus);
	static void opDmaFree(void *ctx, void *va, size_t size);
	static void opClean(void *ctx, const void *va, size_t len);
	static void opInvalidate(void *ctx, const void *va, size_t len);
	static void opDelayUs(void *ctx, uint32_t us);
	static uint64_t opNowUs(void *ctx);
	static void opInput(void *ctx, const uint8_t *data, uint32_t len);
	static void opVlog(void *ctx, const char *fmt, va_list ap);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;

	/* The slots with a body of ours (kc-vma2-27.2.1.bin); the names are the generated
	 * header's. */
	uint64_t __kexthdr_slot_273(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::outputPacket(__mbuf*, void*) */
	uint64_t __kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::getFeatures() const */
	uint64_t __kexthdr_slot_312(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::createWorkLoop() */
	uint64_t __kexthdr_slot_316(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::enable(IONetworkInterface*) */
	uint64_t __kexthdr_slot_317(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::disable(IONetworkInterface*) */
	uint64_t __kexthdr_pure_362_getHardwareAddress(uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE; /* the pure slot 362 */
};

OSDefineMetaClassAndStructors(DtvEthernet, IOEthernetController);

/* ---- The ops -------------------------------------------------------------------------------- */

/*
 * The register windows.  The barriers are DtvXHCI.cpp's, on the same bus (RP1 behind PCIe):
 * a read is followed by a load barrier, a write preceded by a store barrier, so a posted
 * write cannot pass a later read of the same path.  A window that is not mapped reads as all
 * ones, which the core takes for an absent controller.
 */
uint32_t
DtvEthernet::opRd32(void *ctx, uint32_t off)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);
	uint32_t val;

	if (self->fGemRegs == nullptr) {
		return 0xFFFFFFFFu;
	}
	val = *(volatile uint32_t *)((uintptr_t)self->fGemRegs + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return val;
}

void
DtvEthernet::opWr32(void *ctx, uint32_t off, uint32_t val)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);

	if (self->fGemRegs == nullptr) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)((uintptr_t)self->fGemRegs + off) = val;
}

uint32_t
DtvEthernet::opClkRd32(void *ctx, uint32_t off)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);
	uint32_t val;

	if (self->fClkRegs == nullptr) {
		return 0xFFFFFFFFu;
	}
	val = *(volatile uint32_t *)((uintptr_t)self->fClkRegs + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return val;
}

void
DtvEthernet::opClkWr32(void *ctx, uint32_t off, uint32_t val)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);

	if (self->fClkRegs == nullptr) {
		return;
	}
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)((uintptr_t)self->fClkRegs + off) = val;
}

/*
 * One DMA block: physically contiguous, write-combined, in the kernel task, with no bound on
 * the physical address — the GEM's descriptors are 64-bit (the core refuses a design without
 * ADDR64), and on this board a CPU physical address of RAM may be above 4 GiB.  Write-combined
 * (Normal non-cacheable) is the choice DtvXHCI.cpp makes for its rings on the same bus and
 * board: RP1's bus masters are not coherent with the CPU's caches, and a write-combined
 * mapping is seen by both sides as it is written, so no cache maintenance is needed — the
 * core's clean and invalidate are barriers (opClean/opInvalidate).  kIOMapInhibitCache
 * (Device memory) is not used: it faults on the kernel's memset (DC ZVA) on this board
 * (DtvPlatform.cpp's mailbox buffer, logs/uart_20261208-022028.log), so the block is zeroed
 * by words below, as there.
 *
 * The address the device is given is the CPU physical address plus dma_offset, what an RP1
 * bus master adds to reach RAM (dtv_platform_rp1; the firmware's inbound windows all agree
 * on it, or dtv_platform_rp1 answers ENODEV).  The offset is a delta and can be negative, so
 * it is added as a signed quantity and a wrap is refused: a wrapped address would aim the
 * DMA at the wrong memory.
 */
void *
DtvEthernet::opDmaAlloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);
	IOBufferMemoryDescriptor *md;
	IOByteCount segLen = 0;
	addr64_t phys;
	void *va;
	size_t alloc;
	int64_t delta;
	uint64_t b;
	uint32_t i;

	if (size == 0u || bus == nullptr) {
		return nullptr;
	}
	/* Rounded to whole kernel pages (16 KiB on arm64), which satisfies both DTV_GEM_DMA_ALIGN
	 * (64) and DTV_GEM_RING_ALIGN (8192) and keeps each descriptor ring inside one page so it
	 * cannot straddle a 4 GiB boundary. Larger alignments are encoded in the physical mask. */
	alloc = (size + page_size - 1u) & ~(size_t)(page_size - 1u);
	mach_vm_address_t mask = (mach_vm_address_t)~0ULL;
	if (align > page_size && (align & (align - 1u)) == 0u) {
		mask &= ~((mach_vm_address_t)align - 1u);
	}
	md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryHostPhysicallyContiguous |
		kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    (mach_vm_size_t)alloc, mask);
	if (md == nullptr) {
		return nullptr;
	}
	phys = md->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	va = md->getBytesNoCopy();
	if (phys == 0 || va == nullptr || segLen < size ||
	    (align > 1u && (phys & (align - 1u)) != 0u)) {
		md->release();
		return nullptr;
	}
	delta = (int64_t)self->fRp1.dma_offset;
	if ((delta >= 0 && phys > ~(uint64_t)0 - (uint64_t)delta) ||
	    (delta < 0 && phys < (uint64_t)(-delta))) {
		IOLog("dtv gem: a DMA block at 0x%llx wraps with dma_offset 0x%llx: refused\n",
		    (unsigned long long)phys, (unsigned long long)self->fRp1.dma_offset);
		md->release();
		return nullptr;
	}
	b = (uint64_t)phys + (uint64_t)delta;

	/* Zeroed by words: the memory is write-combined, not cached, and the kernel's bzero
	 * faults on it (see above). */
	{
		volatile uint32_t *w = (volatile uint32_t *)va;

		for (size_t j = 0; j < alloc / sizeof(uint32_t); j++) {
			w[j] = 0u;
		}
	}

	IOLockLock(self->fDmaLock);
	for (i = 0u; i < self->fDmaCount && i < 8u; i++) {
		if (self->fDmaVa[i] == nullptr) {
			break;
		}
	}
	if (i >= 8u) {
		IOLockUnlock(self->fDmaLock);
		md->release();
		return nullptr;
	}
	self->fDmaMd[i] = md;
	self->fDmaVa[i] = va;
	if (i == self->fDmaCount) {
		self->fDmaCount++;
	}
	IOLockUnlock(self->fDmaLock);
	*bus = b;
	return va;
}

void
DtvEthernet::opDmaFree(void *ctx, void *va, size_t size)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);
	IOBufferMemoryDescriptor *md = nullptr;
	uint32_t i;

	(void)size;
	if (va == nullptr) {
		return;
	}
	IOLockLock(self->fDmaLock);
	for (i = 0u; i < self->fDmaCount && i < 8u; i++) {
		if (self->fDmaVa[i] == va) {
			md = self->fDmaMd[i];
			self->fDmaMd[i] = nullptr;
			self->fDmaVa[i] = nullptr;
			break;
		}
	}
	IOLockUnlock(self->fDmaLock);
	if (md != nullptr) {
		md->release();
	}
}

/*
 * The cache operations.  The blocks are write-combined (opDmaAlloc): there is no CPU cache
 * line to clean or invalidate, so both are the barrier that orders the CPU's writes against
 * the device's view (clean: dsb drains the write buffers to RAM before the device reads) and
 * the device's writes against the CPU's reads (invalidate: dsb, and the read of
 * non-cacheable memory then comes from RAM).  This is what DtvXHCI.cpp does for its rings on
 * the same bus.  Were the memory mapped cached instead, these two would have to do the real
 * cache maintenance by address and length — the core already calls them at the right places
 * (dtv_gem.h), and tests/gem_host.c checks that it did.
 */
void
DtvEthernet::opClean(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
	__asm__ volatile("dsb sy" ::: "memory");
}

void
DtvEthernet::opInvalidate(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * Delays: under a millisecond the busy wait of IODelay (the core's polls, 2 and 10 us),
 * above it a sleep — never a busy loop longer than 1 ms outside start-up.  As DtvWiFi.cpp.
 */
void
DtvEthernet::opDelayUs(void *ctx, uint32_t us)
{
	(void)ctx;
	if (us < 1000u) {
		IODelay(us);
	} else {
		IOSleep((us + 999u) / 1000u);
	}
}

uint64_t
DtvEthernet::opNowUs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000u;
}

/*
 * A frame the core received, FCS removed.  Runs on the driver thread, inside dtv_gem_poll,
 * with fTxLock held: the guard first (a refused frame costs no mbuf), then one mbuf of its
 * own (dtv_mbuf.h), allocated without waiting, then inputPacket with the queue option —
 * which only appends to the interface's input queue and does not enter the stack, so no
 * stack lock is taken while fTxLock is held.  The thread flushes the queue with
 * flushInputQueue after it has released fTxLock (run()).  The input queue is not
 * lock-protected by the family; the driver thread is its only user, which is what the
 * family's documentation asks of a driver that leverages it.
 */
void
DtvEthernet::opInput(void *ctx, const uint8_t *data, uint32_t len)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(ctx);
	mbuf_t m;

	if (self->fInterface == nullptr) {
		return;
	}
	int verdict = dtv_netguard_verdict(data, len, 0, self->fGuardMode);
	if (verdict != DTV_NETGUARD_PASS) {
		self->countGuardDrop(&self->fGuardDropRx, self->fGuardDropRxByVerdict, verdict,
		    "received");
		return;
	}
	m = dtv_mbuf_frame(data, len, MBUF_DONTWAIT);
	if (m == nullptr) {
		self->countDecade(&self->fRxNoMbuf, "a received frame dropped for want of an mbuf");
		return;
	}
	/* Slot 277, IONetworkInterface::inputPacket(mbuf_t, UInt32 length, IOOptionBits options,
	 * void *param): the length is the frame's, the option enqueues it.  A virtual call
	 * through the generated declaration, so it takes the interface's own slot. */
	self->fInterface->__kexthdr_slot_277((uint64_t)m, (uint64_t)len, kDtvInputQueuePacket, 0u,
	    0u, 0u, 0u);
	self->fInputQueued = true;
}

/*
 * The core's log line: one IOLog call, one line, starting with the core's prefix
 * (DTV_GEM_LOG_PREFIX, which the caller adds) and ending with a newline, so no other
 * thread's line comes between.
 */
void
DtvEthernet::opVlog(void *ctx, const char *fmt, va_list ap)
{
	char msg[220];
	char line[256];

	(void)ctx;
	vsnprintf(msg, sizeof(msg), fmt, ap);
	snprintf(line, sizeof(line), "%s%s\n", DTV_GEM_LOG_PREFIX, msg);
	IOLog("%s", line);
}

/* ---- The thread and the interrupt ----------------------------------------------------------- */

/*
 * The hard handler, called by the kernel on RP1 vector 6.  Hard interrupt context: the core
 * reads the status, clears it, masks the sources it took and says whether the thread must
 * run; the wake is a flag and an IOLockWakeup, nothing else.  The RP1 vector is level-held
 * until dtv_platform_rp1_irq_rearm(6) (DtvPlatform.h), which the thread does after its poll;
 * a handler that took nothing — a status the thread's own second look already cleared, or
 * the interrupts not on yet — rearms at once, or the vector would stay held and every later
 * interrupt be lost.
 */
void
DtvEthernet::interruptHandler(void *context, uint32_t vec)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(context);

	(void)vec;
	if (dtv_gem_interrupt(&self->fCore)) {
		/* Before the wake: a thread on its way to sleep tests the flag under the lock. */
		self->fWake = true;
		IOLockWakeup(self->fLock, (void *)&self->fWake, true);
	} else {
		dtv_platform_rp1_irq_rearm(kDtvRp1IrqEth);
	}
}

void
DtvEthernet::threadEntry(void *argument, wait_result_t waitResult)
{
	DtvEthernet *self = static_cast<DtvEthernet *>(argument);

	(void)waitResult;
	self->run();
	IOLockLock(self->fLock);
	self->fThreadRunning = false;
	IOLockUnlock(self->fLock);
	IOLockWakeup(self->fLock, (void *)&self->fThreadRunning, true);
}

/* True of the 1st, 10th, 100th... occurrence: a boot under load is not flooded. */
void
DtvEthernet::countDecade(uint64_t *counter, const char *what)
{
	uint64_t n = ++*counter;
	uint64_t m = n;

	while (m >= 10u && m % 10u == 0u) {
		m /= 10u;
	}
	if (m == 1u) {
		IOLog("dtv gem: %s: %llu in all\n", what, (unsigned long long)n);
	}
}

void
DtvEthernet::countGuardDrop(uint64_t *total, uint64_t byVerdict[DTV_NETGUARD_VERDICT_COUNT],
    int verdict, const char *dir)
{
	(*total)++;
	if (verdict < 0 || verdict >= DTV_NETGUARD_VERDICT_COUNT) {
		return;
	}
	uint64_t n = ++byVerdict[verdict];
	uint64_t m = n;

	while (m >= 10u && m % 10u == 0u) {
		m /= 10u;
	}
	if (m == 1u) {
		IOLog("dtv gem: %s frame refused by guard (%s): %llu in all\n", dir,
		    dtv_netguard_reason(verdict), (unsigned long long)n);
	}
}

IONetworkMedium *
DtvEthernet::mediumFor(enum dtv_gem_speed speed, bool fullDuplex) const
{
	switch (speed) {
	case DTV_GEM_SPEED_10:
		return fMedia[fullDuplex ? 2 : 1];
	case DTV_GEM_SPEED_100:
		return fMedia[fullDuplex ? 4 : 3];
	case DTV_GEM_SPEED_1000:
		return fMedia[fullDuplex ? 6 : 5];
	default:
		return fMedia[0]; /* the automatic medium */
	}
}

/*
 * Report the link to the family: slot 310, setLinkStatus(status, activeMedium, speed, data).
 * Down (or a PHY fault) is valid without active and without a medium; up is valid and active
 * with the medium of the negotiated speed and duplex and the speed in bits per second.
 */
void
DtvEthernet::reportLink(const struct dtv_gem_link *link)
{
	uint32_t status = kDtvLinkValid;
	uint64_t speed = 0u;
	IONetworkMedium *medium = nullptr;

	if (link->up && !link->fault) {
		status |= kDtvLinkActive;
		speed = (uint64_t)link->speed * 1000000ULL;
		medium = mediumFor(link->speed, link->full_duplex);
	}
	IONetworkController::__kexthdr_slot_310((uint64_t)status, (uint64_t)medium, speed, 0u, 0u,
	    0u, 0u);
	if (link->up && !link->fault) {
		IOLog("dtv gem: link up at %u Mbit/s %s duplex, reported to the family\n",
		    (unsigned int)link->speed, link->full_duplex ? "full" : "half");
	} else {
		IOLog("dtv gem: link down, reported to the family\n");
	}
}

/*
 * The driver's thread.  Everything that takes time runs here, never in start(): the halt of
 * a controller the firmware may have left running (the core's first act, before anything else
 * is touched), the PHY and the rings, the link polls once a second, and the drains of both
 * rings.  If the board has no RP1 or the GEM does not come up, the thread says so once and
 * ends: the interface stays registered, without a link.
 */
void
DtvEthernet::run()
{
	static const struct dtv_gem_ops kOps = {
	    opRd32, opWr32, opClkRd32, opClkWr32, opDmaAlloc, opDmaFree, opClean, opInvalidate,
	    opDelayUs, opNowUs, nullptr, /* phy_reset: no hold on RP1 GPIO 32 (see below) */
	    opInput, opVlog,
	};
	struct dtv_gem_config cfg;
	struct dtv_gem_stats stats;
	int rc;

	/* The board.  On a machine that is not the Pi 5 this answers ENODEV and the interface
	 * stays without a link, as the brief wants. */
	rc = dtv_platform_rp1(&fRp1);
	if (rc != 0) {
		IOLog("dtv gem: no RP1 on this machine (%d): the interface stays without a link\n",
		    rc);
		return;
	}
	fGemRegs = dtv_platform_map(fRp1.regs_phys + kDtvGemRp1Offset, DTV_GEM_REG_BYTES);
	fClkRegs = dtv_platform_map(fRp1.regs_phys + kDtvClkRp1Offset, DTV_GEM_CLK_REG_BYTES);
	if (fGemRegs == nullptr || fClkRegs == nullptr) {
		IOLog("dtv gem: the register windows could not be mapped: the interface stays without "
		    "a link\n");
		return;
	}
	IOLog("dtv gem: RP1 registers at 0x%llx, dma_offset 0x%llx, GEM and clock windows mapped\n",
	    (unsigned long long)fRp1.regs_phys, (unsigned long long)fRp1.dma_offset);

	/* The first touch of the GEM: stop what the firmware may have left running, its DMA
	 * aimed at memory that is ours now (dtv_gem.h).  ETIMEDOUT still leaves the queues off
	 * and the core says so; only ENODEV means there is nothing to drive. */
	rc = dtv_gem_quiesce(&kOps, this);
	if (rc == DTV_GEM_ENODEV) {
		IOLog("dtv gem: no GEM at RP1's Ethernet node: the interface stays without a link\n");
		return;
	}
	if (rc != DTV_GEM_OK) {
		IOLog("dtv gem: the controller did not go quiet (%d): driven all the same\n", rc);
	}

	/* The interrupt, level-triggered (the DTS: IRQ_TYPE_LEVEL_HIGH).  Without it the thread
	 * still drains both rings on its one-second poll, so a failure here degrades the driver
	 * rather than stopping it. */
	rc = dtv_platform_rp1_irq(kDtvRp1IrqEth, true, interruptHandler, this);
	if (rc == 0) {
		fIrqRegistered = true;
	} else {
		IOLog("dtv gem: RP1 interrupt %u not registered (%d): polling once a second only\n",
		    kDtvRp1IrqEth, rc);
	}

	/* The PHY's reset line is RP1 GPIO 32 (bcm2712-rpi-5-b.dts lines 199-210), and
	 * DtvPlatform.h gives no GPIO access: ops->phy_reset is NULL and the core skips the
	 * reset.  The firmware booted over this link, so the PHY is out of reset and answering;
	 * the core restarts its auto-negotiation over MDIO all the same. */
	memset(&cfg, 0, sizeof(cfg));
	memcpy(cfg.mac, fAddress.bytes, sizeof(cfg.mac));
	cfg.promiscuous = false;
	cfg.clk_parent_hz = kDtvClkParentHz;
	rc = dtv_gem_init(&fCore, &kOps, this, &cfg);
	if (rc != DTV_GEM_OK) {
		IOLog("dtv gem: the core could not bring the GEM up (%d): the interface stays without "
		    "a link\n",
		    rc);
		return;
	}
	/* What the firmware left of RP1's clock ETH, once, for the bench: the core divides it
	 * per link speed but never enables it. */
	IOLog("dtv gem: RP1 clock ETH ctrl 0x%x div %u as the firmware left it\n",
	    opClkRd32(this, DTV_GEM_CLK_ETH_CTRL), opClkRd32(this, DTV_GEM_CLK_ETH_DIV_INT));

	rc = dtv_gem_start(&fCore);
	if (rc != DTV_GEM_OK) {
		IOLog("dtv gem: the queues could not be started (%d): the interface stays without a "
		    "link\n",
		    rc);
		dtv_gem_release(&fCore);
		return;
	}
	IOLockLock(fTxLock);
	fCoreRunning = true;
	if (fOpenWanted) {
		(void)dtv_gem_open(&fCore);
	}
	IOLockUnlock(fTxLock);
	IOLog("dtv gem: the queues are started; the link poll runs once a second\n");

	/* The thread's loop (dtv_gem.h): poll until a round finds nothing, report a link change,
	 * flush the input queue outside fTxLock, and sleep until the interrupt or one second —
	 * the link poll's period.  The RP1 vector is rearmed BEFORE the wait is declared and the
	 * wake flag tested: a handler that ran in between has set the flag, and no event is
	 * slept through.  An event is never lost: it is in the device with its source unmasked
	 * (the handler takes it), in g->pending, or being drained (dtv_gem.h). */
	while (!fStopping) {
		struct dtv_gem_link link;
		bool again;
		bool linkChanged;
		uint64_t deadline = 0;

		IOLockLock(fTxLock);
		again = dtv_gem_poll(&fCore);
		if (fCore.faulted && !fCore.running) {
			/* A bus error stopped the queues inside the poll: restart them; the core
			 * re-arms both rings from where they stand (dtv_gem.c, dtv_gem_start). */
			(void)dtv_gem_start(&fCore);
			again = true;
		}
		linkChanged = dtv_gem_link_changed(&fCore, &link);
		IOLockUnlock(fTxLock);

		if (linkChanged) {
			reportLink(&link);
		}
		if (fInputQueued && fInterfaceReady) {
			fInputQueued = false;
			/* Slot 278, IONetworkInterface::flushInputQueue(): submits the queued
			 * frames to the stack.  Outside fTxLock and never from the hard
			 * interrupt, so a synchronous outputPacket callback from the stack takes
			 * the lock free.  Only once the interface is registered (start() sets the
			 * flag after registerService): before that the stack is not attached and
			 * the frames wait in the queue, which inputPacket's queue option only
			 * appends to. */
			fInterface->__kexthdr_slot_278(0u, 0u, 0u, 0u, 0u, 0u, 0u);
		}
		if (fStopping) {
			break;
		}
		if (again || dtv_gem_pending(&fCore)) {
			continue;
		}
		if (fIrqRegistered) {
			dtv_platform_rp1_irq_rearm(kDtvRp1IrqEth);
		}
		clock_interval_to_deadline(1u, kSecondScale, &deadline);
		/* The wait is declared BEFORE the flag is read: the handler takes no lock, and one
		 * that ran between a test and a sleep would be slept through for the whole second. */
		assert_wait_deadline((event_t)&fWake, THREAD_UNINT, deadline);
		if (fWake) {
			thread_wakeup((event_t)&fWake); /* our own wait is over */
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
		fWake = false;
	}

	/* Stopped: the queues off and the DMA memory freed here, on the thread that owns the
	 * core, never under a stack thread. */
	IOLockLock(fTxLock);
	fCoreRunning = false;
	(void)dtv_gem_stop(&fCore);
	IOLockUnlock(fTxLock);
	dtv_gem_stats(&fCore, &stats);
	IOLog("dtv gem: stopped: %llu rx %llu tx, %llu rx dropped, %llu tx dropped, %llu tx "
	    "errors, %llu bus errors, %llu overruns, %u link changes\n",
	    (unsigned long long)stats.rx_packets, (unsigned long long)stats.tx_packets,
	    (unsigned long long)stats.rx_dropped, (unsigned long long)stats.tx_dropped,
	    (unsigned long long)stats.tx_errors, (unsigned long long)stats.bus_errors,
	    (unsigned long long)stats.rx_overruns, (unsigned int)stats.link_changes);
	dtv_gem_release(&fCore);
}

/*
 * Ends the thread: the flag, the wake, then a bounded wait for the thread to have stopped
 * the core itself — the core's stop talks to the device, and only the thread may.  Answers
 * whether the thread ended.
 */
bool
DtvEthernet::stopThread()
{
	uint64_t deadline = 0;

	if (fLock == nullptr) {
		return true; /* start() ended before it had one */
	}
	fStopping = true;
	fWake = true;
	IOLockWakeup(fLock, (void *)&fWake, true);
	if (!fThreadRunning) {
		return true;
	}
	clock_interval_to_deadline(kDtvStopMs, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	while (fThreadRunning) {
		if (IOLockSleepDeadline(fLock, (void *)&fThreadRunning, deadline, THREAD_UNINT) ==
		    THREAD_TIMED_OUT) {
			break;
		}
	}
	bool ended = !fThreadRunning;
	IOLockUnlock(fLock);
	if (!ended) {
		IOLog("dtv gem: the thread did not stop in %u ms\n", kDtvStopMs);
	}
	return ended;
}

/* ---- IOService ------------------------------------------------------------------------------- */

bool
DtvEthernet::start(IOService *provider)
{
	char arg[32] = {};
	bool haveFirmwareMac = false;

	/* OFF BY DEFAULT: without dtveth=1 nothing is logged and start() fails; DtvNullEthernet
	 * then starts, as today (DtvEthArg.h). */
	if (!dtvEthWanted()) {
		return false;
	}
	if (!IONetworkController::start(provider)) {
		IOLog("dtv gem: IONetworkController::start failed\n");
		return false;
	}

	/* Read dtvnet_open once (0 local, 1 open, 2 web; any other value is 0). */
	fGuardMode = dtvNetGuardMode();
	if (fGuardMode == DTV_NETGUARD_MODE_OPEN) {
		IOLog("dtv gem: network guard mode=%s (dtvnet_open=1): OFF, every frame may pass\n",
		    dtv_netguard_mode_name(fGuardMode));
	} else if (fGuardMode == DTV_NETGUARD_MODE_WEB) {
		IOLog("dtv gem: network guard mode=%s (dtvnet_open=2): local + global unicast, "
		      "Apple networks and DNS guarded\n",
		    dtv_netguard_mode_name(fGuardMode));
	} else {
		IOLog("dtv gem: network guard mode=%s (dtvnet_open=0): local frames only "
		      "(dtvnet_open=2 for web, 1 for open)\n",
		    dtv_netguard_mode_name(fGuardMode));
	}

	/* The MAC address: the firmware's, property call 0x00010003 (6 bytes in an 8-byte
	 * buffer, as DtvWiFi.cpp reads it).  If that fails, the dtvether_mac= of
	 * DtvNullEthernet (the parser of DtvEthArg.h, shared), and if that is absent or
	 * malformed, the same default DtvNullEthernet uses.  The call is one bounded mailbox
	 * transaction (DtvPlatform.h: at most half a second, microseconds on a live firmware)
	 * and it is here because the interface cannot carry IOMACAddress without the address;
	 * everything that takes real time runs on the thread below. */
	{
		uint8_t value[8] = {0, 0, 0, 0, 0, 0, 0, 0};

		if (dtv_platform_fw_property(kDtvTagBoardMac, value, sizeof(value)) == 0 &&
		    (value[0] & 1u) == 0u &&
		    (value[0] | value[1] | value[2] | value[3] | value[4] | value[5]) != 0u) {
			memcpy(fAddress.bytes, value, sizeof(fAddress.bytes));
			haveFirmwareMac = true;
		}
	}
	if (!haveFirmwareMac && PE_parse_boot_arg_str("dtvether_mac", arg, sizeof(arg))) {
		IOEthernetAddress parsed;

		if (dtvParseMac(arg, parsed.bytes)) {
			fAddress = parsed;
			IOLog("dtv gem: dtvether_mac %s accepted (the firmware gave no MAC)\n", arg);
		} else {
			IOLog("dtv gem: dtvether_mac %s malformed or multicast, keeping the default\n",
			    arg);
		}
	}
	IOLog("dtv gem: MAC %02x:%02x:%02x:%02x:%02x:%02x (%s)\n", fAddress.bytes[0],
	    fAddress.bytes[1], fAddress.bytes[2], fAddress.bytes[3], fAddress.bytes[4],
	    fAddress.bytes[5], haveFirmwareMac ? "the firmware's" : "the default or dtvether_mac");

	/* The shell's own memory, before the interface exists: the family enables the interface
	 * while attaching it (slot 316), and may send (slot 273), which take these locks. */
	fTxLock = IOLockAlloc();
	fLock = IOLockAlloc();
	fDmaLock = IOLockAlloc();
	fTxStaging = (uint8_t *)IOMalloc(kDtvMaxFrameBytes);
	if (fTxLock == nullptr || fLock == nullptr || fDmaLock == nullptr ||
	    fTxStaging == nullptr) {
		IOLog("dtv gem: no memory for the shell\n");
		return false;
	}

	/* The medium dictionary: one automatic medium and 10/100/1000 each in half and full
	 * duplex, so that the link can be reported at the speed the PHY negotiated. */
	{
		OSDictionary *media = OSDictionary::withCapacity(7);
		static const struct {
			uint32_t type;
			uint64_t speed;
		} kMedia[7] = {
		    {kDtvMediumAuto, 1000000000ULL},
		    {kDtvMedium10Half, 10000000ULL},
		    {kDtvMedium10Full, 10000000ULL},
		    {kDtvMedium100Half, 100000000ULL},
		    {kDtvMedium100Full, 100000000ULL},
		    {kDtvMedium1000Half, 1000000000ULL},
		    {kDtvMedium1000Full, 1000000000ULL},
		};
		bool ok = media != nullptr;

		for (uint32_t i = 0u; ok && i < 7u; i++) {
			fMedia[i] = IONetworkMedium::medium(kMedia[i].type, kMedia[i].speed, 0u, i,
			    nullptr);
			ok = fMedia[i] != nullptr &&
			    IONetworkMedium::addMedium(media, fMedia[i]);
		}
		/* Slot 308, publishMediumDictionary(const OSDictionary*). */
		if (!ok || !IONetworkController::__kexthdr_slot_308((uint64_t)media, 0u, 0u, 0u, 0u,
				 0u, 0u)) {
			IOLog("dtv gem: publishing the medium dictionary failed\n");
			if (media) {
				media->release();
			}
			return false;
		}
		media->release(); /* the family keeps its own reference */
	}

	/* The link is down until the core's poll says otherwise: valid, not active, no medium
	 * (slot 310).  DtvNullEthernet reports valid and active at once; the real link comes
	 * later, on the thread. */
	IONetworkController::__kexthdr_slot_310((uint64_t)kDtvLinkValid, 0u, 0u, 0u, 0u, 0u, 0u);

	/* IOBuiltin on the controller before the interface exists, and the interface published
	 * only once it carries IOBuiltin and IOMACAddress: IOTimeSyncClockManager matches on the
	 * interface's publication and reads its MAC in that notification, so attachInterface
	 * does not register it (false) and registerService comes last — DtvNullEthernet's
	 * order, which WindowServer's wait depends on. */
	setProperty("IOBuiltin", true);
	{
		OSData *mac = OSData::withBytes(fAddress.bytes, sizeof(fAddress.bytes));

		if (mac) {
			setProperty("IOMACAddress", mac);
			mac->release();
		}
	}

	IONetworkInterface *iface = nullptr;
	/* Slot 318, attachInterface(IONetworkInterface **, bool doRegister): false, so the
	 * interface is registered below, once it carries its properties. */
	if (!IONetworkController::__kexthdr_slot_318((uint64_t)&iface, 0u, 0u, 0u, 0u, 0u, 0u) ||
	    iface == nullptr) {
		IOLog("dtv gem: attachInterface failed\n");
		return false;
	}
	fInterface = iface;
	{
		IOService *interfaceService = reinterpret_cast<IOService *>(iface);
		OSData *mac = OSData::withBytes(fAddress.bytes, sizeof(fAddress.bytes));

		interfaceService->setProperty("IOBuiltin", true);
		/* The only wired interface: user space finds the machine's own MAC by
		 * IOPropertyMatch {IOPrimaryInterface: true} under IOEthernetInterface (Project
		 * Malum b576465, malum-kext/eth_registry.cpp, MIT).  A plain truth about en0,
		 * so no boot argument; set before the interface is registered below. */
		interfaceService->setProperty("IOPrimaryInterface", true);
		if (mac) {
			interfaceService->setProperty("IOMACAddress", mac);
			mac->release();
		}
	}

	/* The thread starts before the interface is registered, so that a slow bring-up never
	 * delays the registration; it registers nothing itself. */
	{
		thread_t thread = THREAD_NULL;
		kern_return_t kr;

		fThreadRunning = true;
		kr = kernel_thread_start(threadEntry, this, &thread);
		if (kr != KERN_SUCCESS) {
			fThreadRunning = false;
			IOLog("dtv gem: the thread could not be started (%d)\n", kr);
			return false;
		}
		thread_set_thread_name(thread, "dtv_gem");
		thread_deallocate(thread);
	}

	reinterpret_cast<IOService *>(fInterface)->registerService();
	fInterfaceReady = true;
	registerService();
	IOLog("dtv gem: started (dtveth=1): the interface is registered, the bring-up runs on its "
	    "own thread\n");
	return true;
}

void
DtvEthernet::stop(IOService *provider)
{
	(void)stopThread();
	IONetworkController::stop(provider);
}

void
DtvEthernet::systemWillShutdown(IOOptionBits specifier)
{
	/* The queues off and the DMA memory freed before the power goes: nothing of the GEM may
	 * keep writing into memory while the machine powers off. */
	(void)stopThread();
	IOLog("dtv gem: system will shut down: the queues are stopped\n");
	IONetworkController::systemWillShutdown(specifier);
}

void
DtvEthernet::free(void)
{
	uint32_t i;

	for (i = 0u; i < 7u; i++) {
		if (fMedia[i] != nullptr) {
			fMedia[i]->release();
			fMedia[i] = nullptr;
		}
	}
	if (fTxStaging != nullptr) {
		IOFree(fTxStaging, kDtvMaxFrameBytes);
		fTxStaging = nullptr;
	}
	if (fTxLock != nullptr) {
		IOLockFree(fTxLock);
		fTxLock = nullptr;
	}
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	if (fDmaLock != nullptr) {
		IOLockFree(fDmaLock);
		fDmaLock = nullptr;
	}
	if (fWorkLoop != nullptr) {
		fWorkLoop->release();
		fWorkLoop = nullptr;
	}
	IOEthernetController::free();
}

IOWorkLoop *
DtvEthernet::getWorkLoop() const
{
	return fWorkLoop != nullptr ? fWorkLoop : IOService::getWorkLoop();
}

/* ---- The family's slots --------------------------------------------------------------------- */

uint64_t
DtvEthernet::__kexthdr_slot_273(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* Slot 273, IONetworkController::outputPacket(mbuf_t, void*): one frame out.  The chain
	 * is flattened into the staging buffer under fTxLock (several stack threads may be here
	 * at once, and the core's transmit state is not atomic), the guard judges the whole
	 * frame, and the core copies it into its own transmit buffer.  The mbuf is freed exactly
	 * once, on every path, through the family's freePacket (slot 303), after the lock is
	 * released.  A full ring or a closed interface drops and counts; the queue is not
	 * stalled, for nothing would restart it (no output queue object exists here). */
	mbuf_t m = (mbuf_t)a1;
	size_t total = 0u;
	bool overflow = false;
	uint64_t rc = kDtvOutputDropped;

	if (m == nullptr) {
		return kDtvOutputDropped;
	}
	IOLockLock(fTxLock);
	for (mbuf_t p = m; p != nullptr; p = mbuf_next(p)) {
		size_t l = mbuf_len(p);

		if (l == 0u) {
			continue; /* an empty part of the chain: nothing to copy */
		}
		if (total + l > kDtvMaxFrameBytes) {
			overflow = true; /* a jumbo frame: refused, not truncated */
			break;
		}
		memcpy(fTxStaging + total, mbuf_data(p), l);
		total += l;
	}
	if (overflow || total < DTV_GEM_ETH_HDR_BYTES || total > kDtvMaxFrameBytes) {
		countDecade(&fTxDropped, "a frame too long or too short to send, dropped");
	} else {
		int verdict = dtv_netguard_verdict(fTxStaging, (uint32_t)total, 1, fGuardMode);

		if (verdict != DTV_NETGUARD_PASS) {
			countGuardDrop(&fGuardDropTx, fGuardDropTxByVerdict, verdict, "sent");
		} else {
			int r = dtv_gem_output(&fCore, fTxStaging, (uint32_t)total);

			if (r == DTV_GEM_OK) {
				rc = kDtvOutputSuccess;
			} else {
				countDecade(&fTxDropped, r == DTV_GEM_ENXIO ?
				    "a frame sent before the interface was open, dropped" :
				    "a frame the GEM could not take, dropped");
			}
		}
	}
	IOLockUnlock(fTxLock);
	/* Slot 303, IONetworkController::freePacket(mbuf_t, IOOptionBits options): options 0
	 * releases the packet at once. */
	IONetworkController::__kexthdr_slot_303((uint64_t)m, 0u, 0u, 0u, 0u, 0u, 0u);
	return rc;
}

uint64_t
DtvEthernet::__kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* Slot 274, IONetworkController::getFeatures() const: the parent's features and
	 * NoBSDWait, so that start() does not wait for IOBSD in the matching thread (see the
	 * enum above). */
	return IONetworkController::__kexthdr_slot_274(0u, 0u, 0u, 0u, 0u, 0u, 0u) |
	    kDtvFeatureNoBSDWait;
}

uint64_t
DtvEthernet::__kexthdr_slot_312(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* Slot 312, IONetworkController::createWorkLoop(): the parent's start() calls it before
	 * getWorkLoop(); the controller gets a work loop of its own, as DtvNullEthernet does. */
	if (fWorkLoop == nullptr) {
		fWorkLoop = IOWorkLoop::workLoop();
	}
	return fWorkLoop != nullptr;
}

uint64_t
DtvEthernet::__kexthdr_slot_316(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* Slot 316, IONetworkController::enable(IONetworkInterface*): the interface is open.  The
	 * family comes here through its own enable(IOService*), slot 287, which tells the interface
	 * from the kernel debugger: overriding that one, as this class first did, means that no
	 * frame is ever sent (m27-hw-9: en0 up, and every frame dropped).
	 * This can come before the thread has brought the GEM up (the family enables the
	 * interface while attaching it, inside start()), so the wish is recorded and the thread
	 * opens the core when it starts the queues; success either way, or the attach would
	 * fail. */
	bool first;

	IOLockLock(fTxLock);
	first = !fOpenWanted;
	fOpenWanted = true;
	if (fCoreRunning) {
		(void)dtv_gem_open(&fCore);
	}
	IOLockUnlock(fTxLock);
	if (first) {
		IOLog("dtv gem: the interface is open\n");
	}
	/* The family writes IOPrimaryInterface again from isPrimaryInterface() when it gives the
	 * interface its unit number, and that is false here (no "built-in" property above the
	 * controller): the value set before registration read No on the board (m27-hw-65).  The
	 * interface is opened after it is named, so the truth is set again here. */
	if (fInterface != nullptr) {
		reinterpret_cast<IOService *>(fInterface)->setProperty("IOPrimaryInterface", true);
	}
	return kIOReturnSuccess;
}

uint64_t
DtvEthernet::__kexthdr_slot_317(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* Slot 317, IONetworkController::disable(IONetworkInterface*): the interface is closed.
	 * Frames in flight complete and are reclaimed by the poll; new ones are refused by the
	 * core (ENXIO) and dropped here. */
	IOLockLock(fTxLock);
	fOpenWanted = false;
	if (fCoreRunning) {
		(void)dtv_gem_close(&fCore);
	}
	IOLockUnlock(fTxLock);
	IOLog("dtv gem: the interface is closed\n");
	return kIOReturnSuccess;
}

uint64_t
DtvEthernet::__kexthdr_pure_362_getHardwareAddress(uint64_t a1, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* Slot 362, the pure virtual IOEthernetController::getHardwareAddress(IOEthernetAddress*)
	 * (kc-vma2-27.2.1.bin): copy the 6 bytes of our address and succeed. */
	if (a1) {
		memcpy(((IOEthernetAddress *)a1)->bytes, fAddress.bytes, sizeof(fAddress.bytes));
	}
	return kIOReturnSuccess;
}
