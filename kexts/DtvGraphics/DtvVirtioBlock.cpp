/*
 * DtvVirtioBlock: QEMU's virtio-mmio block device as an IOBlockStorageDevice of ours, so
 * that Apple's IOStorageFamily publishes an IOBlockStorageDriver and an IOMedia above it and
 * APFS can attach to the disk (ADR 0023, point 2, phase P3).  Under QEMU the root is a RAM
 * disk today, and neither QEMU nor the card publishes an IOMedia (the 2026-12-15 pivot
 * study, section 1); this class is the QEMU half of the fix.
 *
 * The class matches IOResources, like DtvNullEthernet.  In start it looks the bank of the
 * transports up in the device tree (/arm-io/virtio-mmio, the node tools/adt writes when
 * tools.qemuboot runs with --disk); without the node it fails quietly and touches no memory.
 * With the node it maps dtv-phys-base/dtv-phys-size, scans the slots for the first virtio
 * 1.x block device (MagicValue 0x74726976, Version 2, DeviceID 2), resets it, negotiates
 * VIRTIO_F_VERSION_1 (required) plus VIRTIO_BLK_F_FLUSH and VIRTIO_BLK_F_BLK_SIZE when
 * offered, and sets up one split virtqueue (queue 0, min(QueueNumMax, 128) descriptors) in
 * physically contiguous memory.  Requests are polled, not interrupted: doAsyncReadWrite
 * builds a descriptor chain (header, the buffer's physical segments, status byte), notifies
 * and polls the used ring with a bounded wait, then completes through the completion it
 * was given; a lock serializes the requests.  doSynchronize/doSynchronizeCache send
 * VIRTIO_BLK_T_FLUSH when it was negotiated.
 *
 * Apple's IOBlockStorageDevice (com.apple.iokit.IOStorageFamily) is declared by the header
 * tools/kexthdr generates into build/kexts/gen/IOBlockStorageDevice.h at build time (ADR
 * 0020); the slot numbers below are the ones that header carries, read in macOS 27.2.1's
 * collection kc-vma2-27.2.1.bin: IOBlockStorageDevice has 326 slots there, its own from 272,
 * 14 of them pure, named from AppleVirtIOBlockStorageDevice, which implements them all.
 * This branch targets macOS 27.2.1's collection only.
 *
 * The virtqueue layout and the polled one-request-at-a-time pattern are the ones of the
 * prior art below, read for the mechanism only; this file is our own code:
 * Upstream: oosexgang/hakios-xnu-kernel e72c3ed, drivers/board/virtio_blk.c and
 * drivers/board/virtio.h (MIT)
 * Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b, drivers/common/ramblock/NativeRamBlock.cpp
 * (the IOBlockStorageDevice subclass pattern: the report methods, doSynchronize funnelling
 * into doSynchronizeCache, doAsyncReadWrite's block and count in blocks, IOStorage::complete)
 * (BSD-2-Clause-Patent)
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "IOBlockStorageDevice.h"
#include "DtvDiskIdentity.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <machine/machine_routines.h>
#include <string.h>

/* --- Apple types we call, declared minimally -----------------------------------------------
 * No exported header declares IOStorageFamily's IOStorage, IOStorageCompletion or
 * IOStorageAttributes, so they are declared here with Apple's mangled symbol as the asm
 * label (the same technique the generated header uses for the vtable slots and
 * DtvNullEthernet.cpp for IONetworkMedium): the placer of tools/prelink binds the reference
 * by that name.  The one symbol below is N_EXT in kc-vma2-27.2.1.bin's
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

/* ml_io_map maps a device's registers into the kernel map.  The exported header keeps its
 * declaration behind MACH_KERNEL_PRIVATE, which a kext does not define, so it is declared
 * here; the symbol is N_EXT in our kernel (the console's and the card's driver map their
 * registers through it, pe_arm_io_map in patch 0050). */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/* --- The virtio-mmio transport, modern (Version 2) ----------------------------------------
 * QEMU's -M virt has 32 transports of 0x200 bytes at 0x0a000000 + i * 0x200, interrupt SPI
 * 16 + i; -global virtio-mmio.force-legacy=false makes them virtio 1.x ("modern", MMIO
 * Version 2).  The register offsets are the modern layout of the virtio specification's
 * "Virtio Over MMIO" chapter, the one QEMU's hw/virtio/virtio-mmio.c implements. */
enum {
	kVirtioMmioMagicValue = 0x000,	      /* RO, 0x74726976 "virt" */
	kVirtioMmioVersion = 0x004,	      /* RO, 2 when modern */
	kVirtioMmioDeviceID = 0x008,	      /* RO, 2 = block device */
	kVirtioMmioDeviceFeatures = 0x010,    /* RO */
	kVirtioMmioDeviceFeaturesSel = 0x014, /* WO */
	kVirtioMmioDriverFeatures = 0x020,    /* WO */
	kVirtioMmioDriverFeaturesSel = 0x024, /* WO */
	kVirtioMmioQueueSel = 0x030,	      /* WO */
	kVirtioMmioQueueNumMax = 0x034,	      /* RO */
	kVirtioMmioQueueNum = 0x038,	      /* WO */
	kVirtioMmioQueueReady = 0x044,	      /* RW, 1 once the queue is set up */
	kVirtioMmioQueueNotify = 0x050,	      /* WO, the queue index */
	kVirtioMmioInterruptStatus = 0x060,   /* RO, not read: no interrupt is used */
	kVirtioMmioInterruptACK = 0x064,      /* WO */
	kVirtioMmioStatus = 0x070,	      /* RW */
	kVirtioMmioQueueDescLow = 0x080,      /* WO, the descriptor table's address */
	kVirtioMmioQueueDescHigh = 0x084,
	kVirtioMmioQueueAvailLow = 0x090, /* WO, the available (driver) ring's address */
	kVirtioMmioQueueAvailHigh = 0x094,
	kVirtioMmioQueueUsedLow = 0x0a0, /* WO, the used (device) ring's address */
	kVirtioMmioQueueUsedHigh = 0x0a4,
	kVirtioMmioConfigGeneration = 0x0fc, /* RO, changes when the configuration changes */
	kVirtioMmioConfig = 0x100,	     /* RO, the device's configuration */

	kVirtioMmioMagic = 0x74726976,
	kVirtioMmioVersionModern = 2,
	kVirtioDeviceIDBlock = 2,

	/* Status bits. */
	kVirtioStatusAcknowledge = 0x1,
	kVirtioStatusDriver = 0x2,
	kVirtioStatusDriverOK = 0x4,
	kVirtioStatusFeaturesOK = 0x8,

	/* Feature bits: VIRTIO_F_VERSION_1 is bit 32, the high word of the features. */
	kVirtioFFeatureVersion1 = 32,
	kVirtioBlkFBlkSize = 6, /* the config carries the block size */
	kVirtioBlkFFlush = 9,	/* VIRTIO_BLK_T_FLUSH is supported */

	/* virtio-blk request types and status. */
	kVirtioBlkTIn = 0,  /* read */
	kVirtioBlkTOut = 1, /* write */
	kVirtioBlkTFlush = 4,
	kVirtioBlkSOk = 0,

	/* Descriptor and available-ring flags. */
	kVringDescFNext = 0x1,
	kVringDescFWrite = 0x2, /* the device writes into this buffer */
	kVringAvailFNoInterrupt = 0x1,

	/* The one queue this driver uses, and its size. */
	kDtvVirtioQueueIndex = 0,
	kDtvVirtioQueueMax = 128,

	/* The bounded wait of a polled request: 100 us steps, 30 s at most. */
	kDtvVirtioPollStepUs = 100,
	kDtvVirtioPollMaxUs = 30 * 1000 * 1000,

	/* The block device's configuration: capacity in 512-byte sectors at +0, block size
	 * at +20 when VIRTIO_BLK_F_BLK_SIZE was negotiated (after size_max, seg_max and the
	 * geometry). */
	kVirtioBlkConfigCapacity = 0,
	kVirtioBlkConfigBlkSize = 20,
	kVirtioBlkSectorSize = 512,
};

/* The split virtqueue, as the specification lays it out. */
struct DtvVirtioDesc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
struct DtvVirtioAvail {
	uint16_t flags;
	uint16_t idx;
	uint16_t ring[]; /* then the used event */
};
struct DtvVirtioUsedElem {
	uint32_t id;
	uint32_t len;
};
struct DtvVirtioUsed {
	uint16_t flags;
	uint16_t idx;
	DtvVirtioUsedElem ring[]; /* then the available event */
};
struct DtvVirtioBlkHeader {
	uint32_t type;
	uint32_t reserved;
	uint64_t sector;
};

/* The virtqueue lives in one physically contiguous block: the descriptor table at
 * offset 0, the available ring right after it, the used ring page-aligned, then the one
 * request header and status byte this driver reuses (requests are serialized by the
 * lock, so one header and one status byte serve every request). */
static uint32_t dtvAvailOffset(uint32_t queueSize)
{
	return (uint32_t)(16 * queueSize);
}

static uint32_t dtvUsedOffset(void)
{
	return 4096;
}

static uint32_t dtvHeaderOffset(uint32_t queueSize)
{
	return dtvUsedOffset() + 8 + 8 * queueSize;
}

static uint32_t dtvStatusOffset(uint32_t queueSize)
{
	return dtvHeaderOffset(queueSize) + (uint32_t)sizeof(DtvVirtioBlkHeader);
}

static uint64_t dtvVringSize(uint32_t queueSize)
{
	uint64_t size = dtvStatusOffset(queueSize) + 1;
	return (size + 4095) & ~4095ull;
}

static inline uint32_t dtvRegRead(volatile uint8_t *slot, uint32_t offset)
{
	return *(volatile uint32_t *)(slot + offset);
}

static inline void dtvRegWrite(volatile uint8_t *slot, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(slot + offset) = value;
}

/* One property of the /arm-io/virtio-mmio node, as raw bytes: every property of a
 * device-tree entry is an OSData in the registry. */
static bool dtvReadProperty(IORegistryEntry *node, const char *name, void *out, unsigned int size)
{
	OSData *data = OSDynamicCast(OSData, node->copyProperty(name));
	if (data == nullptr || data->getLength() != size) {
		if (data != nullptr)
			data->release();
		return false;
	}
	memcpy(out, data->getBytesNoCopy(), size);
	data->release();
	return true;
}

class DtvVirtioBlock : public IOBlockStorageDevice
{
	OSDeclareDefaultStructors(DtvVirtioBlock);

	volatile uint8_t *fRegs = nullptr; /* the mapped bank of transports */
	volatile uint8_t *fDev = nullptr;  /* the block device's slot */
	uint32_t fSlot = 0;
	uint64_t fFeatures = 0; /* the features we negotiated */
	uint64_t fCapacity = 0; /* in 512-byte sectors */
	uint32_t fBlockSize = 512;
	uint64_t fBlocks = 0; /* the capacity in blocks of fBlockSize, the unit IOStorage speaks */

	uint8_t *fVring = nullptr;
	uint64_t fVringPhys = 0;
	uint64_t fVringSize = 0;
	uint32_t fQueueSize = 0;
	uint16_t fUsedIdx = 0;
	IOLock *fLock = nullptr;
	bool fErrorLogged = false;

	/* One request: a chain of the header, the data segments and the status byte, notified
	 * and polled.  The caller holds fLock. */
	IOReturn submit(uint32_t type, uint64_t sector, const uint64_t *segAddr,
			const uint32_t *segLen, uint32_t segCount, bool deviceWritesData,
			uint32_t *usedLen);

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

OSDefineMetaClassAndStructors(DtvVirtioBlock, IOBlockStorageDevice);

bool DtvVirtioBlock::start(IOService *provider)
{
	if (!IOBlockStorageDevice::start(provider)) {
		IOLog("DtvVirtioBlock: IOService::start failed\n");
		return false;
	}

	/* The bank of the transports, as the board's device tree tells it.  Without the node
	 * (the card, or QEMU without --disk) there is no virtio disk here: fail quietly. */
	IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/virtio-mmio", gIODTPlane);
	if (node == nullptr) {
		IOLog("DtvVirtioBlock: no /arm-io/virtio-mmio node: no virtio disk on this "
		      "machine\n");
		return false;
	}
	uint64_t physBase = 0, physSize = 0;
	uint32_t slotCount = 0, slotStride = 0;
	bool complete = dtvReadProperty(node, "dtv-phys-base", &physBase, sizeof(physBase)) &&
			dtvReadProperty(node, "dtv-phys-size", &physSize, sizeof(physSize)) &&
			dtvReadProperty(node, "slot-count", &slotCount, sizeof(slotCount)) &&
			dtvReadProperty(node, "slot-stride", &slotStride, sizeof(slotStride));
	node->release();
	if (!complete || physBase == 0 || physSize == 0 || slotCount == 0 || slotStride == 0) {
		IOLog("DtvVirtioBlock: the /arm-io/virtio-mmio node is incomplete\n");
		return false;
	}

	fRegs = (volatile uint8_t *)ml_io_map((vm_offset_t)physBase, (vm_size_t)physSize);
	if (fRegs == nullptr) {
		IOLog("DtvVirtioBlock: the bank at %#llx (%#llx bytes) could not be mapped\n",
		      (unsigned long long)physBase, (unsigned long long)physSize);
		return false;
	}

	/* Scan the slots for the first virtio 1.x block device. */
	for (uint32_t i = 0; i < slotCount; i++) {
		volatile uint8_t *slot = fRegs + (uint64_t)i * slotStride;
		if (dtvRegRead(slot, kVirtioMmioMagicValue) != kVirtioMmioMagic ||
		    dtvRegRead(slot, kVirtioMmioVersion) != kVirtioMmioVersionModern ||
		    dtvRegRead(slot, kVirtioMmioDeviceID) != kVirtioDeviceIDBlock)
			continue;
		fSlot = i;
		fDev = slot;
		break;
	}
	if (fDev == nullptr) {
		IOLog("DtvVirtioBlock: no virtio block device among the %u slots\n", slotCount);
		return false;
	}

	/* Reset the device, then negotiate: VIRTIO_F_VERSION_1 (required), and FLUSH and
	 * BLK_SIZE when the device offers them. */
	dtvRegWrite(fDev, kVirtioMmioStatus, 0);
	dtvRegWrite(fDev, kVirtioMmioStatus, kVirtioStatusAcknowledge | kVirtioStatusDriver);
	dtvRegWrite(fDev, kVirtioMmioDeviceFeaturesSel, 0);
	uint64_t featuresLo = dtvRegRead(fDev, kVirtioMmioDeviceFeatures);
	dtvRegWrite(fDev, kVirtioMmioDeviceFeaturesSel, 1);
	uint64_t featuresHi = dtvRegRead(fDev, kVirtioMmioDeviceFeatures);
	uint64_t deviceFeatures = featuresLo | (featuresHi << 32);
	uint64_t wanted =
	    (1ull << kVirtioFFeatureVersion1) |
	    (deviceFeatures & ((1ull << kVirtioBlkFBlkSize) | (1ull << kVirtioBlkFFlush)));
	dtvRegWrite(fDev, kVirtioMmioDriverFeaturesSel, 0);
	dtvRegWrite(fDev, kVirtioMmioDriverFeatures, (uint32_t)(wanted & 0xffffffffu));
	dtvRegWrite(fDev, kVirtioMmioDriverFeaturesSel, 1);
	dtvRegWrite(fDev, kVirtioMmioDriverFeatures, (uint32_t)(wanted >> 32));
	dtvRegWrite(fDev, kVirtioMmioStatus,
		    kVirtioStatusAcknowledge | kVirtioStatusDriver | kVirtioStatusFeaturesOK);
	if ((dtvRegRead(fDev, kVirtioMmioStatus) & kVirtioStatusFeaturesOK) == 0) {
		IOLog("DtvVirtioBlock: slot %u refused the negotiated features\n", fSlot);
		return false;
	}
	fFeatures = wanted;

	/* One split virtqueue (queue 0) in physically contiguous memory. */
	dtvRegWrite(fDev, kVirtioMmioQueueSel, kDtvVirtioQueueIndex);
	uint32_t numMax = dtvRegRead(fDev, kVirtioMmioQueueNumMax);
	if (numMax == 0) {
		IOLog("DtvVirtioBlock: slot %u has no queue\n", fSlot);
		return false;
	}
	fQueueSize = numMax < kDtvVirtioQueueMax ? numMax : kDtvVirtioQueueMax;
	dtvRegWrite(fDev, kVirtioMmioQueueNum, fQueueSize);
	fVringSize = dtvVringSize(fQueueSize);
	IOPhysicalAddress vringPhys = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	fVring = (uint8_t *)IOMallocContiguous(fVringSize, 4096, &vringPhys);
#pragma clang diagnostic pop
	if (fVring == nullptr) {
		IOLog("DtvVirtioBlock: the %#llx-byte virtqueue could not be allocated\n",
		      (unsigned long long)fVringSize);
		return false;
	}
	fVringPhys = vringPhys;
	memset(fVring, 0, fVringSize);
	DtvVirtioAvail *avail = (DtvVirtioAvail *)(fVring + dtvAvailOffset(fQueueSize));
	avail->flags = kVringAvailFNoInterrupt; /* requests are polled, not interrupted */
	uint64_t descPhys = fVringPhys;
	uint64_t availPhys = fVringPhys + dtvAvailOffset(fQueueSize);
	uint64_t usedPhys = fVringPhys + dtvUsedOffset();
	dtvRegWrite(fDev, kVirtioMmioQueueDescLow, (uint32_t)descPhys);
	dtvRegWrite(fDev, kVirtioMmioQueueDescHigh, (uint32_t)(descPhys >> 32));
	dtvRegWrite(fDev, kVirtioMmioQueueAvailLow, (uint32_t)availPhys);
	dtvRegWrite(fDev, kVirtioMmioQueueAvailHigh, (uint32_t)(availPhys >> 32));
	dtvRegWrite(fDev, kVirtioMmioQueueUsedLow, (uint32_t)usedPhys);
	dtvRegWrite(fDev, kVirtioMmioQueueUsedHigh, (uint32_t)(usedPhys >> 32));
	dtvRegWrite(fDev, kVirtioMmioQueueReady, 1);
	dtvRegWrite(fDev, kVirtioMmioStatus,
		    kVirtioStatusAcknowledge | kVirtioStatusDriver | kVirtioStatusFeaturesOK |
			kVirtioStatusDriverOK);

	/* The block device's configuration: the capacity in 512-byte sectors, and the block
	 * size when VIRTIO_BLK_F_BLK_SIZE was negotiated. */
	volatile uint8_t *config = fDev + kVirtioMmioConfig;
	/* The 64-bit capacity is read as two 32-bit words, again while the configuration
	 * generation moves under the read, as the specification asks of a field wider than
	 * 32 bits (QEMU's virtio-mmio serves its configuration 4 bytes at a time). */
	uint32_t generation;
	do {
		generation = dtvRegRead(fDev, kVirtioMmioConfigGeneration);
		uint64_t capacityLo = *(volatile uint32_t *)(config + kVirtioBlkConfigCapacity);
		uint64_t capacityHi = *(volatile uint32_t *)(config + kVirtioBlkConfigCapacity + 4);
		fCapacity = capacityLo | (capacityHi << 32);
	} while (dtvRegRead(fDev, kVirtioMmioConfigGeneration) != generation);
	if ((fFeatures & (1ull << kVirtioBlkFBlkSize)) != 0)
		fBlockSize = *(volatile uint32_t *)(config + kVirtioBlkConfigBlkSize);
	if (fBlockSize == 0 || fBlockSize % kVirtioBlkSectorSize != 0)
		fBlockSize = kVirtioBlkSectorSize;
	fBlocks = fCapacity / (fBlockSize / kVirtioBlkSectorSize);

	fLock = IOLockAlloc();
	if (fLock == nullptr) {
		IOLog("DtvVirtioBlock: the request lock could not be allocated\n");
		return false;
	}

	setProperty("Physical Interconnect", "Virtual Interface");
	setProperty("Physical Interconnect Location", "Internal");
	dtv_disk_is_solid_state(this);

	IOLog("dtv virtio-blk: slot %u, %llu sectors, block size %u, features 0x%llx\n", fSlot,
	      (unsigned long long)fCapacity, fBlockSize, (unsigned long long)fFeatures);
	registerService();
	return true;
}

IOReturn DtvVirtioBlock::submit(uint32_t type, uint64_t sector, const uint64_t *segAddr,
				const uint32_t *segLen, uint32_t segCount, bool deviceWritesData,
				uint32_t *usedLen)
{
	/* segCount + 2 descriptors (the header and the status byte) must fit the queue. */
	if (segCount + 2 > fQueueSize)
		return kIOReturnNoMemory;

	DtvVirtioDesc *desc = (DtvVirtioDesc *)fVring;
	DtvVirtioAvail *avail = (DtvVirtioAvail *)(fVring + dtvAvailOffset(fQueueSize));
	volatile DtvVirtioUsed *used = (volatile DtvVirtioUsed *)(fVring + dtvUsedOffset());
	DtvVirtioBlkHeader *header = (DtvVirtioBlkHeader *)(fVring + dtvHeaderOffset(fQueueSize));
	volatile uint8_t *status = fVring + dtvStatusOffset(fQueueSize);
	uint64_t headerPhys = fVringPhys + dtvHeaderOffset(fQueueSize);
	uint64_t statusPhys = fVringPhys + dtvStatusOffset(fQueueSize);

	header->type = type;
	header->reserved = 0;
	header->sector = sector;
	*status = 0xff;

	uint32_t i = 0;
	desc[i].addr = headerPhys;
	desc[i].len = (uint32_t)sizeof(*header);
	desc[i].flags = kVringDescFNext;
	desc[i].next = (uint16_t)(i + 1);
	i++;
	for (uint32_t s = 0; s < segCount; s++) {
		desc[i].addr = segAddr[s];
		desc[i].len = segLen[s];
		desc[i].flags =
		    (uint16_t)(kVringDescFNext | (deviceWritesData ? kVringDescFWrite : 0));
		desc[i].next = (uint16_t)(i + 1);
		i++;
	}
	desc[i].addr = statusPhys;
	desc[i].len = 1;
	desc[i].flags = kVringDescFWrite;
	desc[i].next = 0;

	avail->ring[avail->idx % fQueueSize] = 0; /* the chain's head */
	OSMemoryBarrier(); /* the descriptors and the ring entry before the index */
	avail->idx++;
	OSMemoryBarrier();
	dtvRegWrite(fDev, kVirtioMmioQueueNotify, kDtvVirtioQueueIndex);

	/* Poll the used ring, bounded; no interrupt is taken. */
	uint64_t waited = 0;
	while (used->idx == fUsedIdx) {
		if (waited >= kDtvVirtioPollMaxUs) {
			if (!fErrorLogged) {
				fErrorLogged = true;
				IOLog("DtvVirtioBlock: a request on slot %u timed out after %llu "
				      "us\n",
				      fSlot, (unsigned long long)waited);
			}
			return kIOReturnTimeout;
		}
		IODelay(kDtvVirtioPollStepUs);
		waited += kDtvVirtioPollStepUs;
	}
	OSMemoryBarrier();
	uint32_t elemLen = used->ring[fUsedIdx % fQueueSize].len;
	fUsedIdx++;
	if (usedLen != nullptr)
		*usedLen = elemLen;
	if (*status != kVirtioBlkSOk) {
		if (!fErrorLogged) {
			fErrorLogged = true;
			IOLog("DtvVirtioBlock: a request on slot %u failed with status %u\n", fSlot,
			      (unsigned)*status);
		}
		return kIOReturnIOError;
	}
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_272_doEjectMedia(uint64_t, uint64_t, uint64_t, uint64_t,
							 uint64_t, uint64_t, uint64_t)
{
	/* slot 272, IOBlockStorageDevice::doEjectMedia(): the disk is not ejectable. */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_273_doFormatMedia(uint64_t, uint64_t, uint64_t, uint64_t,
							  uint64_t, uint64_t, uint64_t)
{
	/* slot 273, IOBlockStorageDevice::doFormatMedia(unsigned long long). */
	return (uint64_t)kIOReturnUnsupported;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_274_doGetFormatCapacities(uint64_t, uint64_t, uint64_t,
								  uint64_t, uint64_t, uint64_t,
								  uint64_t)
{
	/* slot 274, IOBlockStorageDevice::doGetFormatCapacities(unsigned long long*, unsigned
	 * int) const: no format capacities. */
	return 0;
}

uint64_t DtvVirtioBlock::__kexthdr_slot_276(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t)
{
	/* slot 276, IOBlockStorageDevice::doSynchronizeCache(): flush the device when
	 * VIRTIO_BLK_F_FLUSH was negotiated. */
	if ((fFeatures & (1ull << kVirtioBlkFFlush)) == 0)
		return (uint64_t)kIOReturnUnsupported;
	IOLockLock(fLock);
	IOReturn err = submit(kVirtioBlkTFlush, 0, nullptr, nullptr, 0, false, nullptr);
	IOLockUnlock(fLock);
	return (uint64_t)err;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_277_getVendorString(uint64_t, uint64_t, uint64_t, uint64_t,
							    uint64_t, uint64_t, uint64_t)
{
	/* slot 277, IOBlockStorageDevice::getVendorString(). */
	return (uint64_t)"DarwinTV";
}

uint64_t DtvVirtioBlock::__kexthdr_pure_278_getProductString(uint64_t, uint64_t, uint64_t, uint64_t,
							     uint64_t, uint64_t, uint64_t)
{
	/* slot 278, IOBlockStorageDevice::getProductString(). */
	return (uint64_t)"Virtio Block";
}

uint64_t DtvVirtioBlock::__kexthdr_pure_279_getRevisionString(uint64_t, uint64_t, uint64_t,
							      uint64_t, uint64_t, uint64_t,
							      uint64_t)
{
	/* slot 279, IOBlockStorageDevice::getRevisionString(). */
	return (uint64_t)"1.0";
}

uint64_t DtvVirtioBlock::__kexthdr_pure_280_getAdditionalDeviceInfoString(uint64_t, uint64_t,
									  uint64_t, uint64_t,
									  uint64_t, uint64_t,
									  uint64_t)
{
	/* slot 280, IOBlockStorageDevice::getAdditionalDeviceInfoString(): none. */
	return 0;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_281_reportBlockSize(uint64_t a1, uint64_t, uint64_t,
							    uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 281, IOBlockStorageDevice::reportBlockSize(unsigned long long*). */
	if (a1 != 0)
		*(uint64_t *)a1 = fBlockSize;
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_282_reportEjectability(uint64_t a1, uint64_t, uint64_t,
							       uint64_t, uint64_t, uint64_t,
							       uint64_t)
{
	/* slot 282, IOBlockStorageDevice::reportEjectability(bool*): not ejectable. */
	if (a1 != 0)
		*(bool *)a1 = false;
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_284_reportMaxValidBlock(uint64_t a1, uint64_t, uint64_t,
								uint64_t, uint64_t, uint64_t,
								uint64_t)
{
	/* slot 284, IOBlockStorageDevice::reportMaxValidBlock(unsigned long long*): the last
	 * block of the capacity, in blocks of the reported block size. */
	if (a1 != 0)
		*(uint64_t *)a1 = fBlocks > 0 ? fBlocks - 1 : 0;
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_285_reportMediaState(uint64_t a1, uint64_t a2, uint64_t,
							     uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* slot 285, IOBlockStorageDevice::reportMediaState(bool*, bool*): the disk is
	 * present, and nothing changed. */
	if (a1 != 0)
		*(bool *)a1 = true;
	if (a2 != 0)
		*(bool *)a2 = false;
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_287_reportRemovability(uint64_t a1, uint64_t, uint64_t,
							       uint64_t, uint64_t, uint64_t,
							       uint64_t)
{
	/* slot 287, IOBlockStorageDevice::reportRemovability(bool*): not removable. */
	if (a1 != 0)
		*(bool *)a1 = false;
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_288_reportWriteProtection(uint64_t a1, uint64_t, uint64_t,
								  uint64_t, uint64_t, uint64_t,
								  uint64_t)
{
	/* slot 288, IOBlockStorageDevice::reportWriteProtection(bool*): not write-protected. */
	if (a1 != 0)
		*(bool *)a1 = false;
	return kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_pure_291_doAsyncReadWrite(uint64_t a1, uint64_t a2, uint64_t a3,
							     uint64_t a4, uint64_t a5, uint64_t,
							     uint64_t)
{
	/* slot 291, IOBlockStorageDevice::doAsyncReadWrite(IOMemoryDescriptor*, unsigned
	 * long long block, unsigned long long count, IOStorageAttributes*,
	 * IOStorageCompletion*): block and count are in blocks of the reported block size.  A
	 * read is a kIODirectionIn buffer (the device writes into it), a write a
	 * kIODirectionOut one. */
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

	/* One request at a time; each virtio request carries at most fQueueSize - 2 data
	 * segments, so a long transfer goes as several polled requests, completed once at
	 * the end. */
	uint64_t done = 0;
	IOReturn status = kIOReturnSuccess;
	IOLockLock(fLock);
	uint64_t offset = 0;
	while (offset < bytes && status == kIOReturnSuccess) {
		uint64_t segAddr[kDtvVirtioQueueMax];
		uint32_t segLen[kDtvVirtioQueueMax];
		uint32_t n = 0;
		uint64_t chunkStart = offset;
		while (offset < bytes && n + 2 < fQueueSize) {
			IOByteCount len = 0;
			addr64_t pa = buffer->getPhysicalSegment(offset, &len, kIOMemoryMapperNone);
			if (pa == 0 || len == 0) {
				status = kIOReturnIOError;
				break;
			}
			uint64_t take = len;
			if (take > bytes - offset)
				take = bytes - offset;
			segAddr[n] = pa;
			segLen[n] = (uint32_t)take;
			offset += take;
			n++;
		}
		if (status != kIOReturnSuccess || n == 0)
			break;
		uint64_t sector =
		    (block * fBlockSize + chunkStart) / (uint64_t)kVirtioBlkSectorSize;
		status = submit(isRead ? kVirtioBlkTIn : kVirtioBlkTOut, sector, segAddr, segLen, n,
				isRead, nullptr);
		if (status == kIOReturnSuccess)
			done += offset - chunkStart;
	}
	IOLockUnlock(fLock);
	buffer->complete(direction);

	IOStorage::complete(completion, status, done);
	return (uint64_t)kIOReturnSuccess;
}

uint64_t DtvVirtioBlock::__kexthdr_slot_296(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
					    uint64_t, uint64_t)
{
	/* slot 296, IOBlockStorageDevice::doSynchronize(unsigned long long, unsigned long
	 * long, unsigned int): the flush of 27.2.1's IOBlockStorageDevice, the same
	 * VIRTIO_BLK_T_FLUSH as doSynchronizeCache. */
	return __kexthdr_slot_276(0, 0, 0, 0, 0, 0, 0);
}
