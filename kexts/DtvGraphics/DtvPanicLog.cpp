/*
 * DtvPanicLog: the log of the kernel panic that came before, as a disk macOS's DumpPanic
 * turns into a report in /Library/Logs/DiagnosticReports. The IOBlockStorageDevice shell of
 * the core dtv_paniclog.c (as DtvHardwareReset.cpp is over dtv_wdog.c).
 *
 * The watchdog restarts the board 15 s after a panic (DtvHardwareReset), and nobody reads
 * the serial port in time. The bootloader copies the log to RAM the kernel withholds and
 * names the copy in /chosen/dtv-panic-log (bootloader/src/paniclog.c). With the boot
 * argument dtvpaniclog absent or 1, and the record there, this reads the copy once
 * (IOMemoryDescriptor::withPhysicalAddress, as DtvHvs.cpp maps the console frame: RAM the
 * loader kept), keeps it in memory of its own, and shows it as a read-only disk of 1 MiB
 * that carries EmbeddedDeviceTypePanicLog, which DumpPanic searches for. With
 * dtvpaniclog=0 the driver does nothing.
 *
 * The disk is registered only once the kernel's own wait for the startup disk is over, so
 * that it never takes a BSD number ahead of it; and it waits on a thread call, so that it
 * never holds a start: a wait in start() would hold IOResources' matching thread, which
 * must start the kexts BSD mounts the root with (m27-b62, DtvNullEthernet.cpp). What is
 * waited for is what the kernel waited for (dtv_paniclog_root): the media of the UUID in
 * /chosen/root-matching, else what rd= names. Once the disk was read from its first byte to
 * its last, it is taken away some seconds later: macOS cannot mount it, and it must not
 * stay among the disks.
 *
 * Apple's IOBlockStorageDevice is declared by the header tools/kexthdr generates into
 * build/kexts/gen/IOBlockStorageDevice.h at build time (ADR 0020). The slots with a body of
 * ours are the ones DtvUSBBlock.cpp has, read in the same collection.
 *
 * After Pectin, drivers/storage/panic_log.cpp of commit ddc8073 (MIT, Copyright (c) 2026
 * pectin contributors), which shows the copy as such a disk and takes it away once it was
 * read. The code here is ours.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 *
 * SPDX-License-Identifier: MIT
 */
#include "IOBlockStorageDevice.h"
#include "dtv_paniclog.h"

#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

/* --- Apple types we call, declared minimally -----------------------------------------------
 * No exported header declares IOStorageFamily's IOStorage, IOStorageCompletion or
 * IOStorageAttributes, so they are declared here with Apple's mangled symbol as the asm
 * label, as DtvUSBBlock.cpp declares them: the placer of tools/prelink binds the reference
 * by that name. The one symbol below is N_EXT in the collection's
 * com.apple.iokit.IOStorageFamily. */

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

enum {
	kDtvBlocks = DTV_PANICLOG_BLOCKS, /* 2048 blocks of 512 bytes: 1 MiB */
	/* The disk goes this long after it was read to its end: DumpPanic still asks for
	 * the block size after its last read. */
	kDtvWithdrawSeconds = 5,
	/* How long the root's media has to come before the disk is published all the
	 * same. The kernel's own wait has no end; a board that is not booting loses
	 * nothing here. */
	kDtvRootSeconds = 120,
};

/* The log was given to macOS in this start. IOResources is matched again after the disk has
 * gone, and a second driver would show the same log once more (seen in the emulator). */
static bool gDtvPanicLogShown = false;

/* A property of the device tree, of exactly size bytes, into out; false when the node
 * has no such property of that size. The tree is only read. */
static bool dtvReadProperty(IORegistryEntry *node, const char *name, void *out, unsigned int size)
{
	OSData *data = OSDynamicCast(OSData, node->copyProperty(name));
	bool read = data != nullptr && data->getLength() == size;

	if (read) {
		memcpy(out, data->getBytesNoCopy(), size);
	}
	if (data != nullptr) {
		data->release();
	}
	return read;
}

class DtvPanicLog : public IOBlockStorageDevice
{
	OSDeclareDefaultStructors(DtvPanicLog);

	IOLock *fLock = nullptr;	   /* the core's state and the bounce buffer */
	uint8_t *fLog = nullptr;	   /* the copy, DTV_PANICLOG_BYTES, read once */
	uint8_t *fBounce = nullptr;	   /* a read goes through it to the descriptor */
	thread_call_t fPublish = nullptr;  /* waits for the root, then registers the disk */
	thread_call_t fWithdraw = nullptr; /* ends the disk, kDtvWithdrawSeconds after */
	volatile bool fStopping = false;
	bool fRegistered = false;
	struct dtv_paniclog_progress fProgress = {};
	int fRoot = DTV_PANICLOG_ROOT_NONE;
	char fRootName[DTV_PANICLOG_ROOT_MAX] = {};

	static void publishTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static void withdrawTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	bool load();
	OSDictionary *rootMatching();
	void publish();
	void withdraw();

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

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
								  uint64_t, uint64_t, uint64_t,
								  uint64_t) APPLE_KEXT_OVERRIDE;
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

OSDefineMetaClassAndStructors(DtvPanicLog, IOBlockStorageDevice);

/* --- the copy ------------------------------------------------------------------------------- */

/* Reads the copy into memory of ours, and says what the boot names as its root. False
 * when there is no copy to show, which is the case at every start that follows a start
 * without a panic: nothing is logged then. */
bool DtvPanicLog::load()
{
	const IORegistryPlane *plane = IORegistryEntry::getPlane("IODeviceTree");
	IORegistryEntry *chosen =
	    plane != nullptr ? IORegistryEntry::fromPath("/chosen", plane) : nullptr;
	OSData *matching = nullptr;
	OSData *bootUuid = nullptr;
	IOMemoryDescriptor *descriptor = nullptr;
	IOMemoryMap *map = nullptr;
	uint8_t record[DTV_PANICLOG_RECORD_BYTES] = {};
	char rd[DTV_PANICLOG_ROOT_MAX] = {};
	uint64_t address;
	bool loaded = false;

	if (chosen == nullptr ||
	    !dtvReadProperty(chosen, "dtv-panic-log", record, sizeof(record)) ||
	    !dtv_paniclog_record_ok(record)) {
		goto out;
	}
	address = dtv_paniclog_record_address(record);
	matching = OSDynamicCast(OSData, chosen->copyProperty("root-matching"));
	bootUuid = OSDynamicCast(OSData, chosen->copyProperty("boot-uuid"));
	(void)PE_parse_boot_arg_str("rd", rd, sizeof(rd));
	fRoot = dtv_paniclog_root(
	    matching != nullptr ? (const uint8_t *)matching->getBytesNoCopy() : nullptr,
	    matching != nullptr ? matching->getLength() : 0u,
	    bootUuid != nullptr ? (const uint8_t *)bootUuid->getBytesNoCopy() : nullptr,
	    bootUuid != nullptr ? bootUuid->getLength() : 0u, rd, fRootName, sizeof(fRootName));

	/* The copy is RAM the kernel withholds: reached by its address, as the console
	 * frame is (DtvHvs.cpp), and read once. */
	descriptor =
	    IOMemoryDescriptor::withPhysicalAddress(address, DTV_PANICLOG_BYTES, kIODirectionIn);
	map = descriptor != nullptr ? descriptor->map(kIOMapReadOnly) : nullptr;
	if (map != nullptr) {
		fLog = (uint8_t *)IOMalloc(DTV_PANICLOG_BYTES);
	}
	if (map == nullptr || fLog == nullptr) {
		IOLog("dtv paniclog: the copy at 0x%llx could not be read\n",
		      (unsigned long long)address);
		goto out;
	}
	memcpy(fLog, (const void *)map->getAddress(), DTV_PANICLOG_BYTES);
	if (!dtv_paniclog_valid(fLog, nullptr)) {
		IOLog("dtv paniclog: the copy at 0x%llx holds no valid log: nothing is published\n",
		      (unsigned long long)address);
		goto out;
	}
	loaded = true;

out:
	if (map != nullptr) {
		map->release();
	}
	if (descriptor != nullptr) {
		descriptor->release();
	}
	if (bootUuid != nullptr) {
		bootUuid->release();
	}
	if (matching != nullptr) {
		matching->release();
	}
	if (chosen != nullptr) {
		chosen->release();
	}
	if (!loaded && fLog != nullptr) {
		IOFree(fLog, DTV_PANICLOG_BYTES);
		fLog = nullptr;
	}
	return loaded;
}

/* --- start ---------------------------------------------------------------------------------- */

bool DtvPanicLog::start(IOService *provider)
{
	struct dtv_paniclog_info info = {};
	uint32_t off = 0;

	if (PE_parse_boot_argn("dtvpaniclog", &off, sizeof(off)) && off == 0u) {
		IOLog("dtv paniclog: off (dtvpaniclog=0)\n");
		return false;
	}
	if (gDtvPanicLogShown) {
		return false;
	}
	if (!IOBlockStorageDevice::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		IOLog("dtv paniclog: no lock: off\n");
		return false;
	}
	dtv_paniclog_progress_init(&fProgress);
	if (!load()) {
		return false;
	}
	fBounce = (uint8_t *)IOMalloc(DTV_PANICLOG_BYTES);
	fPublish = thread_call_allocate(publishTrampoline, this);
	fWithdraw = thread_call_allocate(withdrawTrampoline, this);
	if (fBounce == nullptr || fPublish == nullptr || fWithdraw == nullptr) {
		IOLog("dtv paniclog: no memory or no thread call: off\n");
		return false;
	}
	(void)dtv_paniclog_valid(fLog, &info);
	IOLog("dtv paniclog: log of the last panic: %u bytes, checksum %s\n", info.panic_log_length,
	      dtv_paniclog_trim(fLog) ? "matches" : "differs");
	/* DumpPanic searches for this property. */
	setProperty("EmbeddedDeviceTypePanicLog", true);
	setProperty("Physical Interconnect", "Virtual");
	setProperty("Physical Interconnect Location", "Internal");
	thread_call_enter(fPublish);
	return true;
}

/* --- the root's media, then the disk -------------------------------------------------------- */

/* The dictionary the kernel itself waited on for its root, for the root this boot
 * names; null for one that is no disk, and for none. The caller releases it. */
OSDictionary *DtvPanicLog::rootMatching()
{
	OSDictionary *match = nullptr;
	OSDictionary *properties = nullptr;
	OSString *value = nullptr;

	switch (fRoot) {
	case DTV_PANICLOG_ROOT_UUID:
		match = IOService::serviceMatching("IOMedia");
		properties = OSDictionary::withCapacity(1);
		value = OSString::withCString(fRootName);
		if (match != nullptr && properties != nullptr && value != nullptr &&
		    properties->setObject("UUID", value) &&
		    match->setObject("IOPropertyMatch", properties)) {
			break;
		}
		OSSafeReleaseNULL(value);
		OSSafeReleaseNULL(properties);
		OSSafeReleaseNULL(match);
		break;
	case DTV_PANICLOG_ROOT_BOOT_UUID:
		match = IOService::serviceMatching("IOService");
		value = OSString::withCString(fRootName);
		if (match != nullptr && value != nullptr && match->setObject("boot-uuid", value)) {
			break;
		}
		OSSafeReleaseNULL(value);
		OSSafeReleaseNULL(match);
		break;
	case DTV_PANICLOG_ROOT_BSD_NAME:
		match = IOBSDNameMatching(fRootName);
		break;
	default:
		break; /* the root is no disk, or the boot names none */
	}
	OSSafeReleaseNULL(value);
	OSSafeReleaseNULL(properties);
	return match;
}

void DtvPanicLog::publishTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvPanicLog *>(param0)->publish();
}

void DtvPanicLog::publish()
{
	OSDictionary *match;

	if (fStopping) {
		return;
	}
	if (fRoot == DTV_PANICLOG_ROOT_NONE) {
		IOLog("dtv paniclog: the boot names no root device: the log is not published\n");
		return;
	}
	match = rootMatching();
	if (match != nullptr) {
		IOService *root;

		/* The kernel waited on this before it mounted the root
		 * (IOFindBSDRoot): when it answers, the startup disk has its BSD name.
		 * The wait is a count of nanoseconds, not a deadline. */
		root = IOService::waitForMatchingService(match, kDtvRootSeconds * NSEC_PER_SEC);
		match->release();
		if (root != nullptr) {
			root->release();
		} else {
			IOLog(
			    "dtv paniclog: the root device did not come in %u s: published all the "
			    "same\n",
			    kDtvRootSeconds);
		}
	} else if (fRoot != DTV_PANICLOG_ROOT_NO_DISK) {
		/* The dictionary of the root could not be made: nothing is waited for,
		 * and nothing is published ahead of the startup disk. */
		IOLog("dtv paniclog: no matching for the root device: the log is not published\n");
		return;
	}
	IOLockLock(fLock);
	if (fStopping || fRegistered) {
		IOLockUnlock(fLock);
		return;
	}
	fRegistered = true;
	IOLockUnlock(fLock);
	IOLog("dtv paniclog: published: a disk of 1 MiB, read-only, EmbeddedDeviceTypePanicLog\n");
	registerService();
}

void DtvPanicLog::withdrawTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvPanicLog *>(param0)->withdraw();
}

void DtvPanicLog::withdraw()
{
	if (!fStopping) {
		IOLog("dtv paniclog: the log was read to its end: the disk goes away\n");
		gDtvPanicLogShown = true;
		terminate(0);
	}
}

/* --- stop, free ----------------------------------------------------------------------------- */

void DtvPanicLog::stop(IOService *provider)
{
	/* Said under the lock a read holds when it enters the withdrawal: once this
	 * is seen, no read enters it again, and what was entered is cancelled. */
	if (fLock != nullptr) {
		IOLockLock(fLock);
	}
	fStopping = true;
	if (fLock != nullptr) {
		IOLockUnlock(fLock);
	}
	if (fPublish != nullptr) {
		(void)thread_call_cancel_wait(fPublish);
	}
	if (fWithdraw != nullptr) {
		(void)thread_call_cancel_wait(fWithdraw);
	}
	IOBlockStorageDevice::stop(provider);
}

void DtvPanicLog::free()
{
	if (fPublish != nullptr) {
		thread_call_free(fPublish);
	}
	if (fWithdraw != nullptr) {
		thread_call_free(fWithdraw);
	}
	if (fBounce != nullptr) {
		IOFree(fBounce, DTV_PANICLOG_BYTES);
	}
	if (fLog != nullptr) {
		IOFree(fLog, DTV_PANICLOG_BYTES);
	}
	if (fLock != nullptr) {
		IOLockFree(fLock);
	}
	IOBlockStorageDevice::free();
}

/* --- The slots of IOBlockStorageDevice ------------------------------------------------------- */

uint64_t DtvPanicLog::__kexthdr_pure_272_doEjectMedia(uint64_t, uint64_t, uint64_t, uint64_t,
						      uint64_t, uint64_t, uint64_t)
{
	/* slot 272, IOBlockStorageDevice::doEjectMedia(): the disk is not ejectable. */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvPanicLog::__kexthdr_pure_273_doFormatMedia(uint64_t, uint64_t, uint64_t, uint64_t,
						       uint64_t, uint64_t, uint64_t)
{
	/* slot 273, IOBlockStorageDevice::doFormatMedia(unsigned long long). */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvPanicLog::__kexthdr_pure_274_doGetFormatCapacities(uint64_t a1, uint64_t a2, uint64_t,
							       uint64_t, uint64_t, uint64_t,
							       uint64_t)
{
	/* slot 274, IOBlockStorageDevice::doGetFormatCapacities(unsigned long long*,
	 * unsigned int) const: one capacity, the size of the copy in bytes. */
	if (a1 != 0 && a2 != 0) {
		*(uint64_t *)a1 = DTV_PANICLOG_BYTES;
		return 1;
	}
	return 0;
}

uint64_t DtvPanicLog::__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					 uint64_t)
{
	/* slot 276, IOBlockStorageDevice::doSynchronizeCache(): nothing to flush. */
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_277_getVendorString(uint64_t, uint64_t, uint64_t, uint64_t,
							 uint64_t, uint64_t, uint64_t)
{
	/* slot 277, IOBlockStorageDevice::getVendorString(). */
	return (uint64_t)"DarwinTV";
}

uint64_t DtvPanicLog::__kexthdr_pure_278_getProductString(uint64_t, uint64_t, uint64_t, uint64_t,
							  uint64_t, uint64_t, uint64_t)
{
	/* slot 278, IOBlockStorageDevice::getProductString(). */
	return (uint64_t)"Panic Log";
}

uint64_t DtvPanicLog::__kexthdr_pure_279_getRevisionString(uint64_t, uint64_t, uint64_t, uint64_t,
							   uint64_t, uint64_t, uint64_t)
{
	/* slot 279, IOBlockStorageDevice::getRevisionString(). */
	return (uint64_t)"1.0";
}

uint64_t DtvPanicLog::__kexthdr_pure_280_getAdditionalDeviceInfoString(uint64_t, uint64_t, uint64_t,
								       uint64_t, uint64_t, uint64_t,
								       uint64_t)
{
	/* slot 280, IOBlockStorageDevice::getAdditionalDeviceInfoString(): none. */
	return 0;
}

uint64_t DtvPanicLog::__kexthdr_pure_281_reportBlockSize(uint64_t a1, uint64_t, uint64_t, uint64_t,
							 uint64_t, uint64_t, uint64_t)
{
	/* slot 281, IOBlockStorageDevice::reportBlockSize(unsigned long long*). */
	if (a1 != 0) {
		*(uint64_t *)a1 = DTV_PANICLOG_BLOCK;
	}
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_282_reportEjectability(uint64_t a1, uint64_t, uint64_t,
							    uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 282, IOBlockStorageDevice::reportEjectability(bool*): not ejectable. */
	if (a1 != 0) {
		*(bool *)a1 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_284_reportMaxValidBlock(uint64_t a1, uint64_t, uint64_t,
							     uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 284, IOBlockStorageDevice::reportMaxValidBlock(unsigned long long*): the last
	 * block of the copy, in blocks of the reported block size. */
	if (a1 != 0) {
		*(uint64_t *)a1 = kDtvBlocks - 1;
	}
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_285_reportMediaState(uint64_t a1, uint64_t a2, uint64_t,
							  uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 285, IOBlockStorageDevice::reportMediaState(bool*, bool*): the copy is
	 * always there, and nothing changed. */
	if (a1 != 0) {
		*(bool *)a1 = true;
	}
	if (a2 != 0) {
		*(bool *)a2 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_287_reportRemovability(uint64_t a1, uint64_t, uint64_t,
							    uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 287, IOBlockStorageDevice::reportRemovability(bool*): not removable. */
	if (a1 != 0) {
		*(bool *)a1 = false;
	}
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_288_reportWriteProtection(uint64_t a1, uint64_t, uint64_t,
							       uint64_t, uint64_t, uint64_t,
							       uint64_t)
{
	/* slot 288, IOBlockStorageDevice::reportWriteProtection(bool*): read-only. */
	if (a1 != 0) {
		*(bool *)a1 = true;
	}
	return kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_pure_291_doAsyncReadWrite(uint64_t a1, uint64_t a2, uint64_t a3,
							  uint64_t a4, uint64_t a5, uint64_t,
							  uint64_t)
{
	/* slot 291, IOBlockStorageDevice::doAsyncReadWrite(IOMemoryDescriptor*, unsigned
	 * long long block, unsigned long long count, IOStorageAttributes*,
	 * IOStorageCompletion*): block and count are in blocks of the reported block size.
	 * A read is a kIODirectionIn buffer, a write a kIODirectionOut one. The copy is in
	 * memory, so the transfer is done here and now and the completion is called before
	 * this returns: nothing of the disk is ever in flight, and the disk may go as soon
	 * as it was read to its end. kIOReturnSuccess means the completion was called; an
	 * error means it was not. */
	IOMemoryDescriptor *buffer = (IOMemoryDescriptor *)a1;
	IOStorageCompletion *completion = (IOStorageCompletion *)a5;
	IOByteCount bytes;
	IOByteCount done;
	IODirection direction;
	IOReturn prepared;
	int rc;
	bool finished = false; /* said by the core: this read completed the disk */
	bool write;

	(void)a4; /* the attributes: none is read */
	if (buffer == nullptr || completion == nullptr || completion->action == nullptr ||
	    a3 == 0 || fLog == nullptr) {
		return (uint64_t)kIOReturnBadArgument;
	}
	direction = buffer->getDirection();
	write = direction == kIODirectionOut;
	if (!write && direction != kIODirectionIn) {
		return (uint64_t)kIOReturnBadArgument;
	}
	bytes = a3 * DTV_PANICLOG_BLOCK;
	if (buffer->getLength() < bytes) {
		return (uint64_t)kIOReturnBadArgument;
	}
	/* The core refuses the write, and a read past the end: the completion is not
	 * called, as for a bad argument. */
	prepared = buffer->prepare(direction);
	if (prepared != kIOReturnSuccess) {
		return (uint64_t)prepared;
	}
	/* One reader at a time: they share the bounce buffer and the core's state.
	 * The withdrawal is entered here, under the lock that stop() takes to say
	 * it is stopping, with the read that completed the disk: a read that has
	 * passed the test enters the call before stop() cancels it, and one that
	 * comes after finds the flag. So the call never runs after free(). */
	IOLockLock(fLock);
	rc = dtv_paniclog_transfer(&fProgress, fLog, a2, a3, write, fBounce, &finished);
	if (finished && !fStopping) {
		uint64_t deadline = 0;

		clock_interval_to_deadline(kDtvWithdrawSeconds, kSecondScale, &deadline);
		(void)thread_call_enter_delayed(fWithdraw, deadline);
	}
	IOLockUnlock(fLock);
	if (rc != DTV_PANICLOG_OK) {
		buffer->complete(direction);
		return (uint64_t)(rc == DTV_PANICLOG_EREADONLY ? kIOReturnNotPermitted
							       : kIOReturnBadArgument);
	}
	done = buffer->writeBytes(0, fBounce, bytes);
	buffer->complete(direction);
	/* The completion outside the lock: it may call back into the disk. It is
	 * called before this returns, so the disk stays whole until every read of
	 * it has ended when the withdrawal comes. */
	IOStorage::complete(completion, done == bytes ? kIOReturnSuccess : kIOReturnIOError, done);
	return (uint64_t)kIOReturnSuccess;
}

uint64_t DtvPanicLog::__kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					 uint64_t)
{
	/* slot 296, IOBlockStorageDevice::doSynchronize(unsigned long long, unsigned long
	 * long, unsigned int): the flush of 27.2.1's IOBlockStorageDevice, the same
	 * nothing as doSynchronizeCache. */
	return __kexthdr_slot_276(0, 0, 0, 0, 0, 0, 0);
}
