"""hil-setup: one-time, idempotent provisioning of the PiKVM as the DHCP + TFTP
server of the direct Ethernet link to the Pi 5.

Everything lives on the PiKVM root filesystem (read-only outside of setup):

    /etc/systemd/network/eth0.network             static address, no DHCP client, no gateway
    /etc/darwintv-netboot.conf                    dnsmasq: DHCP + TFTP on eth0, DNS disabled
    /etc/systemd/system/darwintv-netboot.service
    /srv/tftp                                     TFTP root (HIL_TFTP_ROOT)

The original eth0.network is kept as eth0.network.darwintv.orig and restored by
``--uninstall``. The wlan0 (LAN) connectivity of the PiKVM is never touched.
"""

from __future__ import annotations

import argparse
import contextlib
import time

from . import ssh
from .config import HilError, load_config

NETWORK_FILE = "/etc/systemd/network/eth0.network"
DNSMASQ_CONF = "/etc/darwintv-netboot.conf"
UNIT_NAME = "darwintv-netboot.service"
UNIT_FILE = f"/etc/systemd/system/{UNIT_NAME}"
END = "DTV_SETUP_EOF"

NETWORK_TEMPLATE = """[Match]
Name={iface}

[Network]
Address={ipv4}
DHCP=no
IPv6AcceptRA=no
# The Pi 5 is often powered off: configure the address anyway, so that dnsmasq
# can bind to it at boot.
ConfigureWithoutCarrier=yes
"""

DNSMASQ_TEMPLATE = """# DarwinTV HIL bench: DHCP + TFTP server for the direct Ethernet link to the
# Pi 5. Written by hil_tools/hil-setup; edit hil.env and rerun instead.
#
# DNS is disabled and every socket is bound to eth0 only, so the PiKVM's wlan0
# (LAN) connectivity is untouched.

port=0
interface={iface}
listen-address={addr}
bind-dynamic
except-interface=lo

dhcp-authoritative
dhcp-range={dhcp_range}
dhcp-leasefile=/run/darwintv-netboot.leases
# No default gateway and no DNS server on the direct link: a lease with a
# gateway would hijack the PiKVM default route (eth0 metric 10 < wlan0 50).
dhcp-option=option:router
dhcp-option=option:dns-server
# The Raspberry Pi bootloader takes its TFTP server from here.
dhcp-boot=,,{addr}
# The EEPROM bootloader is a PXE client (vendor class PXEClient). Without the PXE
# vendor option it logs every OFFER and never sends the REQUEST: "NETBOOT init
# failed" after DHCP_TIMEOUT, then the next boot mode. Measured on the bench,
# 2026-12-05, bootloader 086b83e3. The menu text is the PXE_OPTION43 default.
# Non-PXE clients (the Pi 5 OS) get nothing from this line.
pxe-service=0,"Raspberry Pi Boot"
log-dhcp

enable-tftp
tftp-root={root}
tftp-max=16
"""

UNIT_TEMPLATE = """[Unit]
Description=DarwinTV HIL: DHCP + TFTP on the direct Pi 5 link
After=network.target

[Service]
Type=simple
ExecStart=/usr/bin/dnsmasq -k --conf-file={conf}
Restart=on-failure
RestartSec=2

[Install]
WantedBy=multi-user.target
"""


def render(cfg: dict[str, str]) -> dict[str, str]:
    iface = cfg.get("HIL_IFACE", "eth0")
    ipv4 = cfg.get("HIL_IPV4", "192.168.77.1/24")
    return {
        "iface": iface,
        "addr": ipv4.split("/")[0],
        "network": NETWORK_TEMPLATE.format(iface=iface, ipv4=ipv4),
        "dnsmasq": DNSMASQ_TEMPLATE.format(
            iface=iface,
            addr=ipv4.split("/")[0],
            dhcp_range=cfg.get("HIL_DHCP_RANGE", "192.168.77.10,192.168.77.50,255.255.255.0,12h"),
            root=cfg.get("HIL_TFTP_ROOT", "/srv/tftp").rstrip("/"),
        ),
        "unit": UNIT_TEMPLATE.format(conf=DNSMASQ_CONF),
    }


def _write(name: str, body: str) -> str:
    return f"cat > $SETUP/{name} <<'{END}'\n{body}{END}\n"


def install_script(cfg: dict[str, str], files: dict[str, str]) -> str:
    iface = files["iface"]
    setup = "/tmp/darwintv-hil-setup"
    writes = "".join(
        _write(name, files[key])
        for name, key in (
            ("eth0.network", "network"),
            ("dnsmasq.conf", "dnsmasq"),
            ("unit", "unit"),
        )
    )
    return f"""set -euo pipefail
SETUP={setup}
rm -rf "$SETUP"; mkdir -p "$SETUP"
{writes}rw >/dev/null
mkdir -p {cfg.get("HIL_TFTP_ROOT", "/srv/tftp")}
dnsmasq --test --conf-file="$SETUP/dnsmasq.conf"
[ -e {NETWORK_FILE}.darwintv.orig ] || cp -a {NETWORK_FILE} {NETWORK_FILE}.darwintv.orig
install -m 644 "$SETUP/eth0.network" {NETWORK_FILE}
install -m 644 "$SETUP/dnsmasq.conf" {DNSMASQ_CONF}
install -m 644 "$SETUP/unit" {UNIT_FILE}
systemctl daemon-reload
systemctl enable {UNIT_NAME} >/dev/null 2>&1
systemctl restart {UNIT_NAME}
networkctl reload
networkctl reconfigure {iface}
sync
ro >/dev/null
rm -rf "$SETUP"
echo "installed"
"""


UNINSTALL_SCRIPT = f"""set -euo pipefail
rw >/dev/null
systemctl disable --now {UNIT_NAME} >/dev/null 2>&1 || true
rm -f {UNIT_FILE} {DNSMASQ_CONF}
if [ -e {NETWORK_FILE}.darwintv.orig ]; then mv -f {NETWORK_FILE}.darwintv.orig {NETWORK_FILE}; fi
systemctl daemon-reload
networkctl reload
networkctl reconfigure eth0
sync
ro >/dev/null
echo "uninstalled"
"""


def show_current(cfg: dict[str, str], say) -> None:  # noqa: ANN001
    cp = ssh.pikvm(
        cfg,
        f"echo '--- {NETWORK_FILE} (current) ---'; cat {NETWORK_FILE}; "
        "echo '--- routes ---'; ip route show",
    )
    say(cp.stdout.rstrip())


def verify(cfg: dict[str, str], say) -> bool:  # noqa: ANN001
    files = render(cfg)
    cp = ssh.pikvm(
        cfg,
        f"echo unit=$(systemctl is-active {UNIT_NAME})/$(systemctl is-enabled {UNIT_NAME}); "
        f"echo addr=$(ip -4 -br addr show {files['iface']} | tr -s ' '); "
        "echo root=$(findmnt -no OPTIONS /); echo routes=$(ip route show | tr '\\n' ';')",
    )
    facts = dict(line.split("=", 1) for line in cp.stdout.splitlines() if "=" in line)
    ok = True

    def check(label: str, good: bool, value: str) -> None:
        nonlocal ok
        ok = ok and good
        say(f"  [{'ok' if good else 'FAIL'}] {label}: {value}")

    check("ssh key login", True, "root@pikvm")
    check(
        "darwintv-netboot.service active/enabled",
        facts.get("unit") == "active/enabled",
        facts.get("unit", "?"),
    )
    check("eth0 static address", files["addr"] in facts.get("addr", ""), facts.get("addr", "?"))
    check(
        "root filesystem read-only", facts.get("root", "").startswith("ro"), facts.get("root", "?")
    )
    routes = [r.strip() for r in facts.get("routes", "").split(";") if r.strip()]
    defaults = [r for r in routes if r.startswith("default")]
    check(
        "default route only through wlan0",
        bool(defaults) and all(files["iface"] not in r for r in defaults),
        " | ".join(defaults) or "none",
    )
    return ok


def wait_reboot(cfg: dict[str, str], say) -> None:  # noqa: ANN001
    say("rebooting the PiKVM; waiting for it to come back")
    # The session is torn down before ssh can return: ignore that.
    with contextlib.suppress(HilError):
        ssh.pikvm(cfg, "systemctl reboot", check=False, timeout=10)
    time.sleep(20)
    deadline = time.time() + 150
    while time.time() < deadline:
        try:
            cp = ssh.pikvm(cfg, "true", check=False, timeout=8)
        except HilError:
            cp = None  # still booting, or sshd not up yet
        if cp is not None and cp.returncode == 0:
            return
        time.sleep(5)
    raise HilError("the PiKVM did not come back within 170 s")


def cmd_setup(args: argparse.Namespace) -> int:
    cfg = load_config()

    def say(msg: str) -> None:
        print(f"[hil-setup] {msg}", flush=True)

    if args.check:
        pass
    elif args.reboot:
        wait_reboot(cfg, say)
    elif args.uninstall:
        ssh.pikvm(cfg, "bash -s", stdin=UNINSTALL_SCRIPT.encode(), binary=True)
        say("uninstalled: eth0.network restored, service removed")
    else:
        show_current(cfg, say)
        files = render(cfg)
        ssh.pikvm(cfg, "bash -s", stdin=install_script(cfg, files).encode(), binary=True)
        say("installed on the PiKVM")
    ok = verify(cfg, say)
    say("PASS" if ok else "FAIL")
    return 0 if ok else 1


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("setup", help="provision the PiKVM (eth0 static IP, dnsmasq DHCP+TFTP)")
    g = p.add_mutually_exclusive_group()
    g.add_argument(
        "--reboot",
        action="store_true",
        help="reboot the PiKVM, then verify that everything survived",
    )
    g.add_argument(
        "--uninstall",
        action="store_true",
        help="restore the original eth0.network and remove the service",
    )
    g.add_argument(
        "--check", action="store_true", help="verify the current state without changing anything"
    )
    p.set_defaults(func=cmd_setup)
