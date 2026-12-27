/*
 * dtv_wcl.c: plain C implementation of the macOS 27.2.1 (26B131) IO80211Family / WCL wire layouts
 * declared in dtv_wcl.h.  No allocation, no global state, no libc call, no kernel header, and no
 * logging.
 *
 * Every byte layout, flag bit and message comes from Pectin (MIT, (c) 2026 pectin contributors),
 * read at 8faf196: drivers/wifi/wifi_io80211_26b131.hpp, wifi_native_channels.hpp,
 * wifi_native_wcl_scan.hpp, wifi_native_wcl_scan.cpp, wifi_native_wcl_join.hpp,
 * wifi_native_wcl_join.cpp, wifi_native_registry.cpp, cyw43455_station.hpp and cyw43455_scan.hpp;
 * and from Project Malum's port of it (MIT), read at 9e7ee669.  The names of a scan come from
 * Pectin read at 76cb1c7 (its commits 250624d, 76cb1c7 and 7b9528a).
 *
 * Every buffer arriving from macOS is treated as untrusted: lengths, counts and offsets are
 * checked before reading, unaligned accesses go byte by byte, and NULL arguments answer false/0.
 */

#include "dtv_wcl.h"

/* ---- Internal layout limits ----------------------------------------------------------------- */
#define WCL_SUPPORTED_INCLUDE_OFF 0x12c8u
#define WCL_SUPPORTED_EXCLUDE_OFF 0x12ccu
#define WCL_SUPPORTED_COUNTRY_REQ_OFF 0x12d1u
#define WCL_SUPPORTED_COUNTRY_OFF 0x12d2u
#define WCL_SUPPORTED_MAX ((WCL_SUPPORTED_INCLUDE_OFF - 8u) / 12u)

#define WCL_SCAN_NAME_LEN_OFF 0x1cu
#define WCL_SCAN_NAME_OFF 0x20u
#define WCL_SCAN_CHAN_COUNT_OFF 0x54u
#define WCL_SCAN_CHAN_FIRST_OFF 0x58u
#define WCL_SCAN_CHAN_STRIDE 12u
#define WCL_SCAN_SSID_COUNT_OFF 0x1318u
#define WCL_SCAN_SSID_FIRST_OFF 0x131cu
#define WCL_SCAN_SSID_STRIDE 56u
#define WCL_SCAN_CHAN_MAX                                                                          \
	((WCL_SCAN_SSID_COUNT_OFF - WCL_SCAN_CHAN_FIRST_OFF) / WCL_SCAN_CHAN_STRIDE)

#define WCL_JOIN_IE_LEN_OFF 0xd4u
#define WCL_JOIN_IE_FIRST_OFF 0xd6u
#define WCL_JOIN_CAND_COUNT_OFF 0x214u
#define WCL_JOIN_CAND_FIRST_OFF 0x218u
#define WCL_JOIN_CAND_STRIDE 18u
#define WCL_JOIN_IE_MAX (WCL_JOIN_CAND_COUNT_OFF - WCL_JOIN_IE_FIRST_OFF)
/* Read in 26B131.  The secret: its length, its cipher, its bytes.  Behind the elements, which are
 * macOS's one RSN element: what the network takes, and the PMK of a passphrase. */
#define WCL_JOIN_AUTH_OFF 0x14u
#define WCL_JOIN_KEY_LEN_OFF 0x44u
#define WCL_JOIN_KEY_CIPHER_OFF 0x48u
#define WCL_JOIN_KEY_OFF 0x50u
#define WCL_JOIN_TAKES_OFF 0x1e0u
#define WCL_JOIN_PMK_LEN_OFF 0x1f0u
#define WCL_JOIN_PMK_OFF 0x1f4u
#define WCL_JOIN_TAKES_MIXED 0x02u /* 0x0b for WPA3 and WPA2, 0x0c for WPA3 alone */
#define WCL_CIPHER_PMK 6u
#define WCL_CIPHER_PASSWORD 10u
#define WCL_PMK_BYTES 32u
/* The authentications that begin from a pre-shared key: WPA, WPA2, with fast transition, with SHA-256.
 * 0x80 is 802.1X with fast transition and 0x100 is WPS: not among them. */
#define WCL_AUTH_ANY_PSK (0x2u | 0x8u | 0x10u | 0x400u)
#define WCL_AUTH_SAE 0x1000u /* 0x2000: with fast transition, which the card does not do */

#define WCL_KEY_MAX_LEN 64u
#define WCL_RSN_IE_MAX 257u

/* ---- Small helpers (no libc, byte-by-byte little-endian) ------------------------------------ */

static uint16_t wcl_load_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t wcl_load_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static void wcl_store_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wcl_store_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wcl_store_le64(uint8_t *p, uint64_t v)
{
	wcl_store_le32(p, (uint32_t)(v & 0xffffffffu));
	wcl_store_le32(p + 4u, (uint32_t)(v >> 32));
}

static void wcl_copy(uint8_t *dst, const uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		dst[i] = src[i];
	}
}

static void wcl_zero(uint8_t *dst, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		dst[i] = 0u;
	}
}

static bool wcl_same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (a[i] != b[i]) {
			return false;
		}
	}
	return true;
}

static bool wcl_all_byte(const uint8_t *p, uint32_t n, uint8_t v)
{
	for (uint32_t i = 0; i < n; i++) {
		if (p[i] != v) {
			return false;
		}
	}
	return true;
}

static bool wcl_unicast_bssid(const uint8_t bssid[6])
{
	return (bssid[0] & 1u) == 0u && !wcl_all_byte(bssid, 6u, 0u);
}

static bool wcl_valid_ies(const uint8_t *ies, uint32_t bytes)
{
	uint32_t pos = 0u;

	while (pos < bytes) {
		uint32_t rem = bytes - pos;
		uint32_t step;

		if (rem < 2u) {
			return false;
		}
		step = 2u + (uint32_t)ies[pos + 1u];
		if (step > rem) {
			return false;
		}
		pos += step;
	}
	return true;
}

static bool wcl_is_country_char(uint8_t c)
{
	return (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
	       (c >= (uint8_t)'0' && c <= (uint8_t)'9');
}

static bool wcl_is_upper_letter(uint8_t c)
{
	return c >= (uint8_t)'A' && c <= (uint8_t)'Z';
}

static uint16_t wcl_wide_flag(uint32_t chanspec)
{
	switch ((chanspec >> 11) & 7u) {
	case 3u:
		/* Sideband 0 is lower (extension above); non-zero is upper (extension below). */
		return (chanspec & 0x700u) != 0u ? DTV_WCL_CH_40MHZ : DTV_WCL_CH_ABOVE;
	case 4u:
		return DTV_WCL_CH_80MHZ;
	default:
		return 0u;
	}
}

/* ---- Card capabilities and driver availability ---------------------------------------------- */

void dtv_wcl_card_capabilities(uint8_t out[DTV_WCL_CARD_CAPS_BYTES], bool wpa3)
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_CARD_CAPS_BYTES);
	wcl_store_le32(out, 1u);
	/* CYW43455 WPA2-PSK/CCMP + 802.11n/ac + async SCAN_DONE bits on 26B131. */
	out[4] = 0x4eu;
	out[5] = 0xe6u;
	out[6] = 0x61u;
	out[9] = 0x40u;
	out[12] = 0x01u;
	out[13] = 0x02u;
	if (wpa3) {
		out[10] |= 0x10u; /* number 52: protected management frames */
		out[13] |= 0x08u; /* number 75: SAE */
	}
}

void dtv_wcl_available(uint8_t out[DTV_WCL_AVAILABLE_BYTES], bool available, uint32_t reason)
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_AVAILABLE_BYTES);
	wcl_store_le32(out, 3u);
	wcl_store_le32(out + 0x08u, available ? 1u : 0u);
	wcl_store_le32(out + 0x10u, reason);
}

/* ---- Channels ------------------------------------------------------------------------------- */

uint32_t dtv_wcl_primary_channel(uint16_t chanspec)
{
	uint32_t center = (uint32_t)(chanspec & 0xffu);
	uint32_t band = (uint32_t)(chanspec & 0xc000u);
	uint32_t width = (uint32_t)((chanspec >> 11) & 7u);
	uint32_t sideband = (uint32_t)((chanspec >> 8) & 7u);
	uint32_t subchannels;
	int32_t primary;

	if ((band != 0u && band != 0xc000u) || width < 2u || width > 5u ||
	    (band == 0u && width > 3u)) {
		return 0u;
	}
	subchannels = 1u << (width - 2u);
	if (sideband >= subchannels) {
		return 0u;
	}
	primary = (int32_t)(center + 4u * sideband) - (int32_t)(2u * (subchannels - 1u));
	if (band == 0u) {
		return (primary >= 1 && primary <= 14) ? (uint32_t)primary : 0u;
	}
	return (primary > 14 && primary <= 196) ? (uint32_t)primary : 0u;
}

uint16_t dtv_wcl_scan_chanspec(uint32_t number, uint32_t flags)
{
	switch (flags & (DTV_WCL_CH_2GHZ | DTV_WCL_CH_5GHZ)) {
	case DTV_WCL_CH_2GHZ:
		return (number >= 1u && number <= 14u) ? (uint16_t)(0x1000u | number) : 0u;
	case DTV_WCL_CH_5GHZ:
		return (number >= 34u && number <= 196u) ? (uint16_t)(0xd000u | number) : 0u;
	default:
		return 0u;
	}
}

bool dtv_wcl_channels_parse(const uint8_t *list, uint32_t bytes, struct dtv_wcl_channels *out)
{
	bool seen[197];
	uint32_t count;

	if (!out) {
		return false;
	}
	out->count = 0u;
	if (!list || bytes < 4u) {
		return false;
	}
	count = wcl_load_le32(list);
	if (count > (bytes - 4u) / 4u) {
		return false;
	}
	for (uint32_t i = 0; i < 197u; i++) {
		seen[i] = false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t spec = wcl_load_le32(list + 4u + 4u * i);
		uint32_t number = spec & 0xffu;
		uint16_t band = (spec & 0xc000u) != 0u ? DTV_WCL_CH_5GHZ : DTV_WCL_CH_2GHZ;
		uint16_t primary = dtv_wcl_scan_chanspec(number, band);

		if (primary == 0u || spec != (uint32_t)primary || seen[number] ||
		    out->count >= DTV_WCL_CHANNEL_MAX) {
			continue;
		}
		seen[number] = true;
		out->entries[out->count].chanspec = (uint16_t)spec;
		out->entries[out->count].flags = (uint16_t)(band | DTV_WCL_CH_20MHZ);
		out->entries[out->count].widths = 0u;
		out->count++;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t spec = wcl_load_le32(list + 4u + 4u * i);
		uint32_t number = spec > 0xffffu ? 0u : dtv_wcl_primary_channel((uint16_t)spec);
		uint16_t width = wcl_wide_flag(spec);

		if (number == 0u || width == 0u) {
			continue;
		}
		for (uint32_t e = 0; e < out->count; e++) {
			if ((uint32_t)(out->entries[e].chanspec & 0xffu) == number) {
				out->entries[e].widths = (uint16_t)(out->entries[e].widths | width);
			}
		}
	}
	return out->count != 0u;
}

uint16_t dtv_wcl_channel_flags(uint16_t flags, uint32_t info)
{
	const uint32_t valid = (1u << 0) | (1u << 1);
	const uint32_t radar = 1u << 3;
	const uint32_t tx_restricted = radar | (1u << 4) | (1u << 5) | (1u << 6);

	if ((info & valid) != valid) {
		return 0u;
	}
	if ((info & radar) != 0u) {
		flags = (uint16_t)(flags | DTV_WCL_CH_DFS);
	}
	if ((info & tx_restricted) == 0u) {
		flags = (uint16_t)(flags | DTV_WCL_CH_ACTIVE);
	}
	return flags;
}

bool dtv_wcl_country_parse(const uint8_t *answer, uint32_t bytes, char out[4])
{
	if (!answer || !out || bytes < 4u || answer[3] != 0u) {
		return false;
	}
	if (!wcl_is_country_char(answer[0]) || !wcl_is_country_char(answer[1]) ||
	    (answer[2] != 0u && !wcl_is_country_char(answer[2]))) {
		return false;
	}
	for (uint32_t i = 0; i < 4u; i++) {
		out[i] = (char)answer[i];
	}
	return true;
}

bool dtv_wcl_country_of_ies(const uint8_t *ies, uint32_t bytes, char out[3])
{
	uint32_t pos = 0u;

	if (!ies || !out) {
		return false;
	}
	while (bytes - pos >= 2u) {
		uint32_t length = 2u + (uint32_t)ies[pos + 1u];

		if (length > bytes - pos) {
			break;
		}
		if (ies[pos] == 7u) {
			uint8_t first, second;

			if (length < 5u) {
				return false;
			}
			first = ies[pos + 2u];
			second = ies[pos + 3u];
			/* Codes starting with X are placeholders, except XK (Kosovo). */
			if (!wcl_is_upper_letter(first) || !wcl_is_upper_letter(second) ||
			    (first == (uint8_t)'X' && second != (uint8_t)'K')) {
				return false;
			}
			out[0] = (char)first;
			out[1] = (char)second;
			out[2] = '\0';
			return true;
		}
		pos += length;
	}
	return false;
}

bool dtv_wcl_supported_country(const struct dtv_wcl_channels *channels,
			       const uint8_t data[DTV_WCL_SUPPORTED_BYTES])
{
	if (!channels || !data) {
		return false;
	}
	if (data[WCL_SUPPORTED_COUNTRY_REQ_OFF] == 0u) {
		return true;
	}
	if (channels->country[0] == '\0') {
		return false;
	}
	for (uint32_t i = 0; i < 3u; i++) {
		if (data[WCL_SUPPORTED_COUNTRY_OFF + i] != (uint8_t)channels->country[i]) {
			return false;
		}
	}
	return true;
}

uint32_t dtv_wcl_supported_channels(const struct dtv_wcl_channels *channels,
				    uint8_t data[DTV_WCL_SUPPORTED_BYTES])
{
	uint32_t include, exclude, count, total;

	if (!channels || !data) {
		return 0u;
	}
	include = wcl_load_le32(data + WCL_SUPPORTED_INCLUDE_OFF);
	exclude = wcl_load_le32(data + WCL_SUPPORTED_EXCLUDE_OFF);
	if (include == 0u && exclude == 0u) {
		include = UINT32_MAX;
		wcl_store_le32(data + WCL_SUPPORTED_INCLUDE_OFF, include);
	}
	total = channels->count > DTV_WCL_CHANNEL_MAX ? DTV_WCL_CHANNEL_MAX : channels->count;
	count = 0u;
	for (uint32_t i = 0; i < total; i++) {
		const struct dtv_wcl_channel *ch = &channels->entries[i];
		uint16_t common = (uint16_t)(ch->flags & (uint16_t)~DTV_WCL_CH_20MHZ);
		uint16_t variants[4];

		/* Like Apple's driver, emit one entry for each supported width. */
		variants[0] = ch->flags;
		variants[1] = (ch->widths & DTV_WCL_CH_40MHZ) != 0u
				      ? (uint16_t)(common | DTV_WCL_CH_40MHZ)
				      : 0u;
		variants[2] = (ch->widths & DTV_WCL_CH_ABOVE) != 0u
				      ? (uint16_t)(common | DTV_WCL_CH_40MHZ | DTV_WCL_CH_ABOVE)
				      : 0u;
		variants[3] = (ch->widths & DTV_WCL_CH_80MHZ) != 0u
				      ? (uint16_t)(common | DTV_WCL_CH_80MHZ)
				      : 0u;
		for (uint32_t j = 0; j < 4u; j++) {
			uint16_t flags = variants[j];
			uint8_t *entry;

			if ((flags & include) == 0u || (flags & exclude) != 0u ||
			    count == WCL_SUPPORTED_MAX) {
				continue;
			}
			entry = data + 8u + 12u * count;
			count++;
			wcl_store_le32(entry + 0u, 1u);
			wcl_store_le32(entry + 4u, (uint32_t)(ch->chanspec & 0xffu));
			wcl_store_le32(entry + 8u, (uint32_t)flags);
		}
	}
	wcl_store_le32(data + 0u, 1u);
	wcl_store_le32(data + 4u, count);
	return count;
}

bool dtv_wcl_channel_data(uint8_t out[DTV_WCL_CHANNEL_BYTES], uint16_t chanspec)
{
	uint32_t ch, bw, flags;

	if (!out) {
		return false;
	}
	ch = dtv_wcl_primary_channel(chanspec);
	if (ch == 0u) {
		return false;
	}
	flags = ((chanspec & 0xc000u) == 0xc000u) ? DTV_WCL_CH_5GHZ : DTV_WCL_CH_2GHZ;
	bw = (uint32_t)((chanspec >> 11) & 7u);
	if (bw == 4u) {
		flags |= DTV_WCL_CH_80MHZ;
	} else if (bw == 3u) {
		flags |= DTV_WCL_CH_40MHZ;
	} else {
		flags |= DTV_WCL_CH_20MHZ;
	}
	wcl_store_le32(out + 0u, 1u);
	wcl_store_le32(out + 4u, 1u);
	wcl_store_le32(out + 8u, ch);
	wcl_store_le32(out + 12u, flags);
	return true;
}

/* ---- Scan ----------------------------------------------------------------------------------- */

bool dtv_wcl_scan_read(const uint8_t *wire, uint32_t bytes, struct dtv_wcl_scan *out)
{
	uint32_t channels, ssids, name_len;
	struct dtv_wcl_scan req;

	if (!wire || !out || bytes != DTV_WCL_SCAN_BYTES) {
		return false;
	}
	channels = wcl_load_le32(wire + WCL_SCAN_CHAN_COUNT_OFF);
	ssids = wcl_load_le32(wire + WCL_SCAN_SSID_COUNT_OFF);
	name_len = wcl_load_le32(wire + WCL_SCAN_NAME_LEN_OFF);
	if (channels > WCL_SCAN_CHAN_MAX || ssids > DTV_WCL_SCAN_SSID_MAX || name_len > 32u) {
		return false;
	}
	req.private_address = wire[4] != 0u;
	req.type = wcl_load_le32(wire + 0x40u);
	wcl_copy(req.bssid, wire + 0x14u, 6u);
	req.channel_count = channels;
	req.ssid_count = ssids;
	req.channels = wire + WCL_SCAN_CHAN_FIRST_OFF;
	req.ssids = wire + WCL_SCAN_SSID_FIRST_OFF;
	req.name_len = name_len;
	req.name = wire + WCL_SCAN_NAME_OFF;
	for (uint32_t i = 0; i < ssids; i++) {
		const uint8_t *ssid;
		uint32_t len;

		if (!dtv_wcl_scan_ssid(&req, i, &ssid, &len)) {
			return false;
		}
	}
	out->private_address = req.private_address;
	out->type = req.type;
	wcl_copy(out->bssid, req.bssid, 6u);
	out->channel_count = req.channel_count;
	out->ssid_count = req.ssid_count;
	out->channels = req.channels;
	out->ssids = req.ssids;
	out->name_len = req.name_len;
	out->name = req.name;
	return true;
}

bool dtv_wcl_scan_channel(const struct dtv_wcl_scan *scan, uint32_t index, uint32_t *number,
			  uint32_t *flags)
{
	const uint8_t *entry;

	if (!scan || !scan->channels || !number || !flags || index >= scan->channel_count ||
	    index >= WCL_SCAN_CHAN_MAX) {
		return false;
	}
	entry = scan->channels + index * WCL_SCAN_CHAN_STRIDE;
	*number = wcl_load_le32(entry + 4u);
	*flags = wcl_load_le32(entry + 8u);
	return true;
}

bool dtv_wcl_scan_ssid(const struct dtv_wcl_scan *scan, uint32_t index, const uint8_t **ssid,
		       uint32_t *length)
{
	const uint8_t *entry;
	uint32_t len;

	if (!scan || !scan->ssids || !ssid || !length || index >= scan->ssid_count ||
	    index >= DTV_WCL_SCAN_SSID_MAX) {
		return false;
	}
	entry = scan->ssids + index * WCL_SCAN_SSID_STRIDE;
	len = wcl_load_le32(entry + 4u);
	if (len > 32u) {
		return false;
	}
	*ssid = entry + 8u;
	*length = len;
	return true;
}

/*
 * A network that hides its name answers only a scan that asks for it by that name.  macOS gives the
 * name when somebody types it, and the list of those that it knows when it joins by itself; the
 * list then stands in place of the name, as in Apple's driver (Pectin, commits 250624d and
 * 76cb1c7).  Asking tells the names to whoever listens: a passive scan, and one whose names are all
 * empty, only listen.
 */
bool dtv_wcl_scan_ask(const struct dtv_wcl_scan *scan, uint32_t index, const uint8_t **ssid,
		      uint32_t *length)
{
	bool named = false;

	if (!scan || !ssid || !length || scan->type != 1u) {
		return false;
	}
	if (scan->ssid_count == 0u) {
		if (index != 0u || !scan->name || scan->name_len == 0u) {
			return false;
		}
		*ssid = scan->name;
		*length = scan->name_len;
		return true;
	}
	for (uint32_t i = 0; i < scan->ssid_count && !named; i++) {
		named = dtv_wcl_scan_ssid(scan, i, ssid, length) && *length != 0u;
	}
	return named && dtv_wcl_scan_ssid(scan, index, ssid, length);
}

uint32_t dtv_wcl_scan_chanspecs(const struct dtv_wcl_scan *scan,
				const struct dtv_wcl_channels *channels, uint16_t *out,
				uint32_t max)
{
	uint32_t total, count = 0u;

	if (!scan || !channels || !out || max == 0u) {
		return 0u;
	}
	total = channels->count > DTV_WCL_CHANNEL_MAX ? DTV_WCL_CHANNEL_MAX : channels->count;
	for (uint32_t i = 0; i < total && count < max; i++) {
		uint16_t spec = channels->entries[i].chanspec;
		bool keep = false;

		if (scan->channel_count == 0u) {
			keep = true;
		} else if (spec != 0u) {
			uint32_t req_n = scan->channel_count > WCL_SCAN_CHAN_MAX
						 ? WCL_SCAN_CHAN_MAX
						 : scan->channel_count;

			for (uint32_t j = 0; j < req_n; j++) {
				uint32_t number, flags;

				if (dtv_wcl_scan_channel(scan, j, &number, &flags) &&
				    dtv_wcl_scan_chanspec(number, flags) == spec) {
					keep = true;
					break;
				}
			}
		}
		if (keep) {
			out[count++] = spec;
		}
	}
	return count;
}

uint32_t dtv_wcl_scan_status(uint32_t firmware_status)
{
	if (firmware_status == 0u) {
		return 0u;
	}
	return firmware_status <= 255u ? (0xe0820400u | firmware_status) : 0xe3ff8100u;
}

bool dtv_wcl_scan_wants(const struct dtv_wcl_scan *scan, const uint16_t *chanspecs, uint32_t count,
			const struct dtv_wcl_bss *bss)
{
	uint32_t primary, band;
	uint16_t spec20;
	bool ch_ok = false;

	if (!scan || !chanspecs || count == 0u || !bss) {
		return false;
	}
	if (!wcl_unicast_bssid(bss->bssid)) {
		return false;
	}
	if (!wcl_all_byte(scan->bssid, 6u, 0x00u) && !wcl_all_byte(scan->bssid, 6u, 0xffu) &&
	    !wcl_same(scan->bssid, bss->bssid, 6u)) {
		return false;
	}
	primary = dtv_wcl_primary_channel(bss->chanspec);
	if (primary == 0u) {
		return false;
	}
	band = ((bss->chanspec & 0xc000u) == 0xc000u) ? DTV_WCL_CH_5GHZ : DTV_WCL_CH_2GHZ;
	spec20 = dtv_wcl_scan_chanspec(primary, band);
	if (spec20 == 0u) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (chanspecs[i] == spec20) {
			ch_ok = true;
			break;
		}
	}
	if (!ch_ok) {
		return false;
	}
	if (scan->ssid_count == 0u) {
		return true;
	}
	for (uint32_t i = 0; i < scan->ssid_count && i < DTV_WCL_SCAN_SSID_MAX; i++) {
		const uint8_t *ssid;
		uint32_t len;

		if (!dtv_wcl_scan_ssid(scan, i, &ssid, &len)) {
			continue;
		}
		if (len == 0u) {
			return true;
		}
		if (len == bss->ssid_len && bss->ssid && wcl_same(ssid, bss->ssid, len)) {
			return true;
		}
	}
	return false;
}

void dtv_wcl_bss_named(struct dtv_wcl_bss *bss, const uint8_t *ssid, uint32_t ssid_len)
{
	if (!bss || !ssid || ssid_len == 0u || ssid_len > 32u ||
	    (bss->ssid && !wcl_all_byte(bss->ssid, bss->ssid_len, 0u))) {
		return;
	}
	bss->ssid = ssid;
	bss->ssid_len = ssid_len;
}

/* 00-0F-AC:8, :9 (SAE, and with fast transition), :24, :25 (the same with a group's own hash). */
static bool wcl_sae_suite(const uint8_t *suite)
{
	return suite[0] == 0x00u && suite[1] == 0x0fu && suite[2] == 0xacu &&
	       (suite[3] == 8u || suite[3] == 9u || suite[3] == 24u || suite[3] == 25u);
}

/* The key managements of an RSN element, its two first bytes included. */
struct wcl_akms {
	uint32_t list, count; /* where the suites are in the element */
	bool psk, sae;	      /* 00-0F-AC:2, by which the core joins; any SAE */
	bool plain_sae;	      /* 00-0F-AC:8, the only one that the firmware does, if it does any */
	bool frames_required; /* protected management frames, which the core has in WPA3 alone */
};

static bool wcl_akms_of(const uint8_t *ie, struct wcl_akms *out)
{
	uint32_t len = 2u + (uint32_t)ie[1], at = 8u, count;

	out->list = out->count = 0u;
	out->psk = out->sae = out->plain_sae = out->frames_required = false;
	if (len < at + 2u || wcl_load_le16(ie + 2) != 1u) {
		return false;
	}
	count = wcl_load_le16(ie + at);
	if (count > (len - at - 2u) / 4u) {
		return false;
	}
	at += 2u + count * 4u; /* the pairwise ciphers */
	if (len < at + 2u) {
		return false;
	}
	count = wcl_load_le16(ie + at);
	if (count > (len - at - 2u) / 4u) {
		return false;
	}
	out->list = at + 2u;
	out->count = count;
	for (uint32_t i = 0u; i < count; i++) {
		const uint8_t *suite = ie + out->list + i * 4u;

		out->sae = out->sae || wcl_sae_suite(suite);
		out->plain_sae = out->plain_sae || (wcl_sae_suite(suite) && suite[3] == 8u);
		out->psk = out->psk || (suite[0] == 0x00u && suite[1] == 0x0fu &&
					suite[2] == 0xacu && suite[3] == 2u);
	}
	at = out->list + count * 4u;
	out->frames_required = len - at >= 2u && (wcl_load_le16(ie + at) & (1u << 6)) != 0u;
	return true;
}

bool dtv_wcl_wpa3_alone(const uint8_t *ies, uint32_t ies_len, bool wpa3)
{
	struct wcl_akms akms;

	if (!ies || !wcl_valid_ies(ies, ies_len)) {
		return false;
	}
	for (uint32_t pos = 0u; pos < ies_len; pos += 2u + (uint32_t)ies[pos + 1u]) {
		if (ies[pos] == 48u) {
			return wcl_akms_of(ies + pos, &akms) && (akms.sae || akms.psk) &&
			       (!akms.psk || akms.frames_required) && !(wpa3 && akms.plain_sae);
		}
	}
	return false;
}

bool dtv_wcl_takes_wpa2(const uint8_t *ies, uint32_t ies_len)
{
	struct wcl_akms akms;

	if (!ies || !wcl_valid_ies(ies, ies_len)) {
		return false;
	}
	for (uint32_t pos = 0u; pos < ies_len; pos += 2u + (uint32_t)ies[pos + 1u]) {
		if (ies[pos] == 48u) {
			return wcl_akms_of(ies + pos, &akms) && akms.psk && !akms.frames_required;
		}
	}
	return false;
}

static bool wcl_sae_named(const struct dtv_wcl_sae_tries *tries, const uint8_t *ssid,
			  uint32_t ssid_len)
{
	return ssid_len != 0u && ssid_len == tries->ssid_len &&
	       wcl_same(tries->ssid, ssid, ssid_len);
}

void dtv_wcl_sae_asked(struct dtv_wcl_sae_tries *tries, const uint8_t *ssid, uint32_t ssid_len)
{
	if (!tries || !ssid || ssid_len == 0u || ssid_len > sizeof(tries->ssid)) {
		return;
	}
	if (!wcl_sae_named(tries, ssid, ssid_len)) {
		wcl_copy(tries->ssid, ssid, ssid_len);
		tries->ssid_len = (uint8_t)ssid_len;
		tries->failures = 0u;
	}
	tries->under_way = true;
}

void dtv_wcl_sae_over(struct dtv_wcl_sae_tries *tries, bool connected)
{
	if (!tries || !tries->under_way) {
		return;
	}
	tries->under_way = false;
	if (connected) {
		tries->failures = 0u;
	} else if (tries->failures < DTV_WCL_SAE_TRIES) {
		tries->failures++;
	}
}

bool dtv_wcl_sae_avoided(const struct dtv_wcl_sae_tries *tries, const uint8_t *ssid,
			 uint32_t ssid_len)
{
	return tries && ssid && tries->failures >= DTV_WCL_SAE_TRIES &&
	       wcl_sae_named(tries, ssid, ssid_len);
}

/* What says WPA3 beside the RSN element: the RSN extension (244), and the « RSN override » of the
 * Wi-Fi Alliance (221, 50-6F-9A, types 0x29 to 0x2b), by which an access point announces WPA2 to
 * the old stations and WPA3 to those that know the element. */
static bool wcl_says_wpa3(const uint8_t *ie)
{
	return ie[0] == 244u || (ie[0] == 221u && ie[1] >= 4u && ie[2] == 0x50u && ie[3] == 0x6fu &&
				 ie[4] == 0x9au && ie[5] >= 0x29u && ie[5] <= 0x2bu);
}

uint32_t dtv_wcl_ies_as_wpa2(uint8_t *ies, uint32_t ies_len)
{
	struct wcl_akms akms;
	uint32_t from = 0u, to = 0u;
	bool personal = false;

	if (!ies || !wcl_valid_ies(ies, ies_len)) {
		return ies_len;
	}
	for (uint32_t pos = 0u; pos < ies_len; pos += 2u + (uint32_t)ies[pos + 1u]) {
		if (ies[pos] == 48u) {
			personal = wcl_akms_of(ies + pos, &akms) && akms.psk && !akms.frames_required;
			break;
		}
	}
	if (!personal) {
		return ies_len;
	}
	while (from < ies_len) {
		uint8_t *ie = ies + from;
		uint32_t step = 2u + (uint32_t)ie[1], cut = 0u;

		from += step;
		if (wcl_says_wpa3(ie)) {
			continue;
		}
		if (ie[0] == 48u && wcl_akms_of(ie, &akms) && akms.sae) {
			uint8_t *list = ie + akms.list;
			uint32_t kept = 0u;

			for (uint32_t i = 0u; i < akms.count; i++) {
				if (!wcl_sae_suite(list + i * 4u)) {
					for (uint32_t b = 0u; b < 4u; b++) {
						list[kept * 4u + b] = list[i * 4u + b];
					}
					kept++;
				}
			}
			cut = (akms.count - kept) * 4u;
			wcl_store_le16(list - 2, (uint16_t)kept);
			for (uint32_t i = akms.list + akms.count * 4u; i < step; i++) {
				ie[i - cut] = ie[i];
			}
			ie[1] = (uint8_t)(step - cut - 2u);
		}
		for (uint32_t i = 0u; i < step - cut; i++) {
			ies[to + i] = ie[i];
		}
		to += step - cut;
	}
	return to;
}

uint32_t dtv_wcl_beacon_write(const struct dtv_wcl_bss *bss, uint8_t *out, uint32_t capacity)
{
	uint32_t channel, flags;
	bool rssi_valid;

	if (!bss || !out || capacity < DTV_WCL_BEACON_HEADER) {
		return 0u;
	}
	channel = dtv_wcl_primary_channel(bss->chanspec);
	if (channel == 0u || (bss->control_channel != 0u && bss->control_channel != channel) ||
	    !wcl_unicast_bssid(bss->bssid) || bss->ssid_len > 32u ||
	    (bss->ssid_len != 0u && !bss->ssid) || bss->rssi >= 0 || bss->rssi < -127 ||
	    bss->ies_len > DTV_WCL_IE_MAX || bss->ies_len > capacity - DTV_WCL_BEACON_HEADER ||
	    (bss->ies_len != 0u && (!bss->ies || !wcl_valid_ies(bss->ies, bss->ies_len)))) {
		return 0u;
	}
	wcl_zero(out, DTV_WCL_BEACON_HEADER);
	wcl_store_le32(out + 0x00u, bss->ies_len);
	wcl_store_le16(out + 0x04u, bss->chanspec);
	wcl_copy(out + 0x06u, bss->ssid, bss->ssid_len);
	out[0x26] = (uint8_t)bss->ssid_len;
	out[0x27] = (uint8_t)channel;
	wcl_copy(out + 0x29u, bss->bssid, 6u);
	wcl_store_le32(out + 0x30u, (uint32_t)(int32_t)bss->rssi);
	wcl_store_le16(out + 0x34u, (uint16_t)bss->noise);
	wcl_store_le16(out + 0x36u, (uint16_t)bss->snr);
	wcl_store_le16(out + 0x38u, bss->beacon_interval);
	wcl_store_le16(out + 0x3au, bss->capability);
	/* Version-109 carries SSID, noise and SNR; macOS ignores RSSI unless marked valid. */
	rssi_valid = (bss->firmware_flags & 0x10u) == 0u;
	flags = 0x3002u | (((uint32_t)bss->firmware_flags & 4u) << 4) |
		(rssi_valid ? 0x4000u : 0u);
	wcl_store_le32(out + 0x40u, flags);
	wcl_copy(out + DTV_WCL_BEACON_HEADER, bss->ies, bss->ies_len);
	return DTV_WCL_BEACON_HEADER + bss->ies_len;
}

bool dtv_wcl_bss_info(uint8_t out[DTV_WCL_BEACON_MAX], const uint8_t *beacon, uint32_t beacon_len,
		      int16_t rssi, int16_t noise)
{
	if (!out || !beacon || beacon_len < DTV_WCL_BEACON_HEADER ||
	    beacon_len > DTV_WCL_BEACON_MAX) {
		return false;
	}
	wcl_copy(out, beacon, beacon_len);
	wcl_zero(out + beacon_len, DTV_WCL_BEACON_MAX - beacon_len);
	if (rssi < 0 && rssi >= -127) {
		wcl_store_le32(out + 0x30u, (uint32_t)(int32_t)rssi);
	}
	if (noise < 0 && noise >= -127) {
		wcl_store_le16(out + 0x34u, (uint16_t)noise);
		if (rssi < 0 && rssi >= -127) {
			wcl_store_le16(out + 0x36u, (uint16_t)(rssi > noise ? rssi - noise : 0));
		}
	}
	return true;
}

/* ---- Join and keys -------------------------------------------------------------------------- */

/*
 * The secret of a join.  A PMK is where the cipher 6 puts it; once the card says that it does WPA3,
 * every join has the cipher 10 instead: the characters that somebody typed, and for WPA2 the PMK made of
 * them, further on.  The characters are for SAE alone.  What is behind the elements is not looked at
 * when they run over it.
 */
static void wcl_join_secret(const uint8_t *wire, uint32_t ie_len, struct dtv_wcl_join *req)
{
	uint32_t len = wcl_load_le32(wire + WCL_JOIN_KEY_LEN_OFF);
	uint32_t cipher = wcl_load_le32(wire + WCL_JOIN_KEY_CIPHER_OFF);
	bool behind = ie_len <= WCL_JOIN_TAKES_OFF - WCL_JOIN_IE_FIRST_OFF;

	req->mixed =
	    behind && (wcl_load_le32(wire + WCL_JOIN_TAKES_OFF) & WCL_JOIN_TAKES_MIXED) != 0u;
	req->pmk = 0;
	req->password = 0;
	req->password_len = 0u;
	if (cipher == WCL_CIPHER_PMK && len == WCL_PMK_BYTES) {
		req->pmk = wire + WCL_JOIN_KEY_OFF;
	} else if (cipher == WCL_CIPHER_PASSWORD) {
		if (behind && wcl_load_le32(wire + WCL_JOIN_PMK_LEN_OFF) == WCL_PMK_BYTES) {
			req->pmk = wire + WCL_JOIN_PMK_OFF;
		}
		if (req->sae && len >= DTV_WCL_PASSWORD_MIN && len <= DTV_WCL_PASSWORD_MAX) {
			req->password = wire + WCL_JOIN_KEY_OFF;
			req->password_len = len;
		}
	}
}

bool dtv_wcl_join_read(const uint8_t *wire, uint32_t bytes, struct dtv_wcl_join *out)
{
	uint32_t ssid_len, candidates, ie_len, auth;
	struct dtv_wcl_join req;

	if (!wire || !out || bytes != DTV_WCL_ASSOCIATE_BYTES) {
		return false;
	}
	ssid_len = wcl_load_le32(wire + 0x1cu);
	candidates = wcl_load_le32(wire + WCL_JOIN_CAND_COUNT_OFF);
	ie_len = (uint32_t)wcl_load_le16(wire + WCL_JOIN_IE_LEN_OFF);
	if (ssid_len == 0u || ssid_len > 32u || candidates > DTV_WCL_CANDIDATE_MAX ||
	    ie_len > WCL_JOIN_IE_MAX || !wcl_valid_ies(wire + WCL_JOIN_IE_FIRST_OFF, ie_len)) {
		return false;
	}
	auth = wcl_load_le32(wire + WCL_JOIN_AUTH_OFF);
	req.sae = (auth & WCL_AUTH_SAE) != 0u;
	if (auth == 0u || auth == 1u) {
		req.auth = DTV_WCL_AUTH_OPEN;
	} else if ((auth & WCL_AUTH_ANY_PSK) != 0u) {
		req.auth = DTV_WCL_AUTH_PSK;
	} else if (req.sae) {
		req.auth = DTV_WCL_AUTH_SAE;
	} else {
		req.auth = DTV_WCL_AUTH_OTHER;
	}
	req.ssid = wire + 0x20u;
	req.ssid_len = ssid_len;
	req.candidate_count = candidates;
	req.candidates = wire + WCL_JOIN_CAND_FIRST_OFF;
	req.ies = wire + WCL_JOIN_IE_FIRST_OFF;
	req.ies_len = ie_len;
	wcl_join_secret(wire, ie_len, &req);
	for (uint32_t i = 0; i < candidates; i++) {
		uint8_t bssid[6];
		uint16_t chanspec;

		if (!dtv_wcl_join_candidate(&req, i, bssid, &chanspec)) {
			return false;
		}
	}
	out->auth = req.auth;
	out->sae = req.sae;
	out->mixed = req.mixed;
	out->ssid = req.ssid;
	out->ssid_len = req.ssid_len;
	out->candidate_count = req.candidate_count;
	out->candidates = req.candidates;
	out->ies = req.ies;
	out->ies_len = req.ies_len;
	out->pmk = req.pmk;
	out->password = req.password;
	out->password_len = req.password_len;
	return true;
}

bool dtv_wcl_join_candidate(const struct dtv_wcl_join *join, uint32_t index, uint8_t bssid[6],
			    uint16_t *chanspec)
{
	const uint8_t *cand;
	const uint8_t *cand_bssid;

	if (!join || !join->candidates || !bssid || !chanspec || index >= join->candidate_count ||
	    index >= DTV_WCL_CANDIDATE_MAX) {
		return false;
	}
	cand = join->candidates + index * WCL_JOIN_CAND_STRIDE;
	cand_bssid = cand + 4u;
	if (!wcl_unicast_bssid(cand_bssid)) {
		return false;
	}
	wcl_copy(bssid, cand_bssid, 6u);
	*chanspec = wcl_load_le16(cand + 16u);
	return true;
}

bool dtv_wcl_key_read(const uint8_t *data, uint32_t bytes, struct dtv_wcl_key *out)
{
	uint32_t len;

	if (!data || !out || bytes != DTV_WCL_KEY_BYTES) {
		return false;
	}
	len = wcl_load_le32(data + 4u);
	if (len > WCL_KEY_MAX_LEN) {
		return false;
	}
	out->length = len;
	out->cipher = wcl_load_le32(data + 8u);
	out->flags = wcl_load_le16(data + 12u);
	out->index = wcl_load_le16(data + 14u);
	out->key = data + 16u;
	wcl_copy(out->peer, data + 92u, 6u);
	return true;
}

/* ---- Events --------------------------------------------------------------------------------- */

void dtv_wcl_assoc_event(uint8_t out[DTV_WCL_ASSOC_BYTES], uint16_t status, uint16_t reason,
			 uint16_t ieee_status, bool is_assoc, const uint8_t bssid[6])
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_ASSOC_BYTES);
	wcl_store_le16(out + 0u, status);
	wcl_store_le16(out + 2u, reason);
	out[4] = is_assoc ? 1u : 0u;
	if (bssid) {
		wcl_copy(out + 5u, bssid, 6u);
	}
	if (status != 0u) {
		/* the kernel's updateAuthAssocStatus reads this one of an association (out[4]); that
		 * it has the form of the next is inferred, not seen */
		if (ieee_status != 0u) {
			wcl_store_le32(out + 12u, 0xe0820400u | ((uint32_t)ieee_status & 0xffu));
		}
		wcl_store_le32(out + 20u, 0xe0820400u | ((uint32_t)status & 0xffu));
	}
	if (reason != 0u) {
		wcl_store_le32(out + 24u, 0xe0821000u + (uint32_t)reason);
	}
}

void dtv_wcl_set_ssid_event(uint8_t out[DTV_WCL_SET_SSID_BYTES], uint16_t status, uint16_t reason,
			    const uint8_t bssid[6])
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_SET_SSID_BYTES);
	wcl_store_le16(out + 0u, status);
	wcl_store_le16(out + 2u, reason);
	if (bssid) {
		wcl_copy(out + 4u, bssid, 6u);
	}
	if (status != 0u) {
		wcl_store_le32(out + 12u, 0xe0820400u | ((uint32_t)status & 0xffu));
	}
	if (reason != 0u) {
		wcl_store_le32(out + 16u, 0xe0821000u + (uint32_t)reason);
	}
}

void dtv_wcl_connect_event(uint8_t out[DTV_WCL_CONNECT_BYTES], uint16_t status, uint16_t reason,
			   const uint8_t bssid[6])
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_CONNECT_BYTES);
	wcl_store_le16(out + 0u, status);
	wcl_store_le16(out + 2u, reason);
	if (bssid) {
		wcl_copy(out + 4u, bssid, 6u);
	}
}

void dtv_wcl_link_status(uint8_t out[DTV_WCL_LINK_STATUS_BYTES], const uint8_t bssid[6], bool up,
			 uint32_t reason)
{
	uint32_t mapped;

	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_LINK_STATUS_BYTES);
	if (bssid) {
		wcl_copy(out + 0u, bssid, 6u);
	}
	out[6] = up ? 1u : 0u;
	out[7] = 0u;
	mapped = (reason >= 1u && reason <= 9u) ? (reason - 1u) : 0xffu;
	wcl_store_le32(out + 8u, mapped);
}

void dtv_wcl_deauth_event(uint8_t out[DTV_WCL_DEAUTH_BYTES], uint16_t reason,
			  const uint8_t bssid[6], bool is_deauth)
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_DEAUTH_BYTES);
	wcl_store_le16(out + 8u, reason);
	if (bssid) {
		wcl_copy(out + 10u, bssid, 6u);
	}
	out[16] = is_deauth ? 1u : 0u;
}

/* ---- Link telemetry ------------------------------------------------------------------------- */

void dtv_wcl_rate_decode(uint32_t nrate, struct dtv_wcl_rate *out)
{
	uint32_t encoding, width;

	if (!out) {
		return;
	}
	out->kind = 0u;
	out->mcs = 0u;
	out->streams = 0u;
	out->width_mhz = 0u;
	out->guard_ns = 800u;
	encoding = (nrate >> 24) & 7u;
	width = (nrate >> 16) & 7u;
	if (width >= 1u && width <= 4u) {
		out->width_mhz = (uint16_t)(10u << width);
	}
	if (encoding == 1u) {
		out->kind = 1u;
		out->mcs = (uint8_t)(nrate & 0x7fu);
		out->streams = (uint8_t)(out->mcs < 32u ? (out->mcs / 8u + 1u) : 0u);
	} else if (encoding == 2u) {
		out->kind = 2u;
		out->mcs = (uint8_t)(nrate & 0xfu);
		out->streams = (uint8_t)((nrate >> 4) & 0xfu);
	} else {
		return;
	}
	if ((nrate & 0x800000u) != 0u) {
		out->guard_ns = 400u;
	}
}

void dtv_wcl_rate_data(uint8_t out[DTV_WCL_RATE_BYTES], uint32_t mbps)
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_RATE_BYTES);
	wcl_store_le32(out + 0u, 1u);
	wcl_store_le32(out + 4u, 1u);
	wcl_store_le32(out + 8u, mbps);
}

void dtv_wcl_mcs_data(uint8_t out[DTV_WCL_MCS_BYTES], const struct dtv_wcl_rate *rate)
{
	bool valid;

	if (!out) {
		return;
	}
	valid = rate && rate->kind != 0u;
	wcl_store_le32(out + 0u, valid ? 1u : 0u);
	wcl_store_le32(out + 4u, valid ? (uint32_t)rate->mcs : 0u);
}

void dtv_wcl_vht_mcs_data(uint8_t out[DTV_WCL_VHT_MCS_BYTES], const struct dtv_wcl_rate *rate)
{
	bool valid;

	if (!out) {
		return;
	}
	valid = rate && rate->kind == 2u;
	wcl_store_le32(out + 0u, valid ? 1u : 0u);
	wcl_store_le32(out + 4u, valid ? (uint32_t)rate->mcs : 0u);
	wcl_store_le32(out + 8u, valid ? (uint32_t)rate->streams : 0u);
	wcl_store_le32(out + 12u, valid ? (uint32_t)rate->width_mhz : 0u);
	wcl_store_le32(out + 16u, valid ? (uint32_t)rate->guard_ns : 0u);
}

bool dtv_wcl_rssi_data(uint8_t out[DTV_WCL_RSSI_BYTES], int16_t dbm)
{
	if (!out || dbm >= 0 || dbm < -127) {
		return false;
	}
	wcl_zero(out, DTV_WCL_RSSI_BYTES);
	wcl_store_le32(out + 0u, 1u);
	wcl_store_le32(out + 4u, 1u);
	wcl_store_le32(out + 0x0cu, (uint32_t)(int32_t)dbm);
	wcl_store_le32(out + 0x1cu, (uint32_t)(int32_t)dbm);
	return true;
}

bool dtv_wcl_link_quality(uint8_t out[DTV_WCL_LINK_QUALITY_BYTES], int16_t rssi, int16_t noise,
			  uint32_t tx_packets, uint32_t rx_packets)
{
	if (!out) {
		return false;
	}
	wcl_zero(out, DTV_WCL_LINK_QUALITY_BYTES);
	if (rssi >= 0 || rssi < -127) {
		return false;
	}
	out[0] = 1u;
	wcl_store_le32(out + 4u, (uint32_t)(int32_t)rssi);
	if (noise < 0 && noise >= -127) {
		out[11] = 1u;
		wcl_store_le16(out + 12u, (uint16_t)(rssi > noise ? rssi - noise : 0));
		out[14] = 1u;
		wcl_store_le16(out + 16u, (uint16_t)noise);
	}
	wcl_store_le32(out + 108u, tx_packets);
	wcl_store_le32(out + 116u, rx_packets);
	wcl_store_le32(out + 120u, 1u);
	out[128] = 1u;
	out[129] = 1u;
	out[560] = 1u;
	out[561] = 1u;
	return true;
}

void dtv_wcl_traffic(uint8_t out[DTV_WCL_TRAFFIC_BYTES], uint64_t tx, uint64_t rx, uint64_t now_ns)
{
	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_TRAFFIC_BYTES);
	wcl_store_le64(out + 16u, tx);
	wcl_store_le64(out + 24u, rx);
	wcl_store_le64(out + 48u, now_ns);
}

void dtv_wcl_extended_bss(uint8_t out[DTV_WCL_EXTENDED_BSS_BYTES], bool band_5g, const uint8_t *rsn,
			  uint32_t rsn_len)
{
	static const uint32_t ofdm_rates[8] = {6u, 9u, 12u, 18u, 24u, 36u, 48u, 54u};

	if (!out) {
		return;
	}
	wcl_zero(out, DTV_WCL_EXTENDED_BSS_BYTES);
	/* +0..+187: apple80211_rate_set_data (version 1, 8 OFDM rates). */
	wcl_store_le32(out + 0u, 1u);
	wcl_store_le16(out + 4u, 8u);
	for (uint32_t i = 0; i < 8u; i++) {
		wcl_store_le32(out + 8u + i * 12u, 1u);
		wcl_store_le32(out + 12u + i * 12u, ofdm_rates[i]);
	}
	/* +188..+203: HT MCS (1x1 MCS 0..7). */
	wcl_store_le32(out + 188u, 1u);
	out[192] = 0xffu;
	/* +204..+211: VHT MCS (1x1 MCS 0..9 on 5 GHz). */
	if (band_5g) {
		wcl_store_le32(out + 204u, 1u);
		wcl_store_le16(out + 208u, 0x0002u);
	}
	/* +288..+544: associated RSN element (at most 257 bytes). */
	if (rsn && rsn_len != 0u && rsn_len <= WCL_RSN_IE_MAX) {
		wcl_copy(out + 288u, rsn, rsn_len);
	}
}
