/*
 * DtvHevc: the HEVC decoder of BCM2712, the Raspberry Pi 5's, the shell of the cores dtv_hevc.c
 * (the engine: start-up, IOMMU2, the interrupt) and dtv_hevc_session.c (the sessions: the address
 * plan, the check of a job, the queue).  A port of Pectin's drivers/video/ (MIT, commit 83945a2);
 * kexts/README.md says how a driver is made here.
 *
 * Off by default: without the boot argument dtvhevc= this start() logs nothing and returns false.
 * With it, start() prepares the locks and says one line; the hardware is first touched by the
 * first OPEN, as in Pectin -- the clock asked, the decoder's state read, IOMMU2 programmed --,
 * one line says when the decoder started (its version, the clock's rate) and one when it died
 * (the reason: from then on nothing touches a register until the reboot).
 *
 * A program reaches it through DtvHevcUserClient, which DtvMetalAccelerator makes for the
 * connection type DTV_HEVC_CONNECT_TYPE (dtv_hevc_uapi.h): that accelerator is where Apple's
 * Sandbox lets a program open a client (ADR 0023).  Buffers are IOBufferMemoryDescriptors the
 * service makes for the connection (BUFFER): whole host pages, zeroed, cleaned to memory, mapped
 * into the program as copyback cache by clientMemoryForType, the handle being the memory type.
 * The decoder does not snoop the CPU's caches, so the kernel's view of every buffer is kept in
 * step by cache lines (dc civac before the decoder reads, dc ivac after it wrote: the ops
 * publish and acquire), never by mapping a buffer uncacheable: a program's mapping of a frame
 * may exist before the frame is given to a session, and is not read only.
 *
 * The decoder's interrupt is GIC SPI 98, level-triggered, taken with dtv_platform_spi_irq: the
 * kernel masks the line before the handler runs, and the handler gives it back itself, at its
 * end, once the block's latches are acknowledged and the block reads 0 (dtv_hevc_interrupt).
 * Nothing can be lost that way: the block keeps its latch until the handler acknowledges it and
 * the line is level-triggered, so a line asserted while it is masked -- which happens only
 * inside this handler -- is delivered as soon as it is unmasked; and nothing can storm: the
 * handler leaves with the block's register at 0, so an idle block raises nothing, and an
 * interrupt that was not the awaited one is final -- the line then stays masked for good and the
 * engine dies at its next step.  Unmasking at the arm instead would need a second path, from a
 * thread, under the interrupt lock, and would give the line back after a foreign interrupt with
 * its latch still pending.
 *
 * One worker thread runs the jobs of all sessions, one at a time.  Two IOLocks: the service's
 * (the queue, the sessions, the buffers) and the setup lock (one OPEN or CLOSE at a time, taken
 * before the other).  The interrupt state has an interrupt-safe simple lock, taken with the
 * interrupts off.  Every wait is bounded: a phase by its 500 ms, a close by the job it waits for,
 * a WAIT by its own timeout.
 *
 * Apple's IOService and IOUserClient are the only parents: these classes have no Apple parent to
 * declare.  The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "DtvHevc.h"
#include "DtvPlatform.h"
#include "dtv_hevc.h"
#include "dtv_hevc_session.h"
#include "dtv_hevc_uapi.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeysPrivate.h> /* the family's locking keys */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <sys/errno.h>

/* clang-format off */
/* The decoder's interrupt: GIC SPI 98, the device tree's hevc node (bcm2712-rpi-5-b.dts). */
static const uint32_t kDtvHevcSpi = 98u;

/* The three windows (dtv_hevc.h), as Pectin's hevc_bus.cpp and hevc_irq_bus.cpp map them. */
static const uint64_t kDtvHevcIommuPhys = 0x1000004000ull; /* 16 KiB: IOMMU2, IOMMU4, IOMMU5, IOMMUC */
static const uint64_t kDtvHevcDecoderPhys = 0x1000800000ull; /* the decoder: 64 KiB */
static const uint64_t kDtvHevcIrqPhys = 0x1000840000ull; /* the interrupt block */
static const uint32_t kDtvHevcWindowLength[3] = {16384u, 0x10000u, 0x1000u};

/*
 * The limits of a connection's buffers.  A buffer is whole host pages.  64 MiB each: more than
 * any frame of the largest picture (18 MiB at 4096 x 2176 and 10 bits) and four times the
 * largest bitstream a job may use (16 MiB, DTV_HEVC_MAX_STREAM).  384 MiB for every connection
 * together: what four sessions of four full bitstreams and twenty frames of a 1080p picture
 * take, and then some -- this memory is wired for good, or until a close.
 */
static const uint64_t kDtvHevcMaxBufferBytes = 64ull << 20;
static const uint64_t kDtvHevcAllBufferBytes = 384ull << 20;

/* WAIT sleeps at most this long, whatever was asked (Pectin's max_wait_us). */
static const uint64_t kDtvHevcMaxWaitUs = 10000000u;

/* How long quiesce() waits for the job that runs: two phases of 500 ms, and then some. */
static const uint32_t kDtvHevcQuiesceMs = 3000u;

/* The bits of fSaid: what was logged once, a reason of a refused start each, then the two of
 * the shell. */
static const uint32_t kDtvHevcSaidWindows = 1u << 6u;
static const uint32_t kDtvHevcSaidPages = 1u << 7u;
/* clang-format on */

class DtvHevc;
class DtvHevcUserClient;

/* ---- A buffer ------------------------------------------------------------------------------- */

/*
 * One buffer, the kernel's own or a connection's.  `k` is what the cores see, and it is first:
 * the cores name a buffer by the address of that view.  The fields below are changed under the
 * service's lock only, and only by the connection that made the buffer and by the session that
 * holds it, so FREE, OPEN, a close and a client that dies agree whatever their order.
 */
class DtvHevcBuffer
{
      public:
	struct dtv_hevc_buffer k = {}; /* first: the cores' view */
	IOBufferMemoryDescriptor *fMd = nullptr;
	DtvHevcUserClient *fClient =
	    nullptr;		 /* the connection that made it; NULL: a session's own */
	uint32_t fHandle = 0;	 /* 0: not in a connection's table */
	uint32_t fHolds = 0;	 /* sessions that hold it */
	bool fFreed = false;	 /* the connection gave it up: back when the last holder is gone */
	bool fAbandoned = false; /* the decoder may still reach it: never given back */
};

static_assert(offsetof(DtvHevcBuffer, k) == 0, "the cores name a buffer by its view");

/* ---- The user client ------------------------------------------------------------------------ */

class DtvHevcUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(DtvHevcUserClient);

	DtvHevc *fOwner = nullptr; /* retained: the service, which outlives every client */

      public:
	/* What DtvHevc reads and writes of the connection, under its lock. */
	struct {
		uint32_t handle; /* 0: free */
		DtvHevcBuffer *buffer;
	} fSlots[MH_MAX_BUFFERS] = {};
	uint32_t fNextHandle = 1u; /* never reused in a connection */
	uint64_t fBufferBytes = 0u;
	bool fReleased = false; /* clientClose or clientDied ran: no call is served any more */

	DtvHevcBuffer *listed(uint32_t handle); /* the buffer of a handle, or NULL */

	void setOwner(DtvHevc *owner);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientDied(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
				     IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
				IOExternalMethodDispatch *dispatch, OSObject *target,
				void *reference) APPLE_KEXT_OVERRIDE;

      private:
	void releaseAll(); /* once: the sessions, then the buffers */
};

/* ---- The service ---------------------------------------------------------------------------- */

class DtvHevc : public IOService
{
	OSDeclareDefaultStructors(DtvHevc);

	/* The ops the cores see. */
	static const struct dtv_hevc_ops kOps;
	static const struct dtv_hevc_session_ops kSessionOps;

	IOLock *fLock = nullptr;	  /* the service's: the queue, the sessions, the buffers */
	IOLock *fSetup = nullptr;	  /* one OPEN or CLOSE at a time, taken before fLock */
	IOSimpleLock *fIrqLock = nullptr; /* the interrupt state's, interrupts off around it */
	volatile void *fWindows[3] = {};  /* mapped at the first OPEN */
	struct dtv_hevc_engine fEngine = {};
	struct dtv_hevc_service fService = {};
	struct dtv_hevc_session_ops fSessionOps =
	    {};			       /* kSessionOps, with this service as its ctx */
	uint64_t fAllBufferBytes = 0u; /* every connection's buffers together */
	uint32_t fSaid = 0u;	       /* what was logged once, a bit each */
	uint32_t fWork = 0u;	       /* the worker's event */
	uint32_t fChanged = 0u;	       /* anything a WAIT or a close waits for */
	volatile bool fStopping = false;
	volatile bool fWorkerRunning = false;
	bool fWorkerStarted = false;
	bool fTablesMade = false; /* the engine's two pages: made at the first OPEN */

	static DtvHevc *gDtvHevc;

	static void workerEntry(void *argument, wait_result_t waitResult);
	static void interrupt(void *context, uint32_t spi);

	/* The engine's ops. */
	static uint32_t opRd32(void *ctx, uint32_t window, uint32_t off);
	static void opWr32(void *ctx, uint32_t window, uint32_t off, uint32_t val);
	static uint64_t opUsec(void *ctx);
	static void opBarrier(void *ctx);
	static void opPublish(void *ctx, void *ptr, size_t bytes);
	static void opAcquire(void *ctx, void *ptr, size_t bytes);
	static int opFw(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	static int opBindIrq(void *ctx);
	static bool opLock(void *ctx);
	static void opUnlock(void *ctx, bool on);
	static void opSleepUntilIrq(void *ctx, bool *pending, uint64_t limitUsec);
	static void opWake(void *ctx, bool *pending);
	static void opLog(void *ctx, const char *fmt, ...);

	/* The sessions' ops. */
	static uint64_t opSegment(void *ctx, struct dtv_hevc_buffer *buffer, uint64_t offset,
				  uint32_t *bytes);
	static void opUnpin(void *ctx, struct dtv_hevc_buffer *buffer, bool abandon);
	static void opRelease(void *ctx, struct dtv_hevc_buffer *buffer);
	static void opFreeSession(void *ctx, struct dtv_hevc_session *s);

	struct dtv_hevc_buffer *makeBuffer(uint64_t bytes, DtvHevcUserClient *client);
	void destroyBuffer(struct dtv_hevc_buffer *buffer);

	bool makeTables();
	IOReturn sayOnce(uint32_t bit, const char *what);
	void worker();
	void closeSession(struct dtv_hevc_session *s);
	void closeOwner(DtvHevcUserClient *client);
	void publish();
	void quiesce();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;

	/* What DtvHevcUserClient asks, each from its external method. */
	IOReturn open(DtvHevcUserClient *client, const struct mh_open *in, uint64_t &id);
	IOReturn buffer(DtvHevcUserClient *client, uint64_t bytes, uint64_t &handle);
	IOReturn freeBuffer(DtvHevcUserClient *client, uint64_t handle);
	IOReturn sync(DtvHevcUserClient *client, uint64_t handle, uint64_t bytes);
	IOReturn submit(DtvHevcUserClient *client, IOExternalMethodArguments *args,
			uint64_t &serial);
	IOReturn wait(DtvHevcUserClient *client, uint64_t id, uint64_t serial, uint64_t timeoutUs,
		      uint64_t &state, uint64_t &us);
	IOReturn close(DtvHevcUserClient *client, uint64_t id);
	void releaseBuffers(DtvHevcUserClient *client); /* of a client that closed or died */

	static DtvHevc *service()
	{
		return gDtvHevc;
	}

      private:
	friend class DtvHevcUserClient;
};

DtvHevc *DtvHevc::gDtvHevc = nullptr;

OSDefineMetaClassAndStructors(DtvHevc, IOService);
OSDefineMetaClassAndStructors(DtvHevcUserClient, IOUserClient);

/* The cores' codes as IOKit's. */
static IOReturn dtvHevcResult(int rc)
{
	switch (rc) {
	case DTV_HEVC_OK:
		return kIOReturnSuccess;
	case DTV_HEVC_EARG:
		return kIOReturnBadArgument;
	case DTV_HEVC_EOFFLINE:
		return kIOReturnOffline;
	case DTV_HEVC_ENORES:
		return kIOReturnNoResources;
	case DTV_HEVC_ENOTREADY:
		return kIOReturnNotReady;
	case DTV_HEVC_ENOMEM:
		return kIOReturnNoMemory;
	case DTV_HEVC_EPERM:
		return kIOReturnNotPermitted;
	case DTV_HEVC_ENOTOPEN:
		return kIOReturnNotOpen;
	case DTV_HEVC_EBUSY:
		return kIOReturnBusy;
	case DTV_HEVC_EABORTED:
		return kIOReturnAborted;
	case DTV_HEVC_ENOTFOUND:
		return kIOReturnNotFound;
	default:
		return kIOReturnUnsupported;
	}
}

static uint64_t dtvHevcUp(uint64_t v, uint64_t n)
{
	return (v + n - 1u) / n * n;
}

/* The shell's object of a buffer, from the view the cores name it by (it is first). */
static DtvHevcBuffer *dtvHevcBuffer(struct dtv_hevc_buffer *view)
{
	return reinterpret_cast<DtvHevcBuffer *>(view);
}

/* --- The engine's ops ------------------------------------------------------------------------ */

uint32_t DtvHevc::opRd32(void *ctx, uint32_t window, uint32_t off)
{
	DtvHevc *self = static_cast<DtvHevc *>(ctx);

	if (window >= 3u || off >= kDtvHevcWindowLength[window] ||
	    self->fWindows[window] == nullptr) {
		return 0xffffffffu; /* cannot happen: the core names known offsets only */
	}
	return static_cast<volatile uint32_t *>(self->fWindows[window])[off / 4u];
}

void DtvHevc::opWr32(void *ctx, uint32_t window, uint32_t off, uint32_t val)
{
	DtvHevc *self = static_cast<DtvHevc *>(ctx);

	if (window >= 3u || off >= kDtvHevcWindowLength[window] ||
	    self->fWindows[window] == nullptr) {
		return;
	}
	static_cast<volatile uint32_t *>(self->fWindows[window])[off / 4u] = val;
}

uint64_t DtvHevc::opUsec(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ull;
}

void DtvHevc::opBarrier(void *ctx)
{
	(void)ctx;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Clean and invalidate the CPU's lines of a range to memory: what the CPU wrote, the decoder
 * reads (Pectin's hevc_bus.cpp publish, over its cpu_cache_clean_inv), by 64-byte lines between
 * two barriers. */
void DtvHevc::opPublish(void *ctx, void *ptr, size_t bytes)
{
	uintptr_t at = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63u);
	const uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + bytes;

	(void)ctx;
	__asm__ volatile("dsb sy" ::: "memory");
	for (; at < end; at += 64u) {
		__asm__ volatile("dc civac, %0" : : "r"(at) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Drop the CPU's lines of a range the decoder wrote.  All ranges cover exclusive whole host
 * pages, cleaned before the device used them: never clean stale CPU data over bytes just
 * produced by the decoder. */
void DtvHevc::opAcquire(void *ctx, void *ptr, size_t bytes)
{
	const uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + bytes;
	uintptr_t at = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63u);

	(void)ctx;
	__asm__ volatile("dsb sy" ::: "memory");
	for (; at < end; at += 64u) {
		__asm__ volatile("dc ivac, %0" : : "r"(at) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

int DtvHevc::opFw(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	(void)ctx;
	return dtv_platform_fw_property(tag, value, bytes);
}

/* Once, at the end of the engine's mask test of the interrupt block: the handler is registered
 * and the GIC line enabled, and both stay until the reboot.  0, or an errno. */
int DtvHevc::opBindIrq(void *ctx)
{
	const int rc = dtv_platform_spi_irq(kDtvHevcSpi, true, interrupt, ctx);

	if (rc == 0) {
		/* The handler and the engine it reads stay registered until the reboot: the service
		 * is kept for good, so that the handler never finds it freed (Pectin's handler and
		 * its state are static). */
		static_cast<DtvHevc *>(ctx)->retain();
	}
	return rc;
}

bool DtvHevc::opLock(void *ctx)
{
	DtvHevc *self = static_cast<DtvHevc *>(ctx);
	/* Interrupts off: a simple lock of this kernel does not disable them, and the handler
	 * takes this lock too. */
	const bool on = ml_set_interrupts_enabled(false);

	IOSimpleLockLock(self->fIrqLock);
	return on;
}

void DtvHevc::opUnlock(void *ctx, bool on)
{
	DtvHevc *self = static_cast<DtvHevc *>(ctx);

	IOSimpleLockUnlock(self->fIrqLock);
	(void)ml_set_interrupts_enabled(on);
}

/* Sleeps until the handler ran (wake on *pending) or the engine's clock reaches limitUsec.  The
 * wait is declared under the interrupt lock, so a handler that runs between the two is seen by
 * the thread_block that follows: it returns at once. */
void DtvHevc::opSleepUntilIrq(void *ctx, bool *pending, uint64_t limitUsec)
{
	uint64_t nowNs = 0, delta = 0, now = 0, deadline = 0;
	bool block = false;
	bool on;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
	if (nowNs >= limitUsec * 1000ull) {
		return; /* the limit is past: let the engine see that nothing came */
	}
	nanoseconds_to_absolutetime(limitUsec * 1000ull - nowNs, &delta);
	clock_get_uptime(&now);
	deadline = now + delta;
	on = opLock(ctx);
	if (!*pending) {
		block = assert_wait_deadline(reinterpret_cast<event_t>(pending), THREAD_UNINT,
					     deadline) == THREAD_WAITING;
	}
	opUnlock(ctx, on);
	if (block) {
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

void DtvHevc::opWake(void *ctx, bool *pending)
{
	(void)ctx;
	/* Hard-interrupt context: nothing but the wake. */
	(void)thread_wakeup_prim(reinterpret_cast<event_t>(pending), true, THREAD_AWAKENED);
}

void DtvHevc::opLog(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	(void)vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s", line);
}

const struct dtv_hevc_ops DtvHevc::kOps = {
    opRd32,    opWr32, opUsec,	 opBarrier,	  opPublish, opAcquire, opFw,
    opBindIrq, opLock, opUnlock, opSleepUntilIrq, opWake,    opLog,
};

/* --- The sessions' ops ----------------------------------------------------------------------- */

uint64_t DtvHevc::opSegment(void *ctx, struct dtv_hevc_buffer *buffer, uint64_t offset,
			    uint32_t *bytes)
{
	DtvHevcBuffer *own = dtvHevcBuffer(buffer);
	IOByteCount n = 0;
	addr64_t pa;

	(void)ctx;
	if (own->fMd == nullptr) {
		*bytes = 0u;
		return 0ull;
	}
	pa = own->fMd->getPhysicalSegment((IOByteCount)offset, &n, kIOMemoryMapperNone);
	*bytes = n > 0xffffffffull ? 0xffffffffu : (uint32_t)n;
	return pa;
}

/* A session lets go of a connection's buffer.  With abandon the decoder may still reach it: it
 * is never given back.  Called from a close, which holds the setup lock, never the service's. */
void DtvHevc::opUnpin(void *ctx, struct dtv_hevc_buffer *buffer, bool abandon)
{
	DtvHevc *self = static_cast<DtvHevc *>(ctx);
	DtvHevcBuffer *own = dtvHevcBuffer(buffer);
	DtvHevcBuffer *victim = nullptr;

	IOLockLock(self->fLock);
	if (own->fHolds != 0u) {
		--own->fHolds;
	}
	if (abandon) {
		own->fAbandoned = true;
	}
	if (own->fHolds == 0u && own->fFreed && !own->fAbandoned) {
		victim = own;
	}
	IOLockUnlock(self->fLock);
	if (victim != nullptr) {
		self->destroyBuffer(&victim->k);
	}
}

void DtvHevc::opRelease(void *ctx, struct dtv_hevc_buffer *buffer)
{
	static_cast<DtvHevc *>(ctx)->destroyBuffer(buffer);
}

void DtvHevc::opFreeSession(void *ctx, struct dtv_hevc_session *s)
{
	(void)ctx;
	IOFree(s, sizeof(*s));
}

const struct dtv_hevc_session_ops DtvHevc::kSessionOps = {
    nullptr, DtvHevc::opSegment, DtvHevc::opUnpin, DtvHevc::opRelease, DtvHevc::opFreeSession,
};

/* --- The buffers ----------------------------------------------------------------------------- */

/*
 * One buffer of whole host pages: zeroed, and cleaned to memory so the decoder reads zeros.  A
 * connection's counts against the two limits.  NULL when it cannot be made, or when a
 * connection asks for more than it may.
 */
struct dtv_hevc_buffer *DtvHevc::makeBuffer(uint64_t bytes, DtvHevcUserClient *client)
{
	const uint64_t page = DTV_HEVC_HOST_PAGE;
	IOBufferMemoryDescriptor *md = nullptr;
	DtvHevcBuffer *buffer = nullptr;
	bool counted = false;
	bool prepared = false;

	bytes = dtvHevcUp(bytes, page);
	if (bytes == 0u || bytes > kDtvHevcMaxBufferBytes) {
		return nullptr;
	}
	if (client != nullptr) {
		IOLockLock(fLock);
		if (fAllBufferBytes + bytes <= kDtvHevcAllBufferBytes) {
			fAllBufferBytes += bytes;
			client->fBufferBytes += bytes;
			counted = true;
		}
		IOLockUnlock(fLock);
		if (!counted) {
			return nullptr;
		}
	}
	md = IOBufferMemoryDescriptor::withOptions(kIOMemoryKernelUserShared | kIODirectionInOut,
						   bytes, page);
	prepared = md != nullptr && md->prepare(kIODirectionInOut) == kIOReturnSuccess;
	if (!prepared) {
		goto out;
	}
	buffer = static_cast<DtvHevcBuffer *>(IOMalloc(sizeof(*buffer)));
	if (buffer == nullptr) {
		goto out;
	}
	bzero(buffer, sizeof(*buffer));
	buffer->fMd = md;
	buffer->fClient = client;
	buffer->k.cpu = static_cast<uint8_t *>(md->getBytesNoCopy());
	buffer->k.bytes = md->getLength();
	if (buffer->k.cpu == nullptr || buffer->k.bytes < bytes) {
		destroyBuffer(&buffer->k); /* which gives the descriptor back */
		buffer = nullptr;
		md = nullptr;
		goto out;
	}
	bzero(buffer->k.cpu, buffer->k.bytes);
	opPublish(this, buffer->k.cpu, static_cast<size_t>(buffer->k.bytes));
	return &buffer->k;

out:
	if (md != nullptr) {
		if (prepared) {
			md->complete(kIODirectionInOut);
		}
		md->release();
	}
	if (counted) {
		IOLockLock(fLock);
		fAllBufferBytes -= bytes;
		client->fBufferBytes -= bytes;
		IOLockUnlock(fLock);
	}
	return nullptr;
}

void DtvHevc::destroyBuffer(struct dtv_hevc_buffer *view)
{
	DtvHevcBuffer *buffer = dtvHevcBuffer(view);

	if (buffer->fMd != nullptr) {
		buffer->fMd->complete(kIODirectionInOut);
		buffer->fMd->release();
		buffer->fMd = nullptr;
	}
	IOFree(buffer, sizeof(*buffer));
}

/*
 * The engine's two pages, made once: the root table and the fault page, each one whole host page
 * whose page number the engine is given.  The engine is initialised again with them.  The
 * caller holds the setup lock.  False when they cannot be made.
 */
bool DtvHevc::makeTables()
{
	static const uint64_t phys[3] = {kDtvHevcIommuPhys, kDtvHevcDecoderPhys, kDtvHevcIrqPhys};
	struct dtv_hevc_buffer *root = nullptr, *fault = nullptr;
	uint32_t bytes = 0u;
	uint64_t pa = 0u;
	uint32_t rootPage = 0u, faultPage = 0u;

	for (uint32_t i = 0u; i < 3u; ++i) {
		if (fWindows[i] == nullptr) {
			fWindows[i] =
			    dtv_platform_map(phys[i], kDtvHevcWindowLength[i]); /* for good */
		}
	}
	if (fTablesMade) {
		return fEngine.root != nullptr;
	}
	root = makeBuffer(DTV_HEVC_HOST_PAGE, nullptr);
	fault = makeBuffer(DTV_HEVC_HOST_PAGE, nullptr);
	if (root != nullptr && fault != nullptr) {
		pa = opSegment(this, root, 0u, &bytes);
		if (pa != 0ull && bytes >= DTV_HEVC_HOST_PAGE) {
			rootPage = static_cast<uint32_t>(pa / DTV_HEVC_LEAF);
		}
		pa = opSegment(this, fault, 0u, &bytes);
		if (pa != 0ull && bytes >= DTV_HEVC_HOST_PAGE) {
			faultPage = static_cast<uint32_t>(pa / DTV_HEVC_LEAF);
		}
	}
	fTablesMade = true; /* tried once: the two pages stay for good, or are never made */
	if (root == nullptr || fault == nullptr || rootPage == 0u || faultPage == 0u) {
		if (root != nullptr) {
			destroyBuffer(root);
		}
		if (fault != nullptr) {
			destroyBuffer(fault);
		}
		return false;
	}
	dtv_hevc_init(&fEngine, &kOps, this, reinterpret_cast<uint32_t *>(root->cpu), rootPage,
		      reinterpret_cast<uint32_t *>(fault->cpu), faultPage);
	return true;
}

/* A line said once per boot (the bit of fSaid): nothing is logged again and again by every
 * OPEN of a board whose clock, say, does not answer.  The answer is NotReady. */
IOReturn DtvHevc::sayOnce(uint32_t bit, const char *what)
{
	IOLockLock(fLock);
	const bool said = (fSaid & bit) != 0u;
	fSaid |= bit;
	IOLockUnlock(fLock);
	if (!said) {
		IOLog("dtv hevc: the decoder was not started: %s (nothing was touched)\n", what);
	}
	return kIOReturnNotReady;
}

/* --- The worker ------------------------------------------------------------------------------ */

void DtvHevc::workerEntry(void *argument, wait_result_t waitResult)
{
	(void)waitResult;
	static_cast<DtvHevc *>(argument)->worker();
}

/* One job at a time, in the order they were accepted.  The service's lock is held for each
 * step of the core and dropped around the engine and the cache, which may sleep.  The thread
 * leaves when the service stops and the job in hand is done. */
void DtvHevc::worker()
{
	struct dtv_hevc_entry job = {};
	struct dtv_hevc_took took = {};
	enum dtv_hevc_ran ran;
	bool inHand = false;

	/* The thread keeps the service while it runs: its locks and its engine are its own
	 * until it has left, whatever stop() and free() do meanwhile. */
	retain();
	IOLockLock(fLock);
	fWorkerRunning = true;
	for (;;) {
		if (!inHand) {
			while (!fStopping && !dtv_hevc_worker_take(&fService, &job)) {
				IOLockSleep(fLock, &fWork, THREAD_UNINT);
			}
			inHand = fService.running;
			if (!inHand) {
				break; /* stopping, and nothing was taken */
			}
		}
		IOLockUnlock(fLock);
		dtv_hevc_worker_prepare(&fService, &job);
		ran = dtv_hevc_engine_run(&fEngine, &job.s->space, job.s->stream[job.slot].one,
					  job.s->stream[job.slot].two,
					  job.s->stream[job.slot].commands, &took);
		dtv_hevc_worker_complete(&fService, &job, ran);
		IOLockLock(fLock);
		dtv_hevc_worker_give(&fService, &job, ran, &took);
		inHand = false;
		IOLockUnlock(fLock);
		IOLockWakeup(fLock, &fChanged, false);
		if (ran == DTV_HEVC_RAN_DEAD) {
			publish();
		}
		IOLockLock(fLock);
	}
	fWorkerRunning = false;
	IOLockUnlock(fLock);
	IOLockWakeup(fLock, &fChanged, false); /* stop() waits for this */
	release(); /* the last touch of the service: it may be freed here */
}

/* Hard-interrupt context: the kernel masked the GIC line before this.  The core acknowledges
 * the block's latches; only when it answers that the interrupt was the awaited one and the
 * block reads 0 is the line given back. */
void DtvHevc::interrupt(void *context, uint32_t spi)
{
	DtvHevc *self = static_cast<DtvHevc *>(context);

	(void)spi;
	if (dtv_hevc_interrupt(&self->fEngine)) {
		dtv_platform_spi_unmask(kDtvHevcSpi);
	}
}

/* --- OPEN ------------------------------------------------------------------------------------ */

/*
 * One session, as Pectin's open_session: the buffers pinned (a second use of a handle is
 * refused), the kernel's memory made, the address plan written, the tables filled and published,
 * the worker started, and then -- the first time only -- the engine started, before the session
 * is in the table.  The caller holds the setup lock.
 */
IOReturn DtvHevc::open(DtvHevcUserClient *client, const struct mh_open *in, uint64_t &id)
{
	static const char *const refusals[] = {
	    "",
	    "not the board this was proven on",
	    "too hot, throttled now, or the temperature was not read",
	    "a page of the engine's tables is not a whole host page below 16 GiB",
	    "the decoder's clock did not answer on, at its maximum",
	};
	struct hfe_sizes z = {};
	struct dtv_hevc_session *s = nullptr;
	enum dtv_hevc_refusal refusal = DTV_HEVC_REFUSAL_NONE;
	IOReturn result;
	uint32_t slot;
	uint64_t end = 0u;

	id = 0u;
	if (dtv_hevc_open_check(in, &z) != DTV_HEVC_OK) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fSetup);
	IOLockLock(fLock);
	slot = dtv_hevc_open_slot(&fService);
	const bool stopping = fStopping;
	IOLockUnlock(fLock);
	if (stopping) {
		result = kIOReturnNotReady;
	} else if (!dtv_hevc_usable(&fEngine)) {
		result = kIOReturnOffline;
	} else if (slot == DTV_HEVC_MAX_SESSIONS) {
		result = kIOReturnNoResources;
	} else {
		result = kIOReturnSuccess;
	}

	if (result == kIOReturnSuccess) {
		s = static_cast<struct dtv_hevc_session *>(IOMalloc(sizeof(*s)));
		if (s == nullptr) {
			result = kIOReturnNoMemory;
		} else {
			bzero(s, sizeof(*s));
			s->owner = client;
			s->width = in->width;
			s->height = in->height;
			s->depth = in->depth;
			s->frames = in->frames;
			s->streams = in->bitstreams;
		}
	}
	if (result == kIOReturnSuccess) {
		/* Each buffer must be the client's, free of any session, and large enough: the
		 * same one twice in an OPEN is refused here. */
		const auto pin = [&](uint64_t handle, uint64_t need, struct dtv_hevc_buffer **to) {
			DtvHevcBuffer *found = nullptr;

			IOLockLock(fLock);
			DtvHevcBuffer *b = client->listed(static_cast<uint32_t>(handle));
			if (b != nullptr && b->fHolds == 0u && !b->fAbandoned &&
			    b->k.bytes >= need) {
				b->fHolds = 1u;
				found = b;
			}
			IOLockUnlock(fLock);
			*to = found != nullptr ? &found->k : nullptr;
			return found != nullptr;
		};
		for (uint32_t i = 0u; i < in->frames && result == kIOReturnSuccess; ++i) {
			if (!pin(in->frame_bo[i], z.output, &s->frame[i].buffer)) {
				result = kIOReturnNotPermitted;
			}
		}
		for (uint32_t i = 0u; i < in->bitstreams && result == kIOReturnSuccess; ++i) {
			if (!pin(in->bitstream_bo[i], DTV_HEVC_LEAF, &s->stream[i].buffer)) {
				result = kIOReturnNotPermitted;
			} else {
				s->stream[i].bytes =
				    s->stream[i].buffer->bytes < DTV_HEVC_MAX_STREAM
					? static_cast<uint32_t>(s->stream[i].buffer->bytes)
					: DTV_HEVC_MAX_STREAM;
			}
		}
	}
	if (result == kIOReturnSuccess) {
		/* The copy of the commands (four slots and the 16 KiB of zeros that follow every
		 * bitstream and every command list), the scratch, the motion vectors. */
		s->commands = makeBuffer((uint64_t)DTV_HEVC_FIFO_BYTES * MH_MAX_BITSTREAMS +
					     DTV_HEVC_HOST_PAGE,
					 nullptr);
		s->prediction = makeBuffer(z.prediction, nullptr);
		s->coefficients = makeBuffer(z.coefficients, nullptr);
		s->motion = makeBuffer(
		    (uint64_t)in->frames * dtvHevcUp(z.motion, DTV_HEVC_HOST_PAGE), nullptr);
		if (s->commands == nullptr || s->prediction == nullptr ||
		    s->coefficients == nullptr || s->motion == nullptr) {
			result = kIOReturnNoMemory;
		}
	}
	if (result == kIOReturnSuccess && !dtv_hevc_session_layout(&fService, s, &z, &end)) {
		result = kIOReturnNoResources; /* the buffers cannot be placed, or leave no room */
	}
	if (result == kIOReturnSuccess) {
		/* The first layout measured: a second level table for each 4 MiB. */
		s->tables = makeBuffer((uint64_t)dtv_hevc_session_table_count(end) * DTV_HEVC_LEAF,
				       nullptr);
		if (s->tables == nullptr || !dtv_hevc_session_tables(&fService, s, end) ||
		    !dtv_hevc_session_layout(&fService, s, &z, &end)) {
			result = kIOReturnNoMemory;
		}
	}
	if (result == kIOReturnSuccess) {
		dtv_hevc_session_publish(&fService, s);
	}
	if (result == kIOReturnSuccess && !fWorkerStarted) {
		/* The worker is idle here only if no other session runs: the first start below
		 * happens before any session exists, the later ones touch no hardware. */
		thread_t thread = THREAD_NULL;

		if (kernel_thread_start(workerEntry, this, &thread) != KERN_SUCCESS) {
			result = kIOReturnNoResources;
		} else {
			fWorkerStarted = true;
			thread_set_thread_name(thread, "dtv_hevc");
			thread_deallocate(thread);
		}
	}
	if (result == kIOReturnSuccess) {
		static const char *const windows = "the decoder's registers could not be mapped";
		static const char *const pages = "the engine's two pages could not be made";

		if (fWindows[0] == nullptr || fWindows[1] == nullptr || fWindows[2] == nullptr) {
			(void)makeTables(); /* maps them, and makes the pages */
			if (fWindows[0] == nullptr || fWindows[1] == nullptr ||
			    fWindows[2] == nullptr) {
				result = sayOnce(kDtvHevcSaidWindows, windows);
			}
		}
		if (result == kIOReturnSuccess && fEngine.root == nullptr && !makeTables()) {
			result = sayOnce(kDtvHevcSaidPages, pages);
		}
	}
	if (result == kIOReturnSuccess) {
		const enum dtv_hevc_start started = dtv_hevc_start(&fEngine, &refusal);

		if (started == DTV_HEVC_STARTED) {
			IOLockLock(fLock);
			result = dtvHevcResult(dtv_hevc_open_commit(&fService, s, slot, &id));
			IOLockUnlock(fLock);
		} else if (started == DTV_HEVC_START_REFUSED) {
			result = refusal < sizeof(refusals) / sizeof(refusals[0])
				     ? sayOnce(1u << refusal, refusals[refusal])
				     : kIOReturnNotReady;
		} else {
			result = kIOReturnOffline;
		}
	}
	if (s != nullptr && result != kIOReturnSuccess) {
		/* Nothing of it was given to the decoder, or the decoder cannot reach it: the
		 * buffers are unpinned and the memory given back. */
		dtv_hevc_session_abandon(&fService, s);
	}
	IOLockUnlock(fSetup);
	return result;
}

/* --- CLOSE ----------------------------------------------------------------------------------- */

/*
 * The caller holds the setup lock.  The session is out of the table and idle afterwards: its
 * queued jobs failed, the job that ran is done, and the decoder was told it may no longer use
 * the session's tables -- or the decoder is dead, and the memory stays until the reboot.
 */
void DtvHevc::closeSession(struct dtv_hevc_session *s)
{
	IOLockLock(fLock);
	dtv_hevc_close_begin(&fService, s);
	IOLockWakeup(fLock, &fChanged, false);
	while (!dtv_hevc_close_quiet(&fService, s)) {
		(void)IOLockSleep(fLock, &fChanged, THREAD_UNINT);
	}
	dtv_hevc_close_detach(&fService, s);
	IOLockUnlock(fLock);

	dtv_hevc_close_finish(&fService,
			      s); /* flushes the tables out; gives the memory back, or keeps it */

	IOLockLock(fLock);
	dtv_hevc_close_done(&fService);
	IOLockUnlock(fLock);
	IOLockWakeup(fLock, &fWork, true);
	publish();
}

void DtvHevc::closeOwner(DtvHevcUserClient *client)
{
	IOLockLock(fSetup);
	for (;;) {
		struct dtv_hevc_session *s = nullptr;

		IOLockLock(fLock);
		s = dtv_hevc_find_owner(&fService, client);
		IOLockUnlock(fLock);
		if (s == nullptr) {
			break;
		}
		closeSession(s);
	}
	IOLockUnlock(fSetup);
}

IOReturn DtvHevc::close(DtvHevcUserClient *client, uint64_t id)
{
	struct dtv_hevc_session *s = nullptr;
	IOReturn result = kIOReturnNotOpen;

	IOLockLock(fSetup);
	IOLockLock(fLock);
	s = dtv_hevc_find(&fService, client, id);
	IOLockUnlock(fLock);
	if (s != nullptr) {
		closeSession(s);
		result = kIOReturnSuccess;
	}
	IOLockUnlock(fSetup);
	return result;
}

/* --- The buffers of a connection ------------------------------------------------------------- */

DtvHevcBuffer *DtvHevcUserClient::listed(uint32_t handle)
{
	for (uint32_t i = 0u; i < MH_MAX_BUFFERS; ++i) {
		if (handle != 0u && fSlots[i].handle == handle && fSlots[i].buffer != nullptr) {
			return fSlots[i].buffer;
		}
	}
	return nullptr;
}

IOReturn DtvHevc::buffer(DtvHevcUserClient *client, uint64_t bytes, uint64_t &handle)
{
	const uint64_t page = DTV_HEVC_HOST_PAGE;
	DtvHevcBuffer *made = nullptr;
	uint32_t slot = MH_MAX_BUFFERS;
	bool full = false;

	handle = 0u;
	if (bytes == 0u || bytes > kDtvHevcMaxBufferBytes) {
		return kIOReturnBadArgument;
	}
	made = dtvHevcBuffer(makeBuffer(bytes, client));
	if (made == nullptr) {
		IOLockLock(fLock);
		full = fAllBufferBytes + dtvHevcUp(bytes, page) > kDtvHevcAllBufferBytes;
		IOLockUnlock(fLock);
		return full ? kIOReturnNoResources : kIOReturnNoMemory;
	}
	IOLockLock(fLock);
	/* None for a connection that closed meanwhile: nobody would give the buffer back. */
	for (uint32_t i = 0u; i < MH_MAX_BUFFERS && !client->fReleased; ++i) {
		if (client->fSlots[i].buffer == nullptr) {
			slot = i;
			break;
		}
	}
	if (slot != MH_MAX_BUFFERS) {
		made->fHandle = client->fNextHandle++;
		if (client->fNextHandle == 0u) {
			client->fNextHandle = 1u; /* wrapped: 0 is no handle */
		}
		client->fSlots[slot].handle = made->fHandle;
		client->fSlots[slot].buffer = made;
		handle = made->fHandle;
	} else {
		fAllBufferBytes -= made->k.bytes;
		client->fBufferBytes -= made->k.bytes;
	}
	IOLockUnlock(fLock);
	if (slot == MH_MAX_BUFFERS) {
		destroyBuffer(&made->k);
		return kIOReturnNoResources;
	}
	return kIOReturnSuccess;
}

IOReturn DtvHevc::freeBuffer(DtvHevcUserClient *client, uint64_t handle)
{
	DtvHevcBuffer *victim = nullptr;
	IOReturn result = kIOReturnSuccess;

	IOLockLock(fLock);
	DtvHevcBuffer *b = client->listed(static_cast<uint32_t>(handle));
	if (b == nullptr) {
		result = kIOReturnNotFound;
	} else {
		/* The handle dies at once; the memory when the last holder is gone, and never
		 * when the decoder may still reach it. */
		for (uint32_t i = 0u; i < MH_MAX_BUFFERS; ++i) {
			if (client->fSlots[i].buffer == b) {
				client->fSlots[i].handle = 0u;
				client->fSlots[i].buffer = nullptr;
			}
		}
		b->fHandle = 0u;
		b->fFreed = true;
		fAllBufferBytes -= b->k.bytes;
		client->fBufferBytes -= b->k.bytes;
		if (b->fHolds == 0u && !b->fAbandoned) {
			victim = b;
		}
	}
	IOLockUnlock(fLock);
	if (victim != nullptr) {
		destroyBuffer(&victim->k);
	}
	return result;
}

IOReturn DtvHevc::sync(DtvHevcUserClient *client, uint64_t handle, uint64_t bytes)
{
	/* The descriptor is retained across the cache operation: the client may be dying on
	 * another thread, giving its buffers back meanwhile, and the memory stays valid for as
	 * long as the descriptor is referenced. */
	IOBufferMemoryDescriptor *md = nullptr;
	uint8_t *cpu = nullptr;
	IOReturn result = kIOReturnNotFound;

	IOLockLock(fLock);
	DtvHevcBuffer *b = client->listed(static_cast<uint32_t>(handle));

	if (b != nullptr) {
		result = bytes > b->k.bytes ? kIOReturnBadArgument : kIOReturnSuccess;
		md = b->fMd;
		cpu = b->k.cpu;
		if (md != nullptr) {
			md->retain();
		} else {
			result = kIOReturnNotReady;
		}
	}
	IOLockUnlock(fLock);
	if (result == kIOReturnSuccess && bytes != 0u) {
		/* The CPU's lines go to memory: what a program wrote through its mapping, the
		 * decoder will read. */
		opPublish(this, cpu, static_cast<size_t>(bytes));
	}
	if (md != nullptr) {
		md->release();
	}
	return result;
}

/* A connection that closed or died: every buffer it still lists is given up; those no session
 * holds are given back at once, the others when their session closes.  Runs after the sessions
 * were closed, so a buffer still held is one the decoder may still reach: it stays. */
void DtvHevc::releaseBuffers(DtvHevcUserClient *client)
{
	DtvHevcBuffer *victims[MH_MAX_BUFFERS] = {};
	uint32_t count = 0u;

	IOLockLock(fLock);
	for (uint32_t i = 0u; i < MH_MAX_BUFFERS; ++i) {
		DtvHevcBuffer *b = client->fSlots[i].buffer;

		if (b == nullptr) {
			continue;
		}
		client->fSlots[i].handle = 0u;
		client->fSlots[i].buffer = nullptr;
		b->fHandle = 0u;
		b->fFreed = true;
		fAllBufferBytes -= b->k.bytes;
		client->fBufferBytes -= b->k.bytes;
		if (b->fHolds == 0u && !b->fAbandoned) {
			victims[count++] = b;
		}
	}
	IOLockUnlock(fLock);
	for (uint32_t i = 0u; i < count; ++i) {
		destroyBuffer(&victims[i]->k);
	}
}

/* --- SUBMIT and WAIT ------------------------------------------------------------------------- */

IOReturn DtvHevc::submit(DtvHevcUserClient *client, IOExternalMethodArguments *args,
			 uint64_t &serial)
{
	struct dtv_hevc_input in = {};
	struct mh_job j = {};
	struct dtv_hevc_session *s = nullptr;
	IOMemoryMap *map = nullptr;
	bool wired = false;
	bool copied = false;
	uint32_t slot = 0u;
	int rc;
	IOReturn result = kIOReturnSuccess;

	serial = 0u;
	/* Inline or, over 4096 bytes, a descriptor.  The descriptor is prepared and mapped
	 * read only, never read with IOMemoryDescriptor::readBytes: on the Pi 5 that froze the
	 * whole machine whenever a copy reached the end of a page (Pectin).  Each byte is read
	 * once, from this mapping; only the kernel's copies are ever validated. */
	if (args->structureInputDescriptor == nullptr) {
		in.from = static_cast<const uint8_t *>(args->structureInput);
		in.size = in.from != nullptr ? args->structureInputSize : 0u;
	} else {
		in.by_descriptor = true;
		if (args->structureInputSize == 0u) {
			wired = args->structureInputDescriptor->prepare(kIODirectionOut) ==
				kIOReturnSuccess;
			if (wired) {
				map = args->structureInputDescriptor->map(kIOMapAnywhere |
									  kIOMapReadOnly);
			}
			if (map != nullptr) {
				in.from = reinterpret_cast<const uint8_t *>(
				    static_cast<uintptr_t>(map->getVirtualAddress()));
			}
			if (in.from != nullptr) {
				in.size = args->structureInputDescriptor->getLength();
			}
		}
		if (in.from == nullptr) {
			result = kIOReturnNoResources; /* the descriptor could not be mapped: try
							  again */
			goto out;
		}
	}
	rc = dtv_hevc_job_parse(&in, &j);
	if (rc == DTV_HEVC_OK) {
		IOLockLock(fLock);
		rc = fStopping ? DTV_HEVC_ENOTREADY
			       : dtv_hevc_submit_begin(&fService, client, &j, &s, &slot);
		IOLockUnlock(fLock);
	}
	if (rc != DTV_HEVC_OK) {
		result = dtvHevcResult(rc);
		goto out;
	}
	/* The kernel's private copy of the commands.  The copy may sleep: the session is kept
	 * by the reservation taken above. */
	(void)memcpy(s->commands->cpu + static_cast<size_t>(slot) * DTV_HEVC_FIFO_BYTES,
		     in.from + sizeof(j), static_cast<size_t>(j.fifo_entries) * 8u);
	copied = dtv_hevc_session_accept(s, slot, &j) == DTV_HEVC_ACCEPTED;
	IOLockLock(fLock);
	rc = dtv_hevc_submit_commit(&fService, s, slot, copied, &serial);
	IOLockUnlock(fLock);
	IOLockWakeup(fLock, &fChanged, false); /* a close may wait for the reservation */
	if (rc != DTV_HEVC_OK) {
		result = dtvHevcResult(rc);
		goto out;
	}
	IOLockWakeup(fLock, &fWork, true);

out:
	if (map != nullptr) {
		map->release();
	}
	if (wired) {
		(void)args->structureInputDescriptor->complete(kIODirectionOut);
	}
	return result;
}

IOReturn DtvHevc::wait(DtvHevcUserClient *client, uint64_t id, uint64_t serial, uint64_t timeoutUs,
		       uint64_t &state, uint64_t &us)
{
	uint64_t deadline = 0, now = 0, delta = 0;
	int rc;

	nanoseconds_to_absolutetime(
	    (timeoutUs < kDtvHevcMaxWaitUs ? timeoutUs : kDtvHevcMaxWaitUs) * 1000u, &delta);
	clock_get_uptime(&now);
	deadline = now + delta;
	IOLockLock(fLock);
	for (;;) {
		rc = dtv_hevc_wait_lookup(&fService, client, id, serial, &state, &us);
		if (rc != DTV_HEVC_OK || state != MH_PENDING || timeoutUs == 0u) {
			break;
		}
		clock_get_uptime(&now);
		if (now >= deadline) {
			break; /* still MH_PENDING: ask again */
		}
		const int w = IOLockSleepDeadline(fLock, &fChanged, deadline, THREAD_ABORTSAFE);

		if (w != THREAD_AWAKENED && w != THREAD_TIMED_OUT) {
			rc = DTV_HEVC_EABORTED; /* a killed client leaves */
			break;
		}
	}
	IOLockUnlock(fLock);
	return dtvHevcResult(rc);
}

/* --- The registry ---------------------------------------------------------------------------- */

/* What ioreg carries: the pictures, the errors, the time spent, the state and the reason.
 * Written at the start, at CLOSE and at a death. */
void DtvHevc::publish()
{
	static const char *const lives[3] = {"cold", "running", "dead"};
	uint64_t done = 0u, errors = 0u, entropyUs = 0u, rebuildUs = 0u;
	const enum dtv_hevc_life life = dtv_hevc_life(&fEngine);

	IOLockLock(fLock);
	dtv_hevc_service_totals(&fService, &done, &errors, &entropyUs, &rebuildUs);
	IOLockUnlock(fLock);
	setProperty("pictures-done", done, 64);
	setProperty("pictures-errored", errors, 64);
	setProperty("entropy-microseconds", entropyUs, 64);
	setProperty("reconstruction-microseconds", rebuildUs, 64);
	setProperty("state", lives[life == DTV_HEVC_DEAD ? 2 : life == DTV_HEVC_RUNNING ? 1 : 0]);
	if (life == DTV_HEVC_DEAD) {
		setProperty("death-reason", dtv_hevc_reason_name(dtv_hevc_reason(&fEngine)));
		setProperty("dead-control", fEngine.dead_control, 32);
		setProperty("dead-violation", fEngine.dead_violation, 32);
	} else {
		setProperty("decoder-version", fEngine.version, 32);
		setProperty("clock-rate-hz", fEngine.clock_hz, 32);
	}
}

/* --- start, stop, shutdown ------------------------------------------------------------------- */

bool DtvHevc::start(IOService *provider)
{
	int on = 0;

	/* OFF BY DEFAULT: without dtvhevc= nothing is logged and start() fails, as a driver that
	 * has no device here would. */
	if (!PE_parse_boot_argn("dtvhevc", &on, sizeof(on)) || on != 1) {
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fSetup = IOLockAlloc();
	fIrqLock = IOSimpleLockAlloc();
	if (fLock == nullptr || fSetup == nullptr || fIrqLock == nullptr) {
		IOLog("dtv hevc: no locks: off\n");
		IOService::stop(provider);
		return false; /* free() gives back the locks that were made */
	}
	/* No page yet: the engine answers QUERY and refuses to start until the first OPEN
	 * gives it its two (makeTables). */
	dtv_hevc_init(&fEngine, &kOps, this, nullptr, 0u, nullptr, 0u);
	fSessionOps = kSessionOps;
	fSessionOps.ctx = this;
	dtv_hevc_service_init(&fService, &fSessionOps, &fEngine);
	/* In the power plane, so that systemWillShutdown comes at a power off. */
	joinPMtree(this);
	setName("DtvHevc");
	registerService();
	gDtvHevc = this;
	IOLog(
	    "dtv hevc: dtvhevc=1: the HEVC decoder's service is here; the decoder is first touched "
	    "by the first connection that opens a session\n");
	return true;
}

/* No new job is started; the one that runs is waited for.  The block is left as it is: the
 * decoder is not reset (there is no reset sequence), its clock stays on, and its memory too. */
void DtvHevc::quiesce()
{
	uint64_t deadline = 0;

	fStopping = true;
	clock_interval_to_deadline(kDtvHevcQuiesceMs, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	IOLockWakeup(fLock, &fWork, true);
	while (fService.running || (fWorkerStarted && fWorkerRunning)) {
		if (IOLockSleepDeadline(fLock, &fChanged, deadline, THREAD_UNINT) ==
		    THREAD_TIMED_OUT) {
			IOLog("dtv hevc: the worker did not come to rest in %u ms\n",
			      kDtvHevcQuiesceMs);
			break;
		}
	}
	IOLockUnlock(fLock);
}

void DtvHevc::stop(IOService *provider)
{
	quiesce();
	IOService::stop(provider);
}

void DtvHevc::free()
{
	gDtvHevc = nullptr;
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	if (fSetup != nullptr) {
		IOLockFree(fSetup);
		fSetup = nullptr;
	}
	if (fIrqLock != nullptr) {
		IOSimpleLockFree(fIrqLock);
		fIrqLock = nullptr;
	}
	IOService::free();
}

void DtvHevc::systemWillShutdown(IOOptionBits specifier)
{
	quiesce();
	IOService::systemWillShutdown(specifier);
}

/* --- DtvHevcUserClient ----------------------------------------------------------------------- */

void DtvHevcUserClient::setOwner(DtvHevc *owner)
{
	owner->retain();
	fOwner = owner;
}

bool DtvHevcUserClient::start(IOService *provider)
{
	if (fOwner == nullptr) {
		return false;
	}
	if (!IOUserClient::start(provider)) {
		return false;
	}
	/* A close waits for the calls that run, but calls run side by side: a program hands in
	 * the next picture from one thread while another sleeps in WAIT for the last one.  What
	 * they share is under the service's lock. */
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse);
	return true;
}

/*
 * A connection that closes or dies: its sessions are closed first -- the decoder may still be
 * writing into their buffers -- which waits for the job that runs and gives the decoder's reach
 * back, or keeps everything if it cannot; then the buffers it still lists are given up.  Once,
 * whatever the order of close, death and free.
 */
void DtvHevcUserClient::releaseAll()
{
	bool first = false;

	if (fOwner == nullptr) {
		return;
	}
	IOLockLock(fOwner->fLock);
	first = !fReleased;
	fReleased = true;
	IOLockUnlock(fOwner->fLock);
	if (!first) {
		return;
	}
	fOwner->closeOwner(this);
	fOwner->releaseBuffers(this);
}

void DtvHevcUserClient::free()
{
	releaseAll();
	OSSafeReleaseNULL(fOwner);
	IOUserClient::free();
}

IOReturn DtvHevcUserClient::clientClose()
{
	releaseAll();
	terminate();
	return kIOReturnSuccess;
}

IOReturn DtvHevcUserClient::clientDied()
{
	releaseAll();
	return IOUserClient::clientDied();
}

/* Type = handle: the buffer's descriptor, retained, mapped into the program as copyback cache.
 * It is not read only: a frame's mapping may be made before OPEN, and a bitstream is written
 * through it.  The service keeps the decoder and the CPU's caches apart (publish, acquire). */
IOReturn DtvHevcUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
						IOMemoryDescriptor **memory)
{
	DtvHevcBuffer *b = nullptr;
	IOReturn result = kIOReturnSuccess;

	if (fOwner == nullptr || isInactive()) {
		return kIOReturnNotAttached;
	}
	if (options == nullptr || memory == nullptr) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fOwner->fLock);
	b = fReleased ? nullptr : listed(type);
	if (b == nullptr) {
		result = kIOReturnNotFound;
	} else {
		/* From now on the service publishes it before the decoder writes and invalidates
		 * it after: a client may have written through this mapping. */
		b->k.mapped = true;
		b->fMd->retain();
		*memory = b->fMd;
	}
	IOLockUnlock(fOwner->fLock);
	if (result == kIOReturnSuccess) {
		*options = kIOMapCopybackCache;
	}
	return result;
}

IOReturn DtvHevcUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
					   IOExternalMethodDispatch *, OSObject *, void *)
{
	struct dtv_hevc_call call = {};
	const uint64_t *in = nullptr;
	uint64_t *out = nullptr;
	IOReturn result;
	bool released = true;

	if (args == nullptr || fOwner == nullptr || isInactive()) {
		return kIOReturnNotAttached;
	}
	in = args->scalarInput;
	out = args->scalarOutput;
	call.async = args->asyncWakePort != MACH_PORT_NULL;
	call.scalar_input_count = args->scalarInputCount;
	for (uint32_t i = 0u; i < 3u && i < args->scalarInputCount; ++i) {
		call.scalar_input[i] = in[i];
	}
	call.scalar_output_count = args->scalarOutputCount;
	call.structure_input = args->structureInput;
	call.structure_input_size = args->structureInputSize;
	call.structure_input_descriptor = args->structureInputDescriptor;
	call.structure_output = args->structureOutput;
	call.structure_output_size = args->structureOutputSize;
	call.structure_output_descriptor = args->structureOutputDescriptor;
	IOLockLock(fOwner->fLock);
	released = fReleased;
	IOLockUnlock(fOwner->fLock);
	if (released) {
		return kIOReturnNotAttached;
	}
	const int shape = dtv_hevc_call_shape(selector, &call);

	if (shape != DTV_HEVC_OK) {
		return dtvHevcResult(shape);
	}
	switch (selector) {
	case MH_SEL_QUERY: {
		struct mh_caps caps;

		dtv_hevc_query(&fOwner->fService, &caps);
		(void)memcpy(args->structureOutput, &caps, sizeof(caps));
		result = kIOReturnSuccess;
		break;
	}
	case MH_SEL_BUFFER:
		result = fOwner->buffer(this, in[0], out[0]);
		break;
	case MH_SEL_FREE:
		result = fOwner->freeBuffer(this, in[0]);
		break;
	case MH_SEL_SYNC:
		result = fOwner->sync(this, in[0], in[1]);
		break;
	case MH_SEL_OPEN: {
		struct mh_open o;

		(void)memcpy(&o, args->structureInput, sizeof(o));
		result = fOwner->open(this, &o, out[0]);
		break;
	}
	case MH_SEL_SUBMIT:
		result = fOwner->submit(this, args, out[0]);
		break;
	case MH_SEL_WAIT:
		result = fOwner->wait(this, in[0], in[1], in[2], out[0], out[1]);
		break;
	case MH_SEL_CLOSE:
		result = fOwner->close(this, in[0]);
		break;
	default:
		result = kIOReturnUnsupported;
		break;
	}
	return result;
}

/* --- What DtvMetalAccelerator asks ------------------------------------------------------------ */

bool dtv_hevc_present(void)
{
	return DtvHevc::service() != nullptr;
}

IOReturn dtv_hevc_new_user_client(IOService *accelerator, task_t owningTask, void *securityID,
				  OSDictionary *properties, IOUserClient **handler)
{
	DtvHevc *self = DtvHevc::service();
	DtvHevcUserClient *client;

	if (self == nullptr) {
		return kIOReturnUnsupported;
	}
	client = new DtvHevcUserClient;
	if (client == nullptr) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, DTV_HEVC_CONNECT_TYPE, properties)) {
		client->release();
		return kIOReturnBadArgument;
	}
	client->setOwner(self);
	if (!client->attach(accelerator)) {
		client->release();
		return kIOReturnError;
	}
	if (!client->start(accelerator)) {
		client->detach(accelerator);
		client->release();
		return kIOReturnError;
	}
	*handler = client;
	return kIOReturnSuccess;
}
