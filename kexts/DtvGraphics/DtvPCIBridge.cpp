/*
 * DtvPCIBridge: the PCI host bridge on which Apple's AppleUSBXHCIPCI finds the board's xHCI
 * controllers, for darwin-pi5 (macOS 27.2.1, kernel route dtvusb=apple).
 *
 * A subclass of IOPCIFamily's IOPCIHostBridge, as AppleVirtualPlatformPCIE is on Apple's virtual
 * machine platform, and as small: bus 0 alone, one memory window, and the configuration space the
 * kernel gives (dtv_usbhost.h) -- QEMU's real one, or the Pi 5's two functions that stand for RP1's
 * USB blocks.  What a nub needs beyond PCI, its interrupt and its DMA window, is set on it before
 * it is registered; the address of its BAR becomes the processor's when IOPCIFamily makes the
 * memory descriptor of it.
 *
 * The declaration of IOPCIHostBridge is generated from the collection (tools/kexthdr, build/ only):
 * its placeholders take integers.  The slots are those of macOS 27.2.1, checked by
 * scripts/build-kext.sh.
 *
 * SPDX-License-Identifier: MIT
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <sys/errno.h>

#include "IOPCIHostBridge.h"
#include "dtv_usbhost.h"

/* IOPCIAddressSpace (IOKit/pci/IOPCIDevice.h), the word of an address in configuration space. */
static inline uint32_t spaceBus(uint64_t space)
{
	return (uint32_t)(space >> 16) & 0xffu;
}

static inline uint32_t spaceDevice(uint64_t space)
{
	return (uint32_t)(space >> 11) & 0x1fu;
}

static inline uint32_t spaceFunction(uint64_t space)
{
	return (uint32_t)(space >> 8) & 0x7u;
}

/* registerNumExtended, bits 27 to 24, above the 8-bit offset the accessors are given. */
static inline uint32_t spaceRegister(uint64_t space, uint64_t offset)
{
	return ((uint32_t)(space >> 16) & 0xf00u) | ((uint32_t)offset & 0xffu);
}

#define SLOT(n)                                                                                    \
	uint64_t __kexthdr_slot_##n(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,    \
				    uint64_t) APPLE_KEXT_OVERRIDE
#define PURE(n, name)                                                                              \
	uint64_t __kexthdr_pure_##n##_##name(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,     \
					     uint64_t, uint64_t) APPLE_KEXT_OVERRIDE

class DtvPCIBridge : public IOPCIHostBridge
{
	OSDeclareDefaultStructors(DtvPCIBridge);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;

	SLOT(274); /* UInt8 firstBusNum() */
	SLOT(275); /* UInt8 lastBusNum() */
	SLOT(280); /* bool publishNub(IOPCIDevice *, UInt32 index) */
	SLOT(283); /* bool constructRange(space *, phys, len, OSArray *) */
	SLOT(291); /* bool configure(IOService *) */
	SLOT(319); /* IOReturn setLinkSpeed(tIOPCILinkSpeed, bool) */
	SLOT(320); /* IOReturn getLinkSpeed(tIOPCILinkSpeed *) */
	PURE(292, ioDeviceMemory);
	PURE(293, configRead32);  /* (space, offset) */
	PURE(294, configWrite32); /* (space, offset, data) */
	PURE(295, configRead16);
	PURE(296, configWrite16);
	PURE(297, configRead8);
	PURE(298, configWrite8);
	PURE(299, getBridgeSpace);
};

#define super IOPCIHostBridge
OSDefineMetaClassAndStructors(DtvPCIBridge, IOPCIHostBridge);

#define ARGS                                                                                       \
	uint64_t a1 __unused, uint64_t a2 __unused, uint64_t a3 __unused, uint64_t a4 __unused,    \
	    uint64_t a5 __unused, uint64_t a6 __unused, uint64_t a7 __unused

bool DtvPCIBridge::start(IOService *provider)
{
	uint64_t base = 0, size = 0;

	if (dtv_usbhost_window(&base, &size) != 0) {
		return false;
	}
	if (!super::start(provider)) {
		IOLog("dtv pcibridge: IOPCIFamily's host bridge did not start\n");
		return false;
	}
	IOLog("dtv pcibridge: up, BARs in 0x%llx + 0x%llx\n", base, size);
	return true;
}

uint64_t DtvPCIBridge::__kexthdr_slot_291(ARGS)
{
	uint64_t base = 0, size = 0;

	/* addBridgeMemoryRange(start, length, host): before the family's own configure(). */
	if (dtv_usbhost_window(&base, &size) != 0 ||
	    (__kexthdr_slot_281(base, size, 1, 0, 0, 0, 0) & 1u) == 0u) {
		IOLog("dtv pcibridge: no window for the BARs\n");
		return 0;
	}
	return super::__kexthdr_slot_291(a1, a2, a3, a4, a5, a6, a7);
}

uint64_t DtvPCIBridge::__kexthdr_slot_274(ARGS)
{
	return 0;
}

uint64_t DtvPCIBridge::__kexthdr_slot_275(ARGS)
{
	return 0;
}

/*
 * The nub of a function, made and filled by the family, about to be registered.  The first cell of
 * its "reg" (IEEE 1275's PCI binding) is the address of its configuration space.
 */
uint64_t DtvPCIBridge::__kexthdr_slot_280(ARGS)
{
	IOService *nub = reinterpret_cast<IOService *>(a1);
	OSData *reg = OSDynamicCast(OSData, nub->getProperty("reg"));
	OSDictionary *properties = OSDictionary::withCapacity(3);
	int rc = ENODEV;

	if (reg != NULL && reg->getLength() >= sizeof(uint32_t) && properties != NULL) {
		uint32_t space = *static_cast<const uint32_t *>(reg->getBytesNoCopy());

		rc = dtv_usbhost_nub(spaceDevice(space), properties);
		if (rc == 0) {
			properties->iterateObjects(^bool(const OSSymbol *key, OSObject *value) {
			  nub->setProperty(key, value);
			  return false;
			});
		}
		IOLog("dtv pcibridge: 00:%02x.%x: its interrupt and its DMA window %s (%d)\n",
		      spaceDevice(space), spaceFunction(space), rc == 0 ? "set" : "missing", rc);
	}
	OSSafeReleaseNULL(properties);
	return super::__kexthdr_slot_280(a1, a2, a3, a4, a5, a6, a7);
}

uint64_t DtvPCIBridge::__kexthdr_slot_283(ARGS)
{
	uint32_t space = *reinterpret_cast<const uint32_t *>(a1);
	uint64_t cpu = 0;

	if (dtv_usbhost_cpu(spaceDevice(space), a2, a3, &cpu) != 0) {
		IOLog("dtv pcibridge: 00:%02x.0: nothing behind 0x%llx + 0x%llx\n",
		      spaceDevice(space), a2, a3);
		return 0;
	}
	IOLog("dtv pcibridge: 00:%02x.0: BAR 0x%02x at 0x%llx + 0x%llx, registers at 0x%llx\n",
	      spaceDevice(space), space & 0xffu, a2, a3, cpu);
	return super::__kexthdr_slot_283(a1, cpu, a3, a4, a5, a6, a7);
}

/* No link of ours to speak of.  The family's own two are inline in Apple's header, not exported. */
uint64_t DtvPCIBridge::__kexthdr_slot_319(ARGS)
{
	return (uint32_t)kIOReturnUnsupported;
}

uint64_t DtvPCIBridge::__kexthdr_slot_320(ARGS)
{
	return (uint32_t)kIOReturnUnsupported;
}

uint64_t DtvPCIBridge::__kexthdr_pure_292_ioDeviceMemory(ARGS)
{
	return 0; /* no I/O space */
}

uint64_t DtvPCIBridge::__kexthdr_pure_299_getBridgeSpace(ARGS)
{
	return 0; /* bus 0, device 0, function 0 */
}

uint64_t DtvPCIBridge::__kexthdr_pure_293_configRead32(ARGS)
{
	return dtv_usbhost_cfg_read(spaceBus(a1), spaceDevice(a1), spaceFunction(a1),
				    spaceRegister(a1, a2) & ~3u, 4u);
}

uint64_t DtvPCIBridge::__kexthdr_pure_295_configRead16(ARGS)
{
	return dtv_usbhost_cfg_read(spaceBus(a1), spaceDevice(a1), spaceFunction(a1),
				    spaceRegister(a1, a2) & ~1u, 2u);
}

uint64_t DtvPCIBridge::__kexthdr_pure_297_configRead8(ARGS)
{
	return dtv_usbhost_cfg_read(spaceBus(a1), spaceDevice(a1), spaceFunction(a1),
				    spaceRegister(a1, a2), 1u);
}

uint64_t DtvPCIBridge::__kexthdr_pure_294_configWrite32(ARGS)
{
	dtv_usbhost_cfg_write(spaceBus(a1), spaceDevice(a1), spaceFunction(a1),
			      spaceRegister(a1, a2) & ~3u, 4u, (uint32_t)a3);
	return 0;
}

uint64_t DtvPCIBridge::__kexthdr_pure_296_configWrite16(ARGS)
{
	dtv_usbhost_cfg_write(spaceBus(a1), spaceDevice(a1), spaceFunction(a1),
			      spaceRegister(a1, a2) & ~1u, 2u, (uint32_t)a3 & 0xffffu);
	return 0;
}

uint64_t DtvPCIBridge::__kexthdr_pure_298_configWrite8(ARGS)
{
	dtv_usbhost_cfg_write(spaceBus(a1), spaceDevice(a1), spaceFunction(a1),
			      spaceRegister(a1, a2), 1u, (uint32_t)a3 & 0xffu);
	return 0;
}
