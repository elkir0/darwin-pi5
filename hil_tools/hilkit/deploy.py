"""hil-deploy: publish a netboot set (or one file) into the PiKVM TFTP root.

This is the only deploy path today: TFTP over the direct Ethernet link. The
PiKVM root filesystem is read-only, so each deploy switches it to rw for the
copy and back to ro. Nothing is ever written to the Pi 5 SD card.

    hil-deploy build/netboot/darwintv            # whole tree
    hil-deploy build/netboot/darwintv/kernel8.img  # one file, replaced atomically
    hil-deploy --fetch-firmware build/netboot/darwintv   # DTB, from the Pi 5 SD card
    hil-deploy --empty                     # wipe the TFTP root: leaves the bench neutral
    hil-deploy status [--log N]
"""

from __future__ import annotations

import argparse
import hashlib
import io
import re
import shlex
import tarfile
from collections.abc import Callable
from pathlib import Path

from . import ssh
from .config import REPO_DIR, HilError, load_config

SAFE_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
SAFE_ROOT = re.compile(r"^/[A-Za-z0-9._/-]+$")
IGNORED = {".DS_Store"}
# Copied from the Pi 5 SD card (read-only there) by --fetch-firmware. On the
# Pi 5 the boot firmware and the default armstub live in the EEPROM, so the
# TFTP tree needs neither boot.img2712/fw_2712.img nor any pieeprom/recovery
# file: never put those on the TFTP root, the bootloader would flash them.
FIRMWARE_FILES = ["bcm2712-rpi-5-b.dtb"]
DEFAULT_SET = REPO_DIR / "build" / "netboot" / "darwintv"
Say = Callable[[str], None]


def _root(cfg: dict[str, str]) -> str:
    root = cfg["HIL_TFTP_ROOT"].rstrip("/")
    if not SAFE_ROOT.match(root) or root in ("", "/"):
        raise HilError(f"refusing TFTP root {root!r}")
    return root


def _local_hashes(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    for f in sorted(path.rglob("*")):
        if (
            f.is_file()
            and not f.is_symlink()
            and f.name not in IGNORED
            and not f.name.startswith("._")
        ):
            out[str(f.relative_to(path))] = hashlib.sha256(f.read_bytes()).hexdigest()
    return out


def _verify(cfg: dict[str, str], root: str, local: dict[str, str], say: Say) -> None:
    names = " ".join(shlex.quote(n) for n in local)
    cp = ssh.pikvm(cfg, f"cd {root} && rm -f .stage && sha256sum {names}")
    remote = {}
    for line in cp.stdout.splitlines():
        digest, _sep, name = line.partition("  ")
        remote[name.lstrip("*")] = digest
    bad = [n for n, d in local.items() if remote.get(n) != d]
    if bad:
        raise HilError(f"checksum mismatch after deploy: {', '.join(bad)}")
    say(f"verified {len(local)} file(s) in {root} on the PiKVM")


def push_dir(cfg: dict[str, str], src: Path, say: Say) -> dict[str, str]:
    root = _root(cfg)
    local = _local_hashes(src)
    if not local:
        raise HilError(f"{src} is empty")
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tar:
        for name in local:
            tar.add(src / name, arcname=name, recursive=False)
    script = f"""set -e
rw >/dev/null
mkdir -p {root}/.stage
rm -rf {root}/.stage
mkdir {root}/.stage
tar -x -C {root}/.stage --no-same-owner
chmod -R a+rX {root}/.stage
shopt -s dotglob
for f in {root}/.stage/*; do rm -rf "{root}/$(basename "$f")"; mv -f "$f" {root}/; done
rmdir {root}/.stage
sync
ro >/dev/null
"""
    ssh.pikvm(cfg, "bash -c " + shlex.quote(script), stdin=buf.getvalue(), timeout=180, binary=True)
    _verify(cfg, root, local, say)
    return local


def push_file(cfg: dict[str, str], src: Path, say: Say) -> None:
    root = _root(cfg)
    name = src.name
    if not SAFE_NAME.match(name):
        raise HilError(f"unsupported file name {name!r}")
    script = f"""set -e
rw >/dev/null
mkdir -p {root}
cat > {root}/.incoming
chmod a+r {root}/.incoming
mv -f {root}/.incoming {root}/{name}
sync
ro >/dev/null
"""
    ssh.pikvm(
        cfg, "bash -c " + shlex.quote(script), stdin=src.read_bytes(), timeout=120, binary=True
    )
    _verify(cfg, root, {name: hashlib.sha256(src.read_bytes()).hexdigest()}, say)


def empty_root(cfg: dict[str, str], say: Say) -> int:
    """Wipe the TFTP root, root excepted; return 1 if anything survived, 0 otherwise."""
    root = _root(cfg)
    # One script, like push_dir: rw before, ro after, and ro once more through the
    # EXIT trap if anything fails in between, so the filesystem is never left rw.
    # `find -delete` never follows symlinks and never lets a name through the
    # shell: a hostile entry is unlinked as a link and cannot escape the root.
    script = f"""set -e
rw >/dev/null
trap 'ro >/dev/null' EXIT
find {root} -mindepth 1 -delete
sync
ro >/dev/null
trap - EXIT
find {root} -mindepth 1 -print | sort
"""
    cp = ssh.pikvm(cfg, "bash -c " + shlex.quote(script), timeout=120)
    left = [line for line in cp.stdout.splitlines() if line.strip()]
    if left:
        say(f"TFTP root {root} is NOT empty after the wipe:\n" + "\n".join(left))
        return 1
    say(f"TFTP root {root} is empty: no kernel8.img left for the Pi 5 EEPROM to netboot")
    return 0


def fetch_firmware(cfg: dict[str, str], dest: Path, say: Say) -> None:
    """Copy the Raspberry Pi boot firmware from the Pi 5 SD card (read-only there)."""
    dest.mkdir(parents=True, exist_ok=True)
    for name in FIRMWARE_FILES:
        cp = ssh.pi5(cfg, f"sudo -n cat /boot/firmware/{name}", binary=True, timeout=90)
        if cp is None or cp.returncode != 0 or len(cp.stdout) < 64:
            say(f"warning: {name} not read from the SD card (Pi 5 SD OS up?)")
            continue
        (dest / name).write_bytes(cp.stdout)
        say(f"{name}: {len(cp.stdout)} bytes from the Pi 5 SD card")


def status(cfg: dict[str, str], say: Say, log: int) -> None:
    root = _root(cfg)
    cp = ssh.pikvm(
        cfg,
        f"ls -la {root} 2>&1 | tail -n +2; echo ---; "
        f"ip -4 -br addr show {cfg['HIL_IFACE']} | tr -s ' '",
    )
    for line in cp.stdout.splitlines():
        say(line)
    unit = "darwintv-netboot.service"
    cp = ssh.pikvm(cfg, f"systemctl is-active {unit}; systemctl is-enabled {unit}")
    say(f"darwintv-netboot.service: {', '.join(cp.stdout.split())}")
    if log:
        cp = ssh.pikvm(
            cfg, f"journalctl -u darwintv-netboot.service -n {int(log)} --no-pager -o cat"
        )
        say(f"--- last {log} dnsmasq lines ---\n{cp.stdout.rstrip()}")


def deploy(cfg: dict[str, str], artifact: Path, say: Say) -> int:
    if artifact.is_dir():
        files = push_dir(cfg, artifact, say)
        size = sum((artifact / n).stat().st_size for n in files) // 1024
        say(f"deployed {artifact} ({len(files)} files, {size} KiB)")
    elif artifact.is_file():
        push_file(cfg, artifact, say)
        say(f"deployed {artifact} ({artifact.stat().st_size} bytes)")
    else:
        raise HilError(f"{artifact} does not exist (build it first, e.g. make netboot)")
    return 0


def cmd_deploy(args: argparse.Namespace) -> int:
    cfg = load_config()

    def say(msg: str) -> None:
        print(f"[hil-deploy] {msg}", flush=True)

    if args.empty:
        return empty_root(cfg, say)
    if args.artifact == "status":
        status(cfg, say, args.log)
        return 0
    if args.fetch_firmware:
        fetch_firmware(cfg, args.fetch_firmware, say)
        return 0
    return deploy(cfg, Path(args.artifact).expanduser().resolve(), say)


def add_parser(sub: argparse._SubParsersAction) -> None:  # noqa: SLF001
    p = sub.add_parser("deploy", help="publish files into the PiKVM TFTP root")
    one_target = p.add_mutually_exclusive_group()
    one_target.add_argument(
        "artifact",
        nargs="?",
        default=str(DEFAULT_SET),
        help="directory or file (default: the make netboot tree)",
    )
    one_target.add_argument(
        "--empty",
        action="store_true",
        help="remove every entry of the TFTP root; this is what leaves the bench neutral",
    )
    one_target.add_argument(
        "--fetch-firmware",
        type=Path,
        metavar="DIR",
        help="copy the Pi boot firmware from the Pi 5 SD card into DIR",
    )
    p.add_argument(
        "--log",
        type=int,
        default=0,
        metavar="N",
        help="with status: show the last N dnsmasq log lines",
    )
    p.set_defaults(func=cmd_deploy)
