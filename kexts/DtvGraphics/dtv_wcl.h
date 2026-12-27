/*
 * dtv_wcl.h: the words that macOS's own Wi-Fi (IO80211Family, airportd, the Wi-Fi menu) and a
 * driver exchange, as macOS 27.2.1 (26B131) lays them out in memory.  Plain C with no state, no
 * allocation and no kernel call: DtvAir.cpp calls it in the kernel, tests/wcl_host.c on the Mac.
 *
 * Every layout, number and message comes from Pectin (MIT, (c) 2026 pectin contributors), read at
 * 8faf196: drivers/wifi/wifi_io80211_26b131.hpp, wifi_native_channels.hpp, wifi_native_wcl_scan.cpp,
 * wifi_native_wcl_join.cpp, wifi_native_registry.cpp; and from Project Malum's port of it (MIT), read
 * at 9e7ee669.  They read them in Apple's AppleBCMWLANCore of the same build.  The names of a
 * scan and the network that hides its own are Pectin's of 76cb1c7.
 *
 * All the words are little endian.  A buffer that comes from macOS is read inside its size only, and
 * nothing in it is trusted: a count, a length or an offset that does not fit refuses the whole.
 * Names of networks and addresses are personal data: nothing here logs.
 */
#ifndef DTV_WCL_H
#define DTV_WCL_H

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* ---- The messages a driver posts (IO80211Controller::postMessage) ------------------------------ */
#define DTV_WCL_MSG_COUNTRY_CHANGED 0x0bu
#define DTV_WCL_MSG_LINK_QUALITY 0x27u
#define DTV_WCL_MSG_DRIVER_AVAILABLE 0x37u
#define DTV_WCL_MSG_BEACON 0xc9u /* one network that a scan heard */
#define DTV_WCL_MSG_DEAUTH 0xcbu
#define DTV_WCL_MSG_ASSOC_COMPLETE 0xd3u
#define DTV_WCL_MSG_SET_SSID_COMPLETE 0xd4u
#define DTV_WCL_MSG_CONNECT_COMPLETE 0xd5u
#define DTV_WCL_MSG_LINK_STATUS 0xd8u
#define DTV_WCL_MSG_SCAN_DONE 0xedu

/* ---- The sizes of what is read and written ----------------------------------------------------- */
#define DTV_WCL_CARD_CAPS_BYTES 0x1cu
#define DTV_WCL_AVAILABLE_BYTES 0xf8u
#define DTV_WCL_LINK_QUALITY_BYTES 0x250u
#define DTV_WCL_DEAUTH_BYTES 20u
#define DTV_WCL_ASSOC_BYTES 28u
#define DTV_WCL_SET_SSID_BYTES 20u
#define DTV_WCL_CONNECT_BYTES 164u
#define DTV_WCL_LINK_STATUS_BYTES 16u
#define DTV_WCL_CHANNEL_BYTES 16u
#define DTV_WCL_RATE_BYTES 24u
#define DTV_WCL_MCS_BYTES 8u
#define DTV_WCL_VHT_MCS_BYTES 20u
#define DTV_WCL_RSSI_BYTES 52u
#define DTV_WCL_SUPPORTED_BYTES 0x12d8u /* apple80211_sup_channel_data */
#define DTV_WCL_SCAN_BYTES 0x1550u	/* apple80211ScanRequest */
#define DTV_WCL_ASSOCIATE_BYTES 0x6fcu	/* apple80211AssocCandidates */
#define DTV_WCL_KEY_BYTES 148u		/* apple80211_key */
#define DTV_WCL_BEACON_HEADER 0x44u
#define DTV_WCL_IE_MAX 2048u
#define DTV_WCL_BEACON_MAX (DTV_WCL_BEACON_HEADER + DTV_WCL_IE_MAX)
#define DTV_WCL_EXTENDED_BSS_BYTES 548u
#define DTV_WCL_TRAFFIC_BYTES 56u

/* What Apple's driver answers for what it does not do, and for a station in no network. */
#define DTV_WCL_UNSUPPORTED 0xe082280fu
#define DTV_WCL_NOT_ASSOCIATED 0xe0822403u
#define DTV_WCL_RADIO_POWERED_ON 0xe0821803u /* the reason stock powerOn() gives */

/* ---- What the card can do, and that it is there ------------------------------------------------ */

/* apple80211_capability_data: WPA2-PSK with CCMP, 802.11n/ac, scans that say when they are done.
 * wpa3: the card does SAE and protected management frames, both.  macOS then gives the secret of every
 * personal network, of a WPA2 one too, by the cipher 10 (dtv_wcl_join_read). */
void dtv_wcl_card_capabilities(uint8_t out[DTV_WCL_CARD_CAPS_BYTES], bool wpa3);
void dtv_wcl_available(uint8_t out[DTV_WCL_AVAILABLE_BYTES], bool available, uint32_t reason);

/* ---- The channels ------------------------------------------------------------------------------- */
#define DTV_WCL_CH_20MHZ 0x02u
#define DTV_WCL_CH_40MHZ 0x04u
#define DTV_WCL_CH_2GHZ 0x08u
#define DTV_WCL_CH_5GHZ 0x10u
#define DTV_WCL_CH_ACTIVE 0x80u
#define DTV_WCL_CH_DFS 0x100u
#define DTV_WCL_CH_ABOVE 0x200u /* the 40 MHz extension is above */
#define DTV_WCL_CH_80MHZ 0x400u
#define DTV_WCL_CHANNEL_MAX (14u + (196u - 34u + 1u))

struct dtv_wcl_channel {
	uint16_t chanspec; /* D11AC, 20 MHz */
	uint16_t flags;	   /* DTV_WCL_CH_*, the 20 MHz entry's */
	uint16_t widths;   /* DTV_WCL_CH_40MHZ (below), _ABOVE, _80MHZ: the wider ones it is in */
};

struct dtv_wcl_channels {
	uint32_t count;
	char country[4]; /* two or three letters and a 0; country[0] 0: not known */
	struct dtv_wcl_channel entries[DTV_WCL_CHANNEL_MAX];
};

/* The control channel of a D11AC chanspec, 0 when it is not one of the 2.4 or 5 GHz bands. */
uint32_t dtv_wcl_primary_channel(uint16_t chanspec);
/* The 20 MHz chanspec of a channel number with a band in flags (_2GHZ or _5GHZ), or 0. */
uint16_t dtv_wcl_scan_chanspec(uint32_t number, uint32_t flags);
/* The firmware's "chanspecs" answer: a count, then as many words.  Keeps the 20 MHz channels in
 * order, once each, and notes the wider ones each is in.  False when it is malformed or empty. */
bool dtv_wcl_channels_parse(const uint8_t *list, uint32_t bytes, struct dtv_wcl_channels *out);
/* The flags of a channel with the firmware's per_chan_info: DFS and ACTIVE added; 0: not usable. */
uint16_t dtv_wcl_channel_flags(uint16_t flags, uint32_t info);
/* The firmware's "country" answer (its first four bytes): false when it is no country. */
bool dtv_wcl_country_parse(const uint8_t *answer, uint32_t bytes, char out[4]);
/* The country of the access point: element 7 of a beacon's list.  False when there is none. */
bool dtv_wcl_country_of_ies(const uint8_t *ies, uint32_t bytes, char out[3]);
/* apple80211_sup_channel_data, asked and answered in the same buffer.  Whether the country that it
 * asks for, if any, is ours; and the entries that its include and exclude flags let through. */
bool dtv_wcl_supported_country(const struct dtv_wcl_channels *channels,
			       const uint8_t data[DTV_WCL_SUPPORTED_BYTES]);
uint32_t dtv_wcl_supported_channels(const struct dtv_wcl_channels *channels,
				    uint8_t data[DTV_WCL_SUPPORTED_BYTES]);
/* apple80211_channel_data of the channel in use; false when chanspec is not one. */
bool dtv_wcl_channel_data(uint8_t out[DTV_WCL_CHANNEL_BYTES], uint16_t chanspec);

/* ---- A scan --------------------------------------------------------------------------------------- */
#define DTV_WCL_SCAN_SSID_MAX 10u

/* A scan that macOS asks for.  channels and ssids point inside the request. */
struct dtv_wcl_scan {
	bool private_address;
	uint32_t type; /* 1 active, 2 passive, 3 */
	uint8_t bssid[6];
	uint32_t channel_count, ssid_count;
	const uint8_t *channels, *ssids;
	uint32_t name_len; /* the one network that somebody looks for, 0: none */
	const uint8_t *name;
};

/* False when bytes is not the size of a request, or when a count or a length does not fit. */
bool dtv_wcl_scan_read(const uint8_t *wire, uint32_t bytes, struct dtv_wcl_scan *out);
bool dtv_wcl_scan_channel(const struct dtv_wcl_scan *scan, uint32_t index, uint32_t *number,
			  uint32_t *flags);
bool dtv_wcl_scan_ssid(const struct dtv_wcl_scan *scan, uint32_t index, const uint8_t **ssid,
		       uint32_t *length);
/* The names to ask for on the air, from the index 0 on until it answers false; none: the scan only
 * listens. */
bool dtv_wcl_scan_ask(const struct dtv_wcl_scan *scan, uint32_t index, const uint8_t **ssid,
		      uint32_t *length);
/* The chanspecs to scan: those of ours that the request names, all of ours when it names none, at
 * most max. */
uint32_t dtv_wcl_scan_chanspecs(const struct dtv_wcl_scan *scan,
				const struct dtv_wcl_channels *channels, uint16_t *out,
				uint32_t max);
/* kIOReturn-like word of DTV_WCL_MSG_SCAN_DONE for the firmware's status (0: it went well). */
uint32_t dtv_wcl_scan_status(uint32_t firmware_status);

/* One network, as the card heard it.  ssid and ies point where the caller keeps them. */
struct dtv_wcl_bss {
	uint8_t bssid[6];
	uint16_t chanspec;
	uint8_t control_channel; /* 0: not given; else it must be the chanspec's */
	const uint8_t *ssid;
	uint32_t ssid_len;
	int16_t rssi, noise, snr; /* dBm, dBm (0: not known), dB */
	uint16_t beacon_interval, capability;
	uint8_t firmware_flags; /* of the firmware's record: 0x04, 0x10 (the rssi is not valid) */
	const uint8_t *ies;
	uint32_t ies_len;
};

/* Whether the request wants this network: its BSSID, one of its channels (chanspecs, what the scan
 * listened to), one of its names. */
bool dtv_wcl_scan_wants(const struct dtv_wcl_scan *scan, const uint16_t *chanspecs, uint32_t count,
			const struct dtv_wcl_bss *bss);
/* Gives a network that hides its name (none, or zeros in its place) the one that it was joined by;
 * any other keeps its own. */
void dtv_wcl_bss_named(struct dtv_wcl_bss *bss, const uint8_t *ssid, uint32_t ssid_len);
/* The payload of DTV_WCL_MSG_BEACON, also the first bytes of getWCL_BSS_INFO's answer.  Its length,
 * or 0 when something does not check (a bad BSSID, channel, level, list of elements, room). */
/*
 * The driver joins with a pre-shared key (WPA2), without protected management frames; by SAE too, with
 * them, when the firmware does it (wpa3).  macOS keeps the strongest security it reads under a name, and
 * never falls back on another: of a network that we cannot join so, it asks for « a WPA3 password », and
 * never asks us to join.  A box may send the same name twice on one channel, WPA2 and WPA3 alone
 * (measured on 2026-12-27), so what cannot be joined hides what can.
 *
 * dtv_wcl_wpa3_alone: a personal network that we cannot join, not to be given to macOS: WPA3 alone
 * without SAE here, or a pre-shared key alone that requires protected frames.
 * dtv_wcl_ies_as_wpa2: a network that takes both, as one of WPA2.  Takes out, in place, the SAE suites
 * of the RSN element and what else says WPA3; returns the new length.  Any other list is left as it is.
 */
bool dtv_wcl_wpa3_alone(const uint8_t *ies, uint32_t ies_len, bool wpa3);
uint32_t dtv_wcl_ies_as_wpa2(uint8_t *ies, uint32_t ies_len);

/*
 * WPA3 that does not work must not take away the WPA2 that does.  macOS never falls back by itself: a
 * name that was joined by SAE DTV_WCL_SAE_TRIES times in a row without a connection is remembered until
 * the next start, and its access points of WPA3 alone are kept back when another of that name takes
 * WPA2 (dtv_wcl_takes_wpa2).  One name is remembered, the last.
 */
#define DTV_WCL_SAE_TRIES 2u
#define DTV_WCL_SSID_MAX 32u

struct dtv_wcl_sae_tries {
	uint8_t ssid[DTV_WCL_SSID_MAX];
	uint8_t ssid_len;
	uint8_t failures;
	bool under_way;
};

bool dtv_wcl_takes_wpa2(const uint8_t *ies, uint32_t ies_len);
void dtv_wcl_sae_asked(struct dtv_wcl_sae_tries *tries, const uint8_t *ssid, uint32_t ssid_len);
/* The end of the join, if one by SAE is under way: connected, or not, given up included. */
void dtv_wcl_sae_over(struct dtv_wcl_sae_tries *tries, bool connected);
bool dtv_wcl_sae_avoided(const struct dtv_wcl_sae_tries *tries, const uint8_t *ssid,
			 uint32_t ssid_len);

uint32_t dtv_wcl_beacon_write(const struct dtv_wcl_bss *bss, uint8_t *out, uint32_t capacity);
/* getWCL_BSS_INFO: the beacon kept at the join with the level and the noise of now (0: keep). */
bool dtv_wcl_bss_info(uint8_t out[DTV_WCL_BEACON_MAX], const uint8_t *beacon, uint32_t beacon_len,
		      int16_t rssi, int16_t noise);

/* ---- A join --------------------------------------------------------------------------------------- */
#define DTV_WCL_CANDIDATE_MAX 10u
#define DTV_WCL_PASSWORD_MIN 8u /* of a password for SAE */
#define DTV_WCL_PASSWORD_MAX 63u

/* PSK: any that begins from a pre-shared key; the access point must take WPA2-PSK itself, which the core
 * looks at.  SAE with fast transition is OTHER. */
enum dtv_wcl_auth { DTV_WCL_AUTH_OPEN, DTV_WCL_AUTH_PSK, DTV_WCL_AUTH_SAE, DTV_WCL_AUTH_OTHER };

/* A join that macOS asks for.  Everything points inside the request. */
struct dtv_wcl_join {
	enum dtv_wcl_auth auth;
	bool sae;   /* SAE is asked for: DTV_WCL_AUTH_SAE, or DTV_WCL_AUTH_PSK that allows both */
	bool mixed; /* the network takes WPA2 beside WPA3 */
	const uint8_t *ssid;
	uint32_t ssid_len;
	uint32_t candidate_count;
	const uint8_t *candidates;
	const uint8_t *ies; /* the elements for the association request */
	uint32_t ies_len;
	const uint8_t *pmk;	 /* the 32 bytes of a PMK that came with it, or NULL */
	const uint8_t *password; /* of a join by SAE alone, or NULL: a passphrase of WPA2's is left */
	uint32_t password_len;
};

/* False when it is malformed.  An authentication that we do not know is DTV_WCL_AUTH_OTHER. */
bool dtv_wcl_join_read(const uint8_t *wire, uint32_t bytes, struct dtv_wcl_join *out);
bool dtv_wcl_join_candidate(const struct dtv_wcl_join *join, uint32_t index, uint8_t bssid[6],
			    uint16_t *chanspec);

/* setCIPHER_KEY (apple80211_key).  key points inside data. */
struct dtv_wcl_key {
	uint32_t cipher; /* 0 none, 5 and 8 CCMP, 6 PMK, 9 MSK (802.1X), 10 a password */
	uint32_t length;
	uint16_t flags, index;
	const uint8_t *key;
	uint8_t peer[6];
};
bool dtv_wcl_key_read(const uint8_t *data, uint32_t bytes, struct dtv_wcl_key *out);

/* ---- What became of it ----------------------------------------------------------------------------- */
#define DTV_WCL_STATUS_UNSPECIFIED 1u /* IEEE 802.11 status codes: « unspecified failure » */
#define DTV_WCL_STATUS_CHALLENGE 15u  /* « challenge failure »: a wrong password */

/* ieee_status: the access point's own status code, of an association that failed (status not 0). */
void dtv_wcl_assoc_event(uint8_t out[DTV_WCL_ASSOC_BYTES], uint16_t status, uint16_t reason,
			 uint16_t ieee_status, bool is_assoc, const uint8_t bssid[6]);
void dtv_wcl_set_ssid_event(uint8_t out[DTV_WCL_SET_SSID_BYTES], uint16_t status, uint16_t reason,
			    const uint8_t bssid[6]);
void dtv_wcl_connect_event(uint8_t out[DTV_WCL_CONNECT_BYTES], uint16_t status, uint16_t reason,
			   const uint8_t bssid[6]);
void dtv_wcl_link_status(uint8_t out[DTV_WCL_LINK_STATUS_BYTES], const uint8_t bssid[6], bool up,
			 uint32_t reason);
void dtv_wcl_deauth_event(uint8_t out[DTV_WCL_DEAUTH_BYTES], uint16_t reason,
			  const uint8_t bssid[6], bool is_deauth);

/* ---- The link as it goes ---------------------------------------------------------------------------- */

/* The rate that the firmware's "nrate" word says. */
struct dtv_wcl_rate {
	uint8_t kind; /* 0 legacy, 1 HT, 2 VHT */
	uint8_t mcs, streams;
	uint16_t width_mhz, guard_ns;
};
void dtv_wcl_rate_decode(uint32_t nrate, struct dtv_wcl_rate *out);
void dtv_wcl_rate_data(uint8_t out[DTV_WCL_RATE_BYTES], uint32_t mbps);
void dtv_wcl_mcs_data(uint8_t out[DTV_WCL_MCS_BYTES], const struct dtv_wcl_rate *rate);
void dtv_wcl_vht_mcs_data(uint8_t out[DTV_WCL_VHT_MCS_BYTES], const struct dtv_wcl_rate *rate);
/* False when dbm is not a level (0 or more, under -127): out is then left as it is. */
bool dtv_wcl_rssi_data(uint8_t out[DTV_WCL_RSSI_BYTES], int16_t dbm);
/* The report of every 5 s: without it macOS leaves the network after 60 s.  Packets since the last
 * one.  False, and zeros, when rssi is not a level. */
bool dtv_wcl_link_quality(uint8_t out[DTV_WCL_LINK_QUALITY_BYTES], int16_t rssi, int16_t noise,
			  uint32_t tx_packets, uint32_t rx_packets);
void dtv_wcl_traffic(uint8_t out[DTV_WCL_TRAFFIC_BYTES], uint64_t tx, uint64_t rx, uint64_t now_ns);
/* getWCL_EXTENDED_BSS_INFO: the rate sets, and the RSN element of the association (at most 257). */
void dtv_wcl_extended_bss(uint8_t out[DTV_WCL_EXTENDED_BSS_BYTES], bool band_5g, const uint8_t *rsn,
			  uint32_t rsn_len);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_WCL_H */
