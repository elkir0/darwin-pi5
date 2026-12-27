/*
 * Host test suite for kexts/DtvGraphics/dtv_wcl.c, built and run by tests/test_wcl.py under ASan
 * and UBSan.
 *
 * Includes dtv_wcl.c directly and verifies every function against hand-computed wire bytes,
 * boundary conditions (sizes off by one, counts too large, SSID 32/33, IE lists truncated and
 * 2048/2049, capacity one short, candidates 10/11, association IE overruns, key length 32/64/65,
 * chanspecs across 20/40/80 MHz in both bands, channel lists with duplicates and wide entries,
 * include/exclude masks, country matching, and NULL arguments), followed by a 200,000-buffer
 * fixed-seed fuzz loop over all readers and accessors in exact-sized heap buffers.
 *
 * Fake names ("test-network") and locally administered addresses (02:00:00:...) only.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_wcl.c"

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static bool all_zero(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i] != 0u) {
			return false;
		}
	}
	return true;
}

/* Whether the request in wire asks for just those names, in that order; NULL ends them. */
static bool asks(const uint8_t *wire, const char *const *names)
{
	struct dtv_wcl_scan scan;
	const uint8_t *ssid;
	uint32_t len, n = 0;

	if (!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan)) {
		return false;
	}
	for (; names[n] != NULL; n++) {
		if (!dtv_wcl_scan_ask(&scan, n, &ssid, &len) || len != strlen(names[n]) ||
		    memcmp(ssid, names[n], len) != 0) {
			return false;
		}
	}
	return !dtv_wcl_scan_ask(&scan, n, &ssid, &len);
}

#define ASKS(...) asks(wire, (const char *const[]){__VA_ARGS__})

/* The networks that a scan asks for by their names, and the one that hides its own. */
static void test_names(void)
{
	uint8_t wire[DTV_WCL_SCAN_BYTES], out[DTV_WCL_BEACON_MAX];
	static const uint8_t zeros[12];
	struct dtv_wcl_scan scan;
	struct dtv_wcl_bss bss;
	const uint8_t *ssid;
	uint32_t len;

	printf("== the names that a scan asks for, a network that hides its own\n");
	memset(wire, 0, sizeof(wire));
	wire[4] = 1u; /* macOS sets the private address in every request */
	put_le32(wire + 0x40, 1u);
	CHECK(ASKS(NULL)); /* no name: it listens */
	/* one that somebody typed */
	put_le32(wire + 0x1c, 12u);
	memcpy(wire + 0x20, "test-network", 12u);
	CHECK(ASKS("test-network", NULL));
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(scan.ssid_count == 0u && scan.name_len == 12u); /* what it finds is not filtered */
	for (uint32_t type = 2u; type <= 3u; type++) {
		put_le32(wire + 0x40, type);
		CHECK(ASKS(NULL)); /* a passive scan tells no name */
	}
	put_le32(wire + 0x40, 1u);
	/* the list of those that macOS knows stands in its place, an empty name (any network) in it */
	put_le32(wire + 0x1318, 3u);
	put_le32(wire + 0x131c + 4u, 4u);
	memcpy(wire + 0x131c + 8u, "home", 4u);
	put_le32(wire + 0x131c + 2u * 56u + 4u, 6u);
	memcpy(wire + 0x131c + 2u * 56u + 8u, "office", 6u);
	CHECK(ASKS("home", "", "office", NULL));
	put_le32(wire + 0x40, 2u);
	CHECK(ASKS(NULL));
	put_le32(wire + 0x40, 1u);
	/* a list of empty names alone tells nothing: it listens, as every scan did */
	put_le32(wire + 0x131c + 4u, 0u);
	put_le32(wire + 0x131c + 2u * 56u + 4u, 0u);
	CHECK(ASKS(NULL));
	put_le32(wire + 0x1318, 0u);
	/* 32 bytes, and not 33 */
	put_le32(wire + 0x1c, 32u);
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(dtv_wcl_scan_ask(&scan, 0u, &ssid, &len) && len == 32u && ssid == wire + 0x20);
	CHECK(!dtv_wcl_scan_ask(NULL, 0u, &ssid, &len));
	CHECK(!dtv_wcl_scan_ask(&scan, 0u, NULL, &len));
	CHECK(!dtv_wcl_scan_ask(&scan, 0u, &ssid, NULL));
	put_le32(wire + 0x1c, 33u);
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));

	/* a beacon without a name, or with zeros there, is shown with the name of the join */
	for (uint32_t i = 0; i < 2u; i++) {
		memset(&bss, 0, sizeof(bss));
		bss.bssid[0] = 0x02;
		bss.chanspec = 0x1006u;
		bss.rssi = -50;
		bss.ssid = i == 0u ? NULL : zeros;
		bss.ssid_len = i == 0u ? 0u : sizeof(zeros);
		dtv_wcl_bss_named(&bss, NULL, 4u);
		dtv_wcl_bss_named(&bss, (const uint8_t *)"home", 0u);
		dtv_wcl_bss_named(&bss, wire, 33u);
		CHECK(bss.ssid_len == (i == 0u ? 0u : sizeof(zeros)));
		dtv_wcl_bss_named(&bss, (const uint8_t *)"home", 4u);
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == DTV_WCL_BEACON_HEADER);
		CHECK(out[0x26] == 4u && memcmp(out + 6, "home", 4u) == 0 && all_zero(out + 10, 28u));
	}
	/* one that has its own keeps it */
	dtv_wcl_bss_named(&bss, (const uint8_t *)"office", 6u);
	CHECK(bss.ssid_len == 4u && memcmp(bss.ssid, "home", 4u) == 0);
	dtv_wcl_bss_named(NULL, (const uint8_t *)"office", 6u);
}

/* ---- Card capabilities and driver availability ---------------------------------------------- */

static void test_capabilities_and_availability(void)
{
	uint8_t caps[DTV_WCL_CARD_CAPS_BYTES];
	uint8_t avail[DTV_WCL_AVAILABLE_BYTES];
	const uint8_t want_caps[DTV_WCL_CARD_CAPS_BYTES] = {
		0x01, 0x00, 0x00, 0x00, 0x4e, 0xe6, 0x61, 0x00, 0x00, 0x40, 0x00, 0x00, 0x01, 0x02,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	};
	uint8_t want_avail[DTV_WCL_AVAILABLE_BYTES];

	printf("== card capabilities and driver availability\n");
	memset(caps, 0xaa, sizeof(caps));
	dtv_wcl_card_capabilities(caps, false);
	CHECK(memcmp(caps, want_caps, sizeof(want_caps)) == 0);
	/* WPA3: the numbers 52 and 75, each at its bit behind the first word, and no other */
	dtv_wcl_card_capabilities(caps, true);
	for (uint32_t bit = 0; bit < (sizeof(caps) - 4u) * 8u; bit++) {
		bool had = (want_caps[4u + bit / 8u] >> (bit % 8u) & 1u) != 0u;

		CHECK(((caps[4u + bit / 8u] >> (bit % 8u) & 1u) != 0u) == (had || bit == 52u || bit == 75u));
	}
	CHECK(memcmp(caps, want_caps, 4u) == 0);
	dtv_wcl_card_capabilities(NULL, true);

	memset(avail, 0xaa, sizeof(avail));
	memset(want_avail, 0, sizeof(want_avail));
	want_avail[0] = 0x03;
	want_avail[8] = 0x01;
	want_avail[16] = 0x03;
	want_avail[17] = 0x18;
	want_avail[18] = 0x82;
	want_avail[19] = 0xe0;
	dtv_wcl_available(avail, true, DTV_WCL_RADIO_POWERED_ON);
	CHECK(memcmp(avail, want_avail, sizeof(want_avail)) == 0);

	want_avail[8] = 0x00;
	want_avail[16] = 0xc2;
	want_avail[17] = 0x02;
	want_avail[18] = 0x00;
	want_avail[19] = 0xe0;
	dtv_wcl_available(avail, false, 0xe00002c2u);
	CHECK(memcmp(avail, want_avail, sizeof(want_avail)) == 0);
	dtv_wcl_available(NULL, true, 0u);
}

/* ---- Chanspecs, channel lists, flags, country, supported channels, channel_data ------------- */

static void test_chanspecs_and_channel_data(void)
{
	uint8_t chdata[DTV_WCL_CHANNEL_BYTES];

	printf("== chanspecs (20/40/80 MHz in 2.4 and 5 GHz) and channel data\n");
	/* 2.4 GHz 20 MHz */
	CHECK(dtv_wcl_primary_channel(0x1001u) == 1u);
	CHECK(dtv_wcl_primary_channel(0x1006u) == 6u);
	CHECK(dtv_wcl_primary_channel(0x100eu) == 14u);
	CHECK(dtv_wcl_primary_channel(0x1000u) == 0u);
	CHECK(dtv_wcl_primary_channel(0x100fu) == 0u);
	CHECK(dtv_wcl_primary_channel(0x1106u) == 0u); /* sideband >= 1 for 20 MHz */

	/* 2.4 GHz 40 MHz: center 4 -> lower 2, upper 6 */
	CHECK(dtv_wcl_primary_channel(0x1804u) == 2u);
	CHECK(dtv_wcl_primary_channel(0x1904u) == 6u);
	CHECK(dtv_wcl_primary_channel(0x1a04u) == 0u); /* sideband 2 invalid for 40 MHz */
	CHECK(dtv_wcl_primary_channel(0x1801u) == 0u); /* primary -1 */
	CHECK(dtv_wcl_primary_channel(0x190du) == 0u); /* primary 15 > 14 */
	/* 80 MHz rejected in 2.4 GHz */
	CHECK(dtv_wcl_primary_channel(0x2006u) == 0u);

	/* 5 GHz 20 MHz */
	CHECK(dtv_wcl_primary_channel(0xd024u) == 36u);
	CHECK(dtv_wcl_primary_channel(0xd095u) == 149u);
	CHECK(dtv_wcl_primary_channel(0xd0c4u) == 196u);
	CHECK(dtv_wcl_primary_channel(0xd00eu) == 0u); /* 14 not 5 GHz */
	CHECK(dtv_wcl_primary_channel(0xd0c5u) == 0u); /* 197 > 196 */

	/* 5 GHz 40 MHz: center 38 -> lower 36, upper 40 */
	CHECK(dtv_wcl_primary_channel(0xd826u) == 36u);
	CHECK(dtv_wcl_primary_channel(0xd926u) == 40u);

	/* 5 GHz 80 MHz: center 42 -> 36, 40, 44, 48 */
	CHECK(dtv_wcl_primary_channel(0xe02au) == 36u);
	CHECK(dtv_wcl_primary_channel(0xe12au) == 40u);
	CHECK(dtv_wcl_primary_channel(0xe22au) == 44u);
	CHECK(dtv_wcl_primary_channel(0xe32au) == 48u);
	CHECK(dtv_wcl_primary_channel(0xe42au) == 0u); /* sideband 4 invalid for 80 MHz */

	/* 5 GHz 160 MHz: center 50 -> sb 0 = 36, sb 7 = 64 */
	CHECK(dtv_wcl_primary_channel(0xe832u) == 36u);
	CHECK(dtv_wcl_primary_channel(0xef32u) == 64u);

	/* Invalid bands and widths */
	CHECK(dtv_wcl_primary_channel(0x4024u) == 0u);
	CHECK(dtv_wcl_primary_channel(0x8024u) == 0u);
	CHECK(dtv_wcl_primary_channel(0x0806u) == 0u); /* width 1 */
	CHECK(dtv_wcl_primary_channel(0xf024u) == 0u); /* width 6 */

	/* dtv_wcl_scan_chanspec */
	CHECK(dtv_wcl_scan_chanspec(1u, DTV_WCL_CH_2GHZ) == 0x1001u);
	CHECK(dtv_wcl_scan_chanspec(14u, DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ) == 0x100eu);
	CHECK(dtv_wcl_scan_chanspec(0u, DTV_WCL_CH_2GHZ) == 0u);
	CHECK(dtv_wcl_scan_chanspec(15u, DTV_WCL_CH_2GHZ) == 0u);
	CHECK(dtv_wcl_scan_chanspec(34u, DTV_WCL_CH_5GHZ) == 0xd022u);
	CHECK(dtv_wcl_scan_chanspec(196u, DTV_WCL_CH_5GHZ) == 0xd0c4u);
	CHECK(dtv_wcl_scan_chanspec(33u, DTV_WCL_CH_5GHZ) == 0u);
	CHECK(dtv_wcl_scan_chanspec(197u, DTV_WCL_CH_5GHZ) == 0u);
	CHECK(dtv_wcl_scan_chanspec(6u, 0u) == 0u);
	CHECK(dtv_wcl_scan_chanspec(6u, DTV_WCL_CH_2GHZ | DTV_WCL_CH_5GHZ) == 0u);

	/* dtv_wcl_channel_data golden bytes */
	{
		const uint8_t want_2g20[16] = {0x01, 0, 0, 0, 0x01, 0, 0, 0,
					       0x06, 0, 0, 0, 0x0a, 0, 0, 0};
		const uint8_t want_2g40[16] = {0x01, 0, 0, 0, 0x01, 0, 0, 0,
					       0x06, 0, 0, 0, 0x0c, 0, 0, 0};
		const uint8_t want_5g20[16] = {0x01, 0, 0, 0, 0x01, 0, 0, 0,
					       0x24, 0, 0, 0, 0x12, 0, 0, 0};
		const uint8_t want_5g40[16] = {0x01, 0, 0, 0, 0x01, 0, 0, 0,
					       0x24, 0, 0, 0, 0x14, 0, 0, 0};
		const uint8_t want_5g80[16] = {0x01, 0, 0, 0, 0x01, 0, 0, 0,
					       0x2c, 0, 0, 0, 0x10, 0x04, 0, 0};

		CHECK(dtv_wcl_channel_data(chdata, 0x1006u));
		CHECK(memcmp(chdata, want_2g20, 16) == 0);
		CHECK(dtv_wcl_channel_data(chdata, 0x1904u));
		CHECK(memcmp(chdata, want_2g40, 16) == 0);
		CHECK(dtv_wcl_channel_data(chdata, 0xd024u));
		CHECK(memcmp(chdata, want_5g20, 16) == 0);
		CHECK(dtv_wcl_channel_data(chdata, 0xd826u));
		CHECK(memcmp(chdata, want_5g40, 16) == 0);
		CHECK(dtv_wcl_channel_data(chdata, 0xe22au));
		CHECK(memcmp(chdata, want_5g80, 16) == 0);

		memset(chdata, 0x55, sizeof(chdata));
		CHECK(!dtv_wcl_channel_data(chdata, 0x0000u));
		CHECK(chdata[0] == 0x55u);
		CHECK(!dtv_wcl_channel_data(NULL, 0x1006u));
	}
}

static void test_channels_parse_flags_and_supported(void)
{
	uint8_t list[4 + 12 * 4];
	struct dtv_wcl_channels chs;
	uint8_t sup[DTV_WCL_SUPPORTED_BYTES];

	printf("== channel list parsing, per_chan_info flags, country, supported channels\n");
	memset(&chs, 0, sizeof(chs));

	/* Boundaries for dtv_wcl_channels_parse */
	CHECK(!dtv_wcl_channels_parse(NULL, 8u, &chs));
	CHECK(!dtv_wcl_channels_parse(list, 8u, NULL));
	CHECK(!dtv_wcl_channels_parse(list, 3u, &chs));
	put_le32(list, 0u);
	CHECK(!dtv_wcl_channels_parse(list, 4u, &chs));
	put_le32(list, 2u);
	CHECK(!dtv_wcl_channels_parse(list, 11u, &chs)); /* one byte short for 2 entries */
	put_le32(list, 0xffffffffu);
	CHECK(!dtv_wcl_channels_parse(list, 16u, &chs));

	/* List with duplicates, wide entries (40 below, 40 above, 80), high-bit garbage, orphan */
	put_le32(list + 0, 11u);
	put_le32(list + 4, 0x1001u);	  /* 2G ch 1 (20) */
	put_le32(list + 8, 0x1001u);	  /* duplicate 2G ch 1 */
	put_le32(list + 12, 0x1006u);	  /* 2G ch 6 (20) */
	put_le32(list + 16, 0x1803u);	  /* 2G 40MHz center 3 sb 0 -> primary 1 (ABOVE) */
	put_le32(list + 20, 0x1904u);	  /* 2G 40MHz center 4 sb 1 -> primary 6 (40MHZ below) */
	put_le32(list + 24, 0xd024u);	  /* 5G ch 36 (20) */
	put_le32(list + 28, 0xd826u);	  /* 5G 40MHz center 38 sb 0 -> primary 36 (ABOVE) */
	put_le32(list + 32, 0xe02au);	  /* 5G 80MHz center 42 sb 0 -> primary 36 (80MHZ) */
	put_le32(list + 36, 0xe12au);	  /* 5G 80MHz center 42 sb 1 -> primary 40 (orphan) */
	put_le32(list + 40, 0x0001100bu); /* upper 16 bits non-zero -> ignored */
	put_le32(list + 44, 0xd024u);	  /* duplicate 5G ch 36 */

	CHECK(dtv_wcl_channels_parse(list, 4u + 11u * 4u, &chs));
	CHECK(chs.count == 3u);
	CHECK(chs.entries[0].chanspec == 0x1001u);
	CHECK(chs.entries[0].flags == (DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ));
	CHECK(chs.entries[0].widths == DTV_WCL_CH_ABOVE);
	CHECK(chs.entries[1].chanspec == 0x1006u);
	CHECK(chs.entries[1].flags == (DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ));
	CHECK(chs.entries[1].widths == DTV_WCL_CH_40MHZ);
	CHECK(chs.entries[2].chanspec == 0xd024u);
	CHECK(chs.entries[2].flags == (DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ));
	CHECK(chs.entries[2].widths == (DTV_WCL_CH_ABOVE | DTV_WCL_CH_80MHZ));

	/* dtv_wcl_channel_flags */
	CHECK(dtv_wcl_channel_flags(DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ, 0x0u) == 0u);
	CHECK(dtv_wcl_channel_flags(DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ, 0x1u) == 0u);
	CHECK(dtv_wcl_channel_flags(DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ, 0x2u) == 0u);
	CHECK(dtv_wcl_channel_flags(DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ, 0x3u) ==
	      (DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ | DTV_WCL_CH_ACTIVE));
	/* Radar bit sets DFS and clears ACTIVE */
	CHECK(dtv_wcl_channel_flags(DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ, 0x3u | (1u << 3)) ==
	      (DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ | DTV_WCL_CH_DFS));
	/* Passive/restricted bit (1<<4) clears ACTIVE without DFS */
	CHECK(dtv_wcl_channel_flags(DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ, 0x3u | (1u << 4)) ==
	      (DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ));

	/* Apply flags before testing supported channels */
	chs.entries[0].flags = dtv_wcl_channel_flags(chs.entries[0].flags, 0x3u);
	chs.entries[1].flags = dtv_wcl_channel_flags(chs.entries[1].flags, 0x3u);
	chs.entries[2].flags = dtv_wcl_channel_flags(chs.entries[2].flags, 0x3u | (1u << 3));

	/* Country parsing (firmware answer) */
	{
		char cc[4];
		const uint8_t ok2[4] = {'F', 'R', 0, 0};
		const uint8_t ok3[8] = {'E', '0', '1', 0, 99, 0, 0, 0};
		const uint8_t bad_nul[4] = {'U', 'S', 0, 'X'};
		const uint8_t bad_low[4] = {'u', 's', 0, 0};
		const uint8_t bad_sym[4] = {'U', '-', 0, 0};

		CHECK(dtv_wcl_country_parse(ok2, 4u, cc));
		CHECK(cc[0] == 'F' && cc[1] == 'R' && cc[2] == '\0' && cc[3] == '\0');
		CHECK(dtv_wcl_country_parse(ok3, 8u, cc));
		CHECK(cc[0] == 'E' && cc[1] == '0' && cc[2] == '1' && cc[3] == '\0');
		CHECK(!dtv_wcl_country_parse(ok2, 3u, cc));
		CHECK(!dtv_wcl_country_parse(bad_nul, 4u, cc));
		CHECK(!dtv_wcl_country_parse(bad_low, 4u, cc));
		CHECK(!dtv_wcl_country_parse(bad_sym, 4u, cc));
		CHECK(!dtv_wcl_country_parse(NULL, 4u, cc));
		CHECK(!dtv_wcl_country_parse(ok2, 4u, NULL));
	}

	/* Country of IEs (element 7) */
	{
		char cc[3];
		const uint8_t ies_fr[] = {0x00, 0x04, 't', 'e', 's', 't', 0x07, 0x06, 'F', 'R',
					  ' ',  0x01, 0x0d, 0x14};
		const uint8_t ies_xk[] = {0x07, 0x03, 'X', 'K', ' '};
		const uint8_t ies_xz[] = {0x07, 0x03, 'X', 'Z', ' '};
		const uint8_t ies_short[] = {0x07, 0x02, 'U', 'S'};
		const uint8_t ies_trunc[] = {0x07, 0x05, 'U', 'S', ' '};
		const uint8_t ies_none[] = {0x00, 0x02, 'h', 'i'};

		CHECK(dtv_wcl_country_of_ies(ies_fr, (uint32_t)sizeof(ies_fr), cc));
		CHECK(cc[0] == 'F' && cc[1] == 'R' && cc[2] == '\0');
		CHECK(dtv_wcl_country_of_ies(ies_xk, (uint32_t)sizeof(ies_xk), cc));
		CHECK(cc[0] == 'X' && cc[1] == 'K' && cc[2] == '\0');
		CHECK(!dtv_wcl_country_of_ies(ies_xz, (uint32_t)sizeof(ies_xz), cc));
		CHECK(!dtv_wcl_country_of_ies(ies_short, (uint32_t)sizeof(ies_short), cc));
		CHECK(!dtv_wcl_country_of_ies(ies_trunc, (uint32_t)sizeof(ies_trunc), cc));
		CHECK(!dtv_wcl_country_of_ies(ies_none, (uint32_t)sizeof(ies_none), cc));
		CHECK(!dtv_wcl_country_of_ies(NULL, 5u, cc));
		CHECK(!dtv_wcl_country_of_ies(ies_fr, (uint32_t)sizeof(ies_fr), NULL));
	}

	/* Supported country matching */
	memset(sup, 0, sizeof(sup));
	chs.country[0] = '\0';
	CHECK(dtv_wcl_supported_country(&chs, sup)); /* not requested -> true */
	sup[0x12d1] = 1u;
	sup[0x12d2] = 'F';
	sup[0x12d3] = 'R';
	sup[0x12d4] = '\0';
	CHECK(!dtv_wcl_supported_country(&chs, sup)); /* requested, ours unknown */
	chs.country[0] = 'F';
	chs.country[1] = 'R';
	chs.country[2] = '\0';
	chs.country[3] = '\0';
	CHECK(dtv_wcl_supported_country(&chs, sup)); /* requested, matches */
	sup[0x12d2] = 'U';
	sup[0x12d3] = 'S';
	CHECK(!dtv_wcl_supported_country(&chs, sup)); /* requested, different */
	CHECK(!dtv_wcl_supported_country(NULL, sup));
	CHECK(!dtv_wcl_supported_country(&chs, NULL));

	/* Supported channels: default include=0, exclude=0 -> include becomes UINT32_MAX */
	memset(sup, 0, sizeof(sup));
	{
		uint32_t n = dtv_wcl_supported_channels(&chs, sup);

		/* ch1: 20 + 40above (2); ch6: 20 + 40below (2); ch36: 20 + 40above + 80 (3) => 7 */
		CHECK(n == 7u);
		CHECK(get_le32(sup + 0) == 1u);
		CHECK(get_le32(sup + 4) == 7u);
		CHECK(get_le32(sup + 0x12c8) == UINT32_MAX);
		/* Entry 0: ch 1, 2G|20|ACTIVE = 0x8a */
		CHECK(get_le32(sup + 8) == 1u && get_le32(sup + 12) == 1u &&
		      get_le32(sup + 16) == 0x8au);
		/* Entry 1: ch 1, 2G|40|ABOVE|ACTIVE = 0x28c */
		CHECK(get_le32(sup + 20) == 1u && get_le32(sup + 24) == 1u &&
		      get_le32(sup + 28) == 0x28cu);
		/* Entry 2: ch 6, 2G|20|ACTIVE = 0x8a */
		CHECK(get_le32(sup + 32) == 1u && get_le32(sup + 36) == 6u &&
		      get_le32(sup + 40) == 0x8au);
		/* Entry 3: ch 6, 2G|40|ACTIVE = 0x8c */
		CHECK(get_le32(sup + 44) == 1u && get_le32(sup + 48) == 6u &&
		      get_le32(sup + 52) == 0x8cu);
		/* Entry 4: ch 36, 5G|20|DFS = 0x112 */
		CHECK(get_le32(sup + 56) == 1u && get_le32(sup + 60) == 36u &&
		      get_le32(sup + 64) == 0x112u);
		/* Entry 5: ch 36, 5G|40|ABOVE|DFS = 0x314 */
		CHECK(get_le32(sup + 68) == 1u && get_le32(sup + 72) == 36u &&
		      get_le32(sup + 76) == 0x314u);
		/* Entry 6: ch 36, 5G|80|DFS = 0x510 */
		CHECK(get_le32(sup + 80) == 1u && get_le32(sup + 84) == 36u &&
		      get_le32(sup + 88) == 0x510u);
	}

	/* Include/exclude filter: 5 GHz only, exclude 80 MHz */
	memset(sup, 0, sizeof(sup));
	put_le32(sup + 0x12c8, DTV_WCL_CH_5GHZ);
	put_le32(sup + 0x12cc, DTV_WCL_CH_80MHZ);
	CHECK(dtv_wcl_supported_channels(&chs, sup) == 2u);
	CHECK(get_le32(sup + 4) == 2u);
	CHECK(get_le32(sup + 12) == 36u && get_le32(sup + 16) == 0x112u);
	CHECK(get_le32(sup + 24) == 36u && get_le32(sup + 28) == 0x314u);

	/* Exclude DFS only (include = 0, exclude != 0 -> include stays 0 -> 0 results) */
	memset(sup, 0, sizeof(sup));
	put_le32(sup + 0x12cc, DTV_WCL_CH_DFS);
	CHECK(dtv_wcl_supported_channels(&chs, sup) == 0u);
	CHECK(dtv_wcl_supported_channels(NULL, sup) == 0u);
	CHECK(dtv_wcl_supported_channels(&chs, NULL) == 0u);

	/* Cap at 400 entries (177 channels x 4 widths > 400) */
	{
		struct dtv_wcl_channels full;

		memset(&full, 0, sizeof(full));
		full.count = DTV_WCL_CHANNEL_MAX;
		for (uint32_t i = 0; i < DTV_WCL_CHANNEL_MAX; i++) {
			uint32_t num = i < 14u ? (i + 1u) : (34u + (i - 14u));
			uint16_t band = i < 14u ? DTV_WCL_CH_2GHZ : DTV_WCL_CH_5GHZ;

			full.entries[i].chanspec = dtv_wcl_scan_chanspec(num, band);
			full.entries[i].flags = (uint16_t)(band | DTV_WCL_CH_20MHZ);
			full.entries[i].widths =
				DTV_WCL_CH_40MHZ | DTV_WCL_CH_ABOVE | DTV_WCL_CH_80MHZ;
		}
		memset(sup, 0, sizeof(sup));
		CHECK(dtv_wcl_supported_channels(&full, sup) == 400u);
		CHECK(get_le32(sup + 4) == 400u);
	}
}

/* ---- Scan request, channel selection, matching, status, beacon and bss_info ----------------- */

static void test_scan_and_beacon(void)
{
	uint8_t wire[DTV_WCL_SCAN_BYTES];
	struct dtv_wcl_scan scan;
	struct dtv_wcl_channels chs;
	uint16_t picked[16];
	uint32_t num, flags, len;
	const uint8_t *ssid;

	printf("== scan request, channel selection, scan_wants, beacon_write, bss_info\n");
	memset(wire, 0, sizeof(wire));
	wire[4] = 1u; /* private_address */
	wire[0x14] = 0x02;
	wire[0x15] = 0x00;
	wire[0x16] = 0x00;
	wire[0x17] = 0x00;
	wire[0x18] = 0x00;
	wire[0x19] = 0x10;
	put_le32(wire + 0x40, 2u); /* passive */
	put_le32(wire + 0x54, 2u); /* 2 channels */
	/* Channel 0: ch 6, 2 GHz */
	put_le32(wire + 0x58 + 0, 1u);
	put_le32(wire + 0x58 + 4, 6u);
	put_le32(wire + 0x58 + 8, DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ);
	/* Channel 1: ch 36, 5 GHz */
	put_le32(wire + 0x58 + 12, 1u);
	put_le32(wire + 0x58 + 16, 36u);
	put_le32(wire + 0x58 + 20, DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ);
	/* SSID 0: "test-network" (12 bytes) */
	put_le32(wire + 0x1318, 1u);
	put_le32(wire + 0x131c + 4, 12u);
	memcpy(wire + 0x131c + 8, "test-network", 12u);

	/* Size off by one and NULL */
	CHECK(!dtv_wcl_scan_read(NULL, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, NULL));
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES - 1u, &scan));
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES + 1u, &scan));

	/* Valid read */
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(scan.private_address);
	CHECK(scan.type == 2u);
	CHECK(scan.bssid[0] == 0x02u && scan.bssid[5] == 0x10u);
	CHECK(scan.channel_count == 2u);
	CHECK(scan.ssid_count == 1u);
	CHECK(dtv_wcl_scan_channel(&scan, 0u, &num, &flags) && num == 6u &&
	      flags == (DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ));
	CHECK(dtv_wcl_scan_channel(&scan, 1u, &num, &flags) && num == 36u &&
	      flags == (DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ));
	CHECK(!dtv_wcl_scan_channel(&scan, 2u, &num, &flags));
	CHECK(!dtv_wcl_scan_channel(NULL, 0u, &num, &flags));
	CHECK(!dtv_wcl_scan_channel(&scan, 0u, NULL, &flags));
	CHECK(!dtv_wcl_scan_channel(&scan, 0u, &num, NULL));
	CHECK(dtv_wcl_scan_ssid(&scan, 0u, &ssid, &len) && len == 12u &&
	      memcmp(ssid, "test-network", 12u) == 0);
	CHECK(!dtv_wcl_scan_ssid(&scan, 1u, &ssid, &len));
	CHECK(!dtv_wcl_scan_ssid(NULL, 0u, &ssid, &len));
	CHECK(!dtv_wcl_scan_ssid(&scan, 0u, NULL, &len));
	CHECK(!dtv_wcl_scan_ssid(&scan, 0u, &ssid, NULL));

	/* Counts: 400 ok, 401 refused; 10 SSIDs ok, 11 refused; SSID len 32 ok, 33 refused */
	put_le32(wire + 0x54, 400u);
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	put_le32(wire + 0x54, 401u);
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	put_le32(wire + 0x54, 2u);

	put_le32(wire + 0x1318, 10u);
	put_le32(wire + 0x131c + 9u * 56u + 4u, 32u);
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	put_le32(wire + 0x131c + 9u * 56u + 4u, 33u);
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	put_le32(wire + 0x131c + 9u * 56u + 4u, 0u);
	put_le32(wire + 0x1318, 11u);
	CHECK(!dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	put_le32(wire + 0x1318, 1u);

	/* dtv_wcl_scan_chanspecs */
	memset(&chs, 0, sizeof(chs));
	chs.count = 3u;
	chs.entries[0].chanspec = 0x1001u;
	chs.entries[1].chanspec = 0x1006u;
	chs.entries[2].chanspec = 0xd024u;
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(dtv_wcl_scan_chanspecs(&scan, &chs, picked, 16u) == 2u);
	CHECK(picked[0] == 0x1006u && picked[1] == 0xd024u);
	CHECK(dtv_wcl_scan_chanspecs(&scan, &chs, picked, 1u) == 1u);
	CHECK(picked[0] == 0x1006u);
	/* No channel named -> all of ours */
	put_le32(wire + 0x54, 0u);
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(dtv_wcl_scan_chanspecs(&scan, &chs, picked, 16u) == 3u);
	CHECK(picked[0] == 0x1001u && picked[1] == 0x1006u && picked[2] == 0xd024u);
	/* Duplicate & reversed requested channels preserve our order without duplicates */
	put_le32(wire + 0x54, 4u);
	put_le32(wire + 0x58 + 0 * 12 + 4, 36u);
	put_le32(wire + 0x58 + 0 * 12 + 8, DTV_WCL_CH_5GHZ);
	put_le32(wire + 0x58 + 1 * 12 + 4, 36u);
	put_le32(wire + 0x58 + 1 * 12 + 8, DTV_WCL_CH_5GHZ);
	put_le32(wire + 0x58 + 2 * 12 + 4, 0u);
	put_le32(wire + 0x58 + 2 * 12 + 8, 0u);
	put_le32(wire + 0x58 + 3 * 12 + 4, 1u);
	put_le32(wire + 0x58 + 3 * 12 + 8, DTV_WCL_CH_2GHZ);
	CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
	CHECK(dtv_wcl_scan_chanspecs(&scan, &chs, picked, 16u) == 2u);
	CHECK(picked[0] == 0x1001u && picked[1] == 0xd024u);
	CHECK(dtv_wcl_scan_chanspecs(NULL, &chs, picked, 16u) == 0u);
	CHECK(dtv_wcl_scan_chanspecs(&scan, NULL, picked, 16u) == 0u);
	CHECK(dtv_wcl_scan_chanspecs(&scan, &chs, NULL, 16u) == 0u);
	CHECK(dtv_wcl_scan_chanspecs(&scan, &chs, picked, 0u) == 0u);

	/* dtv_wcl_scan_status */
	CHECK(dtv_wcl_scan_status(0u) == 0u);
	CHECK(dtv_wcl_scan_status(1u) == 0xe0820401u);
	CHECK(dtv_wcl_scan_status(255u) == 0xe08204ffu);
	CHECK(dtv_wcl_scan_status(256u) == 0xe3ff8100u);

	/* dtv_wcl_scan_wants */
	{
		struct dtv_wcl_bss bss;
		const uint16_t list20[2] = {0x1006u, 0xd024u};

		memset(&bss, 0, sizeof(bss));
		bss.bssid[0] = 0x02;
		bss.bssid[5] = 0x10;
		bss.chanspec = 0xe02au; /* 80 MHz, primary ch 36 -> 20 MHz 0xd024 */
		bss.ssid = (const uint8_t *)"test-network";
		bss.ssid_len = 12u;

		/* Exact BSSID + channel + SSID */
		CHECK(dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* Wrong BSSID */
		bss.bssid[5] = 0x11;
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* All-ff BSSID = any */
		memset(wire + 0x14, 0xff, 6u);
		CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
		CHECK(dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* All-zero BSSID = any */
		memset(wire + 0x14, 0x00, 6u);
		CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
		CHECK(dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* Multicast or zero network BSSID refused */
		bss.bssid[0] = 0x03;
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		memset(bss.bssid, 0, 6u);
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		bss.bssid[0] = 0x02;
		bss.bssid[5] = 0x11;
		/* Channel not in listened list */
		bss.chanspec = 0x1001u;
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		bss.chanspec = 0x1904u; /* 40 MHz primary 6 -> 0x1006 */
		CHECK(dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* Wrong SSID */
		bss.ssid = (const uint8_t *)"other";
		bss.ssid_len = 5u;
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* Hidden network (NULL ssid, len 0) rejected when non-empty SSID asked */
		bss.ssid = NULL;
		bss.ssid_len = 0u;
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* Empty asked SSID = wildcard (matches hidden network too) */
		put_le32(wire + 0x1318, 2u);
		put_le32(wire + 0x131c + 56u + 4u, 0u);
		CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
		CHECK(dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* No SSID asked = wildcard */
		put_le32(wire + 0x1318, 0u);
		CHECK(dtv_wcl_scan_read(wire, DTV_WCL_SCAN_BYTES, &scan));
		CHECK(dtv_wcl_scan_wants(&scan, list20, 2u, &bss));
		/* NULL / empty chanspecs */
		CHECK(!dtv_wcl_scan_wants(NULL, list20, 2u, &bss));
		CHECK(!dtv_wcl_scan_wants(&scan, NULL, 2u, &bss));
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 0u, &bss));
		CHECK(!dtv_wcl_scan_wants(&scan, list20, 2u, NULL));
	}

	/* dtv_wcl_beacon_write golden bytes and boundaries */
	{
		struct dtv_wcl_bss bss;
		const uint8_t ies[] = {0x00, 0x0c, 't', 'e', 's', 't', '-',
				       'n',  'e',  't', 'w', 'o', 'r', 'k'};
		uint8_t out[DTV_WCL_BEACON_MAX + 4u];
		uint8_t want[DTV_WCL_BEACON_HEADER + sizeof(ies)];
		uint8_t big_ies[DTV_WCL_IE_MAX + 1u];

		memset(&bss, 0, sizeof(bss));
		bss.bssid[0] = 0x02;
		bss.bssid[5] = 0x22;
		bss.chanspec = 0xe02au; /* primary 36 */
		bss.control_channel = 36u;
		bss.ssid = (const uint8_t *)"test-network";
		bss.ssid_len = 12u;
		bss.rssi = -55;
		bss.noise = -92;
		bss.snr = 37;
		bss.beacon_interval = 100u;
		bss.capability = 0x0431u;
		bss.firmware_flags = 0x04u;
		bss.ies = ies;
		bss.ies_len = (uint32_t)sizeof(ies);

		memset(want, 0, sizeof(want));
		want[0x00] = 0x0e; /* ies_len = 14 */
		want[0x04] = 0x2a;
		want[0x05] = 0xe0; /* chanspec */
		memcpy(want + 0x06, "test-network", 12u);
		want[0x26] = 12u; /* ssid_len */
		want[0x27] = 36u; /* primary channel */
		want[0x29] = 0x02;
		want[0x2e] = 0x22;
		want[0x30] = 0xc9;
		want[0x31] = 0xff;
		want[0x32] = 0xff;
		want[0x33] = 0xff; /* -55 */
		want[0x34] = 0xa4;
		want[0x35] = 0xff; /* -92 */
		want[0x36] = 0x25;
		want[0x37] = 0x00; /* 37 */
		want[0x38] = 0x64;
		want[0x39] = 0x00; /* 100 */
		want[0x3a] = 0x31;
		want[0x3b] = 0x04; /* 0x0431 */
		want[0x40] = 0x42;
		want[0x41] = 0x70; /* 0x3002 | (4<<4) | 0x4000 = 0x7042 */
		memcpy(want + 0x44, ies, sizeof(ies));

		memset(out, 0xaa, sizeof(out));
		CHECK(dtv_wcl_beacon_write(&bss, out, (uint32_t)sizeof(want)) == sizeof(want));
		CHECK(memcmp(out, want, sizeof(want)) == 0);

		/* firmware_flags 0x10 clears RSSI valid bit 0x4000 -> 0x3002; 0x14 -> 0x3042 */
		bss.firmware_flags = 0x10u;
		CHECK(dtv_wcl_beacon_write(&bss, out, (uint32_t)sizeof(want)) == sizeof(want));
		CHECK(get_le32(out + 0x40) == 0x3002u);
		bss.firmware_flags = 0x14u;
		CHECK(dtv_wcl_beacon_write(&bss, out, (uint32_t)sizeof(want)) == sizeof(want));
		CHECK(get_le32(out + 0x40) == 0x3042u);
		bss.firmware_flags = 0x00u;
		CHECK(dtv_wcl_beacon_write(&bss, out, (uint32_t)sizeof(want)) == sizeof(want));
		CHECK(get_le32(out + 0x40) == 0x7002u);

		/* Zero IEs (including NULL pointer) ok; NULL with len > 0 refused */
		bss.ies = NULL;
		bss.ies_len = 0u;
		CHECK(dtv_wcl_beacon_write(&bss, out, DTV_WCL_BEACON_HEADER) ==
		      DTV_WCL_BEACON_HEADER);
		bss.ies_len = 2u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		bss.ies = ies;
		bss.ies_len = (uint32_t)sizeof(ies);

		/* Multicast/zero BSSID and invalid chanspec refused */
		bss.bssid[0] = 0x03u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		memset(bss.bssid, 0, 6u);
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		bss.bssid[0] = 0x02u;
		bss.bssid[5] = 0x22u;
		bss.chanspec = 0x0000u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		bss.chanspec = 0xe02au;

		/* Capacity one short */
		CHECK(dtv_wcl_beacon_write(&bss, out, (uint32_t)sizeof(want) - 1u) == 0u);
		CHECK(dtv_wcl_beacon_write(&bss, out, DTV_WCL_BEACON_HEADER - 1u) == 0u);

		/* Control channel mismatch */
		bss.control_channel = 40u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		bss.control_channel = 0u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == sizeof(want));

		/* SSID 32 ok, 33 refused */
		{
			uint8_t s33[33];

			memset(s33, 'a', sizeof(s33));
			bss.ssid = s33;
			bss.ssid_len = 32u;
			CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == sizeof(want));
			bss.ssid_len = 33u;
			CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
			bss.ssid = NULL;
			bss.ssid_len = 1u;
			CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
			bss.ssid_len = 0u;
			CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == sizeof(want));
		}

		/* RSSI boundaries */
		bss.rssi = 0;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		bss.rssi = -128;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		bss.rssi = -127;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == sizeof(want));
		bss.rssi = -1;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == sizeof(want));

		/* IE list: 2048 valid bytes ok, 2049 refused, truncated IE refused */
		memset(big_ies, 0, sizeof(big_ies));
		for (uint32_t off = 0; off < DTV_WCL_IE_MAX; off += 2u) {
			big_ies[off] = 0xdd;
			big_ies[off + 1u] = 0u;
		}
		bss.ies = big_ies;
		bss.ies_len = DTV_WCL_IE_MAX;
		CHECK(dtv_wcl_beacon_write(&bss, out, DTV_WCL_BEACON_MAX) == DTV_WCL_BEACON_MAX);
		CHECK(dtv_wcl_beacon_write(&bss, out, DTV_WCL_BEACON_MAX - 1u) == 0u);
		bss.ies_len = DTV_WCL_IE_MAX + 1u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		big_ies[1] = 5u; /* truncated */
		bss.ies_len = 4u;
		CHECK(dtv_wcl_beacon_write(&bss, out, sizeof(out)) == 0u);
		CHECK(dtv_wcl_beacon_write(NULL, out, sizeof(out)) == 0u);
		CHECK(dtv_wcl_beacon_write(&bss, NULL, sizeof(out)) == 0u);

		/* dtv_wcl_bss_info */
		{
			uint8_t info[DTV_WCL_BEACON_MAX];

			memset(info, 0xee, sizeof(info));
			CHECK(dtv_wcl_bss_info(info, want, (uint32_t)sizeof(want), -60, -95));
			CHECK(get_le32(info + 0x30) == (uint32_t)(int32_t)-60);
			CHECK((int16_t)(info[0x34] | (info[0x35] << 8)) == -95);
			CHECK((uint16_t)(info[0x36] | (info[0x37] << 8)) == 35u);
			CHECK(all_zero(info + sizeof(want), DTV_WCL_BEACON_MAX - sizeof(want)));

			/* Keep existing when rssi/noise = 0 */
			CHECK(dtv_wcl_bss_info(info, want, (uint32_t)sizeof(want), 0, 0));
			CHECK(get_le32(info + 0x30) == (uint32_t)(int32_t)-55);
			CHECK((int16_t)(info[0x34] | (info[0x35] << 8)) == -92);
			CHECK((uint16_t)(info[0x36] | (info[0x37] << 8)) == 37u);

			/* rssi < noise clamps SNR to 0 */
			CHECK(dtv_wcl_bss_info(info, want, (uint32_t)sizeof(want), -98, -90));
			CHECK((uint16_t)(info[0x36] | (info[0x37] << 8)) == 0u);

			/* Boundaries */
			CHECK(!dtv_wcl_bss_info(info, want, DTV_WCL_BEACON_HEADER - 1u, 0, 0));
			CHECK(!dtv_wcl_bss_info(info, want, DTV_WCL_BEACON_MAX + 1u, 0, 0));
			CHECK(!dtv_wcl_bss_info(NULL, want, (uint32_t)sizeof(want), 0, 0));
			CHECK(!dtv_wcl_bss_info(info, NULL, (uint32_t)sizeof(want), 0, 0));
		}
	}
}

/* ---- Join request, candidates, and cipher keys ---------------------------------------------- */

/* An RSN element after a name: group CCMP, pairwise CCMP, `akms` types of 00-0F-AC, `caps`. */
static uint32_t put_network(uint8_t *out, const uint8_t *akms, uint32_t count, uint16_t caps,
			    bool pmf_group, bool extension)
{
	static const uint8_t name[] = {0u, 4u, 'h', 'o', 'm', 'e'};
	static const uint8_t ccmp[] = {0x00u, 0x0fu, 0xacu, 4u};
	uint32_t at = sizeof(name), rsn = at;

	memcpy(out, name, sizeof(name));
	out[at++] = 48u;
	at++;
	out[at++] = 1u;
	out[at++] = 0u;
	memcpy(out + at, ccmp, 4u);
	at += 4u;
	out[at++] = 1u;
	out[at++] = 0u;
	memcpy(out + at, ccmp, 4u);
	at += 4u;
	out[at++] = (uint8_t)count;
	out[at++] = 0u;
	for (uint32_t i = 0; i < count; i++) {
		memcpy(out + at, ccmp, 3u);
		out[at + 3u] = akms[i];
		at += 4u;
	}
	out[at++] = (uint8_t)caps;
	out[at++] = (uint8_t)(caps >> 8);
	if (pmf_group) { /* no PMKID, the group's management cipher */
		out[at++] = 0u;
		out[at++] = 0u;
		memcpy(out + at, ccmp, 3u);
		out[at + 3u] = 6u;
		at += 4u;
	}
	out[rsn + 1u] = (uint8_t)(at - rsn - 2u);
	if (extension) {
		static const uint8_t override[] = {221u, 5u, 0x50u, 0x6fu, 0x9au, 0x29u, 1u};
		out[at++] = 244u;
		out[at++] = 1u;
		out[at++] = 0x20u;
		memcpy(out + at, override, sizeof(override));
		at += sizeof(override);
	}
	{ /* another element of the Wi-Fi Alliance, which stays */
		static const uint8_t other[] = {221u, 5u, 0x50u, 0x6fu, 0x9au, 0x1cu, 1u};
		memcpy(out + at, other, sizeof(other));
		at += sizeof(other);
	}
	out[at++] = 7u; /* the country, after it */
	out[at++] = 3u;
	out[at++] = 'F';
	out[at++] = 'R';
	out[at++] = ' ';
	return at;
}

static void test_wpa3_and_wpa2(void)
{
	static const uint8_t mixed[] = {2u, 8u}, turned[] = {8u, 2u}, many[] = {8u, 24u, 6u, 2u, 9u, 25u};
	static const uint8_t two[] = {2u}, left[] = {6u, 2u}, alone[] = {8u}, sha256[] = {6u, 8u};
	static const uint8_t fast[] = {9u}, hashed[] = {24u};
	uint8_t got[256], want[256];
	uint32_t n, m;

	printf("== a network of WPA3 and WPA2, shown as one of WPA2\n");
	for (uint32_t k = 0; k < 8u; k++) {
		bool group = (k & 1u) != 0u, extension = (k & 2u) != 0u;
		uint16_t caps = (k & 4u) != 0u ? 0x0080u : 0u; /* protected frames, if one can */

		m = put_network(want, two, 1u, caps, group, false);
		n = put_network(got, mixed, 2u, caps, group, extension);
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == m && memcmp(got, want, m) == 0);
		CHECK(dtv_wcl_ies_as_wpa2(got, m) == m && memcmp(got, want, m) == 0); /* again */
		n = put_network(got, turned, 2u, caps, group, extension);
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == m && memcmp(got, want, m) == 0);
		m = put_network(want, left, 2u, caps, group, false);
		n = put_network(got, many, 6u, caps, group, extension);
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == m && memcmp(got, want, m) == 0);
		CHECK(!dtv_wcl_wpa3_alone(got, m, false) && !dtv_wcl_wpa3_alone(got, m, true));
		/* WPA2 to the old stations, and an element that says WPA3 to the others */
		m = put_network(want, two, 1u, caps, group, false);
		n = put_network(got, two, 1u, caps, group, extension);
		CHECK(!dtv_wcl_wpa3_alone(got, n, false));
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == m && memcmp(got, want, m) == 0);
		/* left as they are: WPA3 alone, no plain pre-shared key, frames required.  Each is one
		 * that a card with SAE joins, and another does not */
		n = put_network(got, alone, 1u, caps, group, extension);
		memcpy(want, got, n);
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == n && memcmp(got, want, n) == 0);
		CHECK(dtv_wcl_wpa3_alone(got, n, false) && !dtv_wcl_wpa3_alone(got, n, true));
		n = put_network(got, sha256, 2u, caps, group, extension);
		memcpy(want, got, n);
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == n && memcmp(got, want, n) == 0);
		CHECK(dtv_wcl_wpa3_alone(got, n, false) && !dtv_wcl_wpa3_alone(got, n, true));
		n = put_network(got, mixed, 2u, 0x00c0u, group, extension);
		memcpy(want, got, n);
		CHECK(dtv_wcl_ies_as_wpa2(got, n) == n && memcmp(got, want, n) == 0);
		CHECK(dtv_wcl_wpa3_alone(got, n, false) && !dtv_wcl_wpa3_alone(got, n, true));
		/* and those that it does not either: a pre-shared key alone that requires protected
		 * frames, SAE with fast transition alone, with a group's own hash */
		n = put_network(got, two, 1u, 0x00c0u, group, extension);
		CHECK(dtv_wcl_wpa3_alone(got, n, false) && dtv_wcl_wpa3_alone(got, n, true));
		n = put_network(got, fast, 1u, 0x00c0u, group, extension);
		CHECK(dtv_wcl_wpa3_alone(got, n, false) && dtv_wcl_wpa3_alone(got, n, true));
		n = put_network(got, hashed, 1u, 0x00c0u, group, extension);
		CHECK(dtv_wcl_wpa3_alone(got, n, false) && dtv_wcl_wpa3_alone(got, n, true));
	}
	/* cut anywhere, or with a count that lies: nothing is read or written past the end */
	for (uint32_t cut = 0; cut <= 40u; cut++) {
		for (uint32_t count = 0; count < 256u; count += 5u) {
			uint8_t *exact;

			n = put_network(got, mixed, 2u, 0u, true, true);
			got[6u + 2u + 2u + 4u + 2u + 4u] = (uint8_t)count;
			got[7] = (uint8_t)(cut < 2u ? 0u : cut - 2u);
			n = 6u + cut;
			exact = malloc(n);
			CHECK(exact != NULL);
			memcpy(exact, got, n);
			(void)dtv_wcl_wpa3_alone(exact, n, (count & 1u) != 0u);
			CHECK(dtv_wcl_ies_as_wpa2(exact, n) <= n);
			free(exact);
		}
	}
	CHECK(dtv_wcl_ies_as_wpa2(NULL, 7u) == 7u && !dtv_wcl_wpa3_alone(NULL, 7u, true));
	{ /* an open network, and one of a company (802.1X): neither is ours to keep back */
		static const uint8_t open_one[] = {0u, 1u, 'a'}, company[] = {1u};

		CHECK(!dtv_wcl_wpa3_alone(open_one, sizeof(open_one), true));
		n = put_network(got, company, 1u, 0x00c0u, false, false);
		CHECK(!dtv_wcl_wpa3_alone(got, n, false));
	}
}

/* A name that SAE failed with twice in a row is avoided until something else is joined by it. */
static void test_sae_tries(void)
{
	static const uint8_t home[] = {'h', 'o', 'm', 'e'}, homes[] = {'h', 'o', 'm', 'e', 's'};
	static const uint8_t two[] = {2u}, mixed[] = {2u, 8u}, alone[] = {8u}, company[] = {1u};
	struct dtv_wcl_sae_tries t;
	uint8_t ies[256], full[DTV_WCL_SSID_MAX + 1u];
	uint32_t n;

	printf("== WPA3 that does not work leaves WPA2 its place\n");
	memset(&t, 0, sizeof(t));
	CHECK(!dtv_wcl_sae_avoided(&t, home, 4u) && !dtv_wcl_sae_avoided(&t, home, 0u));
	dtv_wcl_sae_over(&t, false); /* a WPA2 join that ends: nothing of ours is under way */
	dtv_wcl_sae_over(&t, false);
	CHECK(t.failures == 0u);
	dtv_wcl_sae_asked(&t, home, 4u);
	dtv_wcl_sae_over(&t, false);
	dtv_wcl_sae_over(&t, false); /* one join ends once */
	CHECK(t.failures == 1u && !dtv_wcl_sae_avoided(&t, home, 4u));
	dtv_wcl_sae_asked(&t, home, 4u);
	CHECK(!dtv_wcl_sae_avoided(&t, home, 4u));
	dtv_wcl_sae_over(&t, true); /* it connects: the count begins again */
	dtv_wcl_sae_over(&t, false); /* and the link that is lost later is no failure of SAE */
	CHECK(t.failures == 0u);
	for (uint32_t i = 0; i < 600u; i++) {
		dtv_wcl_sae_asked(&t, home, 4u);
		dtv_wcl_sae_over(&t, false);
		CHECK(dtv_wcl_sae_avoided(&t, home, 4u) == (i >= 1u));
	}
	CHECK(!dtv_wcl_sae_avoided(&t, homes, 5u) && !dtv_wcl_sae_avoided(&t, home, 3u));
	CHECK(!dtv_wcl_sae_avoided(&t, homes + 1, 4u) && !dtv_wcl_sae_avoided(&t, home, 0u));
	dtv_wcl_sae_asked(&t, homes, 5u); /* another name: its own count */
	dtv_wcl_sae_over(&t, false);
	CHECK(!dtv_wcl_sae_avoided(&t, homes, 5u) && !dtv_wcl_sae_avoided(&t, home, 4u));
	memset(full, 'x', sizeof(full));
	for (uint32_t i = 0; i < 2u; i++) {
		dtv_wcl_sae_asked(&t, full, DTV_WCL_SSID_MAX);
		dtv_wcl_sae_asked(&t, full, DTV_WCL_SSID_MAX + 1u); /* too long: not looked at */
		dtv_wcl_sae_asked(&t, full, 0u);
		dtv_wcl_sae_over(&t, false);
	}
	CHECK(dtv_wcl_sae_avoided(&t, full, DTV_WCL_SSID_MAX));
	CHECK(!dtv_wcl_sae_avoided(&t, full, DTV_WCL_SSID_MAX + 1u));
	dtv_wcl_sae_asked(NULL, home, 4u);
	dtv_wcl_sae_over(NULL, true);
	CHECK(!dtv_wcl_sae_avoided(NULL, home, 4u));

	n = put_network(ies, two, 1u, 0x0080u, false, false);
	CHECK(dtv_wcl_takes_wpa2(ies, n) && !dtv_wcl_takes_wpa2(ies, n - 1u));
	n = put_network(ies, mixed, 2u, 0x0080u, true, true);
	CHECK(dtv_wcl_takes_wpa2(ies, n));
	n = put_network(ies, two, 1u, 0x00c0u, false, false);
	CHECK(!dtv_wcl_takes_wpa2(ies, n));
	n = put_network(ies, alone, 1u, 0x00c0u, false, false);
	CHECK(!dtv_wcl_takes_wpa2(ies, n));
	n = put_network(ies, company, 1u, 0u, false, false);
	CHECK(!dtv_wcl_takes_wpa2(ies, n) && !dtv_wcl_takes_wpa2(NULL, 7u));
}

/*
 * The secret of a join once the card says that it does WPA3: the cipher 10.  A WPA2 join has the
 * passphrase and, further on, its PMK, the only one of the two that is of use; one by SAE the password.
 */
static void test_join_by_password(void)
{
	static const uint32_t lengths[] = {0u, 1u, 7u, 8u, 9u, 62u, 63u, 64u, 65u, 264u, 0xffffffffu};
	uint8_t *wire = calloc(1, DTV_WCL_ASSOCIATE_BYTES); /* exact: nothing is read past its end */
	struct dtv_wcl_join join;

	printf("== the secret of a join, once the card does WPA3\n");
	CHECK(wire != NULL);
	put_le32(wire + 0x1c, 4u);
	memcpy(wire + 0x20, "home", 4u);
	put_le16(wire + 0xd4, 22u);
	wire[0xd6] = 48u;
	wire[0xd7] = 20u;
	put_le32(wire + 0x48, 10u);
	memset(wire + 0x50, 'p', 64u);
	memset(wire + 0x1f4, 0xa5, 32u);
	put_le32(wire + 0x1f0, 32u);

	for (uint32_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		bool good = lengths[i] >= 8u && lengths[i] <= 63u;

		put_le32(wire + 0x44, lengths[i]);
		/* WPA2: the PMK from its own place, and the passphrase left where it is */
		put_le32(wire + 0x14, 0x8u);
		CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
		CHECK(join.auth == DTV_WCL_AUTH_PSK && !join.sae && join.pmk == wire + 0x1f4u);
		CHECK(join.password == NULL && join.password_len == 0u);
		/* SAE: the password */
		put_le32(wire + 0x14, 0x1000u);
		CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
		CHECK(join.auth == DTV_WCL_AUTH_SAE && join.sae);
		CHECK(join.password == (good ? wire + 0x50u : NULL));
		CHECK(join.password_len == (good ? lengths[i] : 0u));
	}
	put_le32(wire + 0x44, 12u);
	/* either: both */
	put_le32(wire + 0x14, 0x1008u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	CHECK(join.pmk == wire + 0x1f4u && join.password == wire + 0x50u && join.password_len == 12u);
	/* no PMK there but one of 32 bytes; nor there with the cipher 6, whose place is the other */
	put_le32(wire + 0x14, 0x8u);
	for (uint32_t len = 0; len < 66u; len++) {
		put_le32(wire + 0x1f0, len);
		CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
		CHECK(join.pmk == (len == 32u ? wire + 0x1f4u : NULL));
	}
	put_le32(wire + 0x1f0, 32u);
	put_le32(wire + 0x48, 6u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) && join.pmk == NULL);
	put_le32(wire + 0x44, 32u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) && join.pmk == wire + 0x50u);
	/* neither with any other cipher: 9 is an MSK */
	for (uint32_t cipher = 0; cipher < 16u; cipher++) {
		put_le32(wire + 0x48, cipher);
		put_le32(wire + 0x14, 0x1008u);
		CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
		CHECK((join.pmk != NULL) == (cipher == 6u || cipher == 10u));
		CHECK((join.password != NULL) == (cipher == 10u));
	}
	put_le32(wire + 0x48, 10u);

	/* what the network takes: 0x0b is both, 0x0c WPA3 alone */
	for (uint32_t word = 0; word < 16u; word++) {
		put_le32(wire + 0x1e0, word);
		CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
		CHECK(join.mixed == ((word & 2u) != 0u));
	}
	CHECK(join.mixed);
	/* elements that run over those places: they are elements then, and no key */
	for (uint32_t len = 0x1e0u - 0xd6u - 2u; len <= 318u; len += 2u) {
		bool over = len > 0x1e0u - 0xd6u;

		memset(wire + 0xd6, 0, 0x214u - 0xd6u);
		put_le32(wire + 0x1f0, 32u);
		put_le32(wire + 0x1e0, 0x0bu);
		put_le16(wire + 0xd4, (uint16_t)len);
		if (over) {
			for (uint32_t off = 0; off < len; off += 2u) wire[0xd6u + off] = 0xddu;
			wire[0x1f0] = 32u; /* an element of the number 32 */
			wire[0x1f1] = wire[0x1f2] = wire[0x1f3] = 0u;
			wire[0x1e0] = 0x02u;
		}
		CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
		CHECK(join.mixed == !over && (join.pmk != NULL) == !over);
		CHECK(join.password == wire + 0x50u);
	}
	free(wire);
}

static void test_join_and_keys(void)
{
	uint8_t wire[DTV_WCL_ASSOCIATE_BYTES];
	struct dtv_wcl_join join;
	uint8_t bssid[6];
	uint16_t chanspec;

	printf("== join request, candidates, embedded PMK, setCIPHER_KEY\n");
	memset(wire, 0, sizeof(wire));
	put_le32(wire + 0x14, 0x8u); /* WPA2-PSK */
	put_le32(wire + 0x1c, 12u);
	memcpy(wire + 0x20, "test-network", 12u);
	/* Embedded PMK: cipher 6, length 32 */
	put_le32(wire + 0x44, 32u);
	put_le32(wire + 0x48, 6u);
	for (uint32_t i = 0; i < 32u; i++) {
		wire[0x50u + i] = (uint8_t)(0xa0u + i);
	}
	/* Association IE: one RSN-like TLV (4 bytes) */
	put_le16(wire + 0xd4, 4u);
	wire[0xd6] = 0x30u;
	wire[0xd7] = 0x02u;
	wire[0xd8] = 0x01u;
	wire[0xd9] = 0x00u;
	/* 1 candidate */
	put_le32(wire + 0x214, 1u);
	wire[0x218 + 4] = 0x02;
	wire[0x218 + 9] = 0x33;
	put_le16(wire + 0x218 + 16, 0xd024u);

	/* Size off by one and NULL */
	CHECK(!dtv_wcl_join_read(NULL, DTV_WCL_ASSOCIATE_BYTES, &join));
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, NULL));
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES - 1u, &join));
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES + 1u, &join));

	/* Valid join */
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	CHECK(join.auth == DTV_WCL_AUTH_PSK);
	CHECK(join.ssid_len == 12u && memcmp(join.ssid, "test-network", 12u) == 0);
	CHECK(join.candidate_count == 1u);
	CHECK(join.ies_len == 4u && join.ies == wire + 0xd6u);
	CHECK(join.pmk == wire + 0x50u);
	CHECK(dtv_wcl_join_candidate(&join, 0u, bssid, &chanspec));
	CHECK(bssid[0] == 0x02u && bssid[5] == 0x33u && chanspec == 0xd024u);
	CHECK(!dtv_wcl_join_candidate(&join, 1u, bssid, &chanspec));
	CHECK(!dtv_wcl_join_candidate(NULL, 0u, bssid, &chanspec));
	CHECK(!dtv_wcl_join_candidate(&join, 0u, NULL, &chanspec));
	CHECK(!dtv_wcl_join_candidate(&join, 0u, bssid, NULL));

	/* The authentications: open (0, 1); WPA, WPA2, with fast transition, with SHA-256; SAE.  802.1X
	 * with fast transition (0x80), WPS (0x100) and SAE with fast transition (0x2000) are others. */
	{
		static const struct {
			uint32_t word;
			enum dtv_wcl_auth want;
			bool sae;
		} t[] = {
			{0u, DTV_WCL_AUTH_OPEN, false},	    {1u, DTV_WCL_AUTH_OPEN, false},
			{2u, DTV_WCL_AUTH_PSK, false},	    {8u, DTV_WCL_AUTH_PSK, false},
			{0x10u, DTV_WCL_AUTH_PSK, false},   {0x400u, DTV_WCL_AUTH_PSK, false},
			{0x408u, DTV_WCL_AUTH_PSK, false},  {0x1000u, DTV_WCL_AUTH_SAE, true},
			{0x1008u, DTV_WCL_AUTH_PSK, true},  {0x2000u, DTV_WCL_AUTH_OTHER, false},
			{0x2008u, DTV_WCL_AUTH_PSK, false}, {0x3000u, DTV_WCL_AUTH_SAE, true},
			{0x80u, DTV_WCL_AUTH_OTHER, false}, {0x100u, DTV_WCL_AUTH_OTHER, false},
			{0x40u, DTV_WCL_AUTH_OTHER, false}, {4u, DTV_WCL_AUTH_OTHER, false},
		};

		for (uint32_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
			put_le32(wire + 0x14, t[i].word);
			CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) &&
			      join.auth == t[i].want && join.sae == t[i].sae);
			/* the cipher 6 is a PMK, whatever it is asked for */
			CHECK(join.pmk == wire + 0x50u && join.password == NULL);
		}
	}
	put_le32(wire + 0x14, 0x8u);

	/* Embedded PMK only for cipher 6 with len == 32 */
	put_le32(wire + 0x48, 9u); /* an MSK */
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) && join.pmk == NULL);
	put_le32(wire + 0x48, 6u);
	put_le32(wire + 0x44, 31u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) && join.pmk == NULL);
	put_le32(wire + 0x44, 33u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) && join.pmk == NULL);
	put_le32(wire + 0x44, 32u);

	/* SSID length boundaries: 0 refused, 32 ok, 33 refused */
	put_le32(wire + 0x1c, 0u);
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	put_le32(wire + 0x1c, 32u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	put_le32(wire + 0x1c, 33u);
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	put_le32(wire + 0x1c, 12u);

	/* Association IEs: max 318 ok, 319 refused, truncated TLV refused */
	memset(wire + 0xd6, 0, 318u);
	for (uint32_t off = 0; off < 318u; off += 2u) {
		wire[0xd6u + off] = 0xdd;
		wire[0xd6u + off + 1u] = 0u;
	}
	put_le16(wire + 0xd4, 318u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) && join.ies_len == 318u);
	put_le16(wire + 0xd4, 319u);
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	put_le16(wire + 0xd4, 4u);
	wire[0xd7] = 3u; /* needs 5 bytes, only 4 given */
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	put_le16(wire + 0xd4, 0u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));

	/* Candidate count 0 and 10 ok, 11 refused; non-unicast/zero candidate refused */
	put_le32(wire + 0x214, 0u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join) &&
	      join.candidate_count == 0u);
	for (uint32_t i = 0; i < 10u; i++) {
		uint8_t *c = wire + 0x218u + i * 18u;

		memset(c, 0, 18u);
		c[4] = 0x02u;
		c[9] = (uint8_t)(i + 1u);
		put_le16(c + 16u, (uint16_t)(0x1001u + i));
	}
	put_le32(wire + 0x214, 10u);
	CHECK(dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	CHECK(dtv_wcl_join_candidate(&join, 9u, bssid, &chanspec) && bssid[5] == 10u &&
	      chanspec == 0x100au);
	put_le32(wire + 0x214, 11u);
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	put_le32(wire + 0x214, 10u);
	wire[0x218u + 9u * 18u + 4u] = 0x01u; /* multicast */
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	memset(wire + 0x218u + 9u * 18u + 4u, 0, 6u); /* all-zero BSSID */
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));
	/* Malformed candidate still rejected even when auth is OTHER */
	put_le32(wire + 0x14, 0x40u);
	CHECK(!dtv_wcl_join_read(wire, DTV_WCL_ASSOCIATE_BYTES, &join));

	/* dtv_wcl_key_read */
	{
		uint8_t kbuf[DTV_WCL_KEY_BYTES];
		struct dtv_wcl_key key;

		memset(kbuf, 0, sizeof(kbuf));
		put_le32(kbuf + 4, 32u);
		put_le32(kbuf + 8, 6u);
		put_le16(kbuf + 12, 0x0002u);
		put_le16(kbuf + 14, 1u);
		for (uint32_t i = 0; i < 64u; i++) {
			kbuf[16u + i] = (uint8_t)(i + 1u);
		}
		kbuf[92] = 0x02;
		kbuf[97] = 0x44;

		CHECK(dtv_wcl_key_read(kbuf, DTV_WCL_KEY_BYTES, &key));
		CHECK(key.length == 32u && key.cipher == 6u && key.flags == 0x0002u &&
		      key.index == 1u);
		CHECK(key.key == kbuf + 16u && key.peer[0] == 0x02u && key.peer[5] == 0x44u);

		/* Length 64 ok, 65 refused */
		put_le32(kbuf + 4, 64u);
		CHECK(dtv_wcl_key_read(kbuf, DTV_WCL_KEY_BYTES, &key) && key.length == 64u);
		put_le32(kbuf + 4, 65u);
		CHECK(!dtv_wcl_key_read(kbuf, DTV_WCL_KEY_BYTES, &key));
		put_le32(kbuf + 4, 32u);

		/* Size off by one and NULL */
		CHECK(!dtv_wcl_key_read(kbuf, DTV_WCL_KEY_BYTES - 1u, &key));
		CHECK(!dtv_wcl_key_read(kbuf, DTV_WCL_KEY_BYTES + 1u, &key));
		CHECK(!dtv_wcl_key_read(NULL, DTV_WCL_KEY_BYTES, &key));
		CHECK(!dtv_wcl_key_read(kbuf, DTV_WCL_KEY_BYTES, NULL));
	}
}

/* ---- Events (assoc, set_ssid, connect, link_status, deauth) --------------------------------- */

static void test_events(void)
{
	const uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x55};

	printf("== association, set_ssid, connect, link_status and deauth events\n");
	/* assoc_event */
	{
		uint8_t out[DTV_WCL_ASSOC_BYTES];
		const uint8_t want_ok[DTV_WCL_ASSOC_BYTES] = {
			0, 0, 0, 0, 1, 0x02, 0, 0, 0, 0, 0x55, 0, 0, 0,
			0, 0, 0, 0, 0, 0,    0, 0, 0, 0, 0,    0, 0, 0,
		};
		const uint8_t want_err[DTV_WCL_ASSOC_BYTES] = {
			0x12, 0x01, 0x07, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
			0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x12, 0x04, 0x82, 0xe0, 0x07, 0x10, 0x82, 0xe0,
		};

		const uint8_t want_password[DTV_WCL_ASSOC_BYTES] = {
			0x01, 0x00, 0x01, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00,
			0x55, 0x00, 0x0f, 0x04, 0x82, 0xe0, 0x00, 0x00, 0x00, 0x00,
			0x01, 0x04, 0x82, 0xe0, 0x01, 0x10, 0x82, 0xe0,
		};

		dtv_wcl_assoc_event(out, 0u, 0u, 0u, true, mac);
		CHECK(memcmp(out, want_ok, sizeof(want_ok)) == 0);
		dtv_wcl_assoc_event(out, 0u, 0u, 15u, true, mac); /* made: no status is told */
		CHECK(memcmp(out, want_ok, sizeof(want_ok)) == 0);
		dtv_wcl_assoc_event(out, 0x0112u, 7u, 0u, false, mac);
		CHECK(memcmp(out, want_err, sizeof(want_err)) == 0);
		dtv_wcl_assoc_event(out, 1u, 1u, DTV_WCL_STATUS_CHALLENGE, true, mac);
		CHECK(memcmp(out, want_password, sizeof(want_password)) == 0);
		dtv_wcl_assoc_event(out, 0u, 0u, 0u, false, NULL);
		CHECK(all_zero(out, sizeof(out)));
		dtv_wcl_assoc_event(NULL, 0u, 0u, 0u, true, mac);
	}

	/* set_ssid_event */
	{
		uint8_t out[DTV_WCL_SET_SSID_BYTES];
		const uint8_t want[DTV_WCL_SET_SSID_BYTES] = {
			0x03, 0x00, 0x0f, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x55,
			0x00, 0x00, 0x03, 0x04, 0x82, 0xe0, 0x0f, 0x10, 0x82, 0xe0,
		};

		dtv_wcl_set_ssid_event(out, 3u, 15u, mac);
		CHECK(memcmp(out, want, sizeof(want)) == 0);
		dtv_wcl_set_ssid_event(out, 0u, 0u, NULL);
		CHECK(all_zero(out, sizeof(out)));
		dtv_wcl_set_ssid_event(NULL, 0u, 0u, mac);
	}

	/* connect_event */
	{
		uint8_t out[DTV_WCL_CONNECT_BYTES];
		uint8_t want[DTV_WCL_CONNECT_BYTES];

		memset(want, 0, sizeof(want));
		want[0] = 0x04;
		want[2] = 0x09;
		memcpy(want + 4, mac, 6u);
		memset(out, 0xaa, sizeof(out));
		dtv_wcl_connect_event(out, 4u, 9u, mac);
		CHECK(memcmp(out, want, sizeof(want)) == 0);
		dtv_wcl_connect_event(NULL, 0u, 0u, mac);
	}

	/* link_status */
	{
		uint8_t out[DTV_WCL_LINK_STATUS_BYTES];
		const uint8_t want_up[DTV_WCL_LINK_STATUS_BYTES] = {
			0x02, 0, 0, 0, 0, 0x55, 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0,
		};
		const uint8_t want_9[DTV_WCL_LINK_STATUS_BYTES] = {
			0x02, 0, 0, 0, 0, 0x55, 0x00, 0x00, 0x08, 0, 0, 0, 0, 0, 0, 0,
		};
		const uint8_t want_other[DTV_WCL_LINK_STATUS_BYTES] = {
			0x02, 0, 0, 0, 0, 0x55, 0x00, 0x00, 0xff, 0, 0, 0, 0, 0, 0, 0,
		};

		dtv_wcl_link_status(out, mac, true, 1u);
		CHECK(memcmp(out, want_up, sizeof(want_up)) == 0);
		dtv_wcl_link_status(out, mac, false, 9u);
		CHECK(memcmp(out, want_9, sizeof(want_9)) == 0);
		dtv_wcl_link_status(out, mac, false, 0u);
		CHECK(memcmp(out, want_other, sizeof(want_other)) == 0);
		dtv_wcl_link_status(out, mac, false, 10u);
		CHECK(memcmp(out, want_other, sizeof(want_other)) == 0);
		dtv_wcl_link_status(NULL, mac, true, 1u);
	}

	/* deauth_event */
	{
		uint8_t out[DTV_WCL_DEAUTH_BYTES];
		const uint8_t want[DTV_WCL_DEAUTH_BYTES] = {
			0,    0,    0, 0, 0, 0,    0, 0, 0x03, 0x00,
			0x02, 0x00, 0, 0, 0, 0x55, 1, 0, 0,    0,
		};

		dtv_wcl_deauth_event(out, 3u, mac, true);
		CHECK(memcmp(out, want, sizeof(want)) == 0);
		dtv_wcl_deauth_event(NULL, 3u, mac, false);
	}
}

/* ---- Rate, MCS, VHT MCS, RSSI, link quality, traffic, extended BSS -------------------------- */

static void test_link_telemetry(void)
{
	struct dtv_wcl_rate rate;

	printf("== rate decode, rate/mcs/vht/rssi/lqm/traffic/extended_bss\n");
	/* Legacy: SGI bit ignored, width decoded */
	dtv_wcl_rate_decode(0x0081006cu, &rate);
	CHECK(rate.kind == 0u && rate.mcs == 0u && rate.streams == 0u && rate.width_mhz == 20u &&
	      rate.guard_ns == 800u);
	/* HT: mcs 7, 40 MHz, SGI 400 ns */
	dtv_wcl_rate_decode(0x01820007u, &rate);
	CHECK(rate.kind == 1u && rate.mcs == 7u && rate.streams == 1u && rate.width_mhz == 40u &&
	      rate.guard_ns == 400u);
	/* HT: mcs 15 -> 2 streams, mcs 32 -> 0 streams */
	dtv_wcl_rate_decode(0x0101000fu, &rate);
	CHECK(rate.kind == 1u && rate.mcs == 15u && rate.streams == 2u && rate.guard_ns == 800u);
	dtv_wcl_rate_decode(0x01010020u, &rate);
	CHECK(rate.kind == 1u && rate.mcs == 32u && rate.streams == 0u);
	/* VHT: mcs 9, 1 stream, 80 MHz, SGI 400 ns */
	dtv_wcl_rate_decode(0x02830019u, &rate);
	CHECK(rate.kind == 2u && rate.mcs == 9u && rate.streams == 1u && rate.width_mhz == 80u &&
	      rate.guard_ns == 400u);
	dtv_wcl_rate_decode(0x02830019u, NULL);

	/* rate_data, mcs_data, vht_mcs_data */
	{
		uint8_t rd[DTV_WCL_RATE_BYTES];
		const uint8_t want_rd[DTV_WCL_RATE_BYTES] = {
			0x01, 0, 0, 0, 0x01, 0, 0, 0, 0xb1, 0x01, 0, 0,
			0,    0, 0, 0, 0,    0, 0, 0, 0,    0,    0, 0,
		};
		uint8_t mcs[DTV_WCL_MCS_BYTES];
		const uint8_t want_mcs[DTV_WCL_MCS_BYTES] = {0x01, 0, 0, 0, 0x09, 0, 0, 0};
		uint8_t vht[DTV_WCL_VHT_MCS_BYTES];
		const uint8_t want_vht[DTV_WCL_VHT_MCS_BYTES] = {
			0x01, 0, 0, 0, 0x09, 0, 0, 0, 0x01, 0,
			0,    0, 80, 0, 0,   0, 0x90, 0x01, 0, 0,
		};

		dtv_wcl_rate_data(rd, 433u);
		CHECK(memcmp(rd, want_rd, sizeof(want_rd)) == 0);
		dtv_wcl_rate_data(NULL, 433u);

		dtv_wcl_mcs_data(mcs, &rate);
		CHECK(memcmp(mcs, want_mcs, sizeof(want_mcs)) == 0);
		dtv_wcl_vht_mcs_data(vht, &rate);
		CHECK(memcmp(vht, want_vht, sizeof(want_vht)) == 0);

		/* HT -> valid MCS, zero VHT */
		dtv_wcl_rate_decode(0x01010007u, &rate);
		dtv_wcl_mcs_data(mcs, &rate);
		CHECK(get_le32(mcs) == 1u && get_le32(mcs + 4) == 7u);
		dtv_wcl_vht_mcs_data(vht, &rate);
		CHECK(all_zero(vht, sizeof(vht)));

		/* Legacy / NULL -> all zero */
		dtv_wcl_rate_decode(0x0001006cu, &rate);
		dtv_wcl_mcs_data(mcs, &rate);
		CHECK(all_zero(mcs, sizeof(mcs)));
		dtv_wcl_mcs_data(mcs, NULL);
		CHECK(all_zero(mcs, sizeof(mcs)));
		dtv_wcl_vht_mcs_data(vht, NULL);
		CHECK(all_zero(vht, sizeof(vht)));
	}

	/* rssi_data */
	{
		uint8_t out[DTV_WCL_RSSI_BYTES];
		uint8_t want[DTV_WCL_RSSI_BYTES];

		memset(want, 0, sizeof(want));
		want[0] = 1;
		want[4] = 1;
		want[0x0c] = 0xc9;
		want[0x0d] = 0xff;
		want[0x0e] = 0xff;
		want[0x0f] = 0xff;
		want[0x1c] = 0xc9;
		want[0x1d] = 0xff;
		want[0x1e] = 0xff;
		want[0x1f] = 0xff;
		CHECK(dtv_wcl_rssi_data(out, -55));
		CHECK(memcmp(out, want, sizeof(want)) == 0);
		CHECK(dtv_wcl_rssi_data(out, -1));
		CHECK(dtv_wcl_rssi_data(out, -127));

		memset(out, 0x77, sizeof(out));
		CHECK(!dtv_wcl_rssi_data(out, 0));
		CHECK(out[0] == 0x77u);
		CHECK(!dtv_wcl_rssi_data(out, -128));
		CHECK(out[0] == 0x77u);
		CHECK(!dtv_wcl_rssi_data(NULL, -55));
	}

	/* link_quality */
	{
		uint8_t out[DTV_WCL_LINK_QUALITY_BYTES];
		uint8_t want[DTV_WCL_LINK_QUALITY_BYTES];

		memset(want, 0, sizeof(want));
		want[0] = 1;
		want[4] = 0xc9;
		want[5] = 0xff;
		want[6] = 0xff;
		want[7] = 0xff;
		want[11] = 1;
		want[12] = 0x25; /* -55 - (-92) = 37 */
		want[14] = 1;
		want[16] = 0xa4;
		want[17] = 0xff; /* -92 */
		want[108] = 12;
		want[116] = 34;
		want[120] = 1;
		want[128] = 1;
		want[129] = 1;
		want[560] = 1;
		want[561] = 1;

		memset(out, 0xaa, sizeof(out));
		CHECK(dtv_wcl_link_quality(out, -55, -92, 12u, 34u));
		CHECK(memcmp(out, want, sizeof(want)) == 0);

		/* No noise */
		CHECK(dtv_wcl_link_quality(out, -55, 0, 1u, 2u));
		CHECK(out[11] == 0u && out[14] == 0u && out[12] == 0u && out[16] == 0u);

		/* Invalid RSSI zeroes buffer and returns false */
		memset(out, 0xaa, sizeof(out));
		CHECK(!dtv_wcl_link_quality(out, 0, -90, 1u, 2u));
		CHECK(all_zero(out, sizeof(out)));
		memset(out, 0xaa, sizeof(out));
		CHECK(!dtv_wcl_link_quality(out, -128, -90, 1u, 2u));
		CHECK(all_zero(out, sizeof(out)));
		CHECK(!dtv_wcl_link_quality(NULL, -55, -90, 1u, 2u));
	}

	/* traffic */
	{
		uint8_t out[DTV_WCL_TRAFFIC_BYTES];
		uint8_t want[DTV_WCL_TRAFFIC_BYTES];

		memset(want, 0, sizeof(want));
		want[16] = 0x08;
		want[17] = 0x07;
		want[18] = 0x06;
		want[19] = 0x05;
		want[20] = 0x04;
		want[21] = 0x03;
		want[22] = 0x02;
		want[23] = 0x01;
		want[24] = 0x18;
		want[25] = 0x17;
		want[26] = 0x16;
		want[27] = 0x15;
		want[28] = 0x14;
		want[29] = 0x13;
		want[30] = 0x12;
		want[31] = 0x11;
		want[48] = 0x28;
		want[49] = 0x27;
		want[50] = 0x26;
		want[51] = 0x25;
		want[52] = 0x24;
		want[53] = 0x23;
		want[54] = 0x22;
		want[55] = 0x21;

		dtv_wcl_traffic(out, 0x0102030405060708ULL, 0x1112131415161718ULL,
				0x2122232425262728ULL);
		CHECK(memcmp(out, want, sizeof(want)) == 0);
		dtv_wcl_traffic(NULL, 1u, 2u, 3u);
	}

	/* extended_bss */
	{
		uint8_t out[DTV_WCL_EXTENDED_BSS_BYTES];
		uint8_t rsn[258];
		const uint32_t ofdm[8] = {6u, 9u, 12u, 18u, 24u, 36u, 48u, 54u};

		for (uint32_t i = 0; i < sizeof(rsn); i++) {
			rsn[i] = (uint8_t)(i ^ 0x5au);
		}
		dtv_wcl_extended_bss(out, true, rsn, 257u);
		CHECK(get_le32(out + 0) == 1u);
		CHECK((uint16_t)(out[4] | (out[5] << 8)) == 8u);
		for (uint32_t i = 0; i < 8u; i++) {
			CHECK(get_le32(out + 8u + i * 12u) == 1u);
			CHECK(get_le32(out + 12u + i * 12u) == ofdm[i]);
		}
		CHECK(get_le32(out + 188) == 1u && out[192] == 0xffu);
		CHECK(get_le32(out + 204) == 1u && out[208] == 0x02u && out[209] == 0x00u);
		CHECK(memcmp(out + 288, rsn, 257u) == 0);
		CHECK(all_zero(out + 545, 3u));

		/* 2.4 GHz leaves VHT zeroed; rsn_len 258 ignored */
		dtv_wcl_extended_bss(out, false, rsn, 258u);
		CHECK(all_zero(out + 204, 8u));
		CHECK(all_zero(out + 288, 257u));
		dtv_wcl_extended_bss(NULL, true, rsn, 20u);
	}
}

/* ---- Fixed-seed xorshift fuzzing over every reader and accessor ----------------------------- */

static uint32_t rng_state = 0x6d2b79f5u;

static uint32_t xorshift32(void)
{
	uint32_t x = rng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

static void fill_random(uint8_t *buf, uint32_t len)
{
	uint32_t i = 0u;

	while (i + 4u <= len) {
		uint32_t r = xorshift32();

		buf[i + 0u] = (uint8_t)(r & 0xffu);
		buf[i + 1u] = (uint8_t)((r >> 8) & 0xffu);
		buf[i + 2u] = (uint8_t)((r >> 16) & 0xffu);
		buf[i + 3u] = (uint8_t)((r >> 24) & 0xffu);
		i += 4u;
	}
	while (i < len) {
		buf[i++] = (uint8_t)(xorshift32() & 0xffu);
	}
}

static void test_fuzz_readers(void)
{
	const uint32_t total = 200000u;
	uint32_t accepted_scan = 0u, accepted_join = 0u, accepted_key = 0u;
	uint32_t accepted_ch = 0u, accepted_cc = 0u;
	struct dtv_wcl_channels sample_chs;
	uint8_t sup_buf[DTV_WCL_SUPPORTED_BYTES];

	printf("== fuzz: 200000 buffers over every reader and accessor\n");
	memset(&sample_chs, 0, sizeof(sample_chs));
	sample_chs.count = 2u;
	sample_chs.entries[0].chanspec = 0x1006u;
	sample_chs.entries[0].flags = DTV_WCL_CH_2GHZ | DTV_WCL_CH_20MHZ | DTV_WCL_CH_ACTIVE;
	sample_chs.entries[1].chanspec = 0xd024u;
	sample_chs.entries[1].flags = DTV_WCL_CH_5GHZ | DTV_WCL_CH_20MHZ | DTV_WCL_CH_ACTIVE;

	for (uint32_t iter = 0; iter < total; iter++) {
		uint32_t kind = iter % 5u;
		uint32_t r = xorshift32();
		uint32_t size;
		uint8_t *buf;

		if (kind == 0u) {
			size = (r & 3u) != 0u ? DTV_WCL_SCAN_BYTES
					      : ((r >> 2) % (DTV_WCL_SCAN_BYTES + 16u));
		} else if (kind == 1u) {
			size = (r & 3u) != 0u ? DTV_WCL_ASSOCIATE_BYTES
					      : ((r >> 2) % (DTV_WCL_ASSOCIATE_BYTES + 16u));
		} else if (kind == 2u) {
			size = (r & 3u) != 0u ? DTV_WCL_KEY_BYTES
					      : ((r >> 2) % (DTV_WCL_KEY_BYTES + 16u));
		} else if (kind == 3u) {
			size = r % 256u;
		} else {
			size = r % 128u;
		}
		buf = (uint8_t *)malloc(size ? size : 1u);
		if (!buf) {
			CHECK(false);
			break;
		}
		fill_random(buf, size);

		/* Frequently steer headers into valid ranges to exercise deep accessors. */
		if (kind == 0u && size == DTV_WCL_SCAN_BYTES && (r & 1u) != 0u) {
			uint32_t nc = (r >> 8) % 8u;
			uint32_t ns = (r >> 12) % 4u;

			put_le32(buf + 0x1cu, xorshift32() % 34u);
			put_le32(buf + 0x40u, 1u + xorshift32() % 2u);
			put_le32(buf + 0x54u, nc);
			put_le32(buf + 0x1318u, ns);
			for (uint32_t s = 0; s < ns; s++) {
				put_le32(buf + 0x131cu + s * 56u + 4u, xorshift32() % 34u);
			}
		} else if (kind == 1u && size == DTV_WCL_ASSOCIATE_BYTES && (r & 1u) != 0u) {
			uint32_t nc = (r >> 8) % 5u;

			put_le32(buf + 0x1cu, 1u + ((r >> 12) % 33u));
			put_le16(buf + 0xd4u, 0u);
			put_le32(buf + 0x214u, nc);
			for (uint32_t c = 0; c < nc; c++) {
				buf[0x218u + c * 18u + 4u] &= (uint8_t)~1u;
				buf[0x218u + c * 18u + 4u] |= 0x02u;
			}
		} else if (kind == 2u && size == DTV_WCL_KEY_BYTES && (r & 1u) != 0u) {
			put_le32(buf + 4u, (r >> 8) % 70u);
		} else if (kind == 3u && size >= 8u && (r & 1u) != 0u) {
			uint32_t max_w = (size - 4u) / 4u;
			uint32_t n = max_w ? (1u + ((r >> 8) % max_w)) : 0u;

			put_le32(buf, n);
			if (n > 0u) {
				put_le32(buf + 4u, 0x1001u + ((r >> 16) % 14u));
			}
		} else if (kind == 4u && size >= 5u && (r & 3u) == 0u) {
			buf[0] = 7u;
			buf[1] = 3u;
			buf[2] = (uint8_t)('A' + ((r >> 8) % 26u));
			buf[3] = (uint8_t)('A' + ((r >> 16) % 26u));
			buf[4] = ' ';
		}

		/* Feed every buffer through every reader and, when accepted, its accessors. */
		{
			struct dtv_wcl_scan scan;

			if (dtv_wcl_scan_read(buf, size, &scan)) {
				uint16_t specs[8];
				uint32_t nspec;
				struct dtv_wcl_bss bss;

				accepted_scan++;
				for (uint32_t i = 0; i <= scan.channel_count; i++) {
					uint32_t n = 0, f = 0;

					(void)dtv_wcl_scan_channel(&scan, i, &n, &f);
				}
				for (uint32_t i = 0; i <= scan.ssid_count; i++) {
					const uint8_t *sp = NULL;
					uint32_t sl = 0;

					(void)dtv_wcl_scan_ssid(&scan, i, &sp, &sl);
					if (dtv_wcl_scan_ask(&scan, i, &sp, &sl)) {
						CHECK(sl <= 32u && sp >= buf && sp + sl <= buf + size);
					}
				}
				nspec = dtv_wcl_scan_chanspecs(&scan, &sample_chs, specs, 8u);
				memset(&bss, 0, sizeof(bss));
				bss.bssid[0] = 0x02u;
				bss.bssid[5] = 0x01u;
				bss.chanspec = 0x1006u;
				bss.ssid = (const uint8_t *)"test-network";
				bss.ssid_len = 12u;
				(void)dtv_wcl_scan_wants(&scan, specs, nspec, &bss);
			}
		}
		{
			struct dtv_wcl_join join;

			if (dtv_wcl_join_read(buf, size, &join)) {
				accepted_join++;
				CHECK(join.pmk == NULL || join.pmk + 32u <= buf + size);
				CHECK(join.password == NULL ||
				      (join.sae && join.password_len >= 8u && join.password_len <= 63u &&
				       join.password + join.password_len <= buf + size));
				for (uint32_t i = 0; i <= join.candidate_count; i++) {
					uint8_t b[6];
					uint16_t cs = 0;

					(void)dtv_wcl_join_candidate(&join, i, b, &cs);
				}
			}
		}
		{
			struct dtv_wcl_key key;

			if (dtv_wcl_key_read(buf, size, &key)) {
				accepted_key++;
				CHECK(key.length <= 64u);
			}
		}
		{
			struct dtv_wcl_channels chs;

			memset(&chs, 0, sizeof(chs));
			if (dtv_wcl_channels_parse(buf, size, &chs)) {
				accepted_ch++;
				memset(sup_buf, 0, sizeof(sup_buf));
				(void)dtv_wcl_supported_country(&chs, sup_buf);
				(void)dtv_wcl_supported_channels(&chs, sup_buf);
			}
		}
		{
			char cc3[3];
			char cc4[4];

			if (dtv_wcl_country_of_ies(buf, size, cc3)) {
				accepted_cc++;
			}
			(void)dtv_wcl_country_parse(buf, size, cc4);
		}
		free(buf);
	}

	/* Ensure the fuzzer reached deep valid paths across all five readers. */
	CHECK(accepted_scan > 0u);
	CHECK(accepted_join > 0u);
	CHECK(accepted_key > 0u);
	CHECK(accepted_ch > 0u);
	CHECK(accepted_cc > 0u);
}

int main(void)
{
	test_capabilities_and_availability();
	test_chanspecs_and_channel_data();
	test_channels_parse_flags_and_supported();
	test_scan_and_beacon();
	test_names();
	test_wpa3_and_wpa2();
	test_sae_tries();
	test_join_and_keys();
	test_join_by_password();
	test_events();
	test_link_telemetry();
	test_fuzz_readers();
	printf("%u checks, %u failed\n", checks, failures);
	return failures == 0u ? 0 : 1;
}
