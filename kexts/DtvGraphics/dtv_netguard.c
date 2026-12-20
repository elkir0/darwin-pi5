/*
 * The network guard of darwin-pi5: the core (see dtv_netguard.h for the contract, the
 * rules and what the guard cannot see).
 *
 * A pure function of a frame: no state, no allocation, no kernel header, no ops.  No
 * code is taken from Project Malum (the guard judges addresses and headers, not a
 * device) and none from Linux (GPL-2.0, read only): every rule is the brief's, and
 * every prefix carries its RFC here and in dtv_netguard.h.
 *
 * Every read is bounded twice, by the frame's `len` and by the packet's own length
 * (the IPv4 total length, the IPv6 payload length, ARP's size, EAPOL's header), so a
 * frame cut anywhere is refused and never read past.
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

/* ---- IPv4: the remote addresses that may pass -----------------------------------------
 * (addr & mask) == base, addresses in network order.  Not in the table, and refused:
 * 127/8 (loopback, RFC 1122: no place on a wire), 224.0.1/24 (internetwork control,
 * RFC 5735), 100.64/10 (shared address space, RFC 6598), 0/8 but for 0.0.0.0's DHCP
 * exception below, and every global unicast address.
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

static int ipv4_remote_local(const uint8_t *a)
{
	uint32_t addr = rd32(a);
	uint32_t i;

	for (i = 0; i < sizeof(kLocal4) / sizeof(kLocal4[0]); i++)
		if ((addr & kLocal4[i].mask) == kLocal4[i].base)
			return 1;
	return 0;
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

static int verdict_ipv4(const uint8_t *frame, uint32_t len, uint32_t off, int out)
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
	 * address is refused for its address, one to a local address as a tunnel. */
	if (rd32(remote) == 0u) {
		if (!ipv4_is_dhcp(ip, pkt, ihl, proto))
			return DTV_NETGUARD_REMOTE4;
	} else if (!ipv4_remote_local(remote)) {
		return DTV_NETGUARD_REMOTE4;
	}
	if (proto == 4 || proto == 41 || proto == 47 || proto == 50 || proto == 51)
		return DTV_NETGUARD_TUNNEL;
	return DTV_NETGUARD_PASS;
}

/* ---- IPv6: the remote addresses that may pass -----------------------------------------
 * The first `bits` bits of `base` must match.  Not in the table, and refused: global
 * unicast, 6to4 2002::/16 (RFC 3056), Teredo 2001::/32 (RFC 4380), ::ffff:0:0/96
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
    {{0xfc, 0x00}, 7u},  /* fc00::/7, unique local: RFC 4193 */
    {{0xff, 0x01}, 16u}, /* ff01::/16, interface-local multicast: RFC 4291 */
    {{0xff, 0x02}, 16u}, /* ff02::/16, link-local multicast: RFC 4291 */
    {{0xff, 0x05}, 16u}, /* ff05::/16, site-local multicast: RFC 4291 */
};

static int prefix6_match(const uint8_t *a, const uint8_t *base, uint32_t bits)
{
	uint32_t full = bits / 8u;
	uint32_t rem = bits % 8u;
	uint32_t i;

	for (i = 0; i < full; i++)
		if (a[i] != base[i])
			return 0;
	if (rem != 0u) {
		uint8_t mask = (uint8_t)(0xffu << (8u - rem));
		if ((a[full] & mask) != (base[full] & mask))
			return 0;
	}
	return 1;
}

static int ipv6_remote_local(const uint8_t *a)
{
	uint32_t i;

	for (i = 0; i < sizeof(kLocal6) / sizeof(kLocal6[0]); i++)
		if (prefix6_match(a, kLocal6[i].base, kLocal6[i].bits))
			return 1;
	return 0;
}

static int ipv6_is_unspecified(const uint8_t *a)
{
	uint32_t i;

	for (i = 0; i < 16u; i++)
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

static int verdict_ipv6(const uint8_t *frame, uint32_t len, uint32_t off, int out)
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
		return DTV_NETGUARD_REMOTE6;
	}
	if (nh == 4 || nh == 41 || nh == 47 || nh == 50 || nh == 51)
		return DTV_NETGUARD_TUNNEL;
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

int dtv_netguard_verdict(const uint8_t *frame, uint32_t len, int out, int local_only)
{
	uint32_t off = 14u;
	uint32_t etype;

	if (len < 14u)
		return DTV_NETGUARD_SHORT;
	if (!local_only)
		return DTV_NETGUARD_PASS;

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
		return verdict_ipv4(frame, len, off, out);
	case 0x86ddU:
		return verdict_ipv6(frame, len, off, out);
	case 0x0806u:
		return verdict_arp(frame, len, off);
	case 0x888eu:
		/* EAPOL (IEEE 802.1X): the 4-byte header (version, type, length) whole. */
		return len >= off + 4u ? DTV_NETGUARD_PASS : DTV_NETGUARD_SHORT;
	default:
		return DTV_NETGUARD_ETHERTYPE;
	}
}

int dtv_netguard_allows(const uint8_t *frame, uint32_t len, int out, int local_only)
{
	return dtv_netguard_verdict(frame, len, out, local_only) == DTV_NETGUARD_PASS;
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
		return "the remote IPv4 address is not local";
	case DTV_NETGUARD_REMOTE6:
		return "the remote IPv6 address is not local";
	case DTV_NETGUARD_TUNNEL:
		return "a tunnel protocol, even to a local address";
	default:
		return "unknown verdict";
	}
}
