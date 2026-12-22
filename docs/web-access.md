# The web on the Pi: what protects it, and what is missing

<!-- SPDX-License-Identifier: MIT -->

Night of 2026-12-21 to 22, `m27-hw-111` and later. **Browsing without a list is not safe on this
system.** Safari shows real sites, through a relay that refuses everything except the names of a list.

## How the web gets in

The Pi hangs on a cable to the PiKVM, which routes nothing. The kernel's guard on `dtveth`
(`dtvnet_open=0`, the default) drops every IPv4 packet for an address outside the cable's network.
`hil relay start` runs `hil_tools/relay/webrelay.py` on the PiKVM's side of the cable, as `nobody`,
from `/tmp`, for one night; `tools/guest-update/webproxy/webproxy.sh on` makes it macOS's proxy and
`off` puts DHCP back.

The relay:

- opens a connection for a name of `hil_tools/relay/allow-night.txt` only, ports 80 and 443 only;
- refuses Apple's names first, whatever the list says;
- resolves the name itself and refuses private, local and reserved addresses, so no name leads to
  the home network;
- never sees the content: TLS is end to end between Safari and the site;
- writes each connection and each refusal in a log, with the bytes, never an address path.

A site whose fonts or scripts live under another name misses them until that name is added.

## What was checked on the board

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

## What is missing before a use without a list

1. **The Sandbox.** No Sandbox policy is loaded ([the security debt](security-debt.md)): a page that
   takes over Safari's web process has the rights of the user's session, not of a closed box.
2. **AMFI as Apple has it.** Its checks are stood in for: several rows of the security debt.
3. **The account.** The lab's user has a known password, is an administrator and logs in by itself.
   Nothing listens on the network today, so the password opens nothing from outside.
4. **Updates.** This macOS receives none; its WebKit stays at the version of 27.2.1.
5. **A real network path.** With a router the guard has to open (`dtvnet_open=1`), and then macOS
   speaks to Apple's services by itself, which this project avoids.
6. **The application firewall** is off. It would protect nothing today: no port listens.

Until 1 and 2 are raised, use the relay and its list, sign in nowhere, and type no password.
