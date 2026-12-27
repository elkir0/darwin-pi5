/*
 * DtvAir: the Raspberry Pi 5's Wi-Fi card as a Mac's own (dtvwifi=2), so that macOS's Wi-Fi menu,
 * airportd and System Settings drive it.  A Mac's Wi-Fi driver is a subclass of two classes of
 * Apple's IO80211Family: a controller (the card: its power, its country, what it can do) and a
 * station (the interface en1: the scans, the joins, what the link is like, the packets, which go
 * through IOSkywalkFamily and not through mbufs).  DtvAirController and DtvAirStation are ours.
 *
 * The card is the core's (dtv_cyw43455.c), as with dtvwifi=1, and DtvWiFi.cpp's thread runs it:
 *
 *   - macOS calls the two classes on threads of its own.  A getter answers from struct DtvAir; a
 *     setter checks what it is given, copies it there and wakes the core's thread;
 *   - the core's thread, after each pass of dtv_cyw43455_service, tells macOS what happened and
 *     carries out what was asked (DtvAirWork.cpp), then moves the packets (DtvAirPackets.cpp);
 *   - what macOS is told is a message, posted under the controller's command gate.  Our lock is
 *     never held then: macOS may hold the gate as it calls us, and we take the lock inside.
 *
 * The bytes of the requests, the answers and the messages are dtv_wcl.h's.
 *
 * After Pectin (MIT, (c) 2026 pectin contributors, https://github.com/Cosmo/pectin, read at
 * 8faf196: drivers/wifi/wifi_native_registry.cpp), which proved this order of calls and these
 * values on the same build of macOS and the same chip, and Project Malum's port of it (MIT, read at
 * 9e7ee669). Pectin copies Apple's vtables as it starts; ours are C++ subclasses that the linker
 * checks (ADR 0020, scripts/build-kext.sh step 5).
 *
 * No name of a network, no address and no key is ever logged.
 */
#include "DtvAirKit.h"

#include <kern/clock.h>

OSDefineMetaClassAndStructors(DtvAirController, IO80211Controller);
OSDefineMetaClassAndStructors(DtvAirStation, IO80211InfraProtocol);

static const char kFamily[] = "com.apple.iokit.IO80211Family";
static const uint32_t kInfrastructureRole = 1;
/* <net/if_media.h>: IFM_IEEE80211 with IFM_AUTO, and with IFM_NONE */
static const uint32_t kMediaAuto = 0x80;
static const uint32_t kMediaInactive = 0x82;
/* What isCommandProhibited answers once the driver is gone (ESHUTDOWN), as Apple's does. */
static const uint32_t kProhibited = 58;

/* ---- Answers ----------------------------------------------------------------------------- */

/* An IOReturn as a slot gives it: the caller reads a 32-bit word. */
static uint64_t result(IOReturn code)
{
	return (uint32_t)code;
}

static uint64_t pointer(const void *object)
{
	return reinterpret_cast<uint64_t>(object);
}

static uint8_t *bytesOf(uint64_t argument)
{
	return reinterpret_cast<uint8_t *>(argument);
}

/* The small answers that dtv_wcl.h does not lay out: words after a version of 1. */
static uint64_t answerWord(uint64_t data, uint32_t value)
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	dtvAirPut32(bytesOf(data), 0, 1);
	dtvAirPut32(bytesOf(data), 4, value);
	return kIOReturnSuccess;
}

/* apple80211_version_data: a version, a length on 16 bits, a text. */
static uint64_t answerText(uint64_t data, const char *text)
{
	uint16_t length = (uint16_t)strlen(text);

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	dtvAirPut32(bytesOf(data), 0, 1);
	memcpy(bytesOf(data) + 4, &length, sizeof(length));
	memcpy(bytesOf(data) + 6, text, length + 1u);
	return kIOReturnSuccess;
}

/* A request that this driver does not serve: said once each, which tells what macOS wants. */
static uint64_t refuse(volatile bool *said, const char *request)
{
	if (!__atomic_exchange_n(said, true, __ATOMIC_RELAXED)) {
		IOLog("dtv air: macOS asked for %s: not served\n", request);
	}
	return result((IOReturn)DTV_WCL_UNSUPPORTED);
}

/* ---- The controller ---------------------------------------------------------------------- */

/* The family starts on a work loop of its own, then works on the Wi-Fi queue. */
IOWorkLoop *DtvAirController::getWorkLoop() const
{
	return fAir->controllerStarted ? fAir->workQueue : fAir->baseLoop;
}

uint64_t DtvAirController::__kexthdr_slot_362(DTV_AIR_ARGS(address, ))
{
	if (address == 0) {
		return result(kIOReturnBadArgument);
	}
	memcpy(bytesOf(address), fAir->cardAddress, sizeof(fAir->cardAddress));
	return kIOReturnSuccess;
}

uint64_t DtvAirController::__kexthdr_pure_400_isCommandProhibited(DTV_AIR_ARGS(, ))
{
	return fAir->accepting ? 0 : kProhibited;
}

uint64_t DtvAirController::__kexthdr_slot_401(DTV_AIR_ARGS(, ))
{
	return fAir->workQueue != nullptr;
}

uint64_t DtvAirController::__kexthdr_slot_403(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->workQueue);
}

uint64_t DtvAirController::__kexthdr_pure_409_handleCardSpecific(DTV_AIR_ARGS(, ))
{
	return result(kIOReturnUnsupported);
}

uint64_t DtvAirController::__kexthdr_pure_414_getDRIVER_VERSION(DTV_AIR_ARGS(, data))
{
	return answerText(data, "Broadcom CYW43455 SDIO");
}

uint64_t DtvAirController::__kexthdr_pure_415_getHARDWARE_VERSION(DTV_AIR_ARGS(, data))
{
	return answerText(data, "Broadcom CYW43455 rev 6");
}

uint64_t DtvAirController::__kexthdr_pure_416_getCARD_CAPABILITIES(DTV_AIR_ARGS(, data))
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	dtv_wcl_card_capabilities(bytesOf(data), fAir->sae != kDtvAirSaeOff);
	return kIOReturnSuccess;
}

/* apple80211_power_data: a version, how many radios, the state of each. */
uint64_t DtvAirController::__kexthdr_pure_417_getPOWER(DTV_AIR_ARGS(, data))
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	bool up = fAir->radioUp;
	IOLockUnlock(fAir->lock);
	dtvAirPut32(bytesOf(data), 0, 1);
	dtvAirPut32(bytesOf(data), 4, 1);
	dtvAirPut32(bytesOf(data), 8, up ? 1 : 0);
	return kIOReturnSuccess;
}

uint64_t DtvAirController::__kexthdr_pure_418_setPOWER(DTV_AIR_ARGS(, data))
{
	struct DtvAir *air = fAir;

	if (data == 0 || dtvAirGet32(bytesOf(data), 4) != 1 || dtvAirGet32(bytesOf(data), 8) > 1) {
		return result(kIOReturnBadArgument);
	}
	bool up = dtvAirGet32(bytesOf(data), 8) != 0;
	IOLockLock(air->lock);
	bool was = air->radioUp;
	air->radioUp = up;
	if (up != was) {
		air->powerTarget = up;
		air->powerPending = true;
	}
	air->announcePending = up;
	if (!up) {
		air->leavePending = true;
		air->joinPending = false;
		if (air->scanPending || air->scanRunning) {
			air->scanEnd = (uint32_t)kIOReturnOffline;
		}
	}
	IOLockUnlock(air->lock);
	air->wake(air->wakeCtx);
	IOLog("dtv air: macOS wants the radio %s (it was %s)\n", up ? "on" : "off",
	      was ? "on" : "off");
	return kIOReturnSuccess;
}

/* apple80211_country_code_data: a version, three letters. */
uint64_t DtvAirController::__kexthdr_pure_419_getCOUNTRY_CODE(DTV_AIR_ARGS(, data))
{
	char country[3];

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	memcpy(country, fAir->channels.country, sizeof(country));
	IOLockUnlock(fAir->lock);
	if (country[0] == 0) {
		return result(kIOReturnNotReady);
	}
	dtvAirPut32(bytesOf(data), 0, 1);
	memcpy(bytesOf(data) + 4, country, sizeof(country));
	return kIOReturnSuccess;
}

static char upperLetter(uint8_t c)
{
	if (c >= 'a' && c <= 'z') {
		c = (uint8_t)(c - 'a' + 'A');
	}
	return c >= 'A' && c <= 'Z' ? (char)c : 0;
}

uint64_t DtvAirController::__kexthdr_pure_420_setCOUNTRY_CODE(DTV_AIR_ARGS(, data))
{
	struct DtvAir *air = fAir;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	char first = upperLetter(bytesOf(data)[4]), second = upperLetter(bytesOf(data)[5]);
	if (first == 0 || second == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(air->lock);
	bool accepting = air->accepting;
	if (accepting &&
	    (air->channels.country[0] != first || air->channels.country[1] != second)) {
		air->countryAsked[0] = first;
		air->countryAsked[1] = second;
		air->countryPending = true;
	}
	IOLockUnlock(air->lock);
	if (!accepting) {
		return result(kIOReturnNotReady);
	}
	air->wake(air->wakeCtx);
	return kIOReturnSuccess;
}

uint64_t DtvAirController::__kexthdr_pure_421_setGET_DEBUG_INFO(DTV_AIR_ARGS(, ))
{
	return result(kIOReturnUnsupported);
}

uint64_t DtvAirController::__kexthdr_pure_430_getLogger(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->logStream);
}

uint64_t DtvAirController::__kexthdr_pure_438_getFaultReporterFromDriver(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->faults);
}

/* ---- The station: the interface ---------------------------------------------------------- */

IOWorkLoop *DtvAirStation::getWorkLoop() const
{
	return fAir->workQueue;
}

uint64_t DtvAirStation::__kexthdr_slot_272(DTV_AIR_ARGS(flags, ))
{
	IOReturn rc =
	    (IOReturn)IO80211InfraProtocol::__kexthdr_slot_272(flags, 0u, 0u, 0u, 0u, 0u, 0u);

	if (rc == kIOReturnSuccess) {
		uint8_t address[6];

		dtvAirEnableQueues(fAir, true);
		IOLockLock(fAir->lock);
		memcpy(address, fAir->address, sizeof(address));
		IOLockUnlock(fAir->lock);
		/* setLinkLayerAddress: the interface shows the address that the station uses */
		(void)__kexthdr_slot_346(pointer(address), 0u, 0u, 0u, 0u, 0u, 0u);
	}
	IOLog("dtv air: the interface is enabled: 0x%x\n", (uint32_t)rc);
	return result(rc);
}

uint64_t DtvAirStation::__kexthdr_slot_273(DTV_AIR_ARGS(flags, ))
{
	dtvAirEnableQueues(fAir, false);
	IOReturn rc =
	    (IOReturn)IO80211InfraProtocol::__kexthdr_slot_273(flags, 0u, 0u, 0u, 0u, 0u, 0u);

	IOLog("dtv air: the interface is disabled: 0x%x\n", (uint32_t)rc);
	return result(rc);
}

uint64_t DtvAirStation::__kexthdr_slot_421(DTV_AIR_ARGS(, ))
{
	return fAir->accepting ? 0 : kProhibited;
}

uint64_t DtvAirStation::__kexthdr_slot_429(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->logStream);
}

uint64_t DtvAirStation::__kexthdr_slot_442(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->rxDone);
}

uint64_t DtvAirStation::__kexthdr_slot_443(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->txDone);
}

uint64_t DtvAirStation::__kexthdr_slot_444(DTV_AIR_ARGS(category, ))
{
	uint32_t index = (uint32_t)category;

	return index < DTV_AIR_TX_QUEUES ? pointer(fAir->submission[index]) : 0;
}

uint64_t DtvAirStation::__kexthdr_slot_445(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->pool);
}

uint64_t DtvAirStation::__kexthdr_slot_446(DTV_AIR_ARGS(, ))
{
	return pointer(fAir->pool);
}

uint64_t DtvAirStation::__kexthdr_slot_449(DTV_AIR_ARGS(, ))
{
	return DTV_AIR_TX_QUEUES;
}

/* setMacAddress: a private address of macOS's, or the card's own again. */
uint64_t DtvAirStation::__kexthdr_pure_483(DTV_AIR_ARGS(address, ))
{
	struct DtvAir *air = fAir;

	if (address == 0 || !dtvAirUnicast(bytesOf(address))) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(air->lock);
	memcpy(air->address, bytesOf(address), sizeof(air->address));
	air->addressPending = true;
	IOLockUnlock(air->lock);
	air->wake(air->wakeCtx);
	if (air->queuesEnabled) {
		(void)__kexthdr_slot_346(address, 0u, 0u, 0u, 0u, 0u, 0u);
	}
	return kIOReturnSuccess;
}

/* ---- The station: what the link is like -------------------------------------------------- */

uint64_t DtvAirStation::__kexthdr_pure_484_getCHANNEL(DTV_AIR_ARGS(data, ))
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	uint16_t chanspec = fAir->associated ? fAir->chanspec : 0;
	IOLockUnlock(fAir->lock);
	return result(chanspec != 0 && dtv_wcl_channel_data(bytesOf(data), chanspec)
			  ? kIOReturnSuccess
			  : kIOReturnNotReady);
}

uint64_t DtvAirStation::__kexthdr_pure_485_getPOWERSAVE(DTV_AIR_ARGS(data, ))
{
	return answerWord(data, 0); /* off, and the core keeps it so */
}

uint64_t DtvAirStation::__kexthdr_pure_487_getRATE(DTV_AIR_ARGS(data, ))
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	bool associated = fAir->associated;
	/* until the firmware says it, the top rate of one stream in the band */
	uint32_t mbps = fAir->mbps != 0 ? fAir->mbps : fAir->band5g ? 433 : 72;
	IOLockUnlock(fAir->lock);
	if (!associated) {
		return result(kIOReturnNotReady);
	}
	dtv_wcl_rate_data(bytesOf(data), mbps);
	return kIOReturnSuccess;
}

uint64_t DtvAirStation::__kexthdr_pure_488_getOP_MODE(DTV_AIR_ARGS(data, ))
{
	return answerWord(data, 1); /* APPLE80211_M_STA */
}

uint64_t DtvAirStation::__kexthdr_pure_489_getRSSI(DTV_AIR_ARGS(data, ))
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	int16_t rssi = fAir->associated ? fAir->rssi : 0;
	IOLockUnlock(fAir->lock);
	return result(dtv_wcl_rssi_data(bytesOf(data), rssi) ? kIOReturnSuccess
							     : kIOReturnNotReady);
}

uint64_t DtvAirStation::__kexthdr_pure_490_getSUPPORTED_CHANNELS(DTV_AIR_ARGS(data, ))
{
	IOReturn rc = kIOReturnNotReady;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	if (fAir->channels.count != 0) {
		rc = kIOReturnUnsupported;
		if (dtv_wcl_supported_country(&fAir->channels, bytesOf(data))) {
			(void)dtv_wcl_supported_channels(&fAir->channels, bytesOf(data));
			rc = kIOReturnSuccess;
		}
	}
	IOLockUnlock(fAir->lock);
	return result(rc);
}

/* The rate in use, once the firmware has said one. */
static bool currentRate(struct DtvAir *air, struct dtv_wcl_rate *rate)
{
	IOLockLock(air->lock);
	uint32_t word = air->connected ? air->nrate : 0;
	IOLockUnlock(air->lock);
	if (word == 0) {
		return false;
	}
	dtv_wcl_rate_decode(word, rate);
	return true;
}

uint64_t DtvAirStation::__kexthdr_pure_491_getGUARD_INTERVAL(DTV_AIR_ARGS(data, ))
{
	struct dtv_wcl_rate rate;

	return currentRate(fAir, &rate) ? answerWord(data, rate.guard_ns)
					: result(kIOReturnNotReady);
}

uint64_t DtvAirStation::__kexthdr_pure_492_getMCS(DTV_AIR_ARGS(data, ))
{
	struct dtv_wcl_rate rate;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	if (!currentRate(fAir, &rate)) {
		return result(kIOReturnNotReady);
	}
	dtv_wcl_mcs_data(bytesOf(data), &rate);
	return kIOReturnSuccess;
}

uint64_t DtvAirStation::__kexthdr_pure_495_getMCS_VHT(DTV_AIR_ARGS(data, ))
{
	struct dtv_wcl_rate rate;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	if (!currentRate(fAir, &rate)) {
		return result(kIOReturnNotReady);
	}
	dtv_wcl_vht_mcs_data(bytesOf(data), &rate);
	return kIOReturnSuccess;
}

uint64_t DtvAirStation::__kexthdr_pure_523_getNSS(DTV_AIR_ARGS(data, ))
{
	struct dtv_wcl_rate rate;

	return currentRate(fAir, &rate) ? answerWord(data, rate.streams)
					: result(kIOReturnNotReady);
}

/* apple80211_hw_mac_address: the card's own, whatever address the station uses. */
uint64_t DtvAirStation::__kexthdr_pure_524_getHW_ADDR(DTV_AIR_ARGS(data, ))
{
	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	dtvAirPut32(bytesOf(data), 0, 1);
	memcpy(bytesOf(data) + 4, fAir->cardAddress, sizeof(fAir->cardAddress));
	return kIOReturnSuccess;
}

uint64_t DtvAirStation::__kexthdr_pure_537_getWCL_BSS_INFO(DTV_AIR_ARGS(data, ))
{
	bool known;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	known =
	    fAir->associated && fAir->beaconLen != 0 &&
	    dtv_wcl_bss_info(bytesOf(data), fAir->beacon, fAir->beaconLen, fAir->rssi, fAir->noise);
	IOLockUnlock(fAir->lock);
	return result(known ? kIOReturnSuccess : (IOReturn)DTV_WCL_NOT_ASSOCIATED);
}

uint64_t DtvAirStation::__kexthdr_pure_538_getWCL_TRAFFIC_COUNTERS(DTV_AIR_ARGS(data, ))
{
	uint64_t now = 0;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	dtv_wcl_traffic(bytesOf(data), __atomic_load_n(&fAir->txPackets, __ATOMIC_RELAXED),
			__atomic_load_n(&fAir->rxPackets, __ATOMIC_RELAXED), now);
	return kIOReturnSuccess;
}

uint64_t DtvAirStation::__kexthdr_pure_544_getWCL_EXTENDED_BSS_INFO(DTV_AIR_ARGS(data, ))
{
	bool associated;

	if (data == 0) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(fAir->lock);
	associated = fAir->associated;
	if (associated) {
		dtv_wcl_extended_bss(bytesOf(data), fAir->band5g, fAir->rsn, fAir->rsnLen);
	}
	IOLockUnlock(fAir->lock);
	return result(associated ? kIOReturnSuccess : (IOReturn)DTV_WCL_NOT_ASSOCIATED);
}

/* ---- The station: what macOS asks for ---------------------------------------------------- */

uint64_t DtvAirStation::__kexthdr_pure_614_setWCL_SCAN_REQ(DTV_AIR_ARGS(data, ))
{
	struct DtvAir *air = fAir;
	struct dtv_wcl_scan scan;
	IOReturn rc = kIOReturnNotReady;
	bool joining;

	if (data == 0 || !dtv_wcl_scan_read(bytesOf(data), DTV_WCL_SCAN_BYTES, &scan)) {
		return result(kIOReturnBadArgument);
	}
	if (scan.type < 1 || scan.type > 3) {
		IOLog("dtv air: a scan of the type %u: not served\n", scan.type);
		return result(kIOReturnUnsupported);
	}
	IOLockLock(air->lock);
	/* the card takes no scan while it joins */
	joining =
	    air->joinPending || air->phase == kDtvAirJoining || air->phase == kDtvAirAssociated;
	if (air->accepting && air->radioUp) {
		rc = kIOReturnBusy;
		if (!joining && !air->scanPending && !air->scanRunning) {
			memcpy(air->scanRequest, bytesOf(data), sizeof(air->scanRequest));
			air->scanPending = true;
			rc = kIOReturnSuccess;
		}
	}
	IOLockUnlock(air->lock);
	if (rc == kIOReturnSuccess) {
		air->wake(air->wakeCtx);
	}
	return result(rc);
}

uint64_t DtvAirStation::__kexthdr_pure_609_setWCL_SCAN_ABORT(DTV_AIR_ARGS(, ))
{
	struct DtvAir *air = fAir;

	IOLockLock(air->lock);
	if ((air->scanPending || air->scanRunning) && air->scanEnd == 0) {
		air->scanEnd = dtv_wcl_scan_status(DTV_CYW_EVENT_STATUS_ABORTED);
	}
	IOLockUnlock(air->lock);
	air->wake(air->wakeCtx);
	return kIOReturnSuccess;
}

/* The key of the network to come.  The core does the handshake and gives the firmware its keys: of
 * all that macOS may give here, only the PMK is of use.  A password for SAE comes with its join. */
uint64_t DtvAirStation::__kexthdr_pure_562_setCIPHER_KEY(DTV_AIR_ARGS(data, ))
{
	struct DtvAir *air = fAir;
	struct dtv_wcl_key key;
	IOReturn rc = kIOReturnSuccess;

	if (data == 0 || !dtv_wcl_key_read(bytesOf(data), DTV_WCL_KEY_BYTES, &key)) {
		return result(kIOReturnBadArgument);
	}
	IOLog("dtv air: macOS gives a key: cipher %u, %u bytes\n", key.cipher, key.length);
	if (key.cipher == 9) {
		return result(kIOReturnUnsupported); /* an MSK: 802.1X, which is not done here */
	}
	if (key.cipher != 6) {
		return kIOReturnSuccess;
	}
	if (key.length != 0 && key.length != DTV_WPA2_PMK_BYTES) {
		return result(kIOReturnBadArgument);
	}
	IOLockLock(air->lock);
	if (!air->accepting) {
		rc = kIOReturnNotReady;
	} else {
		dtvAirWipe(air->pmk, sizeof(air->pmk));
		air->havePmk = key.length != 0;
		if (air->havePmk) {
			memcpy(air->pmk, key.key, sizeof(air->pmk));
		}
	}
	IOLockUnlock(air->lock);
	return result(rc);
}

static const char *authName(const struct dtv_wcl_join *join)
{
	switch (join->auth) {
	case DTV_WCL_AUTH_OPEN:
		return "open";
	case DTV_WCL_AUTH_PSK:
		return join->sae ? "WPA2 or SAE" : "WPA2";
	case DTV_WCL_AUTH_SAE:
		return "SAE";
	default:
		return "an authentication that we do not have";
	}
}

uint64_t DtvAirStation::__kexthdr_pure_615_setWCL_ASSOCIATE(DTV_AIR_ARGS(data, ))
{
	struct DtvAir *air = fAir;
	struct dtv_wcl_join join;
	IOReturn rc = kIOReturnNotReady;

	if (data == 0 || !dtv_wcl_join_read(bytesOf(data), DTV_WCL_ASSOCIATE_BYTES, &join)) {
		IOLog("dtv air: macOS wants to join, by a request that cannot be read: refused\n");
		return result(kIOReturnBadArgument);
	}
	IOLog("dtv air: macOS wants to join: %s, %u access points, %s\n", authName(&join),
	      join.candidate_count,
	      join.password != nullptr ? "with a password"
	      : join.pmk != nullptr	? "with a key"
					: "no key");
	if (join.auth != DTV_WCL_AUTH_PSK && !(join.sae && air->sae != kDtvAirSaeOff)) {
		return result(kIOReturnUnsupported);
	}
	IOLockLock(air->lock);
	if (air->accepting && air->radioUp) {
		memcpy(air->joinRequest, bytesOf(data), sizeof(air->joinRequest));
		if (join.pmk != nullptr) {
			memcpy(air->pmk, join.pmk, sizeof(air->pmk));
			air->havePmk = true;
		}
		air->joinPending = true;
		air->leavePending = false;
		air->abortPending = false;
		rc = kIOReturnSuccess;
	}
	IOLockUnlock(air->lock);
	if (rc == kIOReturnSuccess) {
		air->wake(air->wakeCtx);
	}
	return result(rc);
}

/* A leave, or the end of a join, takes the place of a join that waits. */
static uint64_t endLink(struct DtvAir *air, bool *pending, const char *what)
{
	IOLog("dtv air: macOS wants to %s\n", what);
	IOLockLock(air->lock);
	*pending = true;
	air->joinPending = false;
	dtvAirWipe(air->joinRequest, sizeof(air->joinRequest)); /* and what was typed for it */
	IOLockUnlock(air->lock);
	air->wake(air->wakeCtx);
	return kIOReturnSuccess;
}

uint64_t DtvAirStation::__kexthdr_pure_603_setWCL_LEAVE_NETWORK(DTV_AIR_ARGS(, ))
{
	return endLink(fAir, &fAir->leavePending, "leave the network");
}

uint64_t DtvAirStation::__kexthdr_pure_612_setWCL_JOIN_ABORT(DTV_AIR_ARGS(, ))
{
	return endLink(fAir, &fAir->abortPending, "give up the join");
}

uint64_t DtvAirStation::__kexthdr_pure_617_setWCL_LINK_UP_DONE(DTV_AIR_ARGS(, ))
{
	IOLog("dtv air: macOS says that the link is up\n");
	return kIOReturnSuccess;
}

#define DTV_AIR_TAKE(slot)                                                                         \
	uint64_t DtvAirStation::__kexthdr_pure_##slot(DTV_AIR_ARGS(, ))                            \
	{                                                                                          \
		return kIOReturnSuccess;                                                           \
	}
DTV_AIR_TAKE(564_setPOWERSAVE)
DTV_AIR_TAKE(574_setOFFLOAD_ARP)
DTV_AIR_TAKE(598_setBSS_BLACKLIST)
DTV_AIR_TAKE(601_setPM_MODE)
DTV_AIR_TAKE(610_setWCL_REAL_TIME_MODE)
DTV_AIR_TAKE(611_setWCL_ARP_MODE)
DTV_AIR_TAKE(616_setWCL_QOS_PARAMS)
DTV_AIR_TAKE(638_setIPV4_PARAMS)
DTV_AIR_TAKE(646_setWCL_UPDATE_FAST_LANE)

#define DTV_AIR_REFUSE(slot)                                                                       \
	uint64_t DtvAirStation::__kexthdr_pure_##slot(DTV_AIR_ARGS(, ))                            \
	{                                                                                          \
		static volatile bool said;                                                         \
		return refuse(&said, #slot);                                                       \
	}
DTV_AIR_REFUSED_SLOTS(DTV_AIR_REFUSE)

/* ---- The start --------------------------------------------------------------------------- */

/* One line per step: the last one in the log is where the start stopped. */
static bool step(const char *what, IOReturn code)
{
	if (code == kIOReturnSuccess) {
		IOLog("dtv air: %s: done\n", what);
		return true;
	}
	IOLog("dtv air: %s: FAILED (0x%x)\n", what, (uint32_t)code);
	return false;
}

static bool step(const char *what, bool done)
{
	return step(what, (IOReturn)(done ? kIOReturnSuccess : kIOReturnError));
}

static bool makeObjects(struct DtvAir *air)
{
	air->provider = IOService::getResourceService();
	air->baseLoop = IOWorkLoop::workLoop();
	air->workQueue = IO80211WorkQueue::workQueue();
	air->controller = new DtvAirController;
	air->station = new DtvAirStation;
	if (air->controller != nullptr) {
		air->controller->fAir = air;
	}
	if (air->station != nullptr) {
		air->station->fAir = air;
	}
	return step("the work queue and the two objects",
		    air->provider != nullptr && air->baseLoop != nullptr &&
			air->workQueue != nullptr && air->controller != nullptr &&
			air->station != nullptr);
}

/* CoreCapture's log pipe and fault pipe, a stream in each, and the reporter that the family's peer
 * manager registers with: it needs them all to start.  The numbers are Pectin's. */
static bool makeCapture(struct DtvAir *air)
{
	CCPipeOptions pipe;
	CCStreamOptions stream;
	const uint16_t entries = 150;

	bzero(&pipe, sizeof(pipe));
	dtvAirPut32(pipe.bytes, 0x10, 64 * 1024);
	dtvAirPut32(pipe.bytes, 0x20, 1000);
	dtvAirPut32(pipe.bytes, 0x224, 2 * 1024 * 1024);
	dtvAirPut32(pipe.bytes, 0x228, 2);
	bzero(&stream, sizeof(stream));
	dtvAirPut32(stream.bytes, 0x08, UINT32_MAX);
	dtvAirPut32(stream.bytes, 0x0c, UINT32_MAX);
	memcpy(stream.bytes + 0x150, &entries, sizeof(entries));

	air->logPipe = CCPipe::withOwnerNameCapacity(air->controller, "CYW43455", kFamily, &pipe);
	air->logPipeStarted = air->logPipe != nullptr && air->logPipe->start(air->controller);
	if (!step("CoreCapture's log pipe", air->logPipeStarted)) {
		return false;
	}
	air->logStream = CCLogStream::withPipeAndName(air->logPipe, "Driver", &stream);
	air->logStreamStarted = air->logStream != nullptr && air->logStream->start(air->logPipe);
	if (!step("the log stream", air->logStreamStarted)) {
		return false;
	}

	dtvAirPut32(pipe.bytes, 0, 1); /* a pipe of data, not of text */
	dtvAirPut32(stream.bytes, 0, 1);
	air->faultPipe =
	    CCPipe::withOwnerNameCapacity(air->controller, "CYW43455Faults", kFamily, &pipe);
	air->faultPipeStarted = air->faultPipe != nullptr && air->faultPipe->start(air->controller);
	if (!step("CoreCapture's fault pipe", air->faultPipeStarted)) {
		return false;
	}
	air->faultStream = CCDataStream::withPipeAndName(air->faultPipe, "Faults", &stream);
	air->faultStreamStarted =
	    air->faultStream != nullptr && air->faultStream->start(air->faultPipe);
	if (!step("the fault stream", air->faultStreamStarted)) {
		return false;
	}
	CCFaultReporter *reporter =
	    CCFaultReporter::withStreamWorkloop(air->faultStream, air->baseLoop);
	if (reporter != nullptr) {
		air->faults = IO80211FaultReporter::allocWithParams(reporter); /* it retains it */
		reporter->release();
	}
	return step("the fault reporter", air->faults != nullptr);
}

static bool publishMedia(struct DtvAir *air)
{
	OSDictionary *media = OSDictionary::withCapacity(2);
	IONetworkMedium *inactive = IONetworkMedium::medium(kMediaInactive, 0, 0, 0, nullptr);
	IONetworkMedium *automatic = IONetworkMedium::medium(kMediaAuto, 0, 0, 0, nullptr);
	/* slots 308, publishMediumDictionary, and 309, setSelectedMedium: a bool is a byte */
	bool done = media != nullptr && inactive != nullptr && automatic != nullptr &&
		    IONetworkMedium::addMedium(media, inactive) &&
		    IONetworkMedium::addMedium(media, automatic) &&
		    (uint8_t)air->controller->__kexthdr_slot_308(pointer(media), 0u, 0u, 0u, 0u, 0u,
								 0u) != 0 &&
		    (uint8_t)air->controller->__kexthdr_slot_309(pointer(automatic), 0u, 0u, 0u, 0u,
								 0u, 0u) != 0;

	OSSafeReleaseNULL(automatic);
	OSSafeReleaseNULL(inactive);
	OSSafeReleaseNULL(media);
	return done;
}

static IOReturn availableGated(OSObject *, void *argument, void *isAvailable, void *, void *)
{
	struct DtvAir *air = static_cast<struct DtvAir *>(argument);
	bool available = *static_cast<const bool *>(isAvailable);
	IO80211ControllerMonitor *monitor = dtvAirMonitor(air->controller);
	uint8_t event[DTV_WCL_AVAILABLE_BYTES];

	if (monitor == nullptr) {
		return kIOReturnNotReady;
	}
	dtv_wcl_available(event, available,
			  available ? DTV_WCL_RADIO_POWERED_ON : (uint32_t)kIOReturnOffline);
	dtvAirPostMessageSync(air->controller, air->station, DTV_WCL_MSG_DRIVER_AVAILABLE, event,
			      sizeof(event), true);
	return dtvAirMonitorAvailable(monitor) == available ? kIOReturnSuccess : kIOReturnError;
}

static IOReturn publish(struct DtvAir *air, bool available)
{
	return dtvAirRunGated(air->gate, availableGated, air, &available, nullptr, nullptr);
}

void dtvAirPublish(struct DtvAir *air, bool available)
{
	IOReturn rc = publish(air, available);

	IOLog("dtv air: the driver is said to be %s: 0x%x\n", available ? "there" : "gone",
	      (uint32_t)rc);
}

static bool startSteps(struct DtvAir *air)
{
	if (!makeObjects(air) || !step("the controller's init", air->controller->init(nullptr))) {
		return false;
	}
	air->controllerAttached = air->controller->attach(air->provider);
	if (!step("the controller's attach", air->controllerAttached) || !makeCapture(air)) {
		return false;
	}
	air->controllerStarted = air->controller->start(air->provider);
	if (!step("the controller's start", air->controllerStarted) ||
	    !step("the media", publishMedia(air))) {
		return false;
	}
	/* slot 405, getIO80211CommandGate */
	air->gate = reinterpret_cast<IO80211CommandGate *>(
	    air->controller->__kexthdr_slot_405(0u, 0u, 0u, 0u, 0u, 0u, 0u));
	if (!step("the command gate", air->gate != nullptr) ||
	    !step("the station's init", air->station->init())) {
		return false;
	}
	/* slot 425, init(IOService *, ether_addr *) */
	uint8_t address[6];
	memcpy(address, air->cardAddress, sizeof(address));
	if (!step("the station's address", (uint8_t)air->station->__kexthdr_slot_425(
					       pointer(static_cast<IOService *>(air->controller)),
					       pointer(address), 0u, 0u, 0u, 0u, 0u) != 0)) {
		return false;
	}
	dtvAirSetRole(air->station, kInfrastructureRole);
	air->stationAttached = air->station->attach(air->controller);
	if (!step("the station's attach", air->stationAttached)) {
		return false;
	}
	air->stationStarted = air->station->start(air->controller);
	if (!step("the station's start", air->stationStarted)) {
		return false;
	}
	/* slot 447, attachInterface(OSObject *, IOService *) */
	air->linked =
	    (uint8_t)air->controller->__kexthdr_slot_447(
		pointer(static_cast<OSObject *>(air->station)),
		pointer(static_cast<IOService *>(air->controller)), 0u, 0u, 0u, 0u, 0u) != 0;
	if (!step("the interface's attach", air->linked) ||
	    !step("the packets' pool and queues", dtvAirMakeQueues(air))) {
		return false;
	}

	/* slot 326, deferBSDAttach: en1 appears once macOS knows that its driver is there */
	DtvAirRegistration info;
	if (!step("the interface's description", dtvAirDescribe(air, &info)) ||
	    !step("the BSD interface, held",
		  (IOReturn)air->station->__kexthdr_slot_326(1u, 0u, 0u, 0u, 0u, 0u, 0u)) ||
	    !step("the interface's registration", dtvAirRegisterQueues(air, &info))) {
		return false;
	}
	IOLockLock(air->lock);
	air->accepting = true;
	IOLockUnlock(air->lock);
	if (!step("the driver said to be there", publish(air, true))) {
		return false;
	}
	if (!step("the BSD interface, let go",
		  (IOReturn)air->station->__kexthdr_slot_326(0u, 0u, 0u, 0u, 0u, 0u, 0u))) {
		(void)publish(air, false);
		return false;
	}
	air->station->registerService();
	air->controller->registerService();
	return true;
}

/* ---- The rollback ------------------------------------------------------------------------ */

static IOReturn stopStationGated(OSObject *, void *argument, void *, void *, void *)
{
	struct DtvAir *air = static_cast<struct DtvAir *>(argument);

	if (air->linked) {
		/* slot 448, detachInterface(OSObject *, bool) */
		(void)air->controller->__kexthdr_slot_448(
		    pointer(static_cast<OSObject *>(air->station)), 0u, 0u, 0u, 0u, 0u, 0u);
	}
	air->station->stop(air->controller);
	return kIOReturnSuccess;
}

static void stopStarted(IOService *object, IOService *provider, bool started)
{
	if (started) {
		object->stop(provider);
	}
}

/* Undoes the steps that were done, in Pectin's order.  It comes once: the flags stay as they are.
 */
static void rollback(struct DtvAir *air)
{
	IOLockLock(air->lock);
	air->accepting = false;
	IOLockUnlock(air->lock);
	if (air->stationStarted) {
		/* under the gate: the family sleeps on it while its queue drains */
		IOReturn rc =
		    dtvAirRunGated(air->gate, stopStationGated, air, nullptr, nullptr, nullptr);
		IOLog("dtv air: the station is stopped: 0x%x\n", (uint32_t)rc);
	}
	if (air->stationAttached) {
		air->station->detach(air->controller);
	}
	dtvAirDropQueues(air);
	OSSafeReleaseNULL(air->station);
	stopStarted(air->controller, air->provider, air->controllerStarted);
	if (air->controllerAttached) {
		air->controller->detach(air->provider);
	}
	OSSafeReleaseNULL(air->faults);
	stopStarted(air->faultStream, air->faultPipe, air->faultStreamStarted);
	stopStarted(air->logStream, air->logPipe, air->logStreamStarted);
	OSSafeReleaseNULL(air->faultStream);
	OSSafeReleaseNULL(air->logStream);
	stopStarted(air->faultPipe, air->controller, air->faultPipeStarted);
	stopStarted(air->logPipe, air->controller, air->logPipeStarted);
	OSSafeReleaseNULL(air->faultPipe);
	OSSafeReleaseNULL(air->logPipe);
	OSSafeReleaseNULL(air->controller);
	OSSafeReleaseNULL(air->workQueue);
	OSSafeReleaseNULL(air->baseLoop);
	air->gate = nullptr;
}

/* ---- The facade -------------------------------------------------------------------------- */

struct DtvAir *dtv_air_create(void (*wake)(void *ctx), void *ctx)
{
	struct DtvAir *air = static_cast<struct DtvAir *>(IOMalloc(sizeof(*air)));

	if (air == nullptr) {
		return nullptr;
	}
	bzero(air, sizeof(*air));
	air->wake = wake;
	air->wakeCtx = ctx;
	air->lock = IOLockAlloc();
	if (air->lock == nullptr) {
		IOFree(air, sizeof(*air));
		return nullptr;
	}
	return air;
}

void dtv_air_free(struct DtvAir *air)
{
	if (air != nullptr) {
		IOLockFree(air->lock);
		IOFree(air, sizeof(*air));
	}
}

bool dtv_air_start(struct DtvAir *air, struct dtv_cyw43455 *core)
{
	struct dtv_cyw43455_link link;
	int sae = kDtvAirSaeAlone;

	air->core = core;
	(void)PE_parse_boot_argn("dtvwifi_sae", &sae, sizeof(sae));
	air->sae = !dtv_cyw43455_has_sae(core) || sae == 0 ? kDtvAirSaeOff
		   : sae == 2				   ? kDtvAirSaeWhole
							   : kDtvAirSaeAlone;
	IOLog("dtv air: WPA3: %s\n",
	      air->sae == kDtvAirSaeOff	    ? "no"
	      : air->sae == kDtvAirSaeWhole ? "yes, and of a network that takes WPA2 too"
					    : "yes, of a network that takes nothing else");
	memcpy(air->cardAddress, core->mac, sizeof(air->cardAddress));
	memcpy(air->address, core->mac, sizeof(air->address));
	air->radioUp = true;
	if (dtv_cyw43455_link_state(core, &link) == DTV_CYW43455_OK) {
		air->countries = link.countries;
	}
	if (!dtvAirReadChannels(air)) {
		IOLog("dtv air: the firmware's channels could not be read: macOS will see none\n");
	}
	dtvWiFiGuardBegin(&air->guard);
	if (startSteps(air)) {
		IOLog("dtv air: started: macOS drives the Wi-Fi card\n");
		return true;
	}
	rollback(air);
	IOLog("dtv air: not started: the steps done were undone, there is no Wi-Fi\n");
	return false;
}
