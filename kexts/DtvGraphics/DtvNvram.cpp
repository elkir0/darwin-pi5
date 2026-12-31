/*
 * DtvNvram: the NVRAM of macOS kept on the disk. The IONVRAMController shell of the core
 * dtv_nvram.c (see dtv_nvram.h): it starts from /chosen/dtv-nvram-banks, answers the reads and
 * the writes of macOS from memory, and writes what changed back to nvram.bin, on the FAT32
 * partition BOOT of the disk macOS starts from (kexts/README.md, docs/boot-flow.md).
 *
 * macOS reads its NVRAM variables once, from nvram-proxy-data, before any driver runs: the
 * bootloader (bootloader/src/nvram.c) puts there the newest whole bank of the file the firmware
 * loaded behind the payload.  What this driver adds is the other half: a variable macOS sets
 * (Lockdown Mode, what `nvram` writes) is written to the file, so the next start has it.
 *
 * The controller is registered the way a flash chip's would be:
 * IONVRAMController::registerService() hands it to IODTNVRAM
 * (IOPlatformExpert::registerNVRAMController), which reads the header of each bank through select()
 * and read() (IONVRAMCHRPHandler::setController() -> findCurrentBank()) and then publishes the
 * resource IONVRAM.  From then on xnu saves with select(), eraseBank(), write() of the whole bank
 * and sync() (IONVRAMCHRPHandler::serializeVariables()), in that order. The slots are the
 * placeholders of the header tools/kexthdr generates: a subclass overrides them under their
 * generated names, with the generic seven-argument signature.
 *
 * The disk is reached through IOKit's storage layer, so that USB, NVMe, virtio and a disk of
 * Apple's own USB stack are all alike.  The root is mounted from a volume of APFS ("disk2s1"),
 * whose disk is one that APFS makes: the real one is the last IOMedia below the storage driver, up
 * from that volume in the registry ("disk0").  Its first partition ("disk0s1") is an IOMedia too,
 * and this reads and writes it with IOStorage::read(), write() and synchronize().
 *
 * It is never opened through /dev: macOS unmounts /dev when it stops, before the last save of the
 * NVRAM (PESyncNVRAM() in IOPMrootDomain::handlePlatformHaltRestart()).  A device of /dev that a
 * driver holds open stops that unmount for ever, and one that is closed cannot be opened again (a
 * board that never restarted, 2026-12-30).  The partition is open for the time of a read or a write
 * only: a person can mount BOOT, and while it is mounted for writing the save waits.
 *
 * Everything that touches the disk runs on a thread call of the driver's own, never on the
 * caller's, and under no lock the disk path may need: the lock here guards the banks and a few
 * fields, and is never held across a call of the core that goes to the disk.
 *
 * Nothing reaches the disk but whole sectors inside the clusters of nvram.bin, and only once the
 * file was found to hold the banks this start was handed (another disk's file, or one replaced
 * while macOS ran, is left alone for good).  The bank that is not the current one is written
 * first and whole, then flushed: a power cut at any moment leaves one whole bank.
 *
 * Boot argument dtvnvram: absent or 1, on; 0, off and nothing is registered.  Without
 * /chosen/dtv-nvram-banks (a tree packed before the file existed) the driver is off and the NVRAM
 * lasts until the next restart, as before.  One line of the log at each change of state, prefix
 * "dtv nvram: "; never the value of a variable.
 *
 * The core is C11 with no kernel header, tested on the host over the fake disk of
 * tests/dtv_nvram_host.c (tests/test_dtv_nvram.py); this file is the IOKit around it.  Apple's
 * IONVRAMController (a class of the kernel, iokit/Families/IONVRAM/) is declared by the header
 * tools/kexthdr generates into build/kexts/gen/IONVRAMController.h at build time (ADR 0020): 277
 * slots in macOS 27.2.1's collection kc-vma2-27.2.1.bin, its own from 272 (sync, select,
 * eraseBank), read and write pure (275, 276).
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is
 * empty (ADR 0020).
 *
 * SPDX-License-Identifier: MIT
 */
#include "DtvPlatform.h"
#include "IONVRAMController.h"
#include "dtv_nvram.h"

#include <IOKit/IOBSD.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOMedia.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/mount.h>
#include <sys/vnode.h>

/* clang-format off */
/* The time a shutdown waits for what is pending: a dead disk never holds it for longer. */
#define DTV_NVRAM_SHUTDOWN_MS 5000u
/* The disk is looked for again while it is not there, this often and this many times at most
 * (the root is mounted a moment after this starts; a USB disk may take longer to answer). */
#define DTV_NVRAM_RETRY_MS 1000u
#define DTV_NVRAM_RETRIES 120u
/* A save while BOOT is mounted for writing is tried again this often, and when macOS stops. */
#define DTV_NVRAM_BUSY_MS 5000u
#define DTV_NVRAM_BUSY_STOP_MS 100u
/* The most one transfer carries, and how its buffer is aligned: a page of the kernel. */
#define DTV_NVRAM_TRANSFER (DTV_NVRAM_MAX_CLUSTER_SECTORS * DTV_NVRAM_SECTOR)
#define DTV_NVRAM_ALIGN 16384u
/* clang-format on */

class DtvNvram : public IONVRAMController
{
	OSDeclareDefaultStructors(DtvNvram);

	/* fLock guards the banks (through the core) and fForce: never held across
	 * a call that goes to the disk, which is the disk path's own ground. */
	IOLock *fLock = nullptr;
	thread_call_t fWork = nullptr; /* the worker: all that touches the disk runs on it */
	uint8_t *fScratch = nullptr;   /* one sector, the worker's own */
	bool fStopping = false;	       /* set by stop(): the worker runs no more */
	bool fForce = false;	       /* the next write is not kept for the second (a shutdown) */
	uint32_t fTries = 0;	       /* how many times the disk was looked for */
	struct dtv_nvram_state fCore;
	uint8_t *fHanded = nullptr; /* the four buffers of the core, DTV_NVRAM_FILE_BYTES each */
	uint8_t *fBanks = nullptr;
	uint8_t *fStored = nullptr;
	uint8_t *fOut = nullptr;

	static void workTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	int findPartition();
	void forgetPartition();
	void lookForDisk();
	void kick(uint32_t laterMs);
	void work();
	bool waitUntilWritten(uint32_t limitMs);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	/* slot 272: IONVRAMController::sync() */
	uint64_t __kexthdr_slot_272(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE;
	/* slot 273: IONVRAMController::select(unsigned int) */
	uint64_t __kexthdr_slot_273(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE;
	/* slot 274: IONVRAMController::eraseBank() */
	uint64_t __kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE;
	/* slot 275: pure; IONVRAMController::read(IOByteCount, UInt8*, IOByteCount) */
	uint64_t __kexthdr_pure_275(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE;
	/* slot 276: pure; IONVRAMController::write(IOByteCount, UInt8*, IOByteCount) */
	uint64_t __kexthdr_pure_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				    uint64_t) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvNvram, IONVRAMController);

/* --- The ops the core sees: whole sectors of the partition, on the worker ------------------- */

/* What the core is given as its context: the start partition, the worker's alone. */
struct DtvNvramDisk {
	IOMedia *media;	   /* with a reference, once it was found */
	IOService *client; /* who opens it: this driver */
	uint8_t *buffer;   /* DTV_NVRAM_TRANSFER bytes: what a transfer carries */
};

static uint32_t nvramNowMs(void *ctx)
{
	uint64_t ns = 0;

	(void)ctx;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ull);
}

/* The core's lines: each already begins with "dtv nvram: ". */
static void nvramLog(void *ctx, const char *fmt, ...)
{
	va_list ap;
	char line[256];

	(void)ctx;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("%s\n", line);
}

/* One transfer of whole sectors from the first of the partition, on the worker, which has the
 * partition open.  The direction is the descriptor's: the storage drivers read it there. */
static int nvramTransfer(DtvNvramDisk *disk, bool write, uint64_t sector, uint32_t count,
			 void *buffer)
{
	uint32_t bytes = count * DTV_NVRAM_SECTOR;
	IOMemoryDescriptor *memory;
	UInt64 done = 0;
	IOReturn rc;

	if (disk->media == nullptr || count == 0u || count > DTV_NVRAM_MAX_CLUSTER_SECTORS ||
	    sector > UINT64_MAX / DTV_NVRAM_SECTOR) {
		return DTV_NVRAM_EINVAL;
	}
	if (write) {
		memcpy(disk->buffer, buffer, bytes);
	}
	memory = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)disk->buffer, bytes,
						      write ? kIODirectionOut : kIODirectionIn,
						      kernel_task);
	if (memory == nullptr) {
		return DTV_NVRAM_EIO;
	}
	rc = memory->prepare();
	if (rc == kIOReturnSuccess) {
		rc = write ? disk->media->write(disk->client, sector * DTV_NVRAM_SECTOR, memory,
						nullptr, &done)
			   : disk->media->read(disk->client, sector * DTV_NVRAM_SECTOR, memory,
					       nullptr, &done);
		(void)memory->complete();
	}
	memory->release();
	if (rc != kIOReturnSuccess || done != bytes) {
		return DTV_NVRAM_EIO;
	}
	if (!write) {
		memcpy(buffer, disk->buffer, bytes);
	}
	return DTV_NVRAM_OK;
}

static int nvramRead(void *ctx, uint64_t sector, uint32_t count, void *buffer)
{
	return nvramTransfer(static_cast<DtvNvramDisk *>(ctx), false, sector, count, buffer);
}

static int nvramWrite(void *ctx, uint64_t sector, uint32_t count, const void *buffer)
{
	return nvramTransfer(static_cast<DtvNvramDisk *>(ctx), true, sector, count,
			     const_cast<void *>(buffer));
}

/* What was written reaches the disk, as far as the disk can say: the storage driver's own
 * synchronize (doSynchronizeCache), the one a flushed file gets. */
static int nvramFlush(void *ctx)
{
	DtvNvramDisk *disk = static_cast<DtvNvramDisk *>(ctx);

	if (disk->media == nullptr) {
		return DTV_NVRAM_EINVAL;
	}
	return disk->media->synchronize(disk->client, 0, 0, 0) == kIOReturnSuccess ? DTV_NVRAM_OK
										   : DTV_NVRAM_EIO;
}

static const struct dtv_nvram_ops kNvramOps = {nvramRead, nvramWrite, nvramFlush, nvramLog};
static DtvNvramDisk gNvramDisk;

/* --- The start partition of the disk the root is on ------------------------------------------ */

/* The volume the root is mounted from, as the registry has it ("disk4s1"), with a reference; null
 * when the root is not mounted yet, or not from a disk of BSD's (a memory device, the network). */
static IOService *rootVolume()
{
	vnode_t root = vfs_rootvnode();
	struct vfsstatfs *stat;
	const char *from;
	OSDictionary *match;
	IOService *volume = nullptr;

	if (root == NULLVP) {
		return nullptr;
	}
	stat = vfs_statfs(vnode_mount(root));
	from = stat != nullptr ? stat->f_mntfromname : "";
	if (strncmp(from, "/dev/", 5) == 0) {
		from += 5;
	}
	if (strncmp(from, "disk", 4) == 0) {
		match = IOBSDNameMatching(from);
		if (match != nullptr) {
			volume = IOService::copyMatchingService(match);
			match->release();
		}
	}
	vnode_put(root);
	return volume;
}

/*
 * The BSD name of the first partition of the disk macOS starts from, in out (size bytes).  APFS
 * makes a disk of its own for each container, and the root is a volume of one: the disk with the
 * partitions is the last IOMedia on the way up to the storage driver.
 */
static bool bootPartition(char *out, size_t size)
{
	IOService *volume = rootVolume();
	IOService *disk = nullptr;
	OSString *name;
	bool found = false;

	for (IOService *up = volume; up != nullptr; up = up->getProvider()) {
		if (up->metaCast("IOBlockStorageDriver") != nullptr) {
			break;
		}
		if (up->metaCast("IOMedia") != nullptr) {
			disk = up;
		}
	}
	name =
	    disk != nullptr ? OSDynamicCast(OSString, disk->getProperty(kIOBSDNameKey)) : nullptr;
	if (name != nullptr && name->getLength() + 3u <= size) {
		snprintf(out, size, "%ss1", name->getCStringNoCopy());
		found = true;
	}
	OSSafeReleaseNULL(volume);
	return found;
}

/* The worker's: finds the start partition and gives it to the core.  DTV_NVRAM_OK when the file is
 * ours, or what the core answered; a disk that did not answer is no verdict. */
int DtvNvram::findPartition()
{
	char name[16] = {};
	OSDictionary *match;
	IOService *service;
	uint64_t blocks;
	uint32_t block_size;
	int err;

	if (!bootPartition(name, sizeof(name))) {
		return DTV_NVRAM_EAGAIN; /* no root yet, or none on a disk */
	}
	match = IOBSDNameMatching(name);
	service = match != nullptr ? IOService::copyMatchingService(match) : nullptr;
	OSSafeReleaseNULL(match);
	if (service == nullptr || service->metaCast("IOMedia") == nullptr) {
		OSSafeReleaseNULL(service);
		return DTV_NVRAM_EAGAIN;
	}
	gNvramDisk.media = static_cast<IOMedia *>(service);
	/* The core writes 512-byte sectors, and a disk of another sector size is not one it can
	 * find the file on. */
	block_size = (uint32_t)gNvramDisk.media->getPreferredBlockSize();
	if (block_size != DTV_NVRAM_SECTOR) {
		IOLog("dtv nvram: %s has sectors of %u bytes, not %u: off for this start\n", name,
		      block_size, DTV_NVRAM_SECTOR);
		forgetPartition();
		return DTV_NVRAM_ENOENT;
	}
	blocks = gNvramDisk.media->getSize() / DTV_NVRAM_SECTOR;
	if (blocks > UINT32_MAX) {
		blocks = UINT32_MAX;
	}
	if (!gNvramDisk.media->open(this, 0, kIOStorageAccessReader)) {
		forgetPartition();
		return DTV_NVRAM_EIO;
	}
	err = dtv_nvram_attach_disk(&fCore, 0u, (uint32_t)blocks, fScratch);
	gNvramDisk.media->close(this);
	if (err != DTV_NVRAM_OK) {
		/* Not ours, not there, or the disk did not answer: the core said which, in a
		 * line.  A disk that did not answer is looked in again. */
		forgetPartition();
		return err;
	}
	IOLog("dtv nvram: the start partition is %s\n", name);
	return DTV_NVRAM_OK;
}

void DtvNvram::forgetPartition()
{
	OSSafeReleaseNULL(gNvramDisk.media);
}

/* --- The worker ------------------------------------------------------------------------------ */

void DtvNvram::workTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvNvram *>(param0)->work();
}

/* The worker, at each run: the disk is looked for if it is not there yet, then what macOS saved
 * is written, when the second of the last write has passed or at once when the system stops.
 * A write that waits brings the worker back when it may go.  The banks are copied under the lock
 * and the copy is written: macOS may save again while the disk takes its time. */
void DtvNvram::work()
{
	uint32_t wait = 0;
	bool force;
	bool dirty;
	int rc;

	if (fStopping) {
		return;
	}
	lookForDisk();
	IOLockLock(fLock);
	force = fForce;
	dirty = dtv_nvram_snapshot(&fCore);
	IOLockUnlock(fLock);
	if (dirty && fCore.file_state == DTV_NVRAM_FILE_OPEN) {
		if (!gNvramDisk.media->open(this, 0, kIOStorageAccessReaderWriter)) {
			/* Somebody has it open for writing, a mounted BOOT: later.  When macOS
			 * stops, waitUntilWritten() brings the worker back. */
			if (force) {
				IOSleep(DTV_NVRAM_BUSY_STOP_MS);
			} else {
				kick(DTV_NVRAM_BUSY_MS);
			}
		} else {
			/* An answer that is an error was said by the core, and the file is then
			 * not written to any more. */
			rc = dtv_nvram_sync(&fCore, nvramNowMs(nullptr), force, &wait, fScratch);
			gNvramDisk.media->close(this);
			if (rc == DTV_NVRAM_EAGAIN) {
				kick(wait);
			}
		}
	}
	IOLockLock(fLock);
	IOLockWakeup(fLock, this, false);
	IOLockUnlock(fLock);
}

/* The worker again in laterMs, for a write that waits for the second of the last one. */
void DtvNvram::kick(uint32_t laterMs)
{
	uint64_t deadline = 0;

	clock_interval_to_deadline(laterMs, kMillisecondScale, &deadline);
	thread_call_enter_delayed(fWork, deadline);
}

/* The disk is looked for while it is not there: the root is mounted a moment after this driver
 * starts, and a USB disk may answer later still. */
void DtvNvram::lookForDisk()
{
	int rc;

	if (fCore.disk_attached) {
		return;
	}
	if (fTries >= DTV_NVRAM_RETRIES) {
		return; /* said once */
	}
	rc = findPartition();
	if (rc == DTV_NVRAM_OK) {
		return;
	}
	if (rc == DTV_NVRAM_EBADMSG || rc == DTV_NVRAM_ENOENT) {
		return; /* a file that is not ours, or none: the core said which, once */
	}
	if (++fTries >= DTV_NVRAM_RETRIES) {
		IOLog("dtv nvram: the start partition did not answer in %u tries: nothing is "
		      "written\n",
		      fTries);
		return;
	}
	kick(DTV_NVRAM_RETRY_MS);
}

/* Has the worker write what is pending, whatever the time since the last write, and waits for it,
 * at most limitMs.  True when nothing is pending any more, or nothing can be written. */
bool DtvNvram::waitUntilWritten(uint32_t limitMs)
{
	uint64_t deadline = 0;
	bool pending;

	clock_interval_to_deadline(limitMs, kMillisecondScale, &deadline);
	IOLockLock(fLock);
	fForce = true;
	while ((pending = fCore.file_state == DTV_NVRAM_FILE_OPEN && dtv_nvram_dirty(&fCore))) {
		thread_call_enter(fWork);
		if (IOLockSleepDeadline(fLock, this, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
			pending = dtv_nvram_dirty(&fCore);
			break;
		}
	}
	IOLockUnlock(fLock);
	return !pending;
}

/* --- start, stop, shutdown ------------------------------------------------------------------- */

bool DtvNvram::start(IOService *provider)
{
	struct {
		OSData *banks;
		OSData *current;
	} tree = {};
	IORegistryEntry *chosen = nullptr;
	uint32_t current = 0;
	char text[16] = {};
	bool off = false;

	/* ON BY DEFAULT: absent or 1.  "0" starts nothing and registers nothing. */
	if (PE_parse_boot_arg_str("dtvnvram", text, sizeof(text)) && strcmp(text, "0") == 0) {
		IOLog("dtv nvram: dtvnvram=0: off\n");
		return false;
	}
	chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (chosen != nullptr) {
		tree.banks = OSDynamicCast(OSData, chosen->copyProperty("dtv-nvram-banks"));
		tree.current = OSDynamicCast(OSData, chosen->copyProperty("nvram-current-bank"));
		chosen->release();
	}
	if (tree.banks == nullptr || tree.banks->getLength() != DTV_NVRAM_FILE_BYTES) {
		/* A tree packed before nvram.bin existed: off, and the NVRAM lasts until the
		 * next restart, as before. */
		IOLog("dtv nvram: no /chosen/dtv-nvram-banks of %u bytes: off, changes last until "
		      "the next start\n",
		      DTV_NVRAM_FILE_BYTES);
		off = true;
	}
	if (tree.current != nullptr && tree.current->getLength() == sizeof(current)) {
		memcpy(&current, tree.current->getBytesNoCopy(), sizeof(current));
	}
	OSSafeReleaseNULL(tree.current);
	if (off) {
		OSSafeReleaseNULL(tree.banks);
		return false;
	}
	if (!IONVRAMController::start(provider)) {
		OSSafeReleaseNULL(tree.banks);
		return false;
	}
	fHanded = static_cast<uint8_t *>(IOMallocData(DTV_NVRAM_FILE_BYTES));
	fBanks = static_cast<uint8_t *>(IOMallocData(DTV_NVRAM_FILE_BYTES));
	fStored = static_cast<uint8_t *>(IOMallocData(DTV_NVRAM_FILE_BYTES));
	fOut = static_cast<uint8_t *>(IOMallocData(DTV_NVRAM_FILE_BYTES));
	fScratch = static_cast<uint8_t *>(IOMallocData(DTV_NVRAM_SECTOR));
	gNvramDisk.client = this;
	gNvramDisk.buffer =
	    static_cast<uint8_t *>(IOMallocAligned(DTV_NVRAM_TRANSFER, DTV_NVRAM_ALIGN));
	fLock = IOLockAlloc();
	fWork = thread_call_allocate(workTrampoline, this);
	if (fHanded == nullptr || fBanks == nullptr || fStored == nullptr || fOut == nullptr ||
	    fScratch == nullptr || gNvramDisk.buffer == nullptr || fLock == nullptr ||
	    fWork == nullptr) {
		IOLog("dtv nvram: no memory or no thread call: off\n");
		OSSafeReleaseNULL(tree.banks);
		return false;
	}
	memcpy(fHanded, tree.banks->getBytesNoCopy(), DTV_NVRAM_FILE_BYTES);
	OSSafeReleaseNULL(tree.banks);
	/* The current bank is the one the bootloader chose, by xnu's rule (findCurrentBank()),
	 * which the core applies again to the same banks. */
	if (dtv_nvram_start(&fCore, &kNvramOps, &gNvramDisk, fHanded, fBanks, fStored, fOut,
			    current) != DTV_NVRAM_OK ||
	    dtv_nvram_newest(fBanks) != (int)current) {
		IOLog("dtv nvram: the banks of the tree are not two whole or blank ones: off\n");
		return false;
	}
	/* In the power plane, so that systemWillShutdown comes at a power off. */
	joinPMtree(this);
	IOLog("dtv nvram: on, bank %u, generation %u\n", current,
	      dtv_nvram_generation(fBanks + current * DTV_NVRAM_BANK_BYTES));
	/* The disk is looked for from the worker, never from here: start() runs on the matching
	 * thread that brings the root disk up. */
	thread_call_enter(fWork);
	/* IONVRAMController::registerService() hands this to the platform expert, and
	 * BCM2712PlatformExpert to the IODTNVRAM of /options (kernel patch 0264): without that
	 * patch macOS saves nothing here. */
	registerService(0);
	return true;
}

void DtvNvram::stop(IOService *provider)
{
	fStopping = true;
	if (fWork != nullptr) {
		(void)thread_call_cancel_wait(fWork);
	}
	forgetPartition();
	IONVRAMController::stop(provider);
}

void DtvNvram::free(void)
{
	if (fWork != nullptr) {
		(void)thread_call_free(fWork);
		fWork = nullptr;
	}
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	if (fHanded != nullptr) {
		IOFreeData(fHanded, DTV_NVRAM_FILE_BYTES);
	}
	if (fBanks != nullptr) {
		IOFreeData(fBanks, DTV_NVRAM_FILE_BYTES);
	}
	if (fStored != nullptr) {
		IOFreeData(fStored, DTV_NVRAM_FILE_BYTES);
	}
	if (fOut != nullptr) {
		IOFreeData(fOut, DTV_NVRAM_FILE_BYTES);
	}
	if (fScratch != nullptr) {
		IOFreeData(fScratch, DTV_NVRAM_SECTOR);
		if (gNvramDisk.buffer != nullptr) {
			IOFreeAligned(gNvramDisk.buffer, DTV_NVRAM_TRANSFER);
			gNvramDisk.buffer = nullptr;
		}
	}
	fHanded = fBanks = fStored = fOut = fScratch = nullptr;
	IONVRAMController::free();
}

void DtvNvram::systemWillShutdown(IOOptionBits specifier)
{
	/* What is pending is written first, on the worker, and this waits for it for at most
	 * DTV_NVRAM_SHUTDOWN_MS: a dead disk never holds the shutdown for longer. */
	if (fWork != nullptr && !waitUntilWritten(DTV_NVRAM_SHUTDOWN_MS)) {
		IOLog("dtv nvram: the disk did not answer in %u ms at shutdown: what was pending "
		      "is not saved\n",
		      DTV_NVRAM_SHUTDOWN_MS);
	}
	IONVRAMController::systemWillShutdown(specifier);
}

/* --- What xnu asks of its controller --------------------------------------------------------- */

/* slot 272, sync(): xnu's serializeVariables() ends with it and does not wait for the answer.
 * The write goes from the worker, so that the caller's thread is never held by the disk. */
uint64_t DtvNvram::__kexthdr_slot_272(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				      uint64_t)
{
	if (fLock == nullptr || fWork == nullptr || fStopping) {
		return (uint64_t)kIOReturnNotReady;
	}
	thread_call_enter(fWork);
	return (uint64_t)kIOReturnSuccess;
}

/* slot 273, select(bank): the bank the following erase and write are for. */
uint64_t DtvNvram::__kexthdr_slot_273(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				      uint64_t)
{
	uint32_t bank = (uint32_t)a1;
	int rc;

	IOLockLock(fLock);
	rc = dtv_nvram_select_bank(&fCore, bank);
	IOLockUnlock(fLock);
	return (uint64_t)(rc == DTV_NVRAM_OK ? kIOReturnSuccess : kIOReturnBadArgument);
}

/* slot 274, eraseBank(): nothing is erased.  The bank that was there is better than none until
 * the new one is whole, and the core writes the new one over it in whole sectors. */
uint64_t DtvNvram::__kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
				      uint64_t)
{
	return (uint64_t)kIOReturnSuccess;
}

/* slot 275, read(offset, buffer, length): from the selected bank, in memory. */
uint64_t DtvNvram::__kexthdr_pure_275(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t, uint64_t,
				      uint64_t, uint64_t)
{
	int rc;

	IOLockLock(fLock);
	rc = dtv_nvram_read(&fCore, a1, (uint8_t *)(uintptr_t)a2, a3);
	IOLockUnlock(fLock);
	return (uint64_t)(rc == DTV_NVRAM_OK ? kIOReturnSuccess : kIOReturnBadArgument);
}

/* slot 276, write(offset, buffer, length): into the selected bank, in memory; the disk is
 * written when sync() follows. */
uint64_t DtvNvram::__kexthdr_pure_276(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t, uint64_t,
				      uint64_t, uint64_t)
{
	int rc;

	IOLockLock(fLock);
	rc = dtv_nvram_write(&fCore, a1, (const uint8_t *)(uintptr_t)a2, a3);
	IOLockUnlock(fLock);
	return (uint64_t)(rc == DTV_NVRAM_OK ? kIOReturnSuccess : kIOReturnBadArgument);
}
