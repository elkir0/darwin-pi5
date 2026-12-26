# The web on the Pi: how it gets in, what is refused, and the risk

<!-- SPDX-License-Identifier: MIT -->

Since 2026-12-23, Safari on the Pi 5 can reach any public site instead of a short allow list. Two
things stay refused: **Apple's servers** (a hard rule of this project: nothing the image runs talks
to them) and, on the bench, **the owner's home network**.

## Path 1: the bench's relay (`hil relay start --open`)

On the bench, the Pi hangs on a direct cable to the PiKVM, which routes nothing. The kernel's guard
on `dtveth` has nothing to let through: there is no route past the cable, whatever `dtvnet_open` says.
`hil relay start --open` runs `hil_tools/relay/webrelay.py --open` on the PiKVM's side of the cable,
as `nobody`, from `/tmp`; `tools/guest-update/webproxy/webproxy.sh on` sets it as macOS's proxy and
`off` puts DHCP back. Without `--open`, `hil relay start` keeps the allow list
(`hil_tools/relay/allow-night.txt`, or `--allow FILE`); `--open` and `--allow` exclude each other.

What the relay allows and refuses:

- **Names:** in `--open` mode any valid hostname passes except Apple's domains and TLDs (`apple.com`,
  `icloud.com`, `mzstatic.com`, `.apple`, `.beats`, etc.; `APPLE_NAMES` and `APPLE_TLDS` in
  `hil_tools/relay/webrelay.py`). Raw IP forms (dotted, decimal, hex, octal, IPv6 literals) are
  refused without resolution.
- **Addresses:** the relay resolves the name itself (with a 60 s, 512-name positive cache and
  Happy Eyeballs with a 250 ms head start between IPv6 and IPv4) and checks every returned address.
  If even one address is private, loopback, link-local, multicast, reserved, mapped/6to4/Teredo/NAT64,
  or in Apple's allocations (`17.0.0.0/8`, `2620:149::/32`, `2a01:b740::/32`, `2403:300::/32`), the
  whole request is refused — so no hostname can reach the home network.
- **Ports and methods:** `CONNECT`, `GET` and `HEAD` only, ports 80 and 443 only.
- **Bounds and log:** in `--open` mode, up to 512 simultaneous connections, 4 GiB per connection,
  64 GiB total (in allow-list mode: 160 connections, 256 MiB per connection, 8 GiB total). TLS stays
  end to end; the JSON log (`0600`) records host, port, method, byte counts and duration, never a
  path, query, header or body.

## Path 2: direct through a real router (`dtvnet_open=2`)

When the Pi 5 is plugged into a real router (or joined to Wi-Fi), both profiles have
`dtvnet_open=2` (web mode of `kexts/DtvGraphics/dtv_netguard.c`, shared by `DtvEthernet` and `DtvWiFiInterface`).

What `dtvnet_open=2` allows and refuses:

- **Local network:** private IPv4 (`10/8`, `172.16/12`, `192.168/16`), link-local, local multicast
  (including mDNS on `224.0.0.251` / `ff02::fb`), DHCP and IPv6 link-local/ULA/ND/MLD pass as in
  `dtvnet_open=0`, so the router, local DNS and printers work. Because private addresses pass,
  `dtvnet_open=2` does **not** isolate the Pi from the rest of the LAN the way the bench relay does.
- **Public web:** global unicast IPv4 and IPv6 pass, **except** Apple's four verified networks
  (`17.0.0.0/8`, `2620:149::/32`, `2a01:b740::/32`, `2403:300::/32`). Non-global special-purpose
  ranges (`100.64/10`, `127/8`, documentation/benchmarking, non-local multicast, Teredo, 6to4,
  NAT64, IPv4-mapped) stay refused.
- **Apple domains in DNS:** outgoing UDP port 53 queries (IPv4 and IPv6, to local or public
  resolvers) are parsed by a bounded, case-insensitive wire parser using the exact same list as
  `webrelay.py`. Queries naming an Apple domain or TLD, or carrying a compressed, fragmented or
  malformed question, are dropped.
- **Other DNS transports and QUIC:** TCP port 53 and DNS over TLS/QUIC (TCP and UDP port 853) are
  refused. UDP port 443 (QUIC) passes. Tunnel protocols (`4`, `41`, `47`, `50`, `51`) stay refused.

What `dtvnet_open=2` **cannot** see (also documented in `kexts/DtvGraphics/dtv_netguard.h`):

- **DNS over HTTPS (DoH):** encrypted DNS over port 443 looks like ordinary HTTPS/QUIC traffic.
- **A proxy or a VPN:** frames to a proxy or VPN peer carry only the outer peer's address.
- **Apple services on third-party IPs reached without UDP/53 DNS:** a literal IP outside Apple's
  four prefixes, a `/etc/hosts` entry, or an answer obtained over DoH is not caught by the DNS check.

## What was checked on the board

Night of 2026-12-21 to 22 (`m27-hw-111`, through the bench relay):

| Check | Result |
| --- | --- |
| Expired certificate (`expired.badssl.com`) | refused by Safari's network process and by `curl` |
| Wrong name (`wrong.host.badssl.com`) | refused by both |
| Self-signed (`self-signed.badssl.com`) | refused by both |
| Good certificate (`sha256.badssl.com`) | accepted |
| `apple.com` by the proxy | refused by the relay (403) |
| Clock | right: the serial console and the certificates' dates agree |
| TCP ports listening | none |
| UDP ports open | 137 and 138 (NetBIOS), 5353 (mDNS), on the cable only |

Safari refuses a bad certificate by an **empty page**, not by the warning page that a Mac shows: the
page is not loaded, but nothing says why.

## The risk of browsing on this system

Opening the public web does not turn this board into a hardened Mac. The risk depends directly on
which boot profile is running ([`security-debt.md`](security-debt.md)):

| Protection | Strict profile (Apple's security) | Everyday (`daily`) profile |
| --- | --- | --- |
| **Apple's Sandbox around WebKit** | **On** (content, network and GPU processes run in Apple's Sandbox profiles) | **Off** (no Sandbox policy loaded: a compromised web process has the rights of the user's session) |
| **Apple's AMFI** | **On** (enforces code signing and entitlements; `secparity` 56/59) | **Off** (AMFI checks and syscalls are stood in for under `dtv_permissive=1`) |
| **System Integrity Protection (SIP)** | **On** (cryptex and system files protected) | **Stood in for** (rootless answered from `SF_RESTRICTED` alone) |
| **W^X (`MAP_JIT`-only)** | **On** | **On** |
| **macOS / WebKit security updates** | **None** (stays at 27.2.1) | **None** (stays at 27.2.1) |
| **Sealed root volume (`rootauth`)** | **Off** (`rootauth=0`, plus cryptex and GPU-driver stand-ins) | **Off** |
| **Lab account and firewall** | Known-password auto-login admin account (`dtv`); application firewall off | Same |

The **strict profile** is the usual start since 2026-12-26: browse with it. Keep the everyday (`daily`)
profile for installing a driver of ours and for tests, off untrusted public sites. Even in the strict profile, 27.2.1 receives no security
updates and runs with the lab account: do not sign into personal accounts, email or banking, and do
not type real passwords.
