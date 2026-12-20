/*
 * The network guard of darwin-pi5 (AGENTS.md: nothing the image runs talks to an Apple
 * server): one pure function of a frame, which the network drivers (Ethernet, Wi-Fi)
 * call to keep macOS on the LOCAL network.  No state, no allocation, no kernel header,
 * no ops: the same file is built in the kext and on the host (tests/netguard_host.c).
 *
 * The contract:
 *   dtv_netguard_allows(frame, len, out, local_only)   1: the frame may pass, 0: dropped.
 *   dtv_netguard_verdict(frame, len, out, local_only)  why, for a counter (enum below).
 *   `out` is 1 for a frame the machine sends; the REMOTE address is the destination
 *   when `out`, the source otherwise.  `local_only` is 1 when the guard is on.
 *
 * With `local_only` 0 every frame of 14 bytes or more passes (a shorter one is not an
 * Ethernet frame and is refused).  With it on, whatever cannot be parsed is refused:
 *
 * - Ethernet II only, one 802.1Q tag (0x8100) allowed; 802.3 length frames and LLC are
 *   refused, and so is a second tag.  EAPOL (0x888e) passes when its 4-byte header
 *   (version, type, length; IEEE 802.1X) is whole; ARP (0x0806) passes when whole and
 *   Ethernet/IPv4 with hlen 6 and plen 4 (RFC 826).  Any other EtherType is refused.
 * - IPv4 (RFC 791): version, header length and total length are checked against the
 *   frame.  The remote passes when it is in 10/8, 172.16/12, 192.168/16 (RFC 1918),
 *   169.254/16 (RFC 3927), 224.0.0/24 (local network control multicast, RFC 5735),
 *   239/8 (administratively scoped multicast, RFC 2365), or is 255.255.255.255 (limited
 *   broadcast, RFC 919), or is 0.0.0.0 for DHCP only (UDP ports 67/68, RFC 2131).
 *   Everything else is refused: 127/8 (loopback, RFC 1122: it has no place on a wire),
 *   224.0.1/24 (internetwork control, RFC 5735), 100.64/10 (shared address space, RFC
 *   6598), and all global unicast.  A fragment is judged by its addresses like the
 *   rest.  IPv4 options and the addresses inside an ICMP error change nothing: only the
 *   outer header is read (but the UDP ports, for 0.0.0.0's DHCP exception).
 * - IPv6 (RFC 8200): fe80::/10 (link-local, RFC 4291), fc00::/7 (unique local, RFC
 *   4193), ff01::/16, ff02::/16 and ff05::/16 (multicast scopes, RFC 4291) pass, and ::
 *   only for neighbour discovery and MLD (ICMPv6 types 130 to 136 and 143, RFC 4861 and
 *   RFC 2710; MLD rides a hop-by-hop options header, RFC 2711, which is walked to find
 *   the ICMPv6 type).  For ULA and link-local nothing inside is looked at.  Global
 *   unicast, 6to4 (2002::/16, RFC 3056), Teredo (2001::/32, RFC 4380), ::ffff:0:0/96
 *   (IPv4-mapped, RFC 4291) and 64:ff9b::/96 (NAT64, RFC 6052) are refused, and so is
 *   everything else: ::1, the other multicast scopes, fec0::/10 included.
 * - Tunnels would go round the guard: IPv4 protocols 41 (6in4), 4 (IPIP), 47 (GRE),
 *   50/51 (IPsec) are refused even to a local address, and the same next headers in
 *   IPv6.  The remote address is judged first: a tunnel to a foreign address is refused
 *   for its address (DTV_NETGUARD_REMOTE4/6), a tunnel to a local one as
 *   DTV_NETGUARD_TUNNEL.
 *
 * What the guard CANNOT see (say this wherever it is turned on):
 * - a proxy or a VPN on the local network: a local peer relays to the world, and the
 *   guard sees only the outer addresses of the frames on this wire;
 * - DNS: the machine may ask a local resolver (allowed), and the resolver may ask the
 *   world for a name — no connection follows to this machine, and the guard cannot see
 *   it;
 * - a tunnel behind an IPv6 extension header: only the first next-header field is read,
 *   so a hop-by-hop header can hide the payload's protocol from the tunnel rule (for
 *   ULA and link-local remotes nothing inside is looked at at all);
 * - payloads, ports (but DHCP's) and state: it is a development guard, not a firewall.
 *
 * A frame cut inside the packet its header claims (the IPv4 total length, the IPv6
 * payload length) is DTV_NETGUARD_SHORT; a header that contradicts itself (version,
 * header length) is DTV_NETGUARD_IP4/IP6.  Every read is bounded by the frame's `len`
 * and by the packet's own length: the function never reads past `len`.
 */

#ifndef DTV_NETGUARD_H
#define DTV_NETGUARD_H

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Why a frame was refused, for a counter.  DTV_NETGUARD_PASS = 0 first. */
enum dtv_netguard_verdict {
	DTV_NETGUARD_PASS = 0,  /* the frame may pass */
	DTV_NETGUARD_SHORT,     /* the frame ends before the header being read does */
	DTV_NETGUARD_LLC,       /* an 802.3 length field: LLC, not Ethernet II */
	DTV_NETGUARD_TAG2,      /* a second 802.1Q tag: one is allowed */
	DTV_NETGUARD_ETHERTYPE, /* an EtherType the guard does not carry */
	DTV_NETGUARD_ARP,       /* ARP refused: not Ethernet/IPv4, or a length wrong */
	DTV_NETGUARD_IP4,       /* the IPv4 header contradicts itself */
	DTV_NETGUARD_IP6,       /* the IPv6 header contradicts itself */
	DTV_NETGUARD_REMOTE4,   /* the remote IPv4 address is not a local one */
	DTV_NETGUARD_REMOTE6,   /* the remote IPv6 address is not a local one */
	DTV_NETGUARD_TUNNEL,    /* a tunnel protocol, refused even to a local address */
};

/* 1: the frame may pass; 0: dropped. `out`: 1 for a frame the machine sends.
 * `local_only`: the guard is on. */
int dtv_netguard_allows(const uint8_t *frame, uint32_t len, int out, int local_only);

/* why a frame was refused, for a counter: an enum dtv_netguard_verdict,
 * DTV_NETGUARD_PASS = 0 first */
int dtv_netguard_verdict(const uint8_t *frame, uint32_t len, int out, int local_only);

/* The reason of a verdict, as a static string; "unknown verdict" outside the enum. */
const char *dtv_netguard_reason(int verdict);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_NETGUARD_H */
