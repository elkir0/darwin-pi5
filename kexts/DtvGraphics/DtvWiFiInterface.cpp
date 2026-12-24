/*
 * DtvWiFiInterface: the CYW43455's network interface, an IOEthernetController of Apple's
 * IONetworkingFamily, so that the family attaches an IOEthernetInterface and the BSD stack
 * runs over the Wi-Fi link.  The device logic is the core kexts/DtvGraphics/dtv_cyw43455.c
 * (its station); this class is its shell, on the model of DtvNullEthernet.cpp
 * (the generated header, the medium, the interface) and DtvEthernet.cpp (the locks before
 * attachInterface, the wait declared before the flag is read, the network guard).
 * The class is declared in DtvWiFiInterface.h so that DtvWiFi.cpp can create it.
 *
 * DtvWiFi owns the core and its thread (DtvWiFi.cpp); this interface only queues and wakes:
 *
 *   - outputPacket (slot 273) flattens the mbuf chain into the staging buffer, judges the
 *     frame with the network guard (dtv_netguard.h), and appends it to a bounded transmit
 *     queue; the core's thread drains the queue (dequeueTx) and hands each frame to
 *     dtv_cyw43455_send_data.  When the queue is full the frame is dropped and counted, not
 *     stalled: the stack retries on its own timers, and a stalled queue nothing drains
 *     would wedge the boot.
 *   - the core's thread takes the received frames from the core's ring
 *     (dtv_cyw43455_receive_data) and delivers them here (deliverRx), which appends them to
 *     the interface's input queue (inputPacket with the queue option) and flushes
 *     (flushInputQueue) outside the transmit lock, never from the hard interrupt;
 *   - the link status follows the association (setLinkUp): up when the core's link state is
 *     DTV_CYW_LINK_UP (the keys installed, the controlled port open), down otherwise;
 *   - every frame, in and out, passes dtv_netguard_verdict before it moves; refused frames
 *     are freed and counted (total and per verdict), logged by decade.  The mode comes from
 *     dtvnet_open=0|1|2 (DtvEthArg.h: 0 local, 1 open, 2 web; absent or any other value is
 *     0), as DtvEthernet.cpp does.
 *
 * The interface exists only once the firmware is up and its MAC is known: DtvWiFi creates
 * and starts it from its thread, after dtv_cyw43455_download has returned.  The MAC is the
 * one the firmware took (the core's w->mac, the board's MAC plus one; DtvWiFi.cpp reads the
 * board's through the firmware's property call 0x00010003).
 *
 * The interface is NOT built-in: no IOBuiltin is set, so en0 stays the Ethernet's
 * (DtvEthernet or DtvNullEthernet) and this one is en1.  IOTimeSyncClockManager does not
 * match on it.
 *
 * Concurrency:
 *   - outputPacket (slot 273) can be called from several stack threads at once; fTxLock
 *     serializes the queue and the staging buffer against deliverRx and setLinkUp, which
 *     the core's thread runs.
 *   - the locks exist BEFORE attachInterface: the family enables the interface inside it
 *     (slot 316), and enable takes fTxLock.
 *   - every mbuf is freed exactly once, on every path, through the family's freePacket
 *     (slot 303).
 *
 * Apple's IOEthernetController and IONetworkInterface are declared by the headers
 * tools/kexthdr generates into build/kexts/gen/ at build time (ADR 0020); the slot numbers
 * below are the ones those headers carry, read in macOS 27.2.1's collection
 * kc-vma2-27.2.1.bin.  IONetworkMedium and IOEthernetAddress are declared minimally in the
 * header, with Apple's mangled symbols as asm labels, as DtvNullEthernet.cpp does: no
 * exported header declares them.
 *
 * The log strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when
 * __TEXT is empty (ADR 0020).
 */
#include "DtvWiFiInterface.h"
#include "DtvEthArg.h"
#include "IOEthernetInterface.h"
#include "dtv_mbuf.h"
#include "dtv_netguard.h"

#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kpi_mbuf.h>

/* --- Apple types we call, declared minimally -------------------------------------------------
 * The same declarations DtvNullEthernet.cpp and DtvEthernet.cpp carry: no exported header
 * declares the family's IONetworkMedium, so it is declared here with Apple's mangled symbol
 * as the asm label; the placer of tools/prelink binds the reference by that name. */

class IONetworkMedium : public OSObject {
public:
	static IONetworkMedium *medium(uint32_t type, uint64_t speed, uint32_t flags, uint32_t index,
	    const char *name) __asm__("__ZN15IONetworkMedium6mediumEjyjjPKc");
	static bool addMedium(OSDictionary *dict, const IONetworkMedium *medium)
	    __asm__("__ZN15IONetworkMedium9addMediumEP12OSDictionaryPKS_");
};

/* Medium types and link status bits, the IFM_* values of <net/if_media.h> (xnu
 * bsd/net/if_media.h) the family's kIOMedium* and kIONetworkLink* constants alias.
 * IFM_ETHER 0x20, IFM_AUTO 0, IFM_AVALID 1, IFM_ACTIVE 2. */
enum {
	kDtvMediumAuto	 = 0x00000020, /* IFM_AUTO | IFM_ETHER */
	kDtvLinkValid	 = 0x00000001, /* IFM_AVALID, kIONetworkLinkValid */
	kDtvLinkActive	 = 0x00000002, /* IFM_ACTIVE, kIONetworkLinkActive */
	kDtvLinkSpeed	 = 54000000ULL,  /* 54 Mbit/s: the 802.11g top rate the chip does */
	/* IONetworkInterface::inputPacket's kInputOptionQueuePacket: enqueue the packet on the
	 * interface's input queue instead of entering the stack at once; flushInputQueue
	 * submits the queue later. */
	kDtvInputQueuePacket = 0x00000001,
	/* The family's outputPacket return codes (IOOutputQueue.h). */
	kDtvOutputSuccess = 0x00000000,
	kDtvOutputDropped = 0x00000001,
	/* kIONetworkFeatureNoBSDWait: see DtvNullEthernet.cpp. */
	kDtvFeatureNoBSDWait = 0x00000001,
};

OSDefineMetaClassAndStructors(DtvWiFiInterface, IOEthernetController);

/* ---- The helpers -------------------------------------------------------------------------- */

void
DtvWiFiInterface::countDecade(uint64_t *counter, const char *what)
{
	uint64_t n = ++*counter;
	uint64_t m = n;

	while (m >= 10u && m % 10u == 0u) {
		m /= 10u;
	}
	if (m == 1u) {
		IOLog("dtv wifi: %s: %llu in all\n", what, (unsigned long long)n);
	}
}

void
DtvWiFiInterface::countGuardDrop(uint64_t *total, uint64_t byVerdict[DTV_NETGUARD_VERDICT_COUNT],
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
		IOLog("dtv wifi: %s frame refused by guard (%s): %llu in all\n", dir,
		    dtv_netguard_reason(verdict), (unsigned long long)n);
	}
}

void
DtvWiFiInterface::reportLink(bool up)
{
	uint32_t status = kDtvLinkValid;

	if (up) {
		status |= kDtvLinkActive;
	}
	IONetworkController::__kexthdr_slot_310((uint64_t)status,
	    up ? (uint64_t)fMedium : 0u, up ? kDtvLinkSpeed : 0u, 0u, 0u, 0u, 0u);
	IOLog("dtv wifi: link %s, reported to the family\n", up ? "up" : "down");
}

bool
DtvWiFiInterface::attachWifi(const uint8_t mac[6], void (*wake)(void *ctx), void *wakeCtx)
{
	/* attachWifi is the init of this class: it has no properties of its own */
	if (!init(nullptr)) {
		return false;
	}
	memcpy(fAddress.bytes, mac, sizeof(fAddress.bytes));
	fWake = wake;
	fWakeCtx = wakeCtx;

	/* The locks and the queue buffers, before the interface exists: the family enables the
	 * interface inside attachInterface (slot 316), and enable takes fTxLock. */
	fTxLock = IOLockAlloc();
	fTxStaging = (uint8_t *)IOMalloc(DTV_WIFI_MAX_FRAME);
	if (fTxLock == nullptr || fTxStaging == nullptr) {
		IOLog("dtv wifi: no memory for the shell\n");
		return false;
	}
	for (uint32_t i = 0; i < DTV_WIFI_TX_SLOTS; i++) {
		fTxBuf[i] = (uint8_t *)IOMalloc(DTV_WIFI_MAX_FRAME);
		if (fTxBuf[i] == nullptr) {
			IOLog("dtv wifi: no memory for the transmit queue\n");
			return false;
		}
	}

	/* Read dtvnet_open once (0 local, 1 open, 2 web; any other value is 0). */
	fGuardMode = dtvNetGuardMode();
	if (fGuardMode == DTV_NETGUARD_MODE_OPEN) {
		IOLog("dtv wifi: network guard mode=%s (dtvnet_open=1): OFF, every frame may "
		      "pass\n",
		    dtv_netguard_mode_name(fGuardMode));
	} else if (fGuardMode == DTV_NETGUARD_MODE_WEB) {
		IOLog("dtv wifi: network guard mode=%s (dtvnet_open=2): local + global unicast, "
		      "Apple networks and DNS guarded\n",
		    dtv_netguard_mode_name(fGuardMode));
	} else {
		IOLog("dtv wifi: network guard mode=%s (dtvnet_open=0): local frames only "
		      "(dtvnet_open=2 for web, 1 for open)\n",
		    dtv_netguard_mode_name(fGuardMode));
	}
	return true;
}

bool
DtvWiFiInterface::dequeueTx(uint8_t *frame, uint32_t *len)
{
	bool got = false;

	IOLockLock(fTxLock);
	if (fTxTail != fTxHead) {
		uint32_t l = fTxLen[fTxTail];

		memcpy(frame, fTxBuf[fTxTail], l);
		*len = l;
		fTxTail = (uint8_t)((fTxTail + 1u) % DTV_WIFI_TX_SLOTS);
		got = true;
	}
	IOLockUnlock(fTxLock);
	return got;
}

void
DtvWiFiInterface::deliverRx(const uint8_t *frame, uint32_t len)
{
	mbuf_t m;

	if (len < 14u || len > DTV_WIFI_MAX_FRAME) {
		countDecade(&fRxNoMbuf, "a received frame of a bad length, dropped");
		return;
	}
	int verdict = dtv_netguard_verdict(frame, len, 0, fGuardMode);
	if (verdict != DTV_NETGUARD_PASS) {
		countGuardDrop(&fGuardDropRx, fGuardDropRxByVerdict, verdict, "received");
		return;
	}
	m = dtv_mbuf_frame(frame, len, MBUF_WAITOK);
	if (m == nullptr) {
		countDecade(&fRxNoMbuf, "a received frame with no mbuf, dropped");
		return;
	}
	IOLockLock(fTxLock);
	if (fInterfaceReady && fInterface != nullptr) {
		/* Slot 277, IONetworkInterface::inputPacket with the queue option. */
		fInterface->__kexthdr_slot_277((uint64_t)m, (uint64_t)len,
		    (uint64_t)kDtvInputQueuePacket, 0u, 0u, 0u, 0u);
		fInputQueued = true;
	} else {
		mbuf_freem(m);
		countDecade(&fRxNoMbuf, "a received frame before the interface was ready, dropped");
	}
	IOLockUnlock(fTxLock);
	/* The flush, outside fTxLock (slot 278, IONetworkInterface::flushInputQueue()). */
	if (fInputQueued && fInterfaceReady && fInterface != nullptr) {
		fInputQueued = false;
		fInterface->__kexthdr_slot_278(0u, 0u, 0u, 0u, 0u, 0u, 0u);
	}
}

void
DtvWiFiInterface::setLinkUp(bool up)
{
	IOLockLock(fTxLock);
	if (fLinkUp != up) {
		fLinkUp = up;
		IOLockUnlock(fTxLock);
		reportLink(up);
		return;
	}
	IOLockUnlock(fTxLock);
}

/* ---- IOService ------------------------------------------------------------------------------- */

bool
DtvWiFiInterface::start(IOService *provider)
{
	if (fTxStaging == nullptr) {
		IOLog("dtv wifi: attachWifi was not called: the interface does not start\n");
		return false;
	}
	if (!IONetworkController::start(provider)) {
		IOLog("dtv wifi: IONetworkController::start failed\n");
		return false;
	}

	/* One automatic medium at the 802.11g top rate. */
	{
		OSDictionary *media = OSDictionary::withCapacity(1);

		fMedium = IONetworkMedium::medium(kDtvMediumAuto, kDtvLinkSpeed, 0u, 0u, nullptr);
		if (media == nullptr || fMedium == nullptr ||
		    !IONetworkMedium::addMedium(media, fMedium) ||
		    !IONetworkController::__kexthdr_slot_308((uint64_t)media, 0u, 0u, 0u, 0u, 0u,
			 0u)) {
			IOLog("dtv wifi: publishing the medium dictionary failed\n");
			if (media) {
				media->release();
			}
			return false;
		}
		media->release();
	}

	/* The link is down until the association: valid, not active, no medium (slot 310). */
	IONetworkController::__kexthdr_slot_310((uint64_t)kDtvLinkValid, 0u, 0u, 0u, 0u, 0u, 0u);

	/* NOT built-in: no IOBuiltin here, so en0 stays the Ethernet's and this interface is
	 * en1.  IOMACAddress only. */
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
		IOLog("dtv wifi: attachInterface failed\n");
		return false;
	}
	fInterface = iface;
	{
		IOService *interfaceService = reinterpret_cast<IOService *>(iface);
		OSData *mac = OSData::withBytes(fAddress.bytes, sizeof(fAddress.bytes));

		if (mac) {
			interfaceService->setProperty("IOMACAddress", mac);
			mac->release();
		}
	}
	reinterpret_cast<IOService *>(fInterface)->registerService();
	fInterfaceReady = true;
	registerService();
	IOLog("dtv wifi: interface started, MAC %02x:%02x:%02x:%02x:%02x:%02x (the firmware's)\n",
	    fAddress.bytes[0], fAddress.bytes[1], fAddress.bytes[2], fAddress.bytes[3],
	    fAddress.bytes[4], fAddress.bytes[5]);
	return true;
}

void
DtvWiFiInterface::stop(IOService *provider)
{
	IONetworkController::stop(provider);
}

void
DtvWiFiInterface::free(void)
{
	if (fMedium != nullptr) {
		fMedium->release();
		fMedium = nullptr;
	}
	for (uint32_t i = 0; i < DTV_WIFI_TX_SLOTS; i++) {
		if (fTxBuf[i] != nullptr) {
			IOFree(fTxBuf[i], DTV_WIFI_MAX_FRAME);
			fTxBuf[i] = nullptr;
		}
	}
	if (fTxStaging != nullptr) {
		IOFree(fTxStaging, DTV_WIFI_MAX_FRAME);
		fTxStaging = nullptr;
	}
	if (fTxLock != nullptr) {
		IOLockFree(fTxLock);
		fTxLock = nullptr;
	}
	if (fWorkLoop != nullptr) {
		fWorkLoop->release();
		fWorkLoop = nullptr;
	}
	IOEthernetController::free();
}

IOWorkLoop *
DtvWiFiInterface::getWorkLoop() const
{
	return fWorkLoop != nullptr ? fWorkLoop : IOService::getWorkLoop();
}

/* ---- The family's slots --------------------------------------------------------------------- */

uint64_t
DtvWiFiInterface::__kexthdr_slot_273(uint64_t a1, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
	/* Slot 273, IONetworkController::outputPacket(mbuf_t, void*): one frame out.  The chain
	 * is flattened into the staging buffer under fTxLock, the guard judges the whole frame,
	 * and the frame is appended to the bounded queue; the core's thread drains it
	 * (dequeueTx).  A full queue drops and counts.  The mbuf is freed exactly once, on every
	 * path, through the family's freePacket (slot 303), after the lock is released. */
	mbuf_t m = (mbuf_t)a1;
	size_t total = 0u;
	bool overflow = false;
	uint64_t rc = kDtvOutputDropped;
	bool queued = false;

	if (m == nullptr) {
		return kDtvOutputDropped;
	}
	IOLockLock(fTxLock);
	for (mbuf_t p = m; p != nullptr; p = mbuf_next(p)) {
		size_t l = mbuf_len(p);

		if (l == 0u) {
			continue;
		}
		if (total + l > DTV_WIFI_MAX_FRAME) {
			overflow = true;
			break;
		}
		memcpy(fTxStaging + total, mbuf_data(p), l);
		total += l;
	}
	if (overflow || total < 14u || total > DTV_WIFI_MAX_FRAME) {
		countDecade(&fTxDropped, "a frame too long or too short to send, dropped");
	} else {
		int verdict = dtv_netguard_verdict(fTxStaging, (uint32_t)total, 1, fGuardMode);

		if (verdict != DTV_NETGUARD_PASS) {
			countGuardDrop(&fGuardDropTx, fGuardDropTxByVerdict, verdict, "sent");
		} else {
			uint8_t next = (uint8_t)((fTxHead + 1u) % DTV_WIFI_TX_SLOTS);

			if (next == fTxTail) {
				countDecade(&fTxDropped,
				    "a frame when the transmit queue is full, dropped");
			} else {
				memcpy(fTxBuf[fTxHead], fTxStaging, total);
				fTxLen[fTxHead] = (uint16_t)total;
				fTxHead = next;
				queued = true;
				rc = kDtvOutputSuccess;
			}
		}
	}
	IOLockUnlock(fTxLock);
	if (queued && fWake != nullptr) {
		fWake(fWakeCtx);
	}
	/* Slot 303, IONetworkController::freePacket(mbuf_t, IOOptionBits options). */
	IONetworkController::__kexthdr_slot_303((uint64_t)m, 0u, 0u, 0u, 0u, 0u, 0u);
	return rc;
}

uint64_t
DtvWiFiInterface::__kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
	return IONetworkController::__kexthdr_slot_274(0u, 0u, 0u, 0u, 0u, 0u, 0u) |
	    kDtvFeatureNoBSDWait;
}

uint64_t
DtvWiFiInterface::__kexthdr_slot_312(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
	if (fWorkLoop == nullptr) {
		fWorkLoop = IOWorkLoop::workLoop();
	}
	return fWorkLoop != nullptr;
}

uint64_t
DtvWiFiInterface::__kexthdr_slot_316(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
	/* Slot 316, enable(IONetworkInterface*): nothing to open.  The queue takes frames at once
	 * and the core's port drops them until the keys are set. */
	return kIOReturnSuccess;
}

uint64_t
DtvWiFiInterface::__kexthdr_slot_317(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
	return kIOReturnSuccess;
}

uint64_t
DtvWiFiInterface::__kexthdr_pure_362_getHardwareAddress(uint64_t a1, uint64_t, uint64_t,
    uint64_t, uint64_t, uint64_t, uint64_t)
{
	/* Slot 362, the pure virtual getHardwareAddress(IOEthernetAddress*). */
	if (a1) {
		memcpy(((IOEthernetAddress *)a1)->bytes, fAddress.bytes, sizeof(fAddress.bytes));
	}
	return kIOReturnSuccess;
}
