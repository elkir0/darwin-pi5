/*
 * DtvWiFiInterface.h: the CYW43455's network interface, an IOEthernetController of Apple's
 * IONetworkingFamily.  The class is declared here so that DtvWiFi.cpp can create it and call
 * its methods; the implementation is DtvWiFiInterface.cpp.  See that file for the full
 * description of the data path, the guard and the concurrency rules.
 */
#ifndef DTV_WIFI_INTERFACE_H
#define DTV_WIFI_INTERFACE_H

#include "IOEthernetController.h"
#include "dtv_cyw43455.h" /* DTV_CYW_DATA_MAX alone: the interface does not touch the core */
#include "dtv_netguard.h"

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <stdint.h>

struct IOEthernetAddress {
	uint8_t bytes[6];
};

class IONetworkMedium;
class IONetworkInterface;

#define DTV_WIFI_TX_SLOTS 16u
#define DTV_WIFI_MAX_FRAME DTV_CYW_DATA_MAX

class DtvWiFiInterface : public IOEthernetController
{
	OSDeclareDefaultStructors(DtvWiFiInterface);

	void (*fWake)(void *ctx) = nullptr;
	void *fWakeCtx = nullptr;

	IOLock *fTxLock = nullptr;
	uint8_t *fTxStaging = nullptr;
	uint8_t fTxHead = 0, fTxTail = 0;
	uint16_t fTxLen[DTV_WIFI_TX_SLOTS];
	uint8_t *fTxBuf[DTV_WIFI_TX_SLOTS];

	IONetworkInterface *fInterface = nullptr;
	volatile bool fInterfaceReady = false;
	IOWorkLoop *fWorkLoop = nullptr;
	IOEthernetAddress fAddress = {{0, 0, 0, 0, 0, 0}};
	IONetworkMedium *fMedium = nullptr;
	bool fLinkUp = false;
	bool fInputQueued = false;

	int fGuardMode = DTV_NETGUARD_MODE_LOCAL;
	uint64_t fGuardDropRx = 0;
	uint64_t fGuardDropTx = 0;
	uint64_t fGuardDropRxByVerdict[DTV_NETGUARD_VERDICT_COUNT] = {};
	uint64_t fGuardDropTxByVerdict[DTV_NETGUARD_VERDICT_COUNT] = {};
	uint64_t fTxDropped = 0;
	uint64_t fRxNoMbuf = 0;

	void countDecade(uint64_t *counter, const char *what);
	void countGuardDrop(uint64_t *total, uint64_t byVerdict[DTV_NETGUARD_VERDICT_COUNT],
	    int verdict, const char *dir);
	void reportLink(bool up);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop() const APPLE_KEXT_OVERRIDE;

	bool attachWifi(const uint8_t mac[6], void (*wake)(void *ctx), void *wakeCtx);
	bool dequeueTx(uint8_t *frame, uint32_t *len);
	void deliverRx(const uint8_t *frame, uint32_t len);
	void setLinkUp(bool up);

	uint64_t __kexthdr_slot_273(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_274(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_312(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_316(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_317(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_362_getHardwareAddress(uint64_t, uint64_t, uint64_t, uint64_t,
	    uint64_t, uint64_t, uint64_t) APPLE_KEXT_OVERRIDE;
};

#endif /* DTV_WIFI_INTERFACE_H */
