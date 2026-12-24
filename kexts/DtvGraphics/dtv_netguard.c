/*
 * The network guard of darwin-pi5: the core (see dtv_netguard.h for the contract, the
 * rules and what the guard cannot see).
 *
 * A pure function of a frame: no state, no allocation, no kernel header, no ops.  No
 * code is taken from Project Malum (the guard judges addresses and headers, not a
 * device) and none from Linux (GPL-2.0, read only): every rule is the brief's, and
 * every prefix carries its RFC or RDAP registry source here and in dtv_netguard.h.
 *
 * Every read is bounded twice, by the frame's `len` and by the packet's own length
 * (the IPv4 total length, the IPv6 payload length, ARP's size, EAPOL's header, and in
 * web mode the UDP length and DNS wire lengths), so a frame cut anywhere is refused
 * and never read past.
 */

#include "dtv_netguard.h"

/* ---- Big-endian readers: the wire is big-endian, the host is not ---------------------- */

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

/* ---- Apple's domains and TLDs (for outgoing UDP/53 DNS in web mode) -------------------
 * Kept identical to APPLE_NAMES and APPLE_TLDS in hil_tools/relay/webrelay.py
 * (enforced by tests/test_netguard.py).
 */
static const char *const kAppleNames[] = {
    "apple.com",    "icloud.com",    "icloud-content.com", "me.com",	    "mac.com",
    "mzstatic.com", "cdn-apple.com", "apple-cloudkit.com", "apple-dns.net", "apple-dns.cn",
    "aaplimg.com",  "applimg.com",   "apple-mapkit.com",   "itunes.com",    "apple.news",
    "apple.co",	    "appattest.com",
};

static const char *const kAppleTlds[] = {
    "apple",
    "beats",
};

static uint8_t ascii_lower(uint8_t c)
{
	if (c >= 'A' && c <= 'Z')
		return (uint8_t)(c + ('a' - 'A'));
	return c;
}

struct dtv_dns_label {
	uint16_t off; /* offset into dns[]; UDP length <= 65535 so off <= 65527 */
	uint8_t len;  /* 1..63 */
};

/*
 * True when `labels[0..nlabels-1]` ends with the dot-separated lowercase `domain`
 * (e.g. "apple.com" or "beats") on an exact label boundary, case-insensitively.
 */
static int dns_labels_match_suffix(const uint8_t *dns, const struct dtv_dns_label *labels,
				   uint32_t nlabels, const char *domain)
{
	uint32_t dlen = 0u;
	uint32_t end;
	uint32_t li = nlabels;

	while (domain[dlen] != '\0')
		dlen++;
	if (dlen == 0u)
		return 0;
	end = dlen;

	while (end > 0u) {
		uint32_t start = end;
		uint32_t seg_len;
		uint32_t i;

		while (start > 0u && domain[start - 1u] != '.')
			start--;
		seg_len = end - start;
		if (li == 0u)
			return 0;
		li--;
		if ((uint32_t)labels[li].len != seg_len)
			return 0;
		for (i = 0u; i < seg_len; i++) {
			if (ascii_lower(dns[labels[li].off + i]) != (uint8_t)domain[start + i])
				return 0;
		}
		if (start == 0u)
			return 1;
		end = start - 1u; /* step over '.' */
	}
	return 0;
}

static int dns_is_apple(const uint8_t *dns, const struct dtv_dns_label *labels, uint32_t nlabels)
{
	uint32_t i;

	if (nlabels == 0u)
		return 0;
	for (i = 0u; i < sizeof(kAppleNames) / sizeof(kAppleNames[0]); i++) {
		if (dns_labels_match_suffix(dns, labels, nlabels, kAppleNames[i]))
			return 1;
	}
	for (i = 0u; i < sizeof(kAppleTlds) / sizeof(kAppleTlds[0]); i++) {
		if (dns_labels_match_suffix(dns, labels, nlabels, kAppleTlds[i]))
			return 1;
	}
	return 0;
}

/*
 * Outgoing DNS query parser (RFC 1035 section 4.1).  Bounded by `dns_len` and by the
 * 255-octet wire limit per QNAME.  Every question (QDCOUNT >= 1) is parsed; compressed
 * pointers, extended label types (top two bits nonzero), truncated names, names over
 * 255 wire octets, or missing QTYPE/QCLASS are refused with DTV_NETGUARD_DNS_BAD.
 * Additional sections (e.g. EDNS0 OPT) after the questions are left untouched.
 */
static int verdict_dns_query(const uint8_t *dns, uint32_t dns_len)
{
	uint32_t qdcount, q, pos;

	if (dns_len < 12u)
		return DTV_NETGUARD_DNS_BAD;
	qdcount = rd16(dns + 4u);
	if (qdcount == 0u)
		return DTV_NETGUARD_DNS_BAD;
	pos = 12u;

	for (q = 0u; q < qdcount; q++) {
		struct dtv_dns_label labels[128];
		uint32_t nlabels = 0u;
		uint32_t wire_len = 0u;

		for (;;) {
			uint8_t lablen;

			if (pos >= dns_len)
				return DTV_NETGUARD_DNS_BAD;
			lablen = dns[pos++];
			wire_len++;
			if (wire_len > 255u)
				return DTV_NETGUARD_DNS_BAD;
			if (lablen == 0u)
				break;
			if ((lablen & 0xc0u) != 0u) /* compressed or extended label */
				return DTV_NETGUARD_DNS_BAD;
			if ((uint32_t)lablen > dns_len - pos)
				return DTV_NETGUARD_DNS_BAD;
			if (wire_len + (uint32_t)lablen > 255u)
				return DTV_NETGUARD_DNS_BAD;
			/* At most 127 non-empty labels fit in 255 wire octets (2 B each + root). */
			if (nlabels >= 127u)
				return DTV_NETGUARD_DNS_BAD;
			labels[nlabels].off = (uint16_t)pos;
			labels[nlabels].len = lablen;
			nlabels++;
			pos += lablen;
			wire_len += lablen;
		}
		if (dns_len - pos < 4u) /* QTYPE (2) and QCLASS (2) */
			return DTV_NETGUARD_DNS_BAD;
		pos += 4u;
		if (dns_is_apple(dns, labels, nlabels))
			return DTV_NETGUARD_APPLE_DNS;
	}
	return DTV_NETGUARD_PASS;
}

/*
 * Transport checks in web mode (DTV_NETGUARD_MODE_WEB), for a first/unfragmented
 * packet whose L4 header starts at `l4_off` inside the `pkt`-byte IP packet:
 * - TCP port 53 and port 853 (DoT) are refused;
 * - UDP port 853 (DoQ / DoDTLS) is refused;
 * - outgoing UDP port 53 is parsed as a DNS query (refuses Apple domains, compressed,
 *   fragmented or malformed queries);
 * - UDP port 443 (QUIC) and UDP port 5353 (mDNS) pass.
 */
static int verdict_l4_web(const uint8_t *ip, uint32_t pkt, uint32_t l4_off, uint8_t proto, int out,
			  int fragmented)
{
	if (proto == 6u) { /* TCP */
		uint16_t sport, dport, rport;

		if (pkt < l4_off + 4u)
			return DTV_NETGUARD_PASS;
		sport = rd16(ip + l4_off);
		dport = rd16(ip + l4_off + 2u);
		rport = out ? dport : sport;
		if (rport == 53u || rport == 853u)
			return DTV_NETGUARD_DNS_PROTO;
		return DTV_NETGUARD_PASS;
	}
	if (proto == 17u) { /* UDP */
		uint16_t sport, dport, rport;

		if (pkt < l4_off + 4u)
			return DTV_NETGUARD_PASS;
		sport = rd16(ip + l4_off);
		dport = rd16(ip + l4_off + 2u);
		rport = out ? dport : sport;
		if (rport == 853u)
			return DTV_NETGUARD_DNS_PROTO;
		if (out && dport == 53u) {
			uint32_t udp_len;

			if (fragmented || pkt < l4_off + 8u)
				return DTV_NETGUARD_DNS_BAD;
			udp_len = rd16(ip + l4_off + 4u);
			if (udp_len < 8u || udp_len > pkt - l4_off)
				return DTV_NETGUARD_DNS_BAD;
			return verdict_dns_query(ip + l4_off + 8u, udp_len - 8u);
		}
		return DTV_NETGUARD_PASS;
	}
	return DTV_NETGUARD_PASS;
}

/* ---- IPv4: the remote addresses that may pass -----------------------------------------
 * (addr & mask) == base, addresses in network order.  Not in kLocal4, and refused in
 * mode 0: 127/8 (loopback, RFC 1122: no place on a wire), 224.0.1/24 (internetwork
 * control, RFC 5735), 100.64/10 (shared address space, RFC 6598), 0/8 but for 0.0.0.0's
 * DHCP exception below, and every global unicast address.
 */
struct dtv_netguard_prefix4 {
	uint32_t base;
	uint32_t mask;
};

static const struct dtv_netguard_prefix4 kLocal4[] = {
    {0x0a000000u, 0xff000000u}, /* 10.0.0.0/8, private: RFC 1918 */
    {0xac100000u, 0xfff00000u}, /* 172.16.0.0/12, private: RFC 1918 */
    {0xc0a80000u, 0xffff0000u}, /* 192.168.0.0/16, private: RFC 1918 */
    {0xa9fe0000u, 0xffff0000u}, /* 169.254.0.0/16, link-local: RFC 3927 */
    {0xe0000000u, 0xffffff00u}, /* 224.0.0.0/24, local network control: RFC 5735 */
    {0xef000000u, 0xff000000u}, /* 239.0.0.0/8, administratively scoped: RFC 2365 */
    {0xffffffffu, 0xffffffffu}, /* 255.255.255.255, limited broadcast: RFC 919 */
};

/*
 * Apple's IPv4 allocation, verified via ARIN RDAP:
 *   17.0.0.0/8: https://rdap.arin.net/registry/ip/17.0.0.0
 *     handle NET-17-0-0-0-1, name APPLE-WWNET, registrant APPLEC-1-Z (Apple Inc.)
 */
static const struct dtv_netguard_prefix4 kApple4[] = {
    {0x11000000u, 0xff000000u}, /* 17.0.0.0/8, Apple Inc.: ARIN NET-17-0-0-0-1 */
};

/* Non-global IPv4 special-purpose prefixes (RFC 6890), refused in web mode as well
 * (local prefixes in kLocal4 and 0.0.0.0 DHCP are matched before this table). */
static const struct dtv_netguard_prefix4 kNonGlobal4[] = {
    {0x00000000u, 0xff000000u}, /* 0.0.0.0/8, this network: RFC 1122 / RFC 6890 */
    {0x64400000u, 0xffc00000u}, /* 100.64.0.0/10, shared address space: RFC 6598 */
    {0x7f000000u, 0xff000000u}, /* 127.0.0.0/8, loopback: RFC 1122 */
    {0xc0000000u, 0xffffff00u}, /* 192.0.0.0/24, IETF protocol assignments: RFC 6890 */
    {0xc0000200u, 0xffffff00u}, /* 192.0.2.0/24, TEST-NET-1: RFC 5737 */
    {0xc6120000u, 0xfffe0000u}, /* 198.18.0.0/15, benchmarking: RFC 2544 / RFC 6890 */
    {0xc6336400u, 0xffffff00u}, /* 198.51.100.0/24, TEST-NET-2: RFC 5737 */
    {0xcb007100u, 0xffffff00u}, /* 203.0.113.0/24, TEST-NET-3: RFC 5737 */
    {0xe0000000u, 0xf0000000u}, /* 224.0.0.0/4, multicast (non-local): RFC 5771 */
    {0xf0000000u, 0xf0000000u}, /* 240.0.0.0/4, reserved: RFC 1112 */
};

static int ipv4_in_table(const uint8_t *a, const struct dtv_netguard_prefix4 *tbl, uint32_t n)
{
	uint32_t addr = rd32(a);
	uint32_t i;

	for (i = 0u; i < n; i++)
		if ((addr & tbl[i].mask) == tbl[i].base)
			return 1;
	return 0;
}

static int ipv4_remote_local(const uint8_t *a)
{
	return ipv4_in_table(a, kLocal4, (uint32_t)(sizeof(kLocal4) / sizeof(kLocal4[0])));
}

static int ipv4_remote_apple(const uint8_t *a)
{
	return ipv4_in_table(a, kApple4, (uint32_t)(sizeof(kApple4) / sizeof(kApple4[0])));
}

static int ipv4_remote_nonglobal(const uint8_t *a)
{
	return ipv4_in_table(a, kNonGlobal4,
			     (uint32_t)(sizeof(kNonGlobal4) / sizeof(kNonGlobal4[0])));
}

/*
 * 0.0.0.0 as the remote is DHCP only (RFC 2131): UDP (protocol 17), the first fragment
 * (the ports sit in the first), and the ports 67 and 68.  Everything is bounded by the
 * packet's total length, never by the frame's: a frame cut inside the packet was
 * refused before this is called.
 */
static int ipv4_is_dhcp(const uint8_t *ip, uint32_t pkt, uint32_t ihl, uint8_t proto)
{
	uint16_t sport, dport;

	if (proto != 17)
		return 0;
	if ((rd16(ip + 6) & 0x1fffu) != 0u) /* the fragment offset: the first only */
		return 0;
	if (pkt < ihl + 8u) /* the UDP header must be whole inside the packet */
		return 0;
	sport = rd16(ip + ihl);
	dport = rd16(ip + ihl + 2u);
	return (sport == 68u && dport == 67u) || (sport == 67u && dport == 68u);
}

static int verdict_ipv4(const uint8_t *frame, uint32_t len, uint32_t off, int out, int mode)
{
	const uint8_t *ip = frame + off;
	uint32_t avail = len - off;
	uint32_t ihl, pkt;
	uint8_t proto;
	const uint8_t *remote;

	if (avail < 20u)
		return DTV_NETGUARD_SHORT;
	if ((ip[0] >> 4) != 4)
		return DTV_NETGUARD_IP4;
	ihl = (uint32_t)(ip[0] & 0x0fu) * 4u;
	if (ihl < 20u)
		return DTV_NETGUARD_IP4;
	if (avail < ihl)
		return DTV_NETGUARD_SHORT;
	pkt = rd16(ip + 2); /* the total length */
	if (pkt < ihl)
		return DTV_NETGUARD_IP4;
	if (avail < pkt)
		return DTV_NETGUARD_SHORT; /* the frame is cut inside the packet */
	proto = ip[9];
	remote = out ? ip + 16 : ip + 12;

	/* The remote address first, the tunnel protocols after it: a tunnel to a foreign
	 * address is refused for its address, one to an allowed address as a tunnel. */
	if (rd32(remote) == 0u) {
		if (!ipv4_is_dhcp(ip, pkt, ihl, proto))
			return DTV_NETGUARD_REMOTE4;
	} else if (!ipv4_remote_local(remote)) {
		if (mode != DTV_NETGUARD_MODE_WEB)
			return DTV_NETGUARD_REMOTE4;
		if (ipv4_remote_apple(remote))
			return DTV_NETGUARD_APPLE4;
		if (ipv4_remote_nonglobal(remote))
			return DTV_NETGUARD_REMOTE4;
	}
	if (proto == 4 || proto == 41 || proto == 47 || proto == 50 || proto == 51)
		return DTV_NETGUARD_TUNNEL;
	if (mode == DTV_NETGUARD_MODE_WEB) {
		uint16_t frag = rd16(ip + 6);

		if ((frag & 0x1fffu) == 0u)
			return verdict_l4_web(ip, pkt, ihl, proto, out, (frag & 0x2000u) != 0u);
	}
	return DTV_NETGUARD_PASS;
}

/* ---- IPv6: the remote addresses that may pass -----------------------------------------
 * The first `bits` bits of `base` must match.  Not in kLocal6, and refused in mode 0:
 * global unicast, 6to4 2002::/16 (RFC 3056), Teredo 2001::/32 (RFC 4380), ::ffff:0:0/96
 * (IPv4-mapped, RFC 4291), 64:ff9b::/96 (NAT64, RFC 6052), ::1 (loopback), fec0::/10
 * (site-local, deprecated), the other multicast scopes (ff03::, ff08::, ff0e::, ...) —
 * everything but the five prefixes below and ::'s neighbour-discovery exception.
 */
struct dtv_netguard_prefix6 {
	uint8_t base[16];
	uint32_t bits;
};

static const struct dtv_netguard_prefix6 kLocal6[] = {
    {{0xfe, 0x80}, 10u}, /* fe80::/10, link-local unicast: RFC 4291 */
    {{0xfc, 0x00}, 7u},	 /* fc00::/7, unique local: RFC 4193 */
    {{0xff, 0x01}, 16u}, /* ff01::/16, interface-local multicast: RFC 4291 */
    {{0xff, 0x02}, 16u}, /* ff02::/16, link-local multicast: RFC 4291 */
    {{0xff, 0x05}, 16u}, /* ff05::/16, site-local multicast: RFC 4291 */
};

/*
 * Apple's IPv6 allocations, each verified via its RIR's public RDAP service:
 *   2620:149::/32:  https://rdap.arin.net/registry/ip/2620:149::
 *     handle NET6-2620-149-1, name APPLE-WWNET, registrant APPLEC-1 (Apple Inc.)
 *   2a01:b740::/32: https://rdap.db.ripe.net/ip/2a01:b740::
 *     handle 2a01:b740::/32, name APPLE-INTERNET, registrant ORG-ADIL1-RIPE
 *     (Apple Distribution International Ltd.)
 *   2403:300::/32:  https://rdap.apnic.net/ip/2403:300::
 *     handle 2403:300::/32, name APPLE-SG, registrant ORG-ASAP4-AP
 *     (Apple South Asia Pte Ltd)
 */
static const struct dtv_netguard_prefix6 kApple6[] = {
    {{0x26, 0x20, 0x01, 0x49}, 32u}, /* 2620:149::/32, Apple Inc.: ARIN NET6-2620-149-1 */
    {{0x2a, 0x01, 0xb7, 0x40}, 32u}, /* 2a01:b740::/32, Apple: RIPE APPLE-INTERNET */
    {{0x24, 0x03, 0x03, 0x00}, 32u}, /* 2403:300::/32, Apple: APNIC APPLE-SG */
};

/* Non-global IPv6 special-purpose prefixes inside 2000::/3 (RFC 6890 / RFC 9637). */
static const struct dtv_netguard_prefix6 kNonGlobal6[] = {
    {{0x20, 0x01, 0x00, 0x00}, 23u}, /* 2001::/23, IETF protocol assignments (incl. Teredo) */
    {{0x20, 0x01, 0x0d, 0xb8}, 32u}, /* 2001:db8::/32, documentation: RFC 3849 */
    {{0x20, 0x02, 0x00, 0x00}, 16u}, /* 2002::/16, 6to4: RFC 3056 */
    {{0x3f, 0xff, 0x00, 0x00}, 20u}, /* 3fff::/20, documentation: RFC 9637 */
};

static int prefix6_match(const uint8_t *a, const uint8_t *base, uint32_t bits)
{
	uint32_t full = bits / 8u;
	uint32_t rem = bits % 8u;
	uint32_t i;

	for (i = 0u; i < full; i++)
		if (a[i] != base[i])
			return 0;
	if (rem != 0u) {
		uint8_t mask = (uint8_t)(0xffu << (8u - rem));
		if ((a[full] & mask) != (base[full] & mask))
			return 0;
	}
	return 1;
}

static int ipv6_in_table(const uint8_t *a, const struct dtv_netguard_prefix6 *tbl, uint32_t n)
{
	uint32_t i;

	for (i = 0u; i < n; i++)
		if (prefix6_match(a, tbl[i].base, tbl[i].bits))
			return 1;
	return 0;
}

static int ipv6_remote_local(const uint8_t *a)
{
	return ipv6_in_table(a, kLocal6, (uint32_t)(sizeof(kLocal6) / sizeof(kLocal6[0])));
}

static int ipv6_remote_apple(const uint8_t *a)
{
	return ipv6_in_table(a, kApple6, (uint32_t)(sizeof(kApple6) / sizeof(kApple6[0])));
}

/* Global unicast IPv6: 2000::/3 (RFC 4291 / RFC 3587) minus RFC 6890/9637 exclusions. */
static int ipv6_remote_global(const uint8_t *a)
{
	if ((a[0] & 0xe0u) != 0x20u)
		return 0;
	return !ipv6_in_table(a, kNonGlobal6,
			      (uint32_t)(sizeof(kNonGlobal6) / sizeof(kNonGlobal6[0])));
}

static int ipv6_is_unspecified(const uint8_t *a)
{
	uint32_t i;

	for (i = 0u; i < 16u; i++)
		if (a[i] != 0)
			return 0;
	return 1;
}

/*
 * :: as the remote is neighbour discovery and MLD only: ICMPv6 (next header 58) with
 * the type 130 to 136 or 143 (RFC 4861, RFC 2710).  MLD rides a hop-by-hop options
 * header (the router alert option, RFC 2711), so the hop-by-hop headers are walked to
 * the ICMPv6 header; each is at least 8 bytes, so the walk is bounded by the packet's
 * own length.  Anything else — another extension header, a cut chain, a type outside
 * the list — is not ND/MLD.
 */
static int ipv6_is_nd_or_mld(const uint8_t *ip, uint32_t pkt, uint8_t nh)
{
	uint32_t off = 40u;
	uint8_t type;

	while (nh == 0) { /* hop-by-hop options, RFC 8200 section 4.3 */
		uint32_t hlen;

		if (pkt < off + 2u)
			return 0;
		hlen = ((uint32_t)ip[off + 1u] + 1u) * 8u;
		if (pkt < off + hlen)
			return 0;
		nh = ip[off];
		off += hlen;
	}
	if (nh != 58)
		return 0;
	if (pkt < off + 1u)
		return 0;
	type = ip[off];
	return (type >= 130 && type <= 136) || type == 143;
}

static int verdict_ipv6(const uint8_t *frame, uint32_t len, uint32_t off, int out, int mode)
{
	const uint8_t *ip = frame + off;
	uint32_t avail = len - off;
	uint32_t pkt;
	uint8_t nh;
	const uint8_t *remote;

	if (avail < 40u)
		return DTV_NETGUARD_SHORT;
	if ((ip[0] >> 4) != 6)
		return DTV_NETGUARD_IP6;
	pkt = 40u + rd16(ip + 4); /* the fixed header and the payload length */
	if (avail < pkt)
		return DTV_NETGUARD_SHORT;
	nh = ip[6];
	remote = out ? ip + 24 : ip + 8;

	if (ipv6_is_unspecified(remote)) {
		if (!ipv6_is_nd_or_mld(ip, pkt, nh))
			return DTV_NETGUARD_REMOTE6;
	} else if (!ipv6_remote_local(remote)) {
		if (mode != DTV_NETGUARD_MODE_WEB)
			return DTV_NETGUARD_REMOTE6;
		if (ipv6_remote_apple(remote))
			return DTV_NETGUARD_APPLE6;
		if (!ipv6_remote_global(remote))
			return DTV_NETGUARD_REMOTE6;
	}
	if (nh == 4 || nh == 41 || nh == 47 || nh == 50 || nh == 51)
		return DTV_NETGUARD_TUNNEL;
	if (mode == DTV_NETGUARD_MODE_WEB) {
		uint32_t l4_off = 40u;
		int fragmented = 0;

		while (nh == 0u || nh == 43u || nh == 60u || nh == 44u) {
			if (nh == 44u) { /* Fragment header, RFC 8200 section 4.5 */
				uint16_t frag;

				if (pkt < l4_off + 8u)
					return DTV_NETGUARD_IP6;
				frag = rd16(ip + l4_off + 2u);
				nh = ip[l4_off];
				l4_off += 8u;
				if ((frag & 0xfff8u) != 0u) /* non-first fragment */
					return (nh == 4 || nh == 41 || nh == 47 || nh == 50 ||
						nh == 51)
						   ? DTV_NETGUARD_TUNNEL
						   : DTV_NETGUARD_PASS;
				if ((frag & 0x0001u) != 0u) /* M flag: more fragments */
					fragmented = 1;
			} else { /* Hop-by-Hop (0), Routing (43), Destination Options (60) */
				uint32_t hlen;

				if (pkt < l4_off + 2u)
					return DTV_NETGUARD_IP6;
				hlen = ((uint32_t)ip[l4_off + 1u] + 1u) * 8u;
				if (pkt < l4_off + hlen)
					return DTV_NETGUARD_IP6;
				nh = ip[l4_off];
				l4_off += hlen;
			}
			if (nh == 4 || nh == 41 || nh == 47 || nh == 50 || nh == 51)
				return DTV_NETGUARD_TUNNEL;
		}
		return verdict_l4_web(ip, pkt, l4_off, nh, out, fragmented);
	}
	return DTV_NETGUARD_PASS;
}

/* ---- ARP (RFC 826): Ethernet/IPv4 only, its lengths checked --------------------------- */

static int verdict_arp(const uint8_t *frame, uint32_t len, uint32_t off)
{
	const uint8_t *arp = frame + off;
	uint32_t avail = len - off;

	if (avail < 8u)
		return DTV_NETGUARD_SHORT;
	if (rd16(arp) != 1u || rd16(arp + 2) != 0x0800u || arp[4] != 6 || arp[5] != 4)
		return DTV_NETGUARD_ARP;
	if (avail < 8u + 2u * arp[4] + 2u * arp[5])
		return DTV_NETGUARD_SHORT;
	return DTV_NETGUARD_PASS;
}

/* ---- The guard ------------------------------------------------------------------------ */

int dtv_netguard_verdict(const uint8_t *frame, uint32_t len, int out, int mode)
{
	uint32_t off = 14u;
	uint32_t etype;

	if (len < 14u)
		return DTV_NETGUARD_SHORT;
	if (mode == DTV_NETGUARD_MODE_OPEN)
		return DTV_NETGUARD_PASS;
	if (mode != DTV_NETGUARD_MODE_WEB)
		mode = DTV_NETGUARD_MODE_LOCAL;

	etype = rd16(frame + 12);
	if (etype == 0x8100u) { /* one 802.1Q tag is allowed */
		if (len < 18u)
			return DTV_NETGUARD_SHORT;
		etype = rd16(frame + 16);
		off = 18u;
		if (etype == 0x8100u)
			return DTV_NETGUARD_TAG2;
	}
	if (etype < 0x0600u)
		return DTV_NETGUARD_LLC; /* an 802.3 length field: LLC, not Ethernet II */
	switch (etype) {
	case 0x0800u:
		return verdict_ipv4(frame, len, off, out, mode);
	case 0x86ddU:
		return verdict_ipv6(frame, len, off, out, mode);
	case 0x0806u:
		return verdict_arp(frame, len, off);
	case 0x888eu:
		/* EAPOL (IEEE 802.1X): the 4-byte header (version, type, length) whole. */
		return len >= off + 4u ? DTV_NETGUARD_PASS : DTV_NETGUARD_SHORT;
	default:
		return DTV_NETGUARD_ETHERTYPE;
	}
}

int dtv_netguard_allows(const uint8_t *frame, uint32_t len, int out, int mode)
{
	return dtv_netguard_verdict(frame, len, out, mode) == DTV_NETGUARD_PASS;
}

const char *dtv_netguard_reason(int verdict)
{
	switch (verdict) {
	case DTV_NETGUARD_PASS:
		return "pass";
	case DTV_NETGUARD_SHORT:
		return "too short for the header being read";
	case DTV_NETGUARD_LLC:
		return "not Ethernet II (an 802.3 length field or LLC)";
	case DTV_NETGUARD_TAG2:
		return "a second 802.1Q tag";
	case DTV_NETGUARD_ETHERTYPE:
		return "an EtherType the guard refuses";
	case DTV_NETGUARD_ARP:
		return "ARP not Ethernet/IPv4 or with wrong lengths";
	case DTV_NETGUARD_IP4:
		return "malformed IPv4 header";
	case DTV_NETGUARD_IP6:
		return "malformed IPv6 header";
	case DTV_NETGUARD_REMOTE4:
		return "the remote IPv4 address is not allowed";
	case DTV_NETGUARD_REMOTE6:
		return "the remote IPv6 address is not allowed";
	case DTV_NETGUARD_TUNNEL:
		return "a tunnel protocol, even to an allowed address";
	case DTV_NETGUARD_APPLE4:
		return "the remote IPv4 address is in an Apple network";
	case DTV_NETGUARD_APPLE6:
		return "the remote IPv6 address is in an Apple network";
	case DTV_NETGUARD_APPLE_DNS:
		return "an outgoing DNS query names an Apple domain";
	case DTV_NETGUARD_DNS_BAD:
		return "a compressed, fragmented or malformed outgoing DNS query";
	case DTV_NETGUARD_DNS_PROTO:
		return "TCP port 53 or DNS over TLS/QUIC (port 853) refused in web mode";
	default:
		return "unknown verdict";
	}
}

const char *dtv_netguard_mode_name(int mode)
{
	switch (mode) {
	case DTV_NETGUARD_MODE_OPEN:
		return "open";
	case DTV_NETGUARD_MODE_WEB:
		return "web";
	default:
		return "local";
	}
}
