/*
 * DtvAirWork: what the core's thread does for macOS's own Wi-Fi (dtvwifi=2) after each pass of
 * dtv_cyw43455_service; DtvAir.cpp says the whole.  In the order of dtv_air_service: what became
 * of the link is told, then what macOS asked for is carried out.
 *
 *   - A scan.  The request is ours until it has its one DTV_WCL_MSG_SCAN_DONE, however it ends:
 *     the core's end, an abort, a join that comes before it, the radio off, the stop, or a time of
 *     ours if the core says nothing.  The networks go to a table as they are heard (dtv_air_heard
 *     may run while a command waits for its answer, where nothing may be posted), and to macOS
 *     when the scan is over.  It asks for the networks that macOS names, which may hide their
 *     names, and only listens otherwise (dtv_wcl_scan_ask).
 *   - A join.  The core associates and does the four-way handshake by itself, as Pectin's driver
 *     when `fw_supplicant()`: macOS is told of the association first, and that the connection is
 *     complete once the keys are set.  A join that fails, a handshake that fails and a link that
 *     is lost later each have messages of their own: airportd waits for one that does not come.
 *   - The radio.  airportd does not join by itself until it hears that the driver is there, and it
 *     may have started after we said so: it is said again when macOS asks for the radio to be on.
 *   - The country.  The firmware's list of channels follows it: read again, then macOS is told.
 *   - The link's report, every 5 s: without it macOS leaves the network after 60 s.
 *   - A card that is started again.  What was under way ends, each with its own message, and the
 *     driver is said to be gone, then to be back, which has airportd join again.
 *
 * A post to the core wakes the thread, which is ours: the pass to come does not sleep.  One that
 * the core has no room for is tried again at the next pass.  Our lock is not held while macOS is
 * told.
 *
 * After Pectin's wifi_native_boot.cpp and wifi_native_wcl_kernel.cpp (MIT, read at 8faf196, and at
 * 76cb1c7 for the names of a scan and the card started again).
 */
#include "DtvAirKit.h"

#include <kern/clock.h>

/* A scan that the core does not end by then is ended for it.  Longer than any bound of the core's:
 * a scan while in a network takes up to 6 s (measured by Project Malum, 9e7ee669). */
static const uint64_t kScanBoundUs = 15000000;
static const uint64_t kQualityUs = 5000000;
/* What macOS is told when a join could not even be tried, and a link's end without a reason. */
static const uint16_t kFailed = 1;
static const uint16_t kReasonUnknown = 1;

static uint64_t nowUs()
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000u;
}

/* ---- What macOS is told ------------------------------------------------------------------ */

struct Message {
	struct DtvAir *air;
	uint32_t type;
	void *payload;
	size_t bytes;
};

/* The family copies the payload before it returns. */
static IOReturn postGated(OSObject *, void *argument, void *, void *, void *)
{
	const struct Message *message = static_cast<const struct Message *>(argument);

	dtvAirPostMessage(message->air->controller, message->air->station, message->type,
			  message->payload, message->bytes, true);
	return kIOReturnSuccess;
}

void dtvAirPost(struct DtvAir *air, uint32_t type, void *payload, size_t bytes)
{
	struct Message message = {air, type, payload, bytes};
	IOReturn rc = dtvAirRunGated(air->gate, postGated, &message, nullptr, nullptr, nullptr);

	if (rc != kIOReturnSuccess) {
		IOLog("dtv air: the message 0x%x did not go: 0x%x\n", type, (uint32_t)rc);
	}
}

static void tellLink(struct DtvAir *air, bool up, uint32_t reason)
{
	uint8_t event[DTV_WCL_LINK_STATUS_BYTES];

	dtv_wcl_link_status(event, air->bssid, up, reason);
	dtvAirPost(air, DTV_WCL_MSG_LINK_STATUS, event, sizeof(event));
}

static void tellConnected(struct DtvAir *air, uint16_t status, uint16_t reason)
{
	uint8_t event[DTV_WCL_CONNECT_BYTES];

	dtv_wcl_connect_event(event, status, reason, air->bssid);
	dtvAirPost(air, DTV_WCL_MSG_CONNECT_COMPLETE, event, sizeof(event));
}

/* The two messages that say how an association went; ieeeStatus is the access point's word on it. */
static void tellAssociated(struct DtvAir *air, uint16_t status, uint16_t reason,
			   uint16_t ieeeStatus)
{
	uint8_t assoc[DTV_WCL_ASSOC_BYTES], name[DTV_WCL_SET_SSID_BYTES];

	dtv_wcl_assoc_event(assoc, status, reason, ieeeStatus, true, air->bssid);
	dtvAirPost(air, DTV_WCL_MSG_ASSOC_COMPLETE, assoc, sizeof(assoc));
	dtv_wcl_set_ssid_event(name, status, reason, air->bssid);
	dtvAirPost(air, DTV_WCL_MSG_SET_SSID_COMPLETE, name, sizeof(name));
}

static void tellJoinFailed(struct DtvAir *air, uint16_t reason,
			   uint16_t ieeeStatus = DTV_WCL_STATUS_UNSPECIFIED)
{
	tellAssociated(air, kFailed, reason, ieeeStatus);
	tellConnected(air, kFailed, reason);
}

/* ---- The core ---------------------------------------------------------------------------- */

/* A post to the core: false when it has no room now. */
static bool posted(struct DtvAir *air, int rc, const char *what)
{
	if (rc == DTV_CYW43455_EBUSY) {
		return false;
	}
	if (rc == DTV_CYW43455_OK) {
		air->wake(air->wakeCtx);
	} else {
		IOLog("dtv air: the card's driver refused %s (%d)\n", what, rc);
	}
	return true;
}

bool dtvAirReadChannels(struct DtvAir *air)
{
	struct dtv_wcl_channels *found = &air->found;
	uint8_t country[12];
	char letters[4] = {0, 0, 0, 0};
	uint32_t length = 0, kept = 0, dfs = 0;

	bzero(country, sizeof(country));
	if (dtv_cyw43455_read_country(air->core, country) != DTV_CYW43455_OK ||
	    !dtv_wcl_country_parse(country, sizeof(country), letters)) {
		letters[0] = 0;
	}
	if (dtv_cyw43455_read_chanspecs(air->core, air->answer, sizeof(air->answer), &length) !=
		DTV_CYW43455_OK ||
	    length > sizeof(air->answer) || !dtv_wcl_channels_parse(air->answer, length, found)) {
		return false;
	}
	for (uint32_t i = 0; i < found->count; i++) {
		struct dtv_wcl_channel channel = found->entries[i];
		uint32_t info = 0;

		if (dtv_cyw43455_read_channel_info(air->core, channel.chanspec, &info) !=
		    DTV_CYW43455_OK) {
			return false;
		}
		channel.flags = dtv_wcl_channel_flags(channel.flags, info);
		if (channel.flags == 0) {
			continue; /* not allowed here */
		}
		dfs += (channel.flags & DTV_WCL_CH_DFS) != 0 ? 1u : 0u;
		found->entries[kept++] = channel;
	}
	if (kept == 0) {
		return false;
	}
	found->count = kept;
	memcpy(found->country, letters, sizeof(found->country));
	IOLockLock(air->lock);
	memcpy(&air->channels, found, sizeof(air->channels));
	IOLockUnlock(air->lock);
	IOLog("dtv air: %u channels, %u with radars, country %s\n", kept, dfs,
	      letters[0] != 0 ? letters : "not known");
	return true;
}

/* ---- The networks that a scan heard ------------------------------------------------------ */

static struct DtvAirNetwork *findNetwork(struct DtvAir *air, const uint8_t bssid[6])
{
	for (uint32_t i = 0; i < DTV_AIR_NETWORKS; i++) {
		struct DtvAirNetwork *network = &air->networks[i];

		if (network->scan != 0 && memcmp(network->bss.bssid, bssid, 6) == 0) {
			return network;
		}
	}
	return nullptr;
}

/* Where a new network goes: an empty place, else that of the oldest scan, and the weakest there. */
static struct DtvAirNetwork *placeOfNetwork(struct DtvAir *air)
{
	struct DtvAirNetwork *place = &air->networks[0];

	for (uint32_t i = 1; i < DTV_AIR_NETWORKS; i++) {
		struct DtvAirNetwork *network = &air->networks[i];

		if (network->scan < place->scan ||
		    (network->scan == place->scan && network->bss.rssi < place->bss.rssi)) {
			place = network;
		}
	}
	return place;
}

void dtv_air_heard(struct DtvAir *air, const struct dtv_cyw43455_heard *heard)
{
	struct DtvAirNetwork *network;
	uint32_t scan =
	    air->scans + 1; /* 0 is an empty place, and the scans of dtv-wifi count too */

	if (heard->ssid_len > sizeof(network->ssid) || heard->ies_len > sizeof(network->ies)) {
		return;
	}
	network = findNetwork(air, heard->bssid);
	if (network == nullptr) {
		network = placeOfNetwork(air);
		if (network->scan == scan && network->bss.rssi >= heard->rssi) {
			return; /* 64 networks, all of this scan and louder */
		}
	}
	bzero(&network->bss, sizeof(network->bss));
	network->scan = scan;
	memcpy(network->bss.bssid, heard->bssid, sizeof(network->bss.bssid));
	network->bss.chanspec = heard->chanspec;
	network->bss.control_channel = heard->control_channel;
	network->bss.rssi = heard->rssi;
	network->bss.noise = heard->noise;
	network->bss.snr = heard->snr;
	network->bss.beacon_interval = heard->beacon_interval;
	network->bss.capability = heard->capability;
	network->bss.firmware_flags = heard->flags;
	network->bss.ssid_len = heard->ssid_len;
	network->bss.ies_len = heard->ies_len;
	memcpy(network->ssid, heard->ssid, heard->ssid_len);
	memcpy(network->ies, heard->ies, heard->ies_len);
	if (air->sae != kDtvAirSaeWhole) {
		network->bss.ies_len = dtv_wcl_ies_as_wpa2(network->ies, heard->ies_len);
	}
}

/* The network as dtv_wcl.h takes it.  A record without a noise is given the last one known. */
static struct dtv_wcl_bss viewOf(const struct DtvAir *air, const struct DtvAirNetwork *network)
{
	struct dtv_wcl_bss bss = network->bss;

	bss.ssid = network->ssid;
	bss.ies = network->ies;
	if (bss.noise == 0 && air->noise != 0) {
		bss.noise = air->noise;
		bss.snr = (int16_t)(bss.rssi > bss.noise ? bss.rssi - bss.noise : 0);
	}
	return bss;
}

/* ---- The link ---------------------------------------------------------------------------- */

static void enterPhase(struct DtvAir *air, enum DtvAirPhase phase)
{
	IOLockLock(air->lock);
	air->phase = phase;
	IOLockUnlock(air->lock);
}

/* The getters no longer have an association to speak of.  Under the lock. */
static void forgetLink(struct DtvAir *air)
{
	air->associated = false;
	air->connected = false;
	air->chanspec = 0;
	air->rssi = 0;
	air->mbps = 0;
	air->nrate = 0;
	air->beaconLen = 0;
	air->rsnLen = 0;
}

/* The access point that we are associated with, for the getters: its beacon as the scan heard it,
 * with the name that macOS joined it by when it hides its own (Pectin, commit 7b9528a). */
static void rememberLink(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	const struct DtvAirNetwork *network = findNetwork(air, air->bssid);
	uint32_t beaconLen = 0, rsnLen = 0, nameLen = 0;
	const uint8_t *rsn = dtv_cyw43455_rsn_element(air->core, &rsnLen);
	const uint8_t *name = dtv_cyw43455_network_name(air->core, &nameLen);
	uint16_t chanspec = 0;

	if (network != nullptr) {
		struct dtv_wcl_bss bss = viewOf(air, network);

		dtv_wcl_bss_named(&bss, name, nameLen);
		beaconLen = dtv_wcl_beacon_write(&bss, air->event, sizeof(air->event));
		chanspec = network->bss.chanspec;
	}
	if (beaconLen == 0) {
		IOLog("dtv air: the access point is not in the table: macOS will not see its "
		      "beacon\n");
	}
	if (rsn == nullptr || rsnLen > sizeof(air->rsn)) {
		rsnLen = 0;
	}
	IOLockLock(air->lock);
	forgetLink(air);
	air->associated = true;
	air->chanspec = chanspec;
	air->band5g = (chanspec & DTV_CYW_CHANSPEC_5G) == DTV_CYW_CHANSPEC_5G;
	air->rssi = link->rssi;
	memcpy(air->beacon, air->event, beaconLen);
	air->beaconLen = beaconLen;
	if (rsnLen != 0) {
		memcpy(air->rsn, rsn, rsnLen);
	}
	air->rsnLen = rsnLen;
	IOLockUnlock(air->lock);
}

/* The levels that the core reads every few seconds; the last ones stay when it has none. */
static void takeLevels(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	IOLockLock(air->lock);
	if (link->noise_now != 0) {
		air->noise = link->noise_now;
	}
	if (air->connected) {
		if (link->rssi_now != 0) {
			air->rssi = link->rssi_now;
		}
		if (link->rate_mbps != 0) {
			air->mbps = link->rate_mbps;
		}
		if (link->nrate != 0) {
			air->nrate = link->nrate;
		}
		/* the channel in use may be narrower than the access point's */
		if (dtv_wcl_primary_channel(link->chanspec_now) != 0) {
			air->chanspec = link->chanspec_now;
		}
	}
	IOLockUnlock(air->lock);
}

/* An access point names its country: ours is set to it, as Apple's driver does. */
static void takeCountry(struct DtvAir *air)
{
	char country[3] = {0, 0, 0};

	IOLockLock(air->lock);
	if (air->beaconLen > DTV_WCL_BEACON_HEADER &&
	    dtv_wcl_country_of_ies(air->beacon + DTV_WCL_BEACON_HEADER,
				   air->beaconLen - DTV_WCL_BEACON_HEADER, country) &&
	    (country[0] != air->channels.country[0] || country[1] != air->channels.country[1])) {
		air->countryAsked[0] = country[0];
		air->countryAsked[1] = country[1];
		air->countryPending = true;
	}
	IOLockUnlock(air->lock);
}

/* The association is made and the handshake begins. */
static void linkAssociated(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	rememberLink(air, link);
	enterPhase(air, kDtvAirAssociated);
	tellAssociated(air, 0, 0, 0);
	tellLink(air, true, 0);
	IOLog("dtv air: associated by %s: macOS is told\n", link->sae ? "SAE" : "WPA2");
}

/* The keys are set: frames pass. */
static void linkConnected(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	if (air->phase == kDtvAirJoining) {
		linkAssociated(air, link); /* both in one pass */
	}
	IOLockLock(air->lock);
	air->connected = true;
	IOLockUnlock(air->lock);
	takeLevels(air, link);
	takeCountry(air);
	enterPhase(air, kDtvAirConnected);
	dtv_wcl_sae_over(&air->saeTries, true);
	tellConnected(air, 0, 0);
	IOLog("dtv air: connected on channel %u: macOS is told\n", link->channel);
}

/* The core ended the link: what macOS is told depends on how far it had gone. */
static void linkEnded(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	enum DtvAirPhase was = air->phase;
	uint16_t reason = link->end_reason != 0 ? link->end_reason : kReasonUnknown;
	uint16_t status = link->refusal == DTV_CYW_REFUSED_MIC ? DTV_WCL_STATUS_CHALLENGE
			  : link->end_status != 0	       ? link->end_status
							       : DTV_WCL_STATUS_UNSPECIFIED;

	IOLockLock(air->lock);
	forgetLink(air);
	IOLockUnlock(air->lock);
	enterPhase(air, kDtvAirIdle);
	dtv_wcl_sae_over(&air->saeTries, false);
	if (was == kDtvAirJoining) {
		IOLog("dtv air: the join failed (refusal %u, reason %u, status %u): macOS is told\n",
		      (uint32_t)link->refusal, reason, status);
		tellJoinFailed(air, reason, status);
	} else if (was == kDtvAirAssociated) {
		IOLog("dtv air: the handshake failed (refusal %u, reason %u): macOS is told\n",
		      (uint32_t)link->refusal, reason);
		tellConnected(air, kFailed, reason);
		tellLink(air, false, reason);
	} else {
		uint8_t event[DTV_WCL_DEAUTH_BYTES];

		IOLog("dtv air: the link is lost (refusal %u, reason %u): macOS is told\n",
		      (uint32_t)link->refusal, reason);
		dtv_wcl_deauth_event(event, reason, air->bssid, link->end_deauth);
		dtvAirPost(air, DTV_WCL_MSG_DEAUTH, event, sizeof(event));
		tellLink(air, false, reason);
	}
	if (link->state == DTV_CYW_LINK_WAITING) {
		/* macOS decides whether to join again, not the core */
		(void)posted(air, dtv_cyw43455_leave(air->core), "a leave");
	}
}

/* In no network nothing is looked at: what the core still shows is the link before. */
static void serviceLink(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	if (air->phase == kDtvAirIdle) {
		return;
	}
	if (link->state == DTV_CYW_LINK_JOINING || link->state == DTV_CYW_LINK_KEYS ||
	    link->state == DTV_CYW_LINK_UP) {
		if (dtvAirUnicast(link->bssid)) {
			memcpy(air->bssid, link->bssid, sizeof(air->bssid));
		}
	}
	switch (link->state) {
	case DTV_CYW_LINK_JOINING:
		break;
	case DTV_CYW_LINK_KEYS:
		if (air->phase == kDtvAirJoining) {
			linkAssociated(air, link);
		}
		break;
	case DTV_CYW_LINK_UP:
		if (air->phase != kDtvAirConnected) {
			linkConnected(air, link);
		}
		break;
	default:
		linkEnded(air, link);
		break;
	}
}

/* ---- What macOS asked for ---------------------------------------------------------------- */

static void serviceLeave(struct DtvAir *air)
{
	enum DtvAirPhase was = air->phase;

	IOLockLock(air->lock);
	bool leave = air->leavePending, abort = air->abortPending;
	air->leavePending = false;
	air->abortPending = false;
	if (leave || abort) {
		forgetLink(air);
	}
	IOLockUnlock(air->lock);
	if ((!leave && !abort) || was == kDtvAirIdle) {
		return;
	}
	/* a leave takes the place of what waits: there is always room */
	(void)posted(air, dtv_cyw43455_leave(air->core), "a leave");
	enterPhase(air, kDtvAirIdle);
	dtv_wcl_sae_over(&air->saeTries, false); /* macOS does not wait for ever */
	if (abort && was == kDtvAirJoining) {
		tellJoinFailed(air, kReasonUnknown);
	} else if (leave && was != kDtvAirJoining) {
		tellLink(air, false, 0);
	}
}

static void servicePower(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	IOLockLock(air->lock);
	bool pending = air->powerPending, target = air->powerTarget;
	air->powerPending = false;
	/* in a network, or about to be: airportd knows that we are there */
	if (air->associated || air->joinPending) {
		air->announcePending = false;
	}
	bool announce = air->announcePending && !pending && link->radio_on;
	if (announce) {
		air->announcePending = false;
	}
	IOLockUnlock(air->lock);
	if (pending) {
		if (posted(air, dtv_cyw43455_power(air->core, target), "the radio's power")) {
			air->radioAsks = target ? 1 : 0;
		} else {
			IOLockLock(air->lock);
			air->powerPending = true; /* the target may have moved: it is read again */
			IOLockUnlock(air->lock);
		}
	} else if (air->radioAsks != 0) {
		/* the pass between carried it out: it is on, or its commands failed */
		if (link->radio_on) {
			air->radioAsks = 0;
		} else if (air->radioAsks == 1) {
			air->radioAsks = 2;
			(void)posted(air, dtv_cyw43455_power(air->core, true), "the radio's power");
		} else {
			air->radioAsks = 0;
			IOLog("dtv air: the radio was asked twice to come on, and stays off\n");
		}
	}
	if (announce) {
		dtvAirPublish(air, true);
	}
}

static void serviceAddress(struct DtvAir *air)
{
	uint8_t address[6];

	IOLockLock(air->lock);
	bool pending = air->addressPending;
	air->addressPending = false;
	memcpy(address, air->address, sizeof(address));
	IOLockUnlock(air->lock);
	if (pending && !posted(air, dtv_cyw43455_address(air->core, address), "an address")) {
		IOLockLock(air->lock);
		air->addressPending = true;
		IOLockUnlock(air->lock);
	}
}

/* Not while a network is being joined: the list of channels takes some forty commands. */
static void serviceCountry(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	char country[2];

	if (air->phase == kDtvAirJoining || air->phase == kDtvAirAssociated) {
		return;
	}
	IOLockLock(air->lock);
	bool pending = air->countryPending && air->radioUp;
	if (pending) {
		air->countryPending = false;
	}
	memcpy(country, air->countryAsked, sizeof(country));
	IOLockUnlock(air->lock);
	if (pending && !posted(air, dtv_cyw43455_country(air->core, country), "a country")) {
		IOLockLock(air->lock);
		air->countryPending = true;
		IOLockUnlock(air->lock);
	}
	if (link->countries != air->countries) {
		air->countries = link->countries;
		if (dtvAirReadChannels(air)) {
			dtvAirPost(air, DTV_WCL_MSG_COUNTRY_CHANGED, nullptr, 0);
		} else {
			IOLog("dtv air: the channels of the new country could not be read\n");
		}
	}
}

static void serviceJoin(struct DtvAir *air)
{
	struct dtv_cyw43455_target targets[DTV_CYW_TARGET_MAX];
	struct dtv_cyw43455_secret secret = {nullptr, nullptr, 0, false, false};
	struct dtv_wcl_join join;
	uint8_t pmk[DTV_WPA2_PMK_BYTES];
	uint32_t count = 0;
	int rc = DTV_CYW43455_EINVAL;

	IOLockLock(air->lock);
	bool pending = air->joinPending, havePmk = air->havePmk;
	if (pending) {
		air->joinPending = false;
		memcpy(air->join, air->joinRequest, sizeof(air->join));
		memcpy(pmk, air->pmk, sizeof(pmk));
	}
	IOLockUnlock(air->lock);
	if (!pending) {
		return;
	}

	bzero(targets, sizeof(targets));
	bool read = dtv_wcl_join_read(air->join, sizeof(air->join), &join);
	if (read) {
		/* each secret for what macOS asked: the PMK that was kept is not for a join by SAE */
		if (join.auth == DTV_WCL_AUTH_PSK && havePmk) {
			secret.pmk = pmk;
		}
		if (join.password != nullptr && air->sae != kDtvAirSaeOff) {
			secret.password = join.password;
			secret.password_len = join.password_len;
			secret.sae = true;
			secret.frames_required = !join.mixed;
		}
	}
	if (!read) {
		IOLog("dtv air: the join is malformed\n"); /* it was not when it was taken */
	} else if (secret.pmk == nullptr && !secret.sae) {
		IOLog("dtv air: macOS gave no key to join with\n");
	} else {
		for (uint32_t i = 0; i < join.candidate_count && count < DTV_CYW_TARGET_MAX; i++) {
			uint16_t chanspec = 0;

			if (dtv_wcl_join_candidate(&join, i, targets[count].bssid, &chanspec)) {
				targets[count].channel = (uint8_t)dtv_wcl_primary_channel(chanspec);
				count++;
			}
		}
		rc = dtv_cyw43455_join_secret(air->core, join.ssid, (uint8_t)join.ssid_len, &secret,
					      targets, count);
		if (rc == DTV_CYW43455_OK) {
			dtv_wcl_sae_over(&air->saeTries, false); /* one that this one takes the place of */
			if (secret.sae) {
				dtv_wcl_sae_asked(&air->saeTries, join.ssid, join.ssid_len);
			}
		}
	}
	dtvAirWipe(pmk, sizeof(pmk));
	dtvAirWipe(air->join, sizeof(air->join));

	bool taken = posted(air, rc, "a join"), wasUp;
	IOLockLock(air->lock);
	wasUp = air->associated;
	if (!taken) {
		/* again at the next pass, unless macOS changed its mind meanwhile */
		air->joinPending = air->joinPending || (!air->leavePending && !air->abortPending);
	} else {
		if (!air->joinPending) {
			dtvAirWipe(air->joinRequest, sizeof(air->joinRequest));
		}
		forgetLink(air);
	}
	IOLockUnlock(air->lock);
	if (!taken) {
		return;
	}
	if (wasUp) {
		tellLink(air, false, 0); /* the network before */
	}
	memcpy(air->bssid, targets[0].bssid, sizeof(air->bssid));
	if (rc != DTV_CYW43455_OK) {
		if (air->phase != kDtvAirIdle) {
			(void)posted(air, dtv_cyw43455_leave(air->core), "a leave");
		}
		enterPhase(air, kDtvAirIdle);
		tellJoinFailed(air, kReasonUnknown);
		return;
	}
	enterPhase(air, kDtvAirJoining);
	IOLog("dtv air: the join is under way, %s, %u access points to choose from\n",
	      !secret.sae	      ? "WPA2"
	      : secret.pmk == nullptr ? "SAE"
				      : "SAE or WPA2",
	      count);
}

/* ---- A scan ------------------------------------------------------------------------------ */

/* Whether a network is to be kept from macOS: one that we cannot join, or one of WPA3 alone under a name
 * that WPA3 failed with, when another access point of that name, heard at any time, takes WPA2. */
static bool keptBack(const struct DtvAir *air, const struct dtv_wcl_bss *bss)
{
	if (dtv_wcl_wpa3_alone(bss->ies, bss->ies_len, air->sae != kDtvAirSaeOff)) {
		return true;
	}
	if (!dtv_wcl_wpa3_alone(bss->ies, bss->ies_len, false) ||
	    !dtv_wcl_sae_avoided(&air->saeTries, bss->ssid, bss->ssid_len)) {
		return false;
	}
	for (uint32_t i = 0; i < DTV_AIR_NETWORKS; i++) {
		const struct DtvAirNetwork *other = &air->networks[i];

		if (other->scan != 0 && other->bss.ssid_len == bss->ssid_len &&
		    memcmp(other->ssid, bss->ssid, bss->ssid_len) == 0 &&
		    dtv_wcl_takes_wpa2(other->ies, other->bss.ies_len)) {
			return true;
		}
	}
	return false;
}

/* The one end of a request: what it heard, then DTV_WCL_MSG_SCAN_DONE. */
static void endScan(struct DtvAir *air, uint32_t status)
{
	uint32_t heard = 0, given = 0, hidden = 0;

	/* the networks of a request that was carried out, all of them on this thread's memory */
	for (uint32_t i = 0; i < DTV_AIR_NETWORKS && air->scanPosted; i++) {
		const struct DtvAirNetwork *network = &air->networks[i];

		if (network->scan != air->scans + 1) {
			continue;
		}
		heard++;
		struct dtv_wcl_bss bss = viewOf(air, network);
		if (keptBack(air, &bss)) {
			hidden++;
			continue;
		}
		if (!dtv_wcl_scan_wants(&air->scanView, air->chanspecs, air->chanspecCount, &bss)) {
			continue;
		}
		uint32_t bytes = dtv_wcl_beacon_write(&bss, air->event, sizeof(air->event));
		if (bytes != 0) {
			given++;
			dtvAirPost(air, DTV_WCL_MSG_BEACON, air->event, bytes);
		}
	}
	IOLog("dtv air: scan: %u channels, %u names asked for, %u networks heard, %u that we cannot "
	      "join kept back, %u given to macOS, status 0x%x\n",
	      air->scanPosted ? air->chanspecCount : 0, air->scanPosted ? air->namesAsked : 0,
	      heard, hidden, given, status);
	air->scanPosted = false;
	air->chanspecCount = 0;
	air->namesAsked = 0;
	bzero(&air->scanView, sizeof(air->scanView));
	dtvAirWipe(air->scan, sizeof(air->scan));
	/* free before macOS hears of the end, which may bring its next request at once */
	IOLockLock(air->lock);
	air->scanPending = false;
	air->scanRunning = false;
	air->scanEnd = 0;
	dtvAirWipe(air->scanRequest, sizeof(air->scanRequest));
	IOLockUnlock(air->lock);
	dtvAirPost(air, DTV_WCL_MSG_SCAN_DONE, &status, sizeof(status));
}

/* Gives the scan to the core, with the names that macOS has it ask for. */
static int postScan(struct DtvAir *air)
{
	struct dtv_cyw43455_name names[DTV_CYW_SCAN_NAMES];
	const uint8_t *ssid = nullptr;
	uint32_t count = 0, length = 0;

	bzero(names, sizeof(names));
	while (count < DTV_CYW_SCAN_NAMES &&
	       dtv_wcl_scan_ask(&air->scanView, count, &ssid, &length)) {
		names[count].len = (uint8_t)length; /* at most 32: dtv_wcl_scan_read */
		memcpy(names[count].bytes, ssid, length);
		count++;
	}
	air->namesAsked = count;
	int rc =
	    dtv_cyw43455_scan_names(air->core, air->chanspecs, air->chanspecCount, names, count);
	dtvAirWipe(names, sizeof(names));
	return rc;
}

static void serviceScan(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	/* the core takes no scan while a network is being joined */
	bool quiet = air->phase == kDtvAirIdle || air->phase == kDtvAirConnected;

	IOLockLock(air->lock);
	uint32_t end = air->scanEnd;
	bool begin = end == 0 && quiet && air->scanPending;
	if (begin) {
		memcpy(air->scan, air->scanRequest, sizeof(air->scan));
		air->scanPending = false;
		air->scanRunning = true;
	}
	bool running = air->scanRunning;
	bool waits = air->scanPending || (air->scanRunning && !air->scanPosted);
	IOLockUnlock(air->lock);

	if (end == 0 && !quiet && waits) {
		end = (uint32_t)kIOReturnBusy; /* the join came after it */
	}
	if (end != 0) {
		endScan(air, end);
		return;
	}
	if (begin) {
		air->scanSinceUs = nowUs();
		if (dtv_wcl_scan_read(air->scan, sizeof(air->scan), &air->scanView)) {
			air->chanspecCount = dtv_wcl_scan_chanspecs(
			    &air->scanView, &air->channels, air->chanspecs, DTV_CYW_SCAN_CHANNELS);
		}
		if (air->chanspecCount == 0) {
			/* no channel that we may listen to */
			endScan(air, (uint32_t)kIOReturnBadArgument);
			return;
		}
	}
	if (!running) {
		return;
	}
	if (!air->scanPosted) {
		int rc = postScan(air);

		if (posted(air, rc, "a scan")) {
			if (rc != DTV_CYW43455_OK) {
				endScan(air, (uint32_t)kIOReturnError);
				return;
			}
			air->scans++; /* what is heard from now on is this request's */
			air->scanPosted = true;
			air->scanBase = link->scans;
			air->scanSinceUs = nowUs();
			return; /* link is from before it */
		}
	} else if (link->scanning) {
		air->scanBase = link->scans; /* the count moves once ours is over */
	} else if (link->scans != air->scanBase) {
		endScan(air, dtv_wcl_scan_status(link->scan_status));
		return;
	}
	if (nowUs() - air->scanSinceUs >= kScanBoundUs) {
		endScan(air, (uint32_t)kIOReturnTimeout);
	}
}

/* ---- The report of the link -------------------------------------------------------------- */

static void serviceQuality(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	uint8_t report[DTV_WCL_LINK_QUALITY_BYTES];
	uint64_t now = nowUs();

	if (air->phase == kDtvAirConnected) {
		/* no level, no report: the firmware does not hear the access point */
		if (now - air->reportedUs < kQualityUs || link->rssi_now == 0) {
			return;
		}
		if (dtv_wcl_link_quality(report, link->rssi_now, air->noise,
					 (uint32_t)(air->txPackets - air->reportedTx),
					 (uint32_t)(air->rxPackets - air->reportedRx))) {
			dtvAirPost(air, DTV_WCL_MSG_LINK_QUALITY, report, sizeof(report));
		}
	}
	air->reportedUs = now;
	air->reportedTx = air->txPackets;
	air->reportedRx = air->rxPackets;
}

/* ---- The facade -------------------------------------------------------------------------- */

void dtv_air_service(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	takeLevels(air, link);
	serviceLink(air, link);
	serviceLeave(air);
	servicePower(air, link);
	serviceAddress(air);
	serviceCountry(air, link);
	serviceJoin(air);
	serviceScan(air, link);
	dtvAirTransmit(air);
	serviceQuality(air, link);
}

void dtv_air_lost(struct DtvAir *air, const struct dtv_cyw43455_link *link)
{
	struct dtv_wcl_join join;
	uint16_t chanspec = 0;

	IOLockLock(air->lock);
	air->accepting = false; /* until it is back */
	bool joins = air->joinPending, scan = air->scanPending || air->scanRunning;
	air->joinPending = false;
	air->leavePending = false;
	air->abortPending = false;
	memcpy(air->join, air->joinRequest, sizeof(air->join));
	dtvAirWipe(air->joinRequest, sizeof(air->joinRequest));
	IOLockUnlock(air->lock);
	serviceLink(air, link); /* the core ended it */
	if (joins) {
		/* one that the core was not given yet */
		if (dtv_wcl_join_read(air->join, sizeof(air->join), &join)) {
			(void)dtv_wcl_join_candidate(&join, 0, air->bssid, &chanspec);
		}
		tellJoinFailed(air, kReasonUnknown);
	}
	dtvAirWipe(air->join, sizeof(air->join));
	if (scan) {
		endScan(air, (uint32_t)kIOReturnOffline);
	}
	dtvAirDropPackets(air);
	dtvAirPublish(air, false);
}

/* The channels are those known before: the core sets the country again, and they are read again
 * after it (serviceCountry).  The radio, if macOS wants it off, is the core's to switch off. */
void dtv_air_back(struct DtvAir *air)
{
	IOLockLock(air->lock);
	air->accepting = true;
	air->announcePending = false; /* it is said here */
	IOLockUnlock(air->lock);
	air->radioAsks = 0;
	dtvAirPublish(air, true);
}

void dtv_air_stop(struct DtvAir *air)
{
	IOLockLock(air->lock);
	air->accepting = false;
	air->radioUp = false;
	bool scan = air->scanPending || air->scanRunning;
	air->joinPending = false;
	air->havePmk = false;
	dtvAirWipe(air->pmk, sizeof(air->pmk));
	dtvAirWipe(air->joinRequest, sizeof(air->joinRequest));
	IOLockUnlock(air->lock);
	if (scan) {
		endScan(air, (uint32_t)kIOReturnOffline);
	}
	dtvAirDropPackets(air);
	dtvAirPublish(air, false);
}
