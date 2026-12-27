/*
 * DtvWiFiUserClient: the door of tools/wifi/dtv-wifi.c into DtvWiFi: scan, read the table, join
 * (a name and a PMK, never a passphrase), leave, status.
 *
 * Root alone opens it (kIOClientPrivilegeAdministrator, asked in initWithTask).  Every call
 * either posts a request to the core or copies what the core publishes, both under the core's
 * lock: no command goes to the card from here.  The family locks the close against the calls
 * (kIOUserClientDefaultLockingKey), and the driver is retained, so that no call finds the core
 * gone.  A client that closes, or dies, leaves the link as it is.
 */
#include "DtvWiFiUserClient.h"
#include "dtv_cyw43455.h"

#include <IOKit/IOKitKeysPrivate.h> /* the family's locking keys */
#include <IOKit/IOLib.h>
#include <string.h>

static_assert(DTV_WIFI_UC_PMK_BYTES == DTV_WPA2_PMK_BYTES, "the PMK's size");
static_assert(DTV_WIFI_UC_SSID_MAX == DTV_CYW_SSID_MAX, "the name's size");

OSDefineMetaClassAndStructors(DtvWiFiUserClient, IOUserClient);

bool
DtvWiFiUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type,
    OSDictionary *properties)
{
	if (clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		IOLog("dtv wifi: a user client without the administrator's privilege: refused\n");
		return false;
	}
	if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties)) {
		return false;
	}
	setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
	setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
	return true;
}

void
DtvWiFiUserClient::setOwner(IOService *owner, struct dtv_cyw43455 *core, void (*wake)(void *ctx))
{
	owner->retain();
	fOwner = owner;
	fCore = core;
	fWake = wake;
}

IOReturn
DtvWiFiUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

void
DtvWiFiUserClient::free(void)
{
	OSSafeReleaseNULL(fOwner);
	IOUserClient::free();
}

/* The core's answer to a request, as the family's; the thread is woken for one it took. */
IOReturn
DtvWiFiUserClient::post(int rc)
{
	switch (rc) {
	case DTV_CYW43455_OK:
		fWake(fOwner);
		return kIOReturnSuccess;
	case DTV_CYW43455_EBUSY:
		return kIOReturnBusy;
	case DTV_CYW43455_EINVAL:
		return kIOReturnBadArgument;
	case DTV_CYW43455_ENODEV:
		return kIOReturnNotReady; /* the firmware does not run */
	default:
		return kIOReturnError;
	}
}

IOReturn
DtvWiFiUserClient::table(IOExternalMethodArguments *args)
{
	struct dtv_wifi_uc_table *out = static_cast<struct dtv_wifi_uc_table *>(args->structureOutput);
	struct dtv_cyw43455_bss *all;
	const size_t bytes = sizeof(*all) * DTV_CYW_BSS_MAX;

	if (out == nullptr || args->structureOutputSize != sizeof(*out)) {
		return kIOReturnBadArgument;
	}
	all = static_cast<struct dtv_cyw43455_bss *>(IOMalloc(bytes)); /* too large for the stack */
	if (all == nullptr) {
		return kIOReturnNoMemory;
	}
	bzero(out, sizeof(*out));
	out->total = dtv_cyw43455_scan_table(fCore, all, DTV_CYW_BSS_MAX);
	out->count = out->total < DTV_WIFI_UC_SCAN_MAX ? out->total : DTV_WIFI_UC_SCAN_MAX;
	for (uint32_t i = 0; i < out->count; i++) {
		struct dtv_wifi_uc_bss *to = &out->bss[i];

		memcpy(to->bssid, all[i].bssid, sizeof(to->bssid));
		memcpy(to->ssid, all[i].ssid, sizeof(to->ssid));
		to->ssid_len = all[i].ssid_len;
		to->channel = all[i].channel;
		to->band_5g = all[i].band_5g;
		to->security = all[i].security;
		to->rssi = all[i].rssi;
	}
	IOFree(all, bytes);
	return kIOReturnSuccess;
}

IOReturn
DtvWiFiUserClient::join(IOExternalMethodArguments *args)
{
	struct dtv_wifi_uc_join in;
	IOReturn result;

	if (args->structureInput == nullptr || args->structureInputSize != sizeof(in)) {
		return kIOReturnBadArgument;
	}
	memcpy(&in, args->structureInput, sizeof(in));
	/* the core refuses a name of 0 or more than 32 bytes */
	result = post(dtv_cyw43455_join(fCore, in.ssid, in.ssid_len, in.pmk));
	(void)memset_s(&in, sizeof(in), 0, sizeof(in));
	return result;
}

IOReturn
DtvWiFiUserClient::status(IOExternalMethodArguments *args)
{
	struct dtv_wifi_uc_status *out = static_cast<struct dtv_wifi_uc_status *>(args->structureOutput);
	struct dtv_cyw43455_link link;

	if (out == nullptr || args->structureOutputSize != sizeof(*out)) {
		return kIOReturnBadArgument;
	}
	if (dtv_cyw43455_link_state(fCore, &link) != DTV_CYW43455_OK) {
		return kIOReturnError;
	}
	bzero(out, sizeof(*out));
	out->state = (uint32_t)link.state;
	out->refusal = (uint32_t)link.refusal;
	out->scanning = link.scanning ? 1 : 0;
	out->scans = link.scans;
	memcpy(out->bssid, link.bssid, sizeof(out->bssid));
	out->channel = link.channel;
	out->rssi = link.rssi;
	out->eapol_sent = link.eapol_sent;
	out->eapol_received = link.eapol_received;
	out->data_blocked_tx = link.data_blocked_tx;
	out->data_blocked_rx = link.data_blocked_rx;
	out->joins = link.joins;
	out->leaves = link.leaves;
	out->rejoins = link.rejoins;
	out->mic_failures = link.mic_failures;
	return kIOReturnSuccess;
}

IOReturn
DtvWiFiUserClient::counters(IOExternalMethodArguments *args)
{
	struct dtv_wifi_uc_counters *out =
	    static_cast<struct dtv_wifi_uc_counters *>(args->structureOutput);
	struct dtv_cyw43455_link link;

	if (out == nullptr || args->structureOutputSize != sizeof(*out)) {
		return kIOReturnBadArgument;
	}
	if (dtv_cyw43455_link_state(fCore, &link) != DTV_CYW43455_OK) {
		return kIOReturnError;
	}
	bzero(out, sizeof(*out));
	out->irqs = link.counters.irqs;
	out->wakes_irq = link.counters.wakes_irq;
	out->wakes_work = link.counters.wakes_work;
	out->wakes_poll = link.counters.wakes_poll;
	out->late = link.counters.late;
	out->irq_held = link.counters.irq_held;
	out->rx_data = link.counters.rx_data;
	out->tx_data = link.counters.tx_data;
	out->credit_waits = link.counters.credit_waits;
	out->data_dropped = link.counters.data_dropped;
	out->power_save = link.counters.power_save;
	out->power_save_found = link.counters.power_save_found;
	return kIOReturnSuccess;
}

IOReturn
DtvWiFiUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *, OSObject *, void *)
{
	if (arguments == nullptr || fCore == nullptr || isInactive()) {
		return kIOReturnNotAttached;
	}
	switch (selector) {
	case DTV_WIFI_UC_SCAN:
		return post(dtv_cyw43455_scan_request(fCore));
	case DTV_WIFI_UC_TABLE:
		return table(arguments);
	case DTV_WIFI_UC_JOIN:
		/* dtvwifi=2: macOS drives the station, and nobody else */
		return fCore->managed ? kIOReturnExclusiveAccess : join(arguments);
	case DTV_WIFI_UC_LEAVE:
		return fCore->managed ? kIOReturnExclusiveAccess : post(dtv_cyw43455_leave(fCore));
	case DTV_WIFI_UC_STATUS:
		return status(arguments);
	case DTV_WIFI_UC_COUNTERS:
		return counters(arguments);
	default:
		return kIOReturnUnsupported;
	}
}
