/*
 * The network guard of darwin-pi5 (AGENTS.md: nothing the image runs talks to an Apple
 * server): one pure function of a frame, which the network drivers (Ethernet, Wi-Fi)
 * call to keep macOS off Apple's servers and, by default, on the LOCAL network.  No
 * state, no allocation, no kernel header, no ops: the same file is built in the kext
 * and on the host (tests/netguard_host.c).
 *
 * The contract:
 *   dtv_netguard_allows(frame, len, out, mode)   1: the frame may pass, 0: dropped.
 *   dtv_netguard_verdict(frame, len, out, mode)  why, for a counter (enum below).
 *   `out` is 1 for a frame the machine sends; the REMOTE address is the destination
 *   when `out`, the source otherwise.  `mode` is one of enum dtv_netguard_mode (0, 1,
 *   2); any other value is treated as 0 (local only).
 *
 * Modes (matching the boot argument dtvnet_open=0|1|2):
 *
 * - DTV_NETGUARD_MODE_OPEN (1): every frame of 14 bytes or more passes (a shorter one
 *   is not an Ethernet frame and is refused with DTV_NETGUARD_SHORT).
 *
 * - DTV_NETGUARD_MODE_LOCAL (0, default): whatever cannot be parsed is refused:
 *   - Ethernet II only, one 802.1Q tag (0x8100) allowed; 802.3 length frames and LLC
 *     are refused, and so is a second tag.  EAPOL (0x888e) passes when its 4-byte
 *     header (version, type, length; IEEE 802.1X) is whole; ARP (0x0806) passes when
 *     whole and Ethernet/IPv4 with hlen 6 and plen 4 (RFC 826).  Any other EtherType
 *     is refused.
 *   - IPv4 (RFC 791): version, header length and total length are checked against the
 *     frame.  The remote passes when it is in 10/8, 172.16/12, 192.168/16 (RFC 1918),
 *     169.254/16 (RFC 3927), 224.0.0/24 (local network control multicast, RFC 5735),
 *     239/8 (administratively scoped multicast, RFC 2365), or is 255.255.255.255
 *     (limited broadcast, RFC 919), or is 0.0.0.0 for DHCP only (UDP ports 67/68,
 *     RFC 2131).  Everything else is refused: 127/8 (loopback, RFC 1122: it has no
 *     place on a wire), 224.0.1/24 (internetwork control, RFC 5735), 100.64/10 (shared
 *     address space, RFC 6598), and all global unicast.  A fragment is judged by its
 *     addresses like the rest.  IPv4 options and the addresses inside an ICMP error
 *     change nothing: only the outer header is read (but the UDP ports, for 0.0.0.0's
 *     DHCP exception).
 *   - IPv6 (RFC 8200): fe80::/10 (link-local, RFC 4291), fc00::/7 (unique local,
 *     RFC 4193), ff01::/16, ff02::/16 and ff05::/16 (multicast scopes, RFC 4291) pass,
 *     and :: only for neighbour discovery and MLD (ICMPv6 types 130 to 136 and 143,
 *     RFC 4861 and RFC 2710; MLD rides a hop-by-hop options header, RFC 2711, which is
 *     walked to find the ICMPv6 type).  For ULA and link-local nothing inside is looked
 *     at.  Global unicast, 6to4 (2002::/16, RFC 3056), Teredo (2001::/32, RFC 4380),
 *     ::ffff:0:0/96 (IPv4-mapped, RFC 4291) and 64:ff9b::/96 (NAT64, RFC 6052) are
 *     refused, and so is everything else: ::1, the other multicast scopes, fec0::/10
 *     included.
 *   - Tunnels would go round the guard: IPv4 protocols 41 (6in4), 4 (IPIP), 47 (GRE),
 *     50/51 (IPsec) are refused even to a local address, and the same next headers in
 *     IPv6.  The remote address is judged first: a tunnel to a foreign address is
 *     refused for its address (DTV_NETGUARD_REMOTE4/6), a tunnel to a local one as
 *     DTV_NETGUARD_TUNNEL.
 *
 * - DTV_NETGUARD_MODE_WEB (2, "the web", for a Pi on a real router):
 *   - Ethernet II, one 802.1Q tag, EAPOL, ARP and the local prefixes pass as in mode 0
 *     (the router, the local DNS, a printer, mDNS on 224.0.0.251 / ff02::fb).
 *   - Global unicast IPv4 and IPv6 addresses pass, EXCEPT Apple's networks (verified
 *     against public RDAP registries; sources cited in dtv_netguard.c):
 *       17.0.0.0/8 (ARIN), 2620:149::/32 (ARIN), 2a01:b740::/32 (RIPE),
 *       2403:300::/32 (APNIC) -> DTV_NETGUARD_APPLE4 / DTV_NETGUARD_APPLE6.
 *     Non-global special-purpose prefixes (0/8, 100.64/10, 127/8, 192.0.0/24,
 *     192.0.2/24, 198.18/15, 198.51.100/24, 203.0.113/24, non-local multicast,
 *     240/4; and outside 2000::/3 or in 2001::/23, 2001:db8::/32, 2002::/16,
 *     3fff::/20) stay refused with DTV_NETGUARD_REMOTE4 / DTV_NETGUARD_REMOTE6.
 *   - Tunnel protocols (4, 41, 47, 50, 51) stay refused (including behind IPv6
 *     extension headers 0, 43, 44, 60 in web mode).
 *   - Outgoing DNS queries (UDP port 53, IPv4 and IPv6, to any allowed local or
 *     global address): every question is parsed by a bounded, case-insensitive wire
 *     parser matching at label boundaries against Apple's domains and TLDs (the same
 *     list as APPLE_NAMES and APPLE_TLDS in hil_tools/relay/webrelay.py).  A query
 *     naming an Apple domain is refused (DTV_NETGUARD_APPLE_DNS); a compressed,
 *     fragmented, truncated or malformed question (or QDCOUNT == 0) is refused
 *     (DTV_NETGUARD_DNS_BAD).  Multicast DNS (UDP 5353) stays as today.
 *   - TCP port 53 and DNS over TLS/QUIC (TCP or UDP port 853) are refused in web mode
 *     (DTV_NETGUARD_DNS_PROTO).  UDP port 443 (QUIC) passes.
 *
 * What the guard CANNOT see (say this wherever it is turned on):
 * - DNS over HTTPS (DoH): encrypted DNS carried over HTTPS (TCP or UDP port 443)
 *   looks like ordinary web traffic and passes in web mode;
 * - a proxy or a VPN (on the local network in mode 0, or local/remote in mode 2): a
 *   peer relays to the world, and the guard sees only the outer addresses of the
 *   frames on this wire;
 * - in mode 0, DNS: the machine may ask a local resolver (allowed), and the resolver
 *   may ask the world for a name — no connection follows to this machine, and the
 *   guard cannot see it;
 * - in mode 2, an Apple service hosted on a third-party IP outside Apple's four
 *   prefixes when reached without an outgoing UDP/53 DNS query (e.g. literal IP,
 *   cached/hosts entry, or DoH); and local-network isolation (private addresses pass
 *   in mode 2 so the Pi can talk to its router and LAN);
 * - in mode 0, a tunnel behind an IPv6 extension header: only the first next-header
 *   field is read (for ULA and link-local remotes nothing inside is looked at at all);
 * - payloads (beyond DNS questions in mode 2), other ports and state: it is a
 *   development guard, not a firewall.
 *
 * A frame cut inside the packet its header claims (the IPv4 total length, the IPv6
 * payload length) is DTV_NETGUARD_SHORT; a header that contradicts itself (version,
 * header length, or an overflowing IPv6 extension header in web mode) is
 * DTV_NETGUARD_IP4/IP6.  Every read is bounded by the frame's `len` and by the
 * packet's own length: the function never reads past `len`.
 */

#ifndef DTV_NETGUARD_H
#define DTV_NETGUARD_H

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Guard mode, matching the boot argument dtvnet_open=0|1|2.  Any other value is 0. */
enum dtv_netguard_mode {
	DTV_NETGUARD_MODE_LOCAL = 0, /* local network only (default) */
	DTV_NETGUARD_MODE_OPEN = 1,  /* guard off: every Ethernet frame (>= 14 B) passes */
	DTV_NETGUARD_MODE_WEB = 2,   /* local + global unicast, Apple networks & DNS guarded */
};

/* Why a frame was refused, for a counter.  DTV_NETGUARD_PASS = 0 first. */
enum dtv_netguard_verdict {
	DTV_NETGUARD_PASS = 0,	/* the frame may pass */
	DTV_NETGUARD_SHORT,	/* the frame ends before the header being read does */
	DTV_NETGUARD_LLC,	/* an 802.3 length field: LLC, not Ethernet II */
	DTV_NETGUARD_TAG2,	/* a second 802.1Q tag: one is allowed */
	DTV_NETGUARD_ETHERTYPE, /* an EtherType the guard does not carry */
	DTV_NETGUARD_ARP,	/* ARP refused: not Ethernet/IPv4, or a length wrong */
	DTV_NETGUARD_IP4,	/* the IPv4 header contradicts itself */
	DTV_NETGUARD_IP6,	/* the IPv6 header contradicts itself */
	DTV_NETGUARD_REMOTE4,	/* the remote IPv4 address is not allowed in this mode */
	DTV_NETGUARD_REMOTE6,	/* the remote IPv6 address is not allowed in this mode */
	DTV_NETGUARD_TUNNEL,	/* a tunnel protocol, refused even to a local address */
	DTV_NETGUARD_APPLE4,	/* the remote IPv4 address is in an Apple network */
	DTV_NETGUARD_APPLE6,	/* the remote IPv6 address is in an Apple network */
	DTV_NETGUARD_APPLE_DNS, /* an outgoing DNS query names an Apple domain */
	DTV_NETGUARD_DNS_BAD,	/* an outgoing DNS query is compressed, fragmented or malformed */
	DTV_NETGUARD_DNS_PROTO, /* TCP port 53 or DNS over TLS/QUIC (port 853) refused */
	DTV_NETGUARD_VERDICT_COUNT,
};

/* 1: the frame may pass; 0: dropped.  `out`: 1 for a frame the machine sends.
 * `mode`: one of enum dtv_netguard_mode (0, 1, 2; any other value is 0). */
int dtv_netguard_allows(const uint8_t *frame, uint32_t len, int out, int mode);

/* Why a frame was refused, for a counter: an enum dtv_netguard_verdict,
 * DTV_NETGUARD_PASS = 0 first. */
int dtv_netguard_verdict(const uint8_t *frame, uint32_t len, int out, int mode);

/* The reason of a verdict, as a static string; "unknown verdict" outside the enum. */
const char *dtv_netguard_reason(int verdict);

/* The name of a mode ("local", "open", "web"); unknown values map to "local". */
const char *dtv_netguard_mode_name(int mode);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_NETGUARD_H */
