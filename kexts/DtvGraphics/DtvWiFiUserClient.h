/*
 * DtvWiFiUserClient.h: what the user client of DtvWiFi and tools/wifi/dtv-wifi.c say to each
 * other.  Fixed sizes, checked on both sides, no pointer.  The numbers of a state and of a
 * refusal are those of dtv_cyw43455.h.
 */
#ifndef DTV_WIFI_USER_CLIENT_H
#define DTV_WIFI_USER_CLIENT_H

#include <stdint.h>

#define DTV_WIFI_UC_SSID_MAX 32u
#define DTV_WIFI_UC_PMK_BYTES 32u
#define DTV_WIFI_UC_BSSID_BYTES 6u
#define DTV_WIFI_UC_SCAN_MAX 48u

/* The methods: the selectors of IOConnectCallStructMethod.  SCAN, JOIN and LEAVE only ask; how
 * it ended is in STATUS. */
enum dtv_wifi_uc_method {
	DTV_WIFI_UC_SCAN = 0,	/* a scan now; STATUS's scans moves when it is over */
	DTV_WIFI_UC_TABLE = 1,	/* out: struct dtv_wifi_uc_table */
	DTV_WIFI_UC_JOIN = 2,	/* in: struct dtv_wifi_uc_join */
	DTV_WIFI_UC_LEAVE = 3,
	DTV_WIFI_UC_STATUS = 4, /* out: struct dtv_wifi_uc_status */
	/* out: struct dtv_wifi_uc_counters; apart, so that an older tool still reads STATUS */
	DTV_WIFI_UC_COUNTERS = 5,
};

/* One network of the scan's table.  Its name goes to the caller, who is root and asked; the
 * kernel's log never has it.  The bytes are whatever the neighbour chose. */
struct dtv_wifi_uc_bss {
	uint8_t bssid[DTV_WIFI_UC_BSSID_BYTES];
	uint8_t ssid[DTV_WIFI_UC_SSID_MAX];
	uint8_t ssid_len;
	uint8_t channel;
	uint8_t band_5g;
	uint8_t security; /* bit 0 privacy, bit 1 WPA, bit 2 RSN (WPA2, WPA3) */
	int16_t rssi;	  /* dBm */
};

struct dtv_wifi_uc_table {
	uint32_t total; /* how many the driver knows */
	uint32_t count; /* how many follow */
	struct dtv_wifi_uc_bss bss[DTV_WIFI_UC_SCAN_MAX];
};

struct dtv_wifi_uc_join {
	uint8_t ssid[DTV_WIFI_UC_SSID_MAX];
	uint8_t ssid_len;
	uint8_t pmk[DTV_WIFI_UC_PMK_BYTES];
};

struct dtv_wifi_uc_status {
	uint32_t state;	  /* enum dtv_cyw43455_link_state */
	uint32_t refusal; /* enum dtv_cyw43455_refusal */
	uint32_t scanning;
	uint32_t scans;
	uint8_t bssid[DTV_WIFI_UC_BSSID_BYTES];
	uint8_t channel;
	uint8_t reserved;
	int32_t rssi;
	uint32_t eapol_sent, eapol_received;
	uint32_t data_blocked_tx, data_blocked_rx;
	uint32_t joins, leaves, rejoins, mic_failures;
};

/* Since the link last came up: struct dtv_cyw43455_counters, which says what each one means. */
struct dtv_wifi_uc_counters {
	uint32_t irqs;
	uint32_t wakes_irq, wakes_work, wakes_poll;
	uint32_t late, irq_held;
	uint32_t rx_data, tx_data;
	uint32_t credit_waits, data_dropped;
	int32_t power_save, power_save_found;
};

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IOUserClient.h>

struct dtv_cyw43455;

class DtvWiFiUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(DtvWiFiUserClient);

	/* DtvWiFi, retained: it owns the core, whose memory is there as long as this client is. */
	IOService *fOwner = nullptr;
	struct dtv_cyw43455 *fCore = nullptr;
	void (*fWake)(void *ctx) = nullptr;

	IOReturn post(int rc);
	IOReturn table(IOExternalMethodArguments *args);
	IOReturn join(IOExternalMethodArguments *args);
	IOReturn status(IOExternalMethodArguments *args);
	IOReturn counters(IOExternalMethodArguments *args);

      public:
	/* Before start(): whose client it is.  wake(owner) wakes the core's thread. */
	void setOwner(IOService *owner, struct dtv_cyw43455 *core, void (*wake)(void *ctx));

	bool initWithTask(task_t owningTask, void *securityToken, UInt32 type,
	    OSDictionary *properties) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
	    APPLE_KEXT_OVERRIDE;
};
#endif

#endif /* DTV_WIFI_USER_CLIENT_H */
