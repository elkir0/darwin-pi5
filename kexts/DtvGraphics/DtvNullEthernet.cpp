/*
 * DtvNullEthernet: an IOEthernetController with no device behind it, for Q141.  QEMU runs with
 * -nic none, so nothing we load is a network controller; Apple's IOTimeSyncClockManager
 * (com.apple.iokit.IOTimeSyncFamily) registers only once it finds a built-in Ethernet-class
 * IOEthernetInterface carrying an IOMACAddress -- it takes its clock identifier from the
 * first built-in Ethernet interface's MAC -- and clocksyncd, and WindowServer behind it, wait
 * for ever.  This class attaches one such interface with a locally administered address and
 * drops every packet, the null-Ethernet pattern of the prior art below (read for the mechanism
 * only; this file is our own code):
 * Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b, drivers/soc/wifi/Sm8750Wifi/Sm8750WifiEthernet.cpp
 * (lines 14-25) and drivers/soc/wifi/Sm8750Wifi/UPSTREAM (lines 269-273), BSD-2-Clause-Patent
 *
 * Apple's IOEthernetController (com.apple.iokit.IONetworkingFamily) is declared by the header
 * tools/kexthdr generates into build/kexts/gen/IOEthernetController.h at build time (ADR
 * 0020); the slot numbers below are the ones that header carries, read in macOS 27.2.1's
 * collection kc-vma2-27.2.1.bin: IOEthernetController has 400 slots there, its pure virtual is
 * slot 362, getHardwareAddress(IOEthernetAddress*), which no Apple subclass of the collection
 * implements, so the build names it with --pure-name.  This branch targets macOS 27.2.1's
 * collection only.
 *
 * The address: 02:44:54:56:00:01 (locally administered, unicast) by default, overridable with
 * the boot argument dtvether_mac=xx:xx:xx:xx:xx:xx (a malformed or multicast value is refused and
 * the default kept).
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "IOEthernetController.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kpi_mbuf.h>

/* --- Apple types we call, declared minimally -----------------------------------------------
 * No exported header declares the family's IONetworkMedium or IOEthernetAddress, so they are
 * declared here with Apple's mangled symbol as the asm label (the same technique the generated
 * header uses for the vtable slots and DtvMobileFramebuffer.cpp for IOSurface): the placer of
 * tools/prelink binds the reference by that name.  Both symbols are N_EXT in
 * kc-vma2-27.2.1.bin's com.apple.iokit.IONetworkingFamily. */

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

class IONetworkInterface;

/* Medium type and link status bits, the IFM_* values of <net/if_media.h> the family's
 * kIOMedium* and kIONetworkLink* constants alias (kc-vma2-27.2.1.bin). */
enum {
	kDtvMediumEthernetAuto = 0x00000020, /* IFM_AUTO | IFM_ETHER, no option bits */
	kDtvLinkValid          = 0x00000001, /* IFM_AVALID, kIONetworkLinkValid */
	kDtvLinkActive         = 0x00000002, /* IFM_ACTIVE, kIONetworkLinkActive */
	kDtvLinkSpeed          = 1000000000ULL, /* 1 Gbit/s, the speed of the published medium */
	/* The family's "dropped" code for outputPacket: kIOReturnOutputDropped, i.e.
	 * kIOOutputStatusDropped (0x0001) | kIOOutputCommandNone (0x0000) of IOOutputQueue.h. */
	kDtvOutputDropped      = 0x00000001,
	/* kIONetworkFeatureNoBSDWait: IONetworkController::start (0xfffffe00094f2610 in
	 * kc-vma2-27.2.1.bin) begins with `if (!(getFeatures() & 1))
	 * waitForService(resourceMatching("IOBSD"))`.  Matched on IOResources, that wait runs in
	 * IOResources' matching thread, which must also start the HFS kext before bsd_init can mount
	 * the root and publish IOBSD: the boot stops at "cannot mount root, errno = 19" (m27-b62). */
	kDtvFeatureNoBSDWait   = 0x00000001,
};

static int
dtvHexDigit(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* "xx:xx:xx:xx:xx:xx", one or two hex digits per byte; a multicast address (bit 0 of the
 * first byte set) is refused. */
static bool
dtvParseMac(const char *text, IOEthernetAddress *address)
{
	for (unsigned int i = 0; i < 6; i++) {
		unsigned int byte = 0;
		unsigned int digits = 0;
		while (digits < 2) {
			int digit = dtvHexDigit(text[0]);
			if (digit < 0) break;
			byte = byte * 16 + (unsigned int)digit;
			text++;
			digits++;
		}
		if (digits == 0 || (i < 5 && *text != ':') || (i == 5 && *text != '\0')) return false;
		if (i < 5) text++;
		address->bytes[i] = (uint8_t)byte;
	}
	return (address->bytes[0] & 1) == 0;
}

class DtvNullEthernet : public IOEthernetController
{
	OSDeclareDefaultStructors(DtvNullEthernet);

	IOWorkLoop *fWorkLoop = nullptr;
	IONetworkInterface *fInterface = nullptr;
	IOEthernetAddress fAddress = {{0x02, 0x44, 0x54, 0x56, 0x00, 0x01}};

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;

	/* The slots with a body of ours (kc-vma2-27.2.1.bin); the names are the generated header's. */
	uint64_t __kexthdr_slot_273(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::outputPacket(__mbuf*, void*) */
	uint64_t __kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::getFeatures() const */
	uint64_t __kexthdr_slot_287(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::enable(IOService*) */
	uint64_t __kexthdr_slot_288(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::disable(IOService*) */
	uint64_t __kexthdr_slot_312(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::createWorkLoop() */
	uint64_t __kexthdr_slot_316(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::enable(IONetworkInterface*) */
	uint64_t __kexthdr_slot_317(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE; /* IONetworkController::disable(IONetworkInterface*) */
	uint64_t __kexthdr_pure_362_getHardwareAddress(uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE; /* the pure slot 362 */
};

OSDefineMetaClassAndStructors(DtvNullEthernet, IOEthernetController);

bool
DtvNullEthernet::start(IOService *provider)
{
	IOLog("DtvNullEthernet: start\n");
	if (!IONetworkController::start(provider)) {
		IOLog("DtvNullEthernet: IONetworkController::start failed\n");
		return false;
	}
	IOLog("DtvNullEthernet: IONetworkController::start ok, work loop %p\n", getWorkLoop());

	char arg[32] = {};
	if (PE_parse_boot_arg_str("dtvether_mac", arg, sizeof(arg))) {
		IOEthernetAddress parsed;
		if (dtvParseMac(arg, &parsed)) {
			fAddress = parsed;
			IOLog("DtvNullEthernet: dtvether_mac %s accepted\n", arg);
		} else {
			IOLog("DtvNullEthernet: dtvether_mac %s malformed or multicast, keeping the "
			    "default\n", arg);
		}
	}

	OSDictionary *media = OSDictionary::withCapacity(1);
	IONetworkMedium *medium =
	    IONetworkMedium::medium(kDtvMediumEthernetAuto, kDtvLinkSpeed, 0, 0, nullptr);
	if (!media || !medium || !IONetworkMedium::addMedium(media, medium)
	    || !IONetworkController::__kexthdr_slot_308((uint64_t)media, 0, 0, 0, 0, 0, 0)) {
		IOLog("DtvNullEthernet: publishing the medium dictionary failed\n");
		if (media) media->release();
		if (medium) medium->release();
		return false;
	}
	IOLog("DtvNullEthernet: published one automatic medium, speed %llu\n",
	    (unsigned long long)kDtvLinkSpeed);
	IONetworkController::__kexthdr_slot_310(kDtvLinkValid | kDtvLinkActive, (uint64_t)medium, 0,
	    0, 0, 0, 0);
	IOLog("DtvNullEthernet: link status %#x reported (valid and active)\n",
	    kDtvLinkValid | kDtvLinkActive);
	media->release();
	medium->release();

	/* IOBuiltin on the controller before the interface exists, and the interface published only
	 * once it carries IOBuiltin and IOMACAddress: IOTimeSyncClockManager matches on the
	 * interface's publication and reads its MAC in that notification, so attachInterface does
	 * not register it (false) and registerService comes last.  The controller's own IOMACAddress
	 * is published by IOEthernetController::publishProperties (slot 314) from slot 362; it is
	 * set here as well so that the two agree whatever the family does. */
	setProperty("IOBuiltin", true);
	OSData *mac = OSData::withBytes(fAddress.bytes, sizeof(fAddress.bytes));
	if (mac) {
		setProperty("IOMACAddress", mac);
		mac->release();
	}

	IONetworkInterface *iface = nullptr;
	if (!IONetworkController::__kexthdr_slot_318((uint64_t)&iface, 0, 0, 0, 0, 0, 0) || !iface) {
		IOLog("DtvNullEthernet: attachInterface failed\n");
		return false;
	}
	fInterface = iface;
	IOService *interfaceService = reinterpret_cast<IOService *>(iface);
	interfaceService->setProperty("IOBuiltin", true);
	OSData *interfaceMac = OSData::withBytes(fAddress.bytes, sizeof(fAddress.bytes));
	if (interfaceMac) {
		interfaceService->setProperty("IOMACAddress", interfaceMac);
		interfaceMac->release();
	}
	interfaceService->registerService();
	IOLog("DtvNullEthernet: interface %p attached, then registered\n", iface);
	registerService();
	IOLog("DtvNullEthernet: IOBuiltin and IOMACAddress %02x:%02x:%02x:%02x:%02x:%02x set on the "
	    "controller and the interface; every packet is dropped\n",
	    fAddress.bytes[0], fAddress.bytes[1], fAddress.bytes[2], fAddress.bytes[3],
	    fAddress.bytes[4], fAddress.bytes[5]);
	return true;
}

IOWorkLoop *
DtvNullEthernet::getWorkLoop() const
{
	return fWorkLoop != nullptr ? fWorkLoop : IOService::getWorkLoop();
}

uint64_t
DtvNullEthernet::__kexthdr_slot_273(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
	/* slot 273, IONetworkController::outputPacket(__mbuf*, void*): nothing transmits, so the
	 * packet is freed and the family's dropped code returned. */
	if (a1) {
		mbuf_freem((mbuf_t)a1);
	}
	return kDtvOutputDropped;
}

uint64_t
DtvNullEthernet::__kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* slot 274, IONetworkController::getFeatures() const: the parent's features (none for
	 * IONetworkController itself) and NoBSDWait, so that start() does not wait for IOBSD. */
	return IONetworkController::__kexthdr_slot_274(0, 0, 0, 0, 0, 0, 0) | kDtvFeatureNoBSDWait;
}

uint64_t
DtvNullEthernet::__kexthdr_slot_287(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* slot 287, IONetworkController::enable(IOService*): the null controller is always on. */
	IOLog("DtvNullEthernet: enable(IOService*)\n");
	return kIOReturnSuccess;
}

uint64_t
DtvNullEthernet::__kexthdr_slot_288(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* slot 288, IONetworkController::disable(IOService*). */
	IOLog("DtvNullEthernet: disable(IOService*)\n");
	return kIOReturnSuccess;
}

uint64_t
DtvNullEthernet::__kexthdr_slot_312(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* slot 312, IONetworkController::createWorkLoop(): the parent's start() calls it before
	 * getWorkLoop(); the controller gets a work loop of its own. */
	if (fWorkLoop == nullptr) {
		fWorkLoop = IOWorkLoop::workLoop();
	}
	IOLog("DtvNullEthernet: createWorkLoop -> %p\n", fWorkLoop);
	return fWorkLoop != nullptr;
}

uint64_t
DtvNullEthernet::__kexthdr_slot_316(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* slot 316, IONetworkController::enable(IONetworkInterface*). */
	IOLog("DtvNullEthernet: enable(IONetworkInterface*) %p\n", (void *)a1);
	return kIOReturnSuccess;
}

uint64_t
DtvNullEthernet::__kexthdr_slot_317(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t)
{
	/* slot 317, IONetworkController::disable(IONetworkInterface*). */
	IOLog("DtvNullEthernet: disable(IONetworkInterface*) %p\n", (void *)a1);
	return kIOReturnSuccess;
}

uint64_t
DtvNullEthernet::__kexthdr_pure_362_getHardwareAddress(uint64_t a1, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t)
{
	/* slot 362, the pure virtual IOEthernetController::getHardwareAddress(IOEthernetAddress*)
	 * (kc-vma2-27.2.1.bin): copy the 6 bytes of our address and succeed.  The family's
	 * getHardwareAddress(void*, unsigned int*) (slot 285) funnels into this slot, and
	 * IOTimeSyncClockManager reads the interface's MAC through it. */
	if (a1) {
		memcpy(((IOEthernetAddress *)a1)->bytes, fAddress.bytes, sizeof(fAddress.bytes));
	}
	return kIOReturnSuccess;
}
