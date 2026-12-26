/*
 * DtvNVMe: an NVMe controller as an IOBlockStorageDevice of ours, so that Apple's
 * IOStorageFamily publishes an IOBlockStorageDriver and an IOMedia above it (the same
 * pattern as DtvUSBBlock and DtvVirtioBlock).  The device logic is the core
 * kexts/DtvGraphics/dtv_nvme.c, tested on the host over the fake controller of
 * tests/nvme_host.c; the bus is the kernel half, iokit/Kernel/arm/dtv_nvme_pci.c over
 * DtvNVMePCI.cpp, which this class reaches through dtv_platform_nvme() of
 * dtv_nvme_platform.h -- on QEMU `virt` (the generic ECAM host of the ADT) and on the Pi
 * 5 (the external PCIe 1, brought up from reset by the kernel half).
 *
 * OFF BY DEFAULT: without the boot argument dtvnvme=1, start() logs nothing and returns
 * false; a bad argument is off.  start() never waits: it parses the argument, allocates,
 * and starts one thread.  That thread calls dtv_platform_nvme() (blocking, at most 1 s),
 * maps the registers, runs the core's bring-up (dtv_nvme_start, every wait of which is
 * bounded), starts the completion thread and the feeder thread, and only then
 * registerService()s -- the geometry the report slots answer must exist before Apple's
 * IOBlockStorageDriver matches, as a hot-plug block driver registers from its own thread.
 * On a failure the service simply never registers: one log line, nothing else.
 *
 * Two threads run while the disk is up.  The completion thread runs the core's
 * dtv_nvme_thread: completions polled, 50 us of spin then sleeps of at most 1 ms while a
 * command is in flight; no interrupt is taken -- with MSI the interrupt handler would
 * call the core's wake op and nothing else would change (dtv_nvme.h marks the place).
 * The feeder thread runs the transfers: doAsyncReadWrite and the flushes queue onto it
 * and sleep until it has work, so the caller's context never waits on the controller.
 *
 * DMA memory -- the core's queues, its PRP list pages and this class's bounce buffer --
 * is allocated with IOBufferMemoryDescriptor::inTaskWithPhysicalMask (kernel task,
 * physically contiguous) and mapped write-combined, the same invocation as
 * DtvPlatform.cpp's firmware mailbox.  The cache mode is the point: RAM is cached and
 * the board's bus masters are NOT coherent with the CPU's caches, so memory a bus master
 * reads or writes must not be cached; write-combined (Normal non-cacheable) memory is
 * never cached, and the core's clean and invalidate ops are the barriers they are here
 * (a dsb sy: it drains the write-combining buffers before a doorbell, and orders the
 * CPU's reads after a completion).  The physical mask spans every address either machine
 * can have (QEMU's high RAM starts at 2^38, the Pi's RAM is below 2^37), because the
 * controller's PRP entries are 64 bits wide and neither machine restricts them; on the
 * Pi the kernel half's 64 GiB inbound window is what makes cpu + dma_offset reachable.
 *
 * The caller's buffer is never DMA'd into: it may be cached, and no cache maintenance is
 * exported to a kext on this kernel.  Transfers go through the bounce buffer, as
 * DtvUSBBlock does: the feeder copies the caller's descriptor into the bounce before a
 * write and out of it after a read, and one core request is in flight at a time, so one
 * bounce buffer serves every request.  A doAsyncReadWrite larger than the bounce goes as
 * several core requests, and each core request the core itself splits at MDTS stays
 * inside the bounce.  doSynchronize and doSynchronizeCache queue a flush behind the
 * pending transfers and wait for it, so a synchronize really flushes; the normal shutdown
 * notification (CC.SHN) goes out at systemWillShutdown, while the completion thread
 * still reaps, as the core's dtv_nvme_shutdown does it.
 *
 * The waits: every condition a thread sleeps on is flipped under fSleepLock and the
 * wakeup is sent under the same lock, and the waiter holds fSleepLock across its check
 * and its sleep (IOLockSleepDeadline releases the lock atomically with the sleep), so a
 * wake cannot be lost; the queue itself is only ever touched with fSleepLock held outside
 * fQueueLock, which keeps the queue-empty check and the sleep atomic too.  Every wait is
 * bounded by a deadline, so even a lost wake could only delay, never hang.
 *
 * Apple's IOBlockStorageDevice (com.apple.iokit.IOStorageFamily) is declared by the header
 * tools/kexthdr generates into build/kexts/gen/IOBlockStorageDevice.h at build time (ADR
 * 0020); the slot numbers below are the ones that header carries, read in macOS 27.2.1's
 * collection kc-vma2-27.2.1.bin -- the same slots DtvUSBBlock and DtvVirtioBlock use.
 * This branch targets macOS 27.2.1's collection only.
 *
 * The log lines keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "IOBlockStorageDevice.h"

#include "dtv_nvme.h"
#include "dtv_nvme_platform.h"
#include "DtvDiskIdentity.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/errno.h>

/* --- Apple types we call, declared minimally (the same declarations as DtvUSBBlock) ------
 * No exported header declares IOStorageFamily's IOStorage, IOStorageCompletion or
 * IOStorageAttributes, so they are declared here with Apple's mangled symbol as the asm
 * label: the placer of tools/prelink binds the reference by that name. */

struct IOStorageAttributes; /* opaque: no attribute is read */

typedef void (*IOStorageCompletionAction)(void *target, void *parameter, IOReturn status,
					  uint64_t actualByteCount);

/* Apple's order: target, then action, then parameter (IOStorage.h of IOStorageFamily). */
struct IOStorageCompletion {
	void *target;
	IOStorageCompletionAction action;
	void *parameter;
};

class IOStorage
{
      public:
	static void complete(
	    IOStorageCompletion *completion, IOReturn status,
	    uint64_t actualByteCount) __asm__("__ZN9IOStorage8completeEP19IOStorageCompletioniy");
};

/* ml_io_map maps a device's registers into the kernel map.  The exported header keeps its
 * declaration behind MACH_KERNEL_PRIVATE, which a kext does not define, so it is declared
 * here; the symbol is N_EXT in our kernel (DtvVirtioBlock.cpp declares it the same way).
 * There is no ml_io_unmap in the kernel's exports: a mapping, once made, lasts. */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/* --- The driver's constants ----------------------------------------------------------------- */

enum {
	kDtvNVMeBounceBytes = 1024 * 1024, /* the bounce buffer, as DtvUSBBlock's */
	kDtvNVMeDmaMax = 16,		  /* the core takes 6 blocks, plus the bounce */
	kDtvNVMeBringupWaitMs = 120000, /* the bring-up thread at stop: the core's start is
					 * bounded near 51 s worst case, this covers it twice */
	kDtvNVMeSubWaitMs = 60000, /* a sub-request's done: the core's worst-case recovery
				    * is ~41 s (dtv_nvme.c submit_and_wait's limit); this is
				    * the safety net above it, not the expected wait.  The
				    * completion thread can also spend that long inside one
				    * recovery pass, so its stop wait uses it too */
	kDtvNVMeIdleMs = 1000,	  /* an idle thread's sleep is bounded by this */
	kDtvNVMeProductMax = 41,	  /* Identify Controller's MN, 40 bytes + NUL */
	kDtvNVMeRevisionMax = 9,	  /* Identify Controller's FR, 8 bytes + NUL */
};

/* One DMA allocation: its descriptor, kept so dma_free can release it. */
struct DtvNVMeDmaSlot {
	IOBufferMemoryDescriptor *md = nullptr;
	void *va = nullptr;
	size_t size = 0u;
	bool used = false;
};

/* One doAsyncReadWrite (or one flush), queued for the feeder. */
struct DtvNVMeXfer {
	DtvNVMeXfer *next;
	IOMemoryDescriptor *buf;	/* retained; NULL for a flush */
	IODirection dir;
	IOStorageCompletion completion;
	uint64_t block;	/* the first block, in blocks of the device's block size */
	uint64_t count;	/* blocks */
	uint64_t doneBlocks;
	uint64_t actualBytes;
	bool isFlush;
	uint32_t flushSeq;	/* the flush generation, for its waiter */
};

class DtvNVMe;

/* The one core request in flight: a member, so a late completion can never touch freed
 * memory.  Only the feeder submits, and only one at a time. */
struct DtvNVMeSub {
	DtvNVMe *self = nullptr;
	uint64_t bytes = 0u; /* the sub-request's bytes in the bounce */
	volatile bool done = false;
	int status = 0;
};

class DtvNVMe : public IOBlockStorageDevice
{
	OSDeclareDefaultStructors(DtvNVMe);

	struct dtv_nvme *fCore = nullptr;
	struct dtv_nvme_req fSubReq;	/* the one core request in flight */
	struct DtvNVMeSub fSub;
	volatile uint8_t *fRegs = nullptr; /* the controller's registers, mapped */
	uint64_t fDmaOffset = 0;
	uint8_t *fBounce = nullptr;	     /* kDtvNVMeBounceBytes, write-combined */
	uint64_t fBounceBus = 0;	     /* its bus address, dma_offset included */
	uint64_t fBouncePhys = 0;
	IOBufferMemoryDescriptor *fBounceMd = nullptr;
	uint64_t fBlocks = 0;
	uint32_t fBlockSize = 0;
	uint64_t fBounceBlocks = 0;
	char fProduct[kDtvNVMeProductMax] = {};
	char fRevision[kDtvNVMeRevisionMax] = {};

	IOLock *fCoreLock = nullptr;	/* the core's lock op */
	IOLock *fSleepLock = nullptr;	/* every wait channel and the queue's outer lock */
	IOLock *fQueueLock = nullptr;	/* the transfer queue, inside fSleepLock */
	IOLock *fDmaLock = nullptr;	/* the DMA descriptor table */
	IOLock *fFlushLock = nullptr;	/* serializes the flush callers */
	DtvNVMeXfer *fQueueHead = nullptr;
	DtvNVMeXfer *fQueueTail = nullptr;
	struct DtvNVMeDmaSlot fDma[kDtvNVMeDmaMax];
	char fFeederEvent;			/* the feeder's work event */
	char fFlushEvent;			/* the flush waiters' event */

	volatile bool fWake = false;	 /* the completion thread's event */
	volatile bool fReady = false;	 /* the bring-up succeeded and we registered */
	volatile bool fFailed = false;  /* the bring-up failed */
	volatile bool fWedged = false;  /* a sub-request's wait tripped the safety net */
	volatile bool fFeederStop = false;
	volatile bool fFeederRunning = false;
	volatile bool fBringupRunning = false;
	volatile bool fCompRunning = false;
	volatile bool fStopRequested = false;
	bool fShutdownDone = false;
	bool fInitDone = false;		 /* start() finished allocating */
	bool fCoreInit = false;		 /* dtv_nvme_init() was called */
	bool fCompStuck = false;	 /* the completion thread outlived its stop wait */
	uint32_t fFlushSeq = 0;		 /* the flush generation, queued under fQueueLock */
	volatile uint32_t fFlushDoneSeq = 0; /* the generation finishXfer published */
	IOReturn fFlushStatus = kIOReturnSuccess;

	static void bringupEntry(void *argument, wait_result_t waitResult);
	static void compEntry(void *argument, wait_result_t waitResult);
	static void feederEntry(void *argument, wait_result_t waitResult);
	void bringUp();
	void feedRequests();
	IOReturn runXfer(DtvNVMeXfer *xfer);
	void finishXfer(DtvNVMeXfer *xfer, IOReturn status);
	bool waitSub(uint32_t timeoutMs);
	bool waitFlag(volatile bool *flag, uint32_t timeoutMs);
	void quiesce(bool notify);

	/* The core's ops. */
	static uint32_t opRd32(void *ctx, uint32_t off);
	static void opWr32(void *ctx, uint32_t off, uint32_t val);
	static void *opDmaAlloc(void *ctx, size_t size, uint64_t *bus);
	static void opDmaFree(void *ctx, void *va, size_t size);
	static void opClean(void *ctx, const void *va, size_t len);
	static void opInvalidate(void *ctx, const void *va, size_t len);
	static void opDelayUs(void *ctx, uint32_t us);
	static uint64_t opNowUs(void *ctx);
	static void opLock(void *ctx);
	static void opUnlock(void *ctx);
	static void opSleepUs(void *ctx, uint32_t us, uint64_t seq);
	static void opWake(void *ctx);
	static void opBusMasterOff(void *ctx);
	static void opLog(void *ctx, const char *fmt, ...);

	/* The request's runs, over the bounce buffer. */
	static int bounceSeg(struct dtv_nvme_req *req, uint64_t off, struct dtv_nvme_seg *seg);
	static void subDone(struct dtv_nvme_req *req, int status);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;

	/* The slots with a body of ours (kc-vma2-27.2.1.bin); the names are the generated
	 * header's, the same ones DtvUSBBlock uses. */
	uint64_t __kexthdr_pure_272_doEjectMedia(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						 uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_273_doFormatMedia(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_274_doGetFormatCapacities(uint64_t, uint64_t, uint64_t, uint64_t,
							  uint64_t, uint64_t,
							  uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* doSynchronizeCache() */
	uint64_t __kexthdr_pure_277_getVendorString(uint64_t, uint64_t, uint64_t, uint64_t,
						    uint64_t, uint64_t,
						    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_278_getProductString(uint64_t, uint64_t, uint64_t, uint64_t,
						     uint64_t, uint64_t,
						     uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_279_getRevisionString(uint64_t, uint64_t, uint64_t, uint64_t,
						      uint64_t, uint64_t,
						      uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_280_getAdditionalDeviceInfoString(uint64_t, uint64_t, uint64_t,
								  uint64_t, uint64_t,
								  uint64_t, uint64_t)
	    APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_281_reportBlockSize(uint64_t, uint64_t, uint64_t, uint64_t,
						    uint64_t, uint64_t,
						    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_282_reportEjectability(uint64_t, uint64_t, uint64_t, uint64_t,
						       uint64_t, uint64_t,
						       uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_284_reportMaxValidBlock(uint64_t, uint64_t, uint64_t, uint64_t,
							    uint64_t, uint64_t,
							    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_285_reportMediaState(uint64_t, uint64_t, uint64_t, uint64_t,
						     uint64_t, uint64_t,
						     uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_287_reportRemovability(uint64_t, uint64_t, uint64_t, uint64_t,
						       uint64_t, uint64_t,
						       uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_288_reportWriteProtection(uint64_t, uint64_t, uint64_t, uint64_t,
							  uint64_t, uint64_t,
							  uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_291_doAsyncReadWrite(uint64_t, uint64_t, uint64_t, uint64_t,
						     uint64_t, uint64_t,
						     uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE; /* doSynchronize() */
};

OSDefineMetaClassAndStructors(DtvNVMe, IOBlockStorageDevice);

/* ---- The ops -------------------------------------------------------------------------------- */

uint32_t DtvNVMe::opRd32(void *ctx, uint32_t off)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);
	uint32_t val = *(volatile uint32_t *)(self->fRegs + off);

	__asm__ volatile("dmb oshld" ::: "memory");
	return val;
}

void DtvNVMe::opWr32(void *ctx, uint32_t off, uint32_t val)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);

	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(self->fRegs + off) = val;
}

void *DtvNVMe::opDmaAlloc(void *ctx, size_t size, uint64_t *bus)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);
	IOBufferMemoryDescriptor *md;
	IOByteCount segLen = 0;
	addr64_t phys;
	void *va;
	size_t allocSize;
	uint32_t i;

	if (size == 0u || bus == nullptr) {
		return nullptr;
	}
	/*
	 * Write-combined and physically contiguous: the board's bus masters are not coherent
	 * with the CPU's caches, so DMA memory must not be cached (the core's header).  The
	 * mask spans every physical address either machine can have -- QEMU's high RAM starts
	 * at 2^38, the Pi's RAM is below 2^37 -- because the controller's PRP entries are 64
	 * bits wide and neither machine restricts them; on the Pi the kernel half's 64 GiB
	 * inbound window is what makes cpu + dma_offset reachable.
	 */
	allocSize = (size + 4095u) & ~((size_t)4095u);
	md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
		kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    (vm_size_t)allocSize, (mach_vm_address_t)0xffffffffffffull);
	if (md == nullptr) {
		return nullptr;
	}
	phys = md->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	va = md->getBytesNoCopy();
	/* Page aligned and contiguous, as the core's contract asks: the queue bases and the
	 * PRP list pages are given to the controller as physical addresses. */
	if (phys == 0 || va == nullptr || segLen < size || (phys & 0xfffu) != 0u) {
		md->release();
		return nullptr;
	}
	/* Zeroed by words: the memory is write-combined, not cached. */
	{
		volatile uint32_t *w = (volatile uint32_t *)va;

		for (i = 0u; i < allocSize / sizeof(uint32_t); i++) {
			w[i] = 0u;
		}
	}
	IOLockLock(self->fDmaLock);
	for (i = 0u; i < kDtvNVMeDmaMax; i++) {
		if (!self->fDma[i].used) {
			break;
		}
	}
	if (i == kDtvNVMeDmaMax) {
		IOLockUnlock(self->fDmaLock);
		md->release();
		return nullptr;
	}
	self->fDma[i].md = md;
	self->fDma[i].va = va;
	self->fDma[i].size = size;
	self->fDma[i].used = true;
	IOLockUnlock(self->fDmaLock);
	*bus = (uint64_t)phys + self->fDmaOffset;
	return va;
}

void DtvNVMe::opDmaFree(void *ctx, void *va, size_t size)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);
	IOBufferMemoryDescriptor *md = nullptr;
	uint32_t i;

	(void)size;
	if (va == nullptr) {
		return;
	}
	IOLockLock(self->fDmaLock);
	for (i = 0u; i < kDtvNVMeDmaMax; i++) {
		if (self->fDma[i].used && self->fDma[i].va == va) {
			md = self->fDma[i].md;
			self->fDma[i].md = nullptr;
			self->fDma[i].va = nullptr;
			self->fDma[i].size = 0u;
			self->fDma[i].used = false;
			break;
		}
	}
	IOLockUnlock(self->fDmaLock);
	if (md == nullptr) {
		IOLog("dtv nvme: dma_free of memory the table does not hold (%p)\n", va);
		return;
	}
	md->release();
}

/*
 * clean and invalidate are barriers here, not cache maintenance: the DMA memory is
 * write-combined (Normal non-cacheable), so no cache holds it.  clean drains the
 * write-combining buffers and orders the CPU's writes before the doorbell the core rings
 * after it; invalidate orders the CPU's reads of what the controller wrote.  The caller's
 * buffer never reaches the controller (the bounce), so no cached memory is ever DMA'd.
 */
void DtvNVMe::opClean(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
	__asm__ volatile("dsb sy" ::: "memory");
}

void DtvNVMe::opInvalidate(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Under a millisecond the busy wait on the clock (IODelay would block on a timer on this
 * kernel, as DtvXHCI.cpp's glue found); a millisecond or more sleeps.  The core asks for
 * at most 1000 us and may hold its lock across the call, so this takes no lock of ours. */
void DtvNVMe::opDelayUs(void *ctx, uint32_t us)
{
	uint64_t deadline;

	(void)ctx;
	if (us >= 1000u) {
		IOSleep(us / 1000u);
		us %= 1000u;
	}
	if (us > 0u) {
		clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
		while (mach_absolute_time() < deadline) {
		}
	}
}

uint64_t DtvNVMe::opNowUs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000u;
}

void DtvNVMe::opLock(void *ctx)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);

	IOLockLock(self->fCoreLock);
}

void DtvNVMe::opUnlock(void *ctx)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);

	IOLockUnlock(self->fCoreLock);
}

/*
 * The completion thread's sleep.  `seq` is the wake counter the thread read before its
 * last look: a request submitted since then changed it, and its wake may already have come
 * and gone, so the thread must not sleep.  The flag is flipped under fSleepLock and the
 * sleep releases the lock atomically, so a wake that takes the lock cannot be lost; an
 * idle sleep (us == UINT32_MAX) is bounded by a second, so even a lost wake could only
 * delay the thread, never hang it.
 */
void DtvNVMe::opSleepUs(void *ctx, uint32_t us, uint64_t seq)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);
	uint64_t deadline = 0;

	if (dtv_nvme_wake_seq(self->fCore) != seq) {
		return;
	}
	if (us == UINT32_MAX) {
		clock_interval_to_deadline(kDtvNVMeIdleMs, kMillisecondScale, &deadline);
	} else {
		clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
	}
	IOLockLock(self->fSleepLock);
	if (!self->fWake) {
		IOLockSleepDeadline(self->fSleepLock, (void *)&self->fWake, deadline,
				    THREAD_UNINT);
	}
	self->fWake = false;
	IOLockUnlock(self->fSleepLock);
}

/* Any thread, any context: the flag under the lock, then the wakeup under the same lock,
 * so the sleep above cannot miss it.  An interrupt handler would call this too, and
 * nothing else would change. */
void DtvNVMe::opWake(void *ctx)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(ctx);

	IOLockLock(self->fSleepLock);
	self->fWake = true;
	IOLockWakeup(self->fSleepLock, (void *)&self->fWake, false);
	IOLockUnlock(self->fSleepLock);
}

void DtvNVMe::opBusMasterOff(void *ctx)
{
	(void)ctx;
	IOLog("dtv nvme: the controller did not stop: its bus mastering is cut\n");
	dtv_platform_nvme_off();
}

void DtvNVMe::opLog(void *ctx, const char *fmt, ...)
{
	va_list ap;

	(void)ctx;
	va_start(ap, fmt);
	IOLogv(fmt, ap);
	va_end(ap);
}

/* ---- The request's runs, over the bounce buffer ---------------------------------------------- */

/*
 * The core walks the request's buffer through this: the buffer IS the bounce window, at
 * the identity offset, so every chunk of a split request lands where the feeder expects
 * it.  The bounce is page aligned and physically contiguous, so a run ends on a page
 * boundary or at the end of the sub-request, as the core's PRP walk requires.
 */
int DtvNVMe::bounceSeg(struct dtv_nvme_req *req, uint64_t off, struct dtv_nvme_seg *seg)
{
	struct DtvNVMeSub *sub = (struct DtvNVMeSub *)req->cookie;
	DtvNVMe *self = sub->self;
	uint64_t pageLeft;
	uint64_t len;

	if (off >= sub->bytes) {
		return DTV_NVME_EINVAL;
	}
	pageLeft = 4096u - (off & 0xfffu);
	len = sub->bytes - off;
	if (len > pageLeft) {
		len = pageLeft;
	}
	seg->bus = self->fBounceBus + off;
	seg->va = self->fBounce + off;
	seg->len = len;
	return DTV_NVME_OK;
}

/*
 * The core calls this once per request, from the completion thread, from inside
 * dtv_nvme_submit, or from dtv_nvme_shutdown on the caller's thread, with no lock held.
 * It only marks the member sub under fSleepLock and wakes the feeder: the feeder copies
 * the bounce out (a read) before it submits anything else, so a late completion after a
 * wedged wait touches nothing that can be freed.
 */
void DtvNVMe::subDone(struct dtv_nvme_req *req, int status)
{
	struct DtvNVMeSub *sub = (struct DtvNVMeSub *)req->cookie;
	DtvNVMe *self = sub->self;

	IOLockLock(self->fSleepLock);
	sub->status = status;
	sub->done = true;
	IOLockWakeup(self->fSleepLock, (void *)&self->fSub, false);
	IOLockUnlock(self->fSleepLock);
}

/* ---- The feeder and the wait channels ---------------------------------------------------------- */

/* Wait for the one sub-request in flight.  Bounded by kDtvNVMeSubWaitMs, far above the
 * core's own worst-case recovery; the core's contract is that done() always comes, so the
 * bound is a safety net, and tripping it wedges the device rather than risking the bounce.
 * The condition is flipped under fSleepLock by subDone, and this holds fSleepLock across
 * the check and the sleep, so the wake cannot be lost. */
bool DtvNVMe::waitSub(uint32_t timeoutMs)
{
	uint64_t deadline = 0;
	bool timedOut = false;

	clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
	IOLockLock(fSleepLock);
	while (!fSub.done) {
		if (IOLockSleepDeadline(fSleepLock, (void *)&fSub, deadline, THREAD_UNINT) ==
		    THREAD_TIMED_OUT) {
			timedOut = true;
			break;
		}
	}
	IOLockUnlock(fSleepLock);
	return !timedOut;
}

/* Wait for a flag to clear, bounded.  The flag's owner clears it under fSleepLock and
 * wakeups on the flag's own address under the same lock, so the wake cannot be lost. */
bool DtvNVMe::waitFlag(volatile bool *flag, uint32_t timeoutMs)
{
	uint64_t deadline = 0;

	clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
	IOLockLock(fSleepLock);
	while (*flag) {
		if (IOLockSleepDeadline(fSleepLock, (void *)flag, deadline, THREAD_UNINT) ==
		    THREAD_TIMED_OUT) {
			IOLockUnlock(fSleepLock);
			return false;
		}
	}
	IOLockUnlock(fSleepLock);
	return true;
}

/* One queued transfer: its sub-requests, one core request at a time, through the bounce. */
IOReturn DtvNVMe::runXfer(DtvNVMeXfer *xfer)
{
	struct dtv_nvme_req *req = &fSubReq;

	/* Wedged: fail this and every queued transfer promptly, so no completion is lost. */
	if (fWedged) {
		return kIOReturnIOError;
	}
	if (xfer->isFlush) {
		int rc;

		fSub.self = this;
		fSub.bytes = 0u;
		fSub.done = false;
		fSub.status = DTV_NVME_EIO;
		memset(req, 0, sizeof(*req));
		req->done = subDone;
		req->seg = bounceSeg;
		req->cookie = &fSub;
		req->op = DTV_NVME_OP_FLUSH;
		req->lba = 0u;
		req->nblocks = 0u;
		rc = dtv_nvme_submit(fCore, req);
		if (rc != DTV_NVME_OK) {
			return rc == DTV_NVME_ESHUTDOWN ? kIOReturnNotReady : kIOReturnIOError;
		}
		if (!waitSub(kDtvNVMeSubWaitMs)) {
			IOLog("dtv nvme: a flush did not complete in %u ms: the device wedges\n",
			      (unsigned)kDtvNVMeSubWaitMs);
			fWedged = true;
			return kIOReturnIOError;
		}
		return fSub.status == DTV_NVME_OK ? kIOReturnSuccess : kIOReturnIOError;
	}

	while (xfer->doneBlocks < xfer->count) {
		uint64_t blocks = xfer->count - xfer->doneBlocks;
		uint64_t off;
		uint32_t bytes;
		IOByteCount moved;
		int rc;

		if (blocks > fBounceBlocks) {
			blocks = fBounceBlocks;
		}
		off = xfer->doneBlocks * fBlockSize;
		bytes = (uint32_t)(blocks * fBlockSize);
		fSub.self = this;
		fSub.bytes = bytes;
		fSub.done = false;
		fSub.status = DTV_NVME_EIO;
		if (xfer->dir == kIODirectionOut) {
			/* The caller's buffer into the bounce, by the CPU. */
			moved = xfer->buf->readBytes(off, fBounce, bytes);
			if (moved != bytes) {
				IOLog("dtv nvme: the buffer gave %llu bytes at %llu, expected %u\n",
				      (unsigned long long)moved, (unsigned long long)off,
				      (unsigned)bytes);
				return kIOReturnIOError;
			}
		}
		memset(req, 0, sizeof(*req));
		req->done = subDone;
		req->seg = bounceSeg;
		req->cookie = &fSub;
		req->op = xfer->dir == kIODirectionOut ? DTV_NVME_OP_WRITE : DTV_NVME_OP_READ;
		req->lba = xfer->block + xfer->doneBlocks;
		req->nblocks = blocks;
		rc = dtv_nvme_submit(fCore, req);
		if (rc != DTV_NVME_OK) {
			return rc == DTV_NVME_ESHUTDOWN ? kIOReturnNotReady : kIOReturnIOError;
		}
		if (!waitSub(kDtvNVMeSubWaitMs)) {
			IOLog("dtv nvme: a request did not complete in %u ms: the device wedges\n",
			      (unsigned)kDtvNVMeSubWaitMs);
			fWedged = true;
			return kIOReturnIOError;
		}
		if (fSub.status != DTV_NVME_OK) {
			return kIOReturnIOError;
		}
		if (xfer->dir == kIODirectionIn) {
			/* The bounce into the caller's buffer, by the CPU. */
			moved = xfer->buf->writeBytes(off, fBounce, bytes);
			if (moved != bytes) {
				IOLog("dtv nvme: the buffer took %llu bytes at %llu, expected %u\n",
				      (unsigned long long)moved, (unsigned long long)off,
				      (unsigned)bytes);
				return kIOReturnIOError;
			}
		}
		xfer->doneBlocks += blocks;
		xfer->actualBytes += bytes;
	}
	return kIOReturnSuccess;
}

/*
 * Complete one transfer, exactly once, outside the queue lock: the completion may call
 * back into the device.  A read/write answers through its IOStorageCompletion; a flush
 * publishes its generation under fSleepLock for the waiter in doSynchronizeCache, which
 * never touches the transfer after queueing it -- so this always frees it, and a flush
 * whose waiter gave up is still freed here.
 */
void DtvNVMe::finishXfer(DtvNVMeXfer *xfer, IOReturn status)
{
	if (xfer->isFlush) {
		IOLockLock(fSleepLock);
		fFlushStatus = status;
		fFlushDoneSeq = xfer->flushSeq;
		IOLockWakeup(fSleepLock, (void *)&fFlushEvent, false);
		IOLockUnlock(fSleepLock);
	} else {
		xfer->buf->complete(xfer->dir);
		IOStorage::complete(&xfer->completion, status, xfer->actualBytes);
		xfer->buf->release();
	}
	IOFree(xfer, sizeof(*xfer));
}

void DtvNVMe::feederEntry(void *argument, wait_result_t waitResult)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(argument);

	(void)waitResult;
	self->feedRequests();
	IOLockLock(self->fSleepLock);
	self->fFeederRunning = false;
	IOLockWakeup(self->fSleepLock, (void *)&self->fFeederRunning, false);
	IOLockUnlock(self->fSleepLock);
}

/*
 * The feeder thread: sleep until the queue has work or the stop is asked, then run the
 * transfers one at a time.  The queue is only touched with fSleepLock held outside
 * fQueueLock, so the empty check and the sleep are atomic against the append and its
 * wakeup; the idle sleep is bounded by a second all the same.
 */
void DtvNVMe::feedRequests()
{
	for (;;) {
		DtvNVMeXfer *xfer;
		IOReturn status;
		uint64_t deadline = 0;

		IOLockLock(fSleepLock);
		for (;;) {
			bool empty;

			IOLockLock(fQueueLock);
			empty = fQueueHead == nullptr;
			IOLockUnlock(fQueueLock);
			if (!empty || fFeederStop) {
				break;
			}
			clock_interval_to_deadline(kDtvNVMeIdleMs, kMillisecondScale, &deadline);
			IOLockSleepDeadline(fSleepLock, (void *)&fFeederEvent, deadline,
					    THREAD_UNINT);
		}
		IOLockLock(fQueueLock);
		xfer = fFeederStop ? nullptr : fQueueHead;
		if (xfer != nullptr) {
			fQueueHead = xfer->next;
			if (fQueueHead == nullptr) {
				fQueueTail = nullptr;
			}
		}
		IOLockUnlock(fQueueLock);
		IOLockUnlock(fSleepLock);
		if (xfer == nullptr) {
			break; /* the stop is asked: quiesce fails what stays queued */
		}
		status = runXfer(xfer);
		finishXfer(xfer, status);
	}
}

/* ---- The bring-up and completion threads -------------------------------------------------------- */

void DtvNVMe::compEntry(void *argument, wait_result_t waitResult)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(argument);

	(void)waitResult;
	dtv_nvme_thread(self->fCore);
	IOLockLock(self->fSleepLock);
	self->fCompRunning = false;
	IOLockWakeup(self->fSleepLock, (void *)&self->fCompRunning, false);
	IOLockUnlock(self->fSleepLock);
}

void DtvNVMe::bringupEntry(void *argument, wait_result_t waitResult)
{
	DtvNVMe *self = static_cast<DtvNVMe *>(argument);

	(void)waitResult;
	self->bringUp();
	IOLockLock(self->fSleepLock);
	self->fBringupRunning = false;
	IOLockWakeup(self->fSleepLock, (void *)&self->fBringupRunning, false);
	IOLockUnlock(self->fSleepLock);
}

/* Copy an Identify Controller string (space padded, not NUL terminated) and trim it.
 * MN is at byte 24, 40 bytes; FR at byte 64, 8 bytes (NVM Express Base Specification
 * 1.4c, figure 247, the same figure the core's header cites for the identify layout). */
static void idString(char *out, size_t outSize, const uint8_t *field, size_t fieldLen)
{
	size_t len = fieldLen;

	while (len > 0u && (field[len - 1u] == ' ' || field[len - 1u] == 0u)) {
		len--;
	}
	if (len >= outSize) {
		len = outSize - 1u;
	}
	memcpy(out, field, len);
	out[len] = '\0';
}

void DtvNVMe::bringUp()
{
	struct dtv_platform_nvme plat;
	static const struct dtv_nvme_ops ops = {
		opRd32,	opWr32,	opDmaAlloc,	opDmaFree,	opClean, opInvalidate,
		opDelayUs, opNowUs,	opLock,	opUnlock,	opSleepUs, opWake,
		opBusMasterOff, opLog,
	};
	kern_return_t kr;
	thread_t thread = THREAD_NULL;
	int rc;

	if (fStopRequested) {
		goto fail;
	}
	/* The kernel half finds the controller and brings the bus up; blocking, at most 1 s,
	 * and this thread is the one that may wait. */
	rc = dtv_platform_nvme(&plat);
	if (rc != 0) {
		IOLog("dtv nvme: no controller (%d): the driver stops\n", rc);
		goto fail;
	}
	if (plat.regs_size == 0u || plat.regs_size > 1024u * 1024u) {
		IOLog("dtv nvme: the kernel gave an unusable register window (0x%llx bytes)\n",
		      (unsigned long long)plat.regs_size);
		goto fail;
	}
	fDmaOffset = plat.dma_offset;
	fRegs = (volatile uint8_t *)ml_io_map((vm_offset_t)plat.regs_phys,
					      (vm_size_t)plat.regs_size);
	if (fRegs == nullptr) {
		IOLog("dtv nvme: the registers at 0x%llx could not be mapped\n",
		      (unsigned long long)plat.regs_phys);
		goto fail;
	}
	/* The bounce's bus address needs the offset, which only the kernel half knows. */
	fBounceBus = fBouncePhys + fDmaOffset;

	dtv_nvme_init(fCore, &ops, this);
	fCoreInit = true;
	rc = dtv_nvme_start(fCore);
	if (rc != DTV_NVME_OK) {
		IOLog("dtv nvme: the controller did not start (%d): the driver stops\n", rc);
		goto fail;
	}
	/* The geometry, checked once here so no length below can overflow: a power-of-two
	 * block size of 512 to 1 MiB (NVMe LBAF DS is a log2), a non-empty namespace, and a
	 * byte capacity that fits. */
	if (fCore->block_size < 512u || fCore->block_size > kDtvNVMeBounceBytes ||
	    (fCore->block_size & (fCore->block_size - 1u)) != 0u || fCore->nblocks == 0u ||
	    fCore->nblocks > ~(uint64_t)0 / fCore->block_size) {
		IOLog("dtv nvme: the geometry is unusable (%llu blocks of %u bytes)\n",
		      (unsigned long long)fCore->nblocks, (unsigned)fCore->block_size);
		goto fail;
	}
	idString(fProduct, sizeof(fProduct), fCore->id_ctrl + 24u, 40u);
	idString(fRevision, sizeof(fRevision), fCore->id_ctrl + 64u, 8u);
	if (fProduct[0] == '\0') {
		strlcpy(fProduct, "NVMe", sizeof(fProduct));
	}
	if (fRevision[0] == '\0') {
		strlcpy(fRevision, "1.0", sizeof(fRevision));
	}

	/* The completion thread first: the matching that registerService runs may issue
	 * reads whose completions only it reaps. */
	fCompRunning = true;
	kr = kernel_thread_start(compEntry, this, &thread);
	if (kr != KERN_SUCCESS) {
		fCompRunning = false;
		IOLog("dtv nvme: the completion thread could not be started (%d)\n", (int)kr);
		goto fail;
	}
	thread_set_thread_name(thread, "dtv_nvme_comp");
	thread_deallocate(thread);

	/* The feeder thread, which runs every transfer.  The flag is set before the thread
	 * exists, as DtvWiFi does: stop() must not miss a thread about to run. */
	fFeederRunning = true;
	kr = kernel_thread_start(feederEntry, this, &thread);
	if (kr != KERN_SUCCESS) {
		fFeederRunning = false;
		IOLog("dtv nvme: the feeder thread could not be started (%d)\n", (int)kr);
		goto fail;
	}
	thread_set_thread_name(thread, "dtv_nvme_xfer");
	thread_deallocate(thread);

	IOLockLock(fQueueLock);
	fBlocks = fCore->nblocks;
	fBlockSize = fCore->block_size;
	fBounceBlocks = kDtvNVMeBounceBytes / fBlockSize;
	fReady = true;
	IOLockUnlock(fQueueLock);

	if (fStopRequested) {
		/* stop() came during the bring-up: register nothing, let quiesce tear down. */
		goto fail;
	}

	/* Register only now: the geometry the report slots answer exists, as a hot-plug
	 * block driver registers from its own thread. */
	IOLog("dtv nvme: ready, %s %s, %llu blocks of %u bytes, bounce %llu blocks\n", fProduct,
	      fRevision, (unsigned long long)fBlocks, (unsigned)fBlockSize,
	      (unsigned long long)fBounceBlocks);
	/* In the power plane, so that systemWillShutdown comes at a power off. */
	joinPMtree(this);
	registerService();
	return;

fail:
	IOLockLock(fQueueLock);
	fFailed = true;
	fReady = false;
	IOLockUnlock(fQueueLock);
}

/* ---- IOService -------------------------------------------------------------------------------- */

bool DtvNVMe::start(IOService *provider)
{
	int enabled = 0;
	kern_return_t kr;
	thread_t thread = THREAD_NULL;

	if (!PE_parse_boot_argn("dtvnvme", &enabled, sizeof(enabled)) || enabled != 1) {
		return false; /* off by default: nothing is logged */
	}
	if (!IOBlockStorageDevice::start(provider)) {
		IOLog("dtv nvme: IOBlockStorageDevice::start failed\n");
		return false;
	}
	fCore = (struct dtv_nvme *)IOMalloc(sizeof(*fCore));
	fCoreLock = IOLockAlloc();
	fSleepLock = IOLockAlloc();
	fQueueLock = IOLockAlloc();
	fDmaLock = IOLockAlloc();
	fFlushLock = IOLockAlloc();
	if (fCore == nullptr || fCoreLock == nullptr || fSleepLock == nullptr ||
	    fQueueLock == nullptr || fDmaLock == nullptr || fFlushLock == nullptr) {
		IOLog("dtv nvme: no memory for the driver\n");
		return false;
	}
	memset(fCore, 0, sizeof(*fCore));
	memset(fDma, 0, sizeof(fDma));
	fSub.self = this;

	/* The bounce buffer: write-combined and physically contiguous, as the core's queue
	 * memory (the header).  Its bus address is completed in the bring-up thread, which
	 * alone knows the platform's dma_offset. */
	fBounceMd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous |
		kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone | kIOMapWriteCombineCache,
	    (vm_size_t)kDtvNVMeBounceBytes, (mach_vm_address_t)0xffffffffffffull);
	if (fBounceMd == nullptr) {
		IOLog("dtv nvme: the bounce buffer could not be allocated\n");
		return false;
	}
	{
		IOByteCount segLen = 0;
		addr64_t phys = fBounceMd->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);

		fBounce = (uint8_t *)fBounceMd->getBytesNoCopy();
		/* Page aligned, as bounceSeg's PRP walk assumes. */
		if (phys == 0 || fBounce == nullptr || segLen < kDtvNVMeBounceBytes ||
		    (phys & 0xfffu) != 0u) {
			IOLog("dtv nvme: the bounce buffer is unusable\n");
			return false;
		}
		fBouncePhys = phys;
		/* By words: the memory is write-combined, as the queues' (opDmaAlloc). */
		for (uint32_t i = 0u; i < kDtvNVMeBounceBytes / sizeof(uint32_t); i++) {
			((volatile uint32_t *)fBounce)[i] = 0u;
		}
	}
	fInitDone = true;

	setProperty("Physical Interconnect", "PCI-Express");
	setProperty("Physical Interconnect Location", "External");
	dtv_disk_is_solid_state(this);
	setName("DtvNVMe");

	/* The bring-up runs on its own thread: start() never waits, and the service
	 * registers only once the geometry exists (the bring-up thread).  The flag is set
	 * before the thread exists, as DtvWiFi does. */
	fBringupRunning = true;
	kr = kernel_thread_start(bringupEntry, this, &thread);
	if (kr != KERN_SUCCESS) {
		fBringupRunning = false;
		IOLog("dtv nvme: the thread could not be started (%d)\n", (int)kr);
		return false;
	}
	thread_set_thread_name(thread, "dtv_nvme");
	thread_deallocate(thread);
	IOLog("dtv nvme: started (dtvnvme=1), the bring-up runs on its own thread\n");
	return true;
}

/*
 * The disk quiet: no new transfers, the core's shutdown notification (CC.SHN = 01b, the
 * volatile write cache flushed) when asked, then the completion thread stopped and the
 * core released, then the feeder stopped and anything still queued failed.  Runs at
 * systemWillShutdown and at stop(); idempotent.  Every wait is bounded; a wait that trips
 * is logged and the teardown goes on, because a wedged controller must not hang the
 * power-off.  The core's own dtv_nvme_shutdown waits for the requests in flight before
 * the notification, so CC.SHN follows the last write without this thread racing it.
 */
void DtvNVMe::quiesce(bool notify)
{
	if (!fInitDone || fShutdownDone) {
		return;
	}
	fShutdownDone = true;
	fStopRequested = true;

	/* The bring-up thread may still be inside dtv_platform_nvme or dtv_nvme_start; it
	 * checks fStopRequested before registering and exits. */
	if (!waitFlag(&fBringupRunning, kDtvNVMeBringupWaitMs)) {
		IOLog("dtv nvme: the bring-up thread did not finish in %u ms\n",
		      (unsigned)kDtvNVMeBringupWaitMs);
	}

	/* No new transfers; the feeder leaves the queue at its next look. */
	IOLockLock(fSleepLock);
	IOLockLock(fQueueLock);
	fFeederStop = true;
	fReady = false;
	IOLockUnlock(fQueueLock);
	IOLockWakeup(fSleepLock, (void *)&fFeederEvent, false);
	IOLockUnlock(fSleepLock);

	if (notify && fCoreInit) {
		/* The normal shutdown notification, while the completion thread still runs
		 * and reaps (dtv_nvme.c dtv_nvme_shutdown).  Safe in every core state: it
		 * checks started itself. */
		dtv_nvme_shutdown(fCore);
	}

	/* Stop the completion thread: it calls back everything in flight with an error
	 * before it returns, so no completion can arrive after this wait.  The wait covers
	 * a whole recovery pass (~41 s worst case), which the thread may be inside when
	 * the stop comes; if it still has not stopped, the queue memory is leaked rather
	 * than freed under it. */
	if (fCompRunning) {
		dtv_nvme_stop(fCore);
		if (!waitFlag(&fCompRunning, kDtvNVMeSubWaitMs)) {
			IOLog("dtv nvme: the completion thread did not stop in %u ms: its "
			      "memory is leaked\n",
			      (unsigned)kDtvNVMeSubWaitMs);
			fCompStuck = true;
		}
	}
	if (fCoreInit && !fCompStuck) {
		/* The core's contract: stop the thread first, then release. */
		dtv_nvme_release(fCore);
		fCoreInit = false;
	}

	/* The feeder's waitSub always ends once the completion thread has called back
	 * everything in flight; wait for it to leave (bounded) before its memory goes. */
	if (!waitFlag(&fFeederRunning, kDtvNVMeSubWaitMs)) {
		IOLog("dtv nvme: the feeder did not stop in %u ms\n",
		      (unsigned)kDtvNVMeSubWaitMs);
	}

	/* Fail anything still queued: the device is going away.  Each transfer is either
	 * here or owned by the feeder, never both, so each is completed exactly once. */
	for (;;) {
		DtvNVMeXfer *xfer;

		IOLockLock(fSleepLock);
		IOLockLock(fQueueLock);
		xfer = fQueueHead;
		if (xfer != nullptr) {
			fQueueHead = xfer->next;
			if (fQueueHead == nullptr) {
				fQueueTail = nullptr;
			}
		}
		IOLockUnlock(fQueueLock);
		IOLockUnlock(fSleepLock);
		if (xfer == nullptr) {
			break;
		}
		finishXfer(xfer, kIOReturnNotReady);
	}
}

void DtvNVMe::stop(IOService *provider)
{
	quiesce(true);
	IOBlockStorageDevice::stop(provider);
}

void DtvNVMe::systemWillShutdown(IOOptionBits specifier)
{
	/* The disk over the thread at shutdown: the normal shutdown notification (CC.SHN)
	 * when the system powers off or restarts, after the last transfer. */
	quiesce(true);
	IOLog("dtv nvme: system will shut down: the controller was notified\n");
	IOBlockStorageDevice::systemWillShutdown(specifier);
}

void DtvNVMe::free(void)
{
	uint32_t i;
	bool busy;

	quiesce(false);
	/* Defensive: the waits above are bounded and generous, so a thread still running
	 * here should not happen.  If one is, leak its memory rather than free what it
	 * may still touch. */
	busy = fBringupRunning || fCompRunning || fFeederRunning;
	if (busy) {
		IOLog("dtv nvme: a thread is still running at free: its memory is leaked\n");
		IOBlockStorageDevice::free();
		return;
	}
	for (i = 0u; i < kDtvNVMeDmaMax; i++) {
		if (fDma[i].used && fDma[i].md != nullptr) {
			fDma[i].md->release();
			fDma[i].used = false;
		}
	}
	if (fBounceMd != nullptr) {
		fBounceMd->release();
	}
	if (fCore != nullptr) {
		IOFree(fCore, sizeof(*fCore));
	}
	if (fCoreLock != nullptr) {
		IOLockFree(fCoreLock);
	}
	if (fSleepLock != nullptr) {
		IOLockFree(fSleepLock);
	}
	if (fQueueLock != nullptr) {
		IOLockFree(fQueueLock);
	}
	if (fDmaLock != nullptr) {
		IOLockFree(fDmaLock);
	}
	if (fFlushLock != nullptr) {
		IOLockFree(fFlushLock);
	}
	IOBlockStorageDevice::free();
}

/* ---- The IOBlockStorageDevice slots ----------------------------------------------------------- */

uint64_t DtvNVMe::__kexthdr_pure_272_doEjectMedia(uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t, uint64_t)
{
	/* slot 272, doEjectMedia(): the disk is not ejectable. */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvNVMe::__kexthdr_pure_273_doFormatMedia(uint64_t, uint64_t, uint64_t, uint64_t,
						   uint64_t, uint64_t, uint64_t)
{
	/* slot 273, doFormatMedia(): no formatting. */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvNVMe::__kexthdr_pure_274_doGetFormatCapacities(uint64_t, uint64_t, uint64_t,
							   uint64_t, uint64_t, uint64_t,
							   uint64_t)
{
	/* slot 274, doGetFormatCapacities(): no format capacities. */
	return 0;
}

uint64_t DtvNVMe::__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				     uint64_t, uint64_t)
{
	/* slot 276, doSynchronizeCache(): a flush queued behind the pending transfers, and
	 * waited for, so a synchronize really flushes.  The wait is on the flush generation
	 * the feeder publishes, never on the transfer itself, which finishXfer frees. */
	DtvNVMeXfer *xfer;
	uint64_t deadline = 0;
	uint32_t mySeq;
	IOReturn status;

	IOLockLock(fFlushLock); /* one flush at a time: the generation is single */
	IOLockLock(fSleepLock);
	IOLockLock(fQueueLock);
	if (!fReady || fFailed || fWedged || fFeederStop) {
		IOLockUnlock(fQueueLock);
		IOLockUnlock(fSleepLock);
		IOLockUnlock(fFlushLock);
		return (uint64_t)kIOReturnNotReady;
	}
	IOLockUnlock(fQueueLock);
	IOLockUnlock(fSleepLock);

	/* Flush is one of the commands every controller has; without a volatile write cache it
	 * has nothing to do and says so at once. */
	xfer = (DtvNVMeXfer *)IOMalloc(sizeof(*xfer));
	if (xfer == nullptr) {
		IOLockUnlock(fFlushLock);
		return (uint64_t)kIOReturnNoMemory;
	}
	memset(xfer, 0, sizeof(*xfer));
	xfer->isFlush = true;

	IOLockLock(fSleepLock);
	IOLockLock(fQueueLock);
	if (fFeederStop || fWedged || !fReady) {
		IOLockUnlock(fQueueLock);
		IOLockUnlock(fSleepLock);
		IOLockUnlock(fFlushLock);
		IOFree(xfer, sizeof(*xfer));
		return (uint64_t)kIOReturnNotReady;
	}
	mySeq = ++fFlushSeq;
	xfer->flushSeq = mySeq;
	if (fQueueTail != nullptr) {
		fQueueTail->next = xfer;
	} else {
		fQueueHead = xfer;
	}
	fQueueTail = xfer;
	IOLockUnlock(fQueueLock);
	IOLockWakeup(fSleepLock, (void *)&fFeederEvent, false);
	IOLockUnlock(fSleepLock);

	clock_interval_to_deadline(kDtvNVMeSubWaitMs, kMillisecondScale, &deadline);
	IOLockLock(fSleepLock);
	while (fFlushDoneSeq != mySeq) {
		if (IOLockSleepDeadline(fSleepLock, (void *)&fFlushEvent, deadline,
					THREAD_UNINT) == THREAD_TIMED_OUT) {
			break;
		}
	}
	status = fFlushDoneSeq == mySeq ? fFlushStatus : kIOReturnIOError;
	IOLockUnlock(fSleepLock);
	IOLockUnlock(fFlushLock);
	return (uint64_t)status;
}

uint64_t DtvNVMe::__kexthdr_pure_277_getVendorString(uint64_t, uint64_t, uint64_t, uint64_t,
						     uint64_t, uint64_t, uint64_t)
{
	/* slot 277, getVendorString(): the interconnect. */
	return (uint64_t) "PCI-Express";
}

uint64_t DtvNVMe::__kexthdr_pure_278_getProductString(uint64_t, uint64_t, uint64_t, uint64_t,
						      uint64_t, uint64_t, uint64_t)
{
	/* slot 278, getProductString(): the controller's model number (MN). */
	return (uint64_t)fProduct;
}

uint64_t DtvNVMe::__kexthdr_pure_279_getRevisionString(uint64_t, uint64_t, uint64_t, uint64_t,
						       uint64_t, uint64_t, uint64_t)
{
	/* slot 279, getRevisionString(): the controller's firmware revision (FR). */
	return (uint64_t)fRevision;
}

uint64_t DtvNVMe::__kexthdr_pure_280_getAdditionalDeviceInfoString(uint64_t, uint64_t,
								   uint64_t, uint64_t,
								   uint64_t, uint64_t,
								   uint64_t)
{
	/* slot 280, getAdditionalDeviceInfoString(): none. */
	return 0;
}

uint64_t DtvNVMe::__kexthdr_pure_281_reportBlockSize(uint64_t a1, uint64_t, uint64_t,
						     uint64_t, uint64_t, uint64_t,
						     uint64_t)
{
	/* slot 281, reportBlockSize(unsigned long long*). */
	IOLockLock(fQueueLock);
	if (a1 != 0) {
		*(uint64_t *)a1 = fBlockSize;
	}
	IOLockUnlock(fQueueLock);
	return kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_pure_282_reportEjectability(uint64_t a1, uint64_t, uint64_t,
							uint64_t, uint64_t, uint64_t,
							uint64_t)
{
	/* slot 282, reportEjectability(bool*): not ejectable. */
	if (a1 != 0) {
		*(bool *)a1 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_pure_284_reportMaxValidBlock(uint64_t a1, uint64_t, uint64_t,
							 uint64_t, uint64_t, uint64_t,
							 uint64_t)
{
	/* slot 284, reportMaxValidBlock(unsigned long long*): the last block. */
	IOLockLock(fQueueLock);
	if (a1 != 0) {
		*(uint64_t *)a1 = fBlocks > 0u ? fBlocks - 1u : 0u;
	}
	IOLockUnlock(fQueueLock);
	return kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_pure_285_reportMediaState(uint64_t a1, uint64_t a2, uint64_t,
						      uint64_t, uint64_t, uint64_t,
						      uint64_t)
{
	/* slot 285, reportMediaState(bool*, bool*): present while the disk is up, and
	 * nothing changed. */
	IOLockLock(fQueueLock);
	bool present = fReady && !fFailed;

	IOLockUnlock(fQueueLock);
	if (a1 != 0) {
		*(bool *)a1 = present;
	}
	if (a2 != 0) {
		*(bool *)a2 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_pure_287_reportRemovability(uint64_t a1, uint64_t, uint64_t,
							uint64_t, uint64_t, uint64_t,
							uint64_t)
{
	/* slot 287, reportRemovability(bool*): not removable. */
	if (a1 != 0) {
		*(bool *)a1 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_pure_288_reportWriteProtection(uint64_t a1, uint64_t, uint64_t,
							   uint64_t, uint64_t, uint64_t,
							   uint64_t)
{
	/* slot 288, reportWriteProtection(bool*): not write-protected. */
	if (a1 != 0) {
		*(bool *)a1 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_pure_291_doAsyncReadWrite(uint64_t a1, uint64_t a2, uint64_t a3,
						      uint64_t a4, uint64_t a5, uint64_t,
						      uint64_t)
{
	/* slot 291, doAsyncReadWrite(IOMemoryDescriptor*, unsigned long long block,
	 * unsigned long long count, IOStorageAttributes*, IOStorageCompletion*): block and
	 * count are in blocks of the reported block size.  A read is a kIODirectionIn buffer
	 * (the device writes into it), a write a kIODirectionOut one.  The transfer is queued
	 * and runs on the feeder thread through the bounce buffer; kIOReturnSuccess here
	 * means the completion will be called. */
	IOMemoryDescriptor *buffer = (IOMemoryDescriptor *)a1;
	uint64_t block = a2;
	uint64_t count = a3;
	IOStorageCompletion *completion = (IOStorageCompletion *)a5;
	DtvNVMeXfer *xfer;
	IODirection direction;
	uint64_t bytes;
	IOReturn err;

	(void)a4; /* the attributes: none is read */
	if (buffer == nullptr || completion == nullptr || completion->action == nullptr ||
	    count == 0u) {
		return (uint64_t)kIOReturnBadArgument;
	}
	direction = buffer->getDirection();
	if (direction != kIODirectionIn && direction != kIODirectionOut) {
		return (uint64_t)kIOReturnBadArgument;
	}

	IOLockLock(fQueueLock);
	if (!fReady || fFailed || fWedged || fFeederStop) {
		IOLockUnlock(fQueueLock);
		return (uint64_t)kIOReturnNotReady;
	}
	/* Every length and offset checked, with no overflow: the range within the
	 * namespace, and the byte count within the buffer and within uint64. */
	if (block >= fBlocks || count > fBlocks - block ||
	    count > ~(uint64_t)0 / fBlockSize) {
		IOLockUnlock(fQueueLock);
		return (uint64_t)kIOReturnBadArgument;
	}
	bytes = count * fBlockSize;
	if (buffer->getLength() < bytes) {
		IOLockUnlock(fQueueLock);
		return (uint64_t)kIOReturnBadArgument;
	}
	IOLockUnlock(fQueueLock);

	err = buffer->prepare(direction);
	if (err != kIOReturnSuccess) {
		return (uint64_t)err;
	}
	xfer = (DtvNVMeXfer *)IOMalloc(sizeof(*xfer));
	if (xfer == nullptr) {
		buffer->complete(direction);
		return (uint64_t)kIOReturnNoMemory;
	}
	memset(xfer, 0, sizeof(*xfer));
	xfer->buf = buffer;
	buffer->retain();
	xfer->dir = direction;
	xfer->completion = *completion; /* copied: the caller's may go away */
	xfer->block = block;
	xfer->count = count;

	/* The append and its wakeup under fSleepLock, with the queue lock inside: atomic
	 * against the feeder's empty check and sleep, so the wake cannot be lost.  The state
	 * is checked again here because quiesce may have run since the first check. */
	IOLockLock(fSleepLock);
	IOLockLock(fQueueLock);
	if (fFeederStop || fWedged || !fReady || fFailed) {
		IOLockUnlock(fQueueLock);
		IOLockUnlock(fSleepLock);
		buffer->complete(direction);
		buffer->release();
		IOFree(xfer, sizeof(*xfer));
		return (uint64_t)kIOReturnNotReady;
	}
	if (fQueueTail != nullptr) {
		fQueueTail->next = xfer;
	} else {
		fQueueHead = xfer;
	}
	fQueueTail = xfer;
	IOLockUnlock(fQueueLock);
	IOLockWakeup(fSleepLock, (void *)&fFeederEvent, false);
	IOLockUnlock(fSleepLock);
	return (uint64_t)kIOReturnSuccess;
}

uint64_t DtvNVMe::__kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				     uint64_t, uint64_t)
{
	/* slot 296, doSynchronize(unsigned long long, unsigned long long, unsigned int): the
	 * same flush as doSynchronizeCache. */
	return __kexthdr_slot_276(0, 0, 0, 0, 0, 0, 0);
}
