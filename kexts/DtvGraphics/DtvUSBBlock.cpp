/*
 * DtvUSBBlock: the kernel's USB mass-storage disk as an IOBlockStorageDevice of ours, so
 * that Apple's IOStorageFamily publishes an IOBlockStorageDriver and an IOMedia above it and
 * APFS can mount the root from the USB SSD (ADR 0023 point 2, "or a USB SSD"; the gate G3g of
 * ADR 0014, docs/hardware/usb-ssd-root.md).  This is the board's half of the disk of ADR 0023
 * phase P3, the one DtvVirtioBlock is under QEMU.
 *
 * The class matches IOResources on the resource DtvUSBDisk, which the kernel publishes once
 * unit 0 of its USB mass-storage stack is ready (the patches from 0162 up; under QEMU,
 * tools.qemuboot --usb-disk).  The kernel exports the four C functions declared extern "C"
 * below and they are the whole transport: the geometry of a unit, a synchronous block
 * read/write into a kernel virtual buffer, and a flush.  In start the class reads the
 * geometry of unit 0 (block count, block size, the vendor/product string), allocates the
 * bounce buffer and the request lock, and registers.
 *
 * dtv_usb_disk_rw blocks (the USB stack may sleep), so a transfer never runs in the caller's
 * context: doAsyncReadWrite validates the request, prepares the descriptor, queues it and
 * kicks one thread call; the callback drains the queues on a kernel thread (a thread call
 * never runs in interrupt or primary-interrupt context), one request on the disk at a time,
 * reads and writes in turns (dtv_ioturn.h).  fLock guards the queues only.  A transfer larger than
 * the bounce buffer (1 MiB) goes in chunks of whole blocks: for a read the kernel fills the
 * bounce buffer and writeBytes copies it into the descriptor, for a write readBytes fills the
 * bounce buffer and the kernel sends it.  The completion is called from the drain with the
 * actual byte count; an errno of dtv_usb_disk_rw maps to kIOReturnIOError.  doSynchronize and
 * doSynchronizeCache queue a flush, which takes its turn among the writes, and wait for it.
 *
 * Apple's IOBlockStorageDevice (com.apple.iokit.IOStorageFamily) is declared by the header
 * tools/kexthdr generates into build/kexts/gen/IOBlockStorageDevice.h at build time (ADR
 * 0020); the slot numbers below are the ones that header carries, read in macOS 27.2.1's
 * collection kc-vma2-27.2.1.bin: IOBlockStorageDevice has 326 slots there, its own from 272,
 * 14 of them pure, named from AppleVirtIOBlockStorageDevice, which implements them all.
 * This branch targets macOS 27.2.1's collection only.
 *
 * The IOBlockStorageDevice subclass pattern (the report methods, doSynchronize funnelling
 * into doSynchronizeCache, doAsyncReadWrite's block and count in blocks, IOStorage::complete)
 * is the one of the prior art below, read for the mechanism only; this file is our own code:
 * Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b, drivers/common/ramblock/NativeRamBlock.cpp
 * (BSD-2-Clause-Patent)
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "IOBlockStorageDevice.h"
#include "DtvDiskIdentity.h"
#include "dtv_ioturn.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <string.h>
#include <sys/errno.h>

/* --- Apple types we call, declared minimally -----------------------------------------------
 * No exported header declares IOStorageFamily's IOStorage, IOStorageCompletion or
 * IOStorageAttributes, so they are declared here with Apple's mangled symbol as the asm
 * label (the same technique the generated header uses for the vtable slots and
 * DtvVirtioBlock.cpp for IOStorage): the placer of tools/prelink binds the reference by that
 * name.  The one symbol below is N_EXT in kc-vma2-27.2.1.bin's
 * com.apple.iokit.IOStorageFamily. */

struct IOStorageAttributes; /* opaque: no attribute is read */

typedef void (*IOStorageCompletionAction)(void *target, void *parameter, IOReturn status,
					  uint64_t actualByteCount);

/* Apple's order: target, then action, then parameter (IOStorage.h of IOStorageFamily; the
 * layout ProjectMalum checked on macOS 27, malum-kext/vma2_kpi.hpp). */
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

/* --- The kernel's USB mass-storage disk ----------------------------------------------------
 * Exported by the kernel (the patches from 0162 up) once its USB stack has a disk; the kernel
 * publishes the IOResources resource DtvUSBDisk at the same time.  dtv_usb_disk_rw is
 * synchronous and may block; kbuf is a kernel virtual address, lba and nblocks are in blocks
 * of the geometry's block size. */
extern "C" {
int dtv_usb_disk_count(void);
int dtv_usb_disk_geometry(uint32_t unit, uint64_t *block_count, uint32_t *block_size,
			  char *vendor_product, size_t len); /* 0 or errno */
int dtv_usb_disk_rw(uint32_t unit, int is_write, uint64_t lba, uint32_t nblocks,
		    void *kbuf); /* 0 or errno */
int dtv_usb_disk_flush(uint32_t unit); /* 0 or errno */
}

enum {
	kDtvUSBUnit = 0, /* the one disk the kernel publishes DtvUSBDisk for */
	/* The bounce buffer: larger requests go in chunks of whole blocks of at most this size. */
	kDtvUSBBounceBytes = 1024 * 1024,
	/* The vendor/product string of the geometry, NUL-terminated by us. */
	kDtvUSBProductMax = 64,
	/* Requests kept ready, so that a page on its way to the swap file asks for no memory. */
	kDtvUSBPool = 64,
};

/* One queued doAsyncReadWrite, or a flush (fBuffer null), drained on the thread call's thread. */
struct DtvUSBRequest {
	struct dtv_ioturn_req fTurn; /* first: the queues hold this */
	bool fPooled;		     /* from fPool, not from IOMalloc */
	bool fDone;		     /* a flush: its caller waits for this, under fLock */
	IOMemoryDescriptor *fBuffer;
	uint64_t fBlock;  /* in blocks of fBlockSize */
	uint64_t fCount;  /* in blocks */
	IODirection fDirection;
	IOStorageCompletion fCompletion; /* copied: the caller's may go away once we complete */
	IOReturn fStatus;
	uint64_t fActualByteCount;
};

class DtvUSBBlock : public IOBlockStorageDevice
{
	OSDeclareDefaultStructors(DtvUSBBlock);

	uint64_t fBlocks = 0;    /* the capacity in blocks of fBlockSize, the unit IOStorage speaks */
	uint32_t fBlockSize = 0; /* the geometry's block size */
	char fProduct[kDtvUSBProductMax] = {};
	uint8_t *fBounce = nullptr;      /* the bounce buffer, kDtvUSBBounceBytes */
	uint64_t fBounceBlocks = 0;      /* kDtvUSBBounceBytes / fBlockSize */
	IOLock *fLock = nullptr;         /* the queues and the pool, never a transfer: whoever has
					  * something to ask waits for no other's to end */
	thread_call_t fCall = nullptr;   /* the serialized command path the transfers run on */
	struct dtv_ioturn fTurns = {};
	bool fDraining = false;		 /* one thread at a time does the transfers */
	thread_t fDrainer = nullptr;	 /* and this is the one */
	DtvUSBRequest fPool[kDtvUSBPool] = {};
	DtvUSBRequest *fPoolFree = nullptr; /* by fTurn.next */

	static void drainTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	void drainRequests();
	IOReturn performRequest(DtvUSBRequest *req); /* on the draining thread only */
	void submit(DtvUSBRequest *req);
	IOReturn flush();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;

	/* The slots with a body of ours (kc-vma2-27.2.1.bin); the names are the generated
	 * header's. */
	uint64_t __kexthdr_pure_272_doEjectMedia(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						 uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_273_doFormatMedia(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
						  uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_274_doGetFormatCapacities(uint64_t, uint64_t, uint64_t, uint64_t,
							  uint64_t, uint64_t,
							  uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t)
	    APPLE_KEXT_OVERRIDE; /* IOBlockStorageDevice::doSynchronizeCache() */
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
				    uint64_t)
	    APPLE_KEXT_OVERRIDE; /* IOBlockStorageDevice::doSynchronize(y, y, j) */
};

OSDefineMetaClassAndStructors(DtvUSBBlock, IOBlockStorageDevice);

bool DtvUSBBlock::start(IOService *provider)
{
	if (!IOBlockStorageDevice::start(provider)) {
		IOLog("DtvUSBBlock: IOService::start failed\n");
		return false;
	}

	/* The kernel published DtvUSBDisk, so unit 0 is ready; read its geometry. */
	int units = dtv_usb_disk_count();
	if (units <= (int)kDtvUSBUnit) {
		IOLog("DtvUSBBlock: the kernel reports no USB disk unit %d\n", kDtvUSBUnit);
		return false;
	}
	int rc = dtv_usb_disk_geometry(kDtvUSBUnit, &fBlocks, &fBlockSize, fProduct,
				       sizeof(fProduct));
	fProduct[kDtvUSBProductMax - 1] = '\0';
	if (rc != 0 || fBlocks == 0 || fBlockSize < 512 || fBlockSize > kDtvUSBBounceBytes ||
	    fBlockSize % 512 != 0) {
		IOLog("DtvUSBBlock: unit %d's geometry is unusable (rc %d, %llu blocks, %u bytes)\n",
		      kDtvUSBUnit, rc, (unsigned long long)fBlocks, fBlockSize);
		return false;
	}
	fBounceBlocks = kDtvUSBBounceBytes / fBlockSize;

	fBounce = (uint8_t *)IOMalloc(kDtvUSBBounceBytes);
	fLock = IOLockAlloc();
	fCall = thread_call_allocate(drainTrampoline, this);
	if (fBounce == nullptr || fLock == nullptr || fCall == nullptr) {
		IOLog("DtvUSBBlock: the bounce buffer, the lock or the thread call could not be "
		      "allocated\n");
		return false;
	}

	for (uint32_t i = 0; i < kDtvUSBPool; i++) {
		fPool[i].fPooled = true;
		fPool[i].fTurn.next = fPoolFree != nullptr ? &fPoolFree->fTurn : nullptr;
		fPoolFree = &fPool[i];
	}

	setProperty("Physical Interconnect", "USB");
	setProperty("Physical Interconnect Location", "Internal");
	dtv_disk_is_solid_state(this);

	IOLog("dtv usb-disk: unit %d, %llu blocks x %u B, %s\n", kDtvUSBUnit,
	      (unsigned long long)fBlocks, fBlockSize, fProduct);
	registerService();
	return true;
}

void DtvUSBBlock::drainTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	((DtvUSBBlock *)param0)->drainRequests();
}

/* Queue a request and see that a thread drains.  The caller holds nothing. */
void DtvUSBBlock::submit(DtvUSBRequest *req)
{
	IOLockLock(fLock);
	dtv_ioturn_put(&fTurns, &req->fTurn);
	bool start = !fDraining;
	fDraining = true;
	IOLockUnlock(fLock);
	if (start)
		thread_call_enter(fCall);
}

/* The thread call's callback: reads and writes in turns (dtv_ioturn.h) until none is left.  A
 * thread call runs on a kernel thread, never in interrupt context, so dtv_usb_disk_rw may block
 * here.  fLock is not held meanwhile: it was, and a mutex goes back to the thread that has just
 * let it go, so that on a busy disk the others waited seconds to be heard (m27-hw-268). */
void DtvUSBBlock::drainRequests()
{
	IOLockLock(fLock);
	fDrainer = current_thread();
	while (true) {
		DtvUSBRequest *req = (DtvUSBRequest *)(void *)dtv_ioturn_take(&fTurns);
		if (req == nullptr)
			break;
		IOLockUnlock(fLock);
		if (req->fBuffer == nullptr) {
			int rc = dtv_usb_disk_flush(kDtvUSBUnit);
			IOLockLock(fLock);
			req->fStatus = rc == 0 ? kIOReturnSuccess : kIOReturnIOError;
			req->fDone = true; /* it is on its caller's stack: not touched after this */
			IOLockWakeup(fLock, req, false);
			continue;
		}
		req->fStatus = performRequest(req);
		/* Completed outside the lock: the completion may call back into the device. */
		req->fBuffer->complete(req->fDirection);
		IOStorage::complete(&req->fCompletion, req->fStatus, req->fActualByteCount);
		req->fBuffer->release();
		if (!req->fPooled) {
			IOFree(req, sizeof(*req));
			IOLockLock(fLock);
			continue;
		}
		IOLockLock(fLock);
		req->fTurn.next = fPoolFree != nullptr ? &fPoolFree->fTurn : nullptr;
		fPoolFree = req;
	}
	fDrainer = nullptr;
	fDraining = false;
	IOLockUnlock(fLock);
}

/* A flush takes its turn among the writes, and its caller waits for it. */
IOReturn DtvUSBBlock::flush()
{
	DtvUSBRequest req = {};

	if (fDrainer == current_thread()) /* asked by a completion: nobody else would do it */
		return dtv_usb_disk_flush(kDtvUSBUnit) == 0 ? kIOReturnSuccess : kIOReturnIOError;
	req.fTurn.write = 1;
	submit(&req);
	IOLockLock(fLock);
	while (!req.fDone)
		IOLockSleep(fLock, &req, THREAD_UNINT);
	IOLockUnlock(fLock);
	return req.fStatus;
}

/* One request through the bounce buffer, in chunks of whole blocks of at most
 * fBounceBlocks.  The buffer has one user: the draining thread. */
IOReturn DtvUSBBlock::performRequest(DtvUSBRequest *req)
{
	bool isRead = req->fDirection == kIODirectionIn;
	uint64_t done = 0; /* in blocks */
	while (done < req->fCount) {
		uint64_t chunk = req->fCount - done;
		if (chunk > fBounceBlocks)
			chunk = fBounceBlocks;
		uint64_t lba = req->fBlock + done;
		uint32_t bytes = (uint32_t)(chunk * fBlockSize);
		uint64_t offset = done * fBlockSize;
		int rc;
		if (isRead) {
			/* the disk fills the bounce buffer, then it goes into the descriptor */
			rc = dtv_usb_disk_rw(kDtvUSBUnit, 0, lba, (uint32_t)chunk, fBounce);
			if (rc == 0 &&
			    req->fBuffer->writeBytes(offset, fBounce, bytes) != bytes)
				rc = EIO;
		} else {
			/* the descriptor fills the bounce buffer, then it goes to the disk */
			if (req->fBuffer->readBytes(offset, fBounce, bytes) != bytes)
				return kIOReturnIOError;
			rc = dtv_usb_disk_rw(kDtvUSBUnit, 1, lba, (uint32_t)chunk, fBounce);
		}
		if (rc != 0) {
			IOLog("DtvUSBBlock: unit %d %s of %u blocks at %llu failed, errno %d\n",
			      kDtvUSBUnit, isRead ? "read" : "write", (unsigned)chunk,
			      (unsigned long long)lba, rc);
			break;
		}
		done += chunk;
	}
	req->fActualByteCount = done * fBlockSize;
	return done == req->fCount ? kIOReturnSuccess : kIOReturnIOError;
}

uint64_t DtvUSBBlock::__kexthdr_pure_272_doEjectMedia(uint64_t, uint64_t, uint64_t, uint64_t,
							 uint64_t, uint64_t, uint64_t)
{
	/* slot 272, IOBlockStorageDevice::doEjectMedia(): the disk is not ejectable. */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvUSBBlock::__kexthdr_pure_273_doFormatMedia(uint64_t, uint64_t, uint64_t, uint64_t,
							  uint64_t, uint64_t, uint64_t)
{
	/* slot 273, IOBlockStorageDevice::doFormatMedia(unsigned long long). */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvUSBBlock::__kexthdr_pure_274_doGetFormatCapacities(uint64_t, uint64_t, uint64_t,
								  uint64_t, uint64_t, uint64_t,
								  uint64_t)
{
	/* slot 274, IOBlockStorageDevice::doGetFormatCapacities(unsigned long long*, unsigned
	 * int) const: no format capacities. */
	return 0;
}

uint64_t DtvUSBBlock::__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t)
{
	/* slot 276, IOBlockStorageDevice::doSynchronizeCache(): flush the disk, in its turn. */
	return (uint64_t)flush();
}

uint64_t DtvUSBBlock::__kexthdr_pure_277_getVendorString(uint64_t, uint64_t, uint64_t, uint64_t,
							    uint64_t, uint64_t, uint64_t)
{
	/* slot 277, IOBlockStorageDevice::getVendorString(): the interconnect.  The geometry
	 * carries one vendor_product string, reported as the product below. */
	return (uint64_t)"USB";
}

uint64_t DtvUSBBlock::__kexthdr_pure_278_getProductString(uint64_t, uint64_t, uint64_t, uint64_t,
							     uint64_t, uint64_t, uint64_t)
{
	/* slot 278, IOBlockStorageDevice::getProductString(): the vendor/product string of the
	 * geometry. */
	return (uint64_t)fProduct;
}

uint64_t DtvUSBBlock::__kexthdr_pure_279_getRevisionString(uint64_t, uint64_t, uint64_t, uint64_t,
							      uint64_t, uint64_t, uint64_t)
{
	/* slot 279, IOBlockStorageDevice::getRevisionString(). */
	return (uint64_t)"1.0";
}

uint64_t DtvUSBBlock::__kexthdr_pure_280_getAdditionalDeviceInfoString(uint64_t, uint64_t, uint64_t,
									  uint64_t, uint64_t,
									  uint64_t, uint64_t)
{
	/* slot 280, IOBlockStorageDevice::getAdditionalDeviceInfoString(): none. */
	return 0;
}

uint64_t DtvUSBBlock::__kexthdr_pure_281_reportBlockSize(uint64_t a1, uint64_t, uint64_t,
							    uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 281, IOBlockStorageDevice::reportBlockSize(unsigned long long*). */
	if (a1 != 0)
		*(uint64_t *)a1 = fBlockSize;
	return kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_pure_282_reportEjectability(uint64_t a1, uint64_t, uint64_t,
							       uint64_t, uint64_t, uint64_t,
							       uint64_t)
{
	/* slot 282, IOBlockStorageDevice::reportEjectability(bool*): not ejectable. */
	if (a1 != 0)
		*(bool *)a1 = false;
	return kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_pure_284_reportMaxValidBlock(uint64_t a1, uint64_t, uint64_t,
								uint64_t, uint64_t, uint64_t,
								uint64_t)
{
	/* slot 284, IOBlockStorageDevice::reportMaxValidBlock(unsigned long long*): the last
	 * block of the capacity, in blocks of the reported block size. */
	if (a1 != 0)
		*(uint64_t *)a1 = fBlocks > 0 ? fBlocks - 1 : 0;
	return kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_pure_285_reportMediaState(uint64_t a1, uint64_t a2, uint64_t,
							     uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 285, IOBlockStorageDevice::reportMediaState(bool*, bool*): present until the
	 * disk leaves its port (the kernel then counts no disk until the next start), and
	 * nothing changed. */
	if (a1 != 0)
		*(bool *)a1 = dtv_usb_disk_count() > (int)kDtvUSBUnit;
	if (a2 != 0)
		*(bool *)a2 = false;
	return kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_pure_287_reportRemovability(uint64_t a1, uint64_t, uint64_t,
							       uint64_t, uint64_t, uint64_t,
							       uint64_t)
{
	/* slot 287, IOBlockStorageDevice::reportRemovability(bool*): not removable. */
	if (a1 != 0)
		*(bool *)a1 = false;
	return kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_pure_288_reportWriteProtection(uint64_t a1, uint64_t, uint64_t,
								  uint64_t, uint64_t, uint64_t,
								  uint64_t)
{
	/* slot 288, IOBlockStorageDevice::reportWriteProtection(bool*): not write-protected. */
	if (a1 != 0)
		*(bool *)a1 = false;
	return kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_pure_291_doAsyncReadWrite(uint64_t a1, uint64_t a2, uint64_t a3,
							     uint64_t a4, uint64_t a5, uint64_t,
							     uint64_t)
{
	/* slot 291, IOBlockStorageDevice::doAsyncReadWrite(IOMemoryDescriptor*, unsigned
	 * long long block, unsigned long long count, IOStorageAttributes*,
	 * IOStorageCompletion*): block and count are in blocks of the reported block size.  A
	 * read is a kIODirectionIn buffer (the device writes into it), a write a
	 * kIODirectionOut one.  The request is queued and the transfer runs on the thread
	 * call's thread, since dtv_usb_disk_rw blocks; kIOReturnSuccess here means the
	 * completion will be called. */
	IOMemoryDescriptor *buffer = (IOMemoryDescriptor *)a1;
	uint64_t block = a2;
	uint64_t count = a3;
	IOStorageCompletion *completion = (IOStorageCompletion *)a5;
	(void)a4; /* the attributes: none is read */

	if (buffer == nullptr || completion == nullptr || completion->action == nullptr ||
	    count == 0 || block >= fBlocks || count > fBlocks - block)
		return (uint64_t)kIOReturnBadArgument;
	IODirection direction = buffer->getDirection();
	bool isRead = direction == kIODirectionIn;
	if (!isRead && direction != kIODirectionOut)
		return (uint64_t)kIOReturnBadArgument;
	uint64_t bytes = count * fBlockSize;
	if (buffer->getLength() < bytes)
		return (uint64_t)kIOReturnBadArgument;

	IOReturn err = buffer->prepare(direction);
	if (err != kIOReturnSuccess)
		return (uint64_t)err;

	IOLockLock(fLock);
	DtvUSBRequest *req = fPoolFree;
	if (req != nullptr)
		fPoolFree = (DtvUSBRequest *)(void *)req->fTurn.next;
	IOLockUnlock(fLock);
	if (req == nullptr) {
		req = (DtvUSBRequest *)IOMalloc(sizeof(*req));
		if (req == nullptr) {
			buffer->complete(direction);
			return (uint64_t)kIOReturnNoMemory;
		}
		req->fPooled = false;
	}
	req->fTurn.write = isRead ? 0u : 1u;
	req->fDone = false;
	req->fBuffer = buffer;
	buffer->retain();
	req->fBlock = block;
	req->fCount = count;
	req->fDirection = direction;
	req->fCompletion = *completion;
	req->fStatus = kIOReturnSuccess;
	req->fActualByteCount = 0;
	submit(req);
	return (uint64_t)kIOReturnSuccess;
}

uint64_t DtvUSBBlock::__kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t)
{
	/* slot 296, IOBlockStorageDevice::doSynchronize(unsigned long long, unsigned long
	 * long, unsigned int): the flush of 27.2.1's IOBlockStorageDevice, the same
	 * dtv_usb_disk_flush as doSynchronizeCache. */
	return __kexthdr_slot_276(0, 0, 0, 0, 0, 0, 0);
}
