"""What the Pi's firmware loads: the kernel with Apple's kexts, the trust cache, the two payloads.

The kernel and the kext of the kit are ours. Apple's kexts come from the user's own restore image:
its kernel collection is opened here, the kexts that macOS needs are joined to our kernel
(``tools.prelink``), and Apple's trust caches are merged with one of our own programs
(``tools.trustcache``). A payload (``tools.payload``) carries the result, the device tree of the
Pi, the boot line of a profile and the identifiers of the disk's volumes.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import contextlib
import ctypes
import importlib.util
import io
import json
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path

from tools.installer import py39  # noqa: F401 -- before the tools
from tools.installer.common import EXIT_CHECK, EXIT_USAGE, InstallError, sha256_file

COMPRESSION_LZFSE = 0x801
MH_MAGIC_64 = b"\xcf\xfa\xed\xfe"

# the memory map of a payload on the Pi 5 (docs/network-boot.md, docs/facts.md)
PHYS_BASE = 0x03000000
PAYLOAD_CAP = 0x08000000  # PAYLOAD_MAX_SIZE of the kit's loader
MAX_VNODES = 132096


@dataclass(frozen=True)
class Profile:
    """A way to start: a line of ``configs/macos-27/profiles`` and what goes with it."""

    name: str
    line: str
    sip_off: int  # /chosen/asmb/lp-sip0: 2 lifts the protection of the file system
    payload: str  # the file's name on BOOT
    about: str


# The two have the same line. Until 2026-12-28 the first was the lab's ``daily``, "everyday", where
# stand-ins answer for Apple's Sandbox and AMFI: macOS kept the Wi-Fi off in it, and the folders
# that it made there were refused to their own programs in the other one (m27-ssd-14, m27-ssd-16).
PROFILES = {
    "open": Profile(
        "open",
        "strict",
        2,
        "payload.bin",
        "Apple's own Sandbox and AMFI; the system's files may be written, to add something there",
    ),
    "strict": Profile(
        "strict",
        "strict",
        0,
        "payload-strict.bin",
        "Apple's own Sandbox, AMFI and System Integrity Protection; a start is slower",
    ),
}
# what only measures or logs: taken out when a line needs room for a user's choice
MEASURES = ("dtvfbcost", "dtvmetal_stats", "dtvmetal_stderr", "dtvcrash")


# ---- Apple's kernel collection ----


def _der(blob: bytes, at: int) -> tuple[int, int, int]:
    """(tag, start of the content, its length) of the DER element at ``at``."""
    tag, length = blob[at], blob[at + 1]
    at += 2
    if length & 0x80:
        count = length & 0x7F
        length = int.from_bytes(blob[at : at + count], "big")
        at += count
    return tag, at, length


def open_im4p(blob: bytes) -> bytes:
    """The content of an IM4P, decompressed with macOS's own library when it is LZFSE."""
    try:
        tag, at, length = _der(blob, 0)
        end = at + length
        parts = []
        while at < end:
            _, start, size = _der(blob, at)
            parts.append(blob[start : start + size])
            at = start + size
    except IndexError:
        tag, parts = 0, []
    if tag != 0x30 or len(parts) < 4 or parts[0] != b"IM4P":
        raise InstallError("the kernel of the restore image is not an IM4P", code=EXIT_CHECK)
    content = parts[3]
    if content[:3] != b"bvx":
        return content
    library = ctypes.CDLL("/usr/lib/libcompression.dylib")
    library.compression_decode_buffer.restype = ctypes.c_size_t
    library.compression_decode_buffer.argtypes = [
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.c_void_p,
        ctypes.c_int,
    ]
    room = 256 << 20
    target = ctypes.create_string_buffer(room)
    got = library.compression_decode_buffer(
        target, room, content, len(content), None, COMPRESSION_LZFSE
    )
    if got in (0, room):
        raise InstallError("Apple's kernel collection does not decompress", code=EXIT_CHECK)
    return ctypes.string_at(target, got)


def open_collection(kit: Path, member: bytes, out: Path) -> None:
    """Write the kernel collection of a restore image, and check that it is the one we know."""
    content = open_im4p(member)
    if content[:4] != MH_MAGIC_64:
        raise InstallError("Apple's kernel collection is not a Mach-O", code=EXIT_CHECK)
    out.write_bytes(content)
    check_collection(kit, out)


def _settings(kit: Path) -> dict:
    return json.loads((kit / "kernel" / "prelink.json").read_text(encoding="utf-8"))


def check_collection(kit: Path, collection: Path) -> None:
    if sha256_file(collection) != _settings(kit)["collection"]["sha256"]:
        raise InstallError(
            f"{collection} is not the kernel collection that this kit's kext was linked for",
            hint="use the restore image that the kit names (./darwin-pi5-install doctor)",
            code=EXIT_CHECK,
        )


# ---- the repository's tools, called as their command lines are ----


def _tool(main: Callable[[list[str]], int], arguments: Sequence[object], what: str) -> str:
    """Run one of the tools in this process; its messages are shown only when it refuses."""
    output, errors = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
        try:
            code = main([str(argument) for argument in arguments])
        except SystemExit as stop:
            code = stop.code if isinstance(stop.code, int) else 1
        except (ValueError, OSError) as error:
            code = 1
            print(error, file=errors)
    if code:
        lines = (errors.getvalue() or output.getvalue()).strip().splitlines()
        raise InstallError(f"{what} failed:\n  " + "\n  ".join(lines[-8:]), code=EXIT_CHECK)
    return output.getvalue()


def prelink(kit: Path, collection: Path, out: Path) -> None:
    """Join Apple's kexts, and ours, to our kernel."""
    from tools.prelink.__main__ import main

    folder = kit / "kernel"
    arguments: list[object] = ["--kernel", folder / "kernel"]
    arguments += ["--kernel-symbols", folder / "kernel.symbols", "--collection", collection]
    arguments += _settings(kit)["arguments"]
    arguments += ["--external-plist", folder / "DtvGraphics.plist"]
    arguments += ["--external-kext", folder / "DtvGraphics"]
    arguments += ["--output", out, "--report", out.with_name(out.name + ".json"), "--quiet"]
    _tool(main, arguments, "joining Apple's kexts to the kernel")


def trust_cache(apple: Sequence[Path], ours: Sequence[Path], out: Path) -> None:
    """The programs that the kernel may take as part of the system: Apple's list, and ours."""
    from tools.trustcache.trustcache import main

    arguments: list[object] = ["build", "--keep-constraints", "--out", out]
    for path in apple:
        arguments += ["--apple", path]
    for path in ours:
        arguments += ["--macho", path]
    _tool(main, arguments, "making the trust cache")


# ---- the payloads ----


@dataclass(frozen=True)
class BootLine:
    """The boot line, and the arguments that go beside it, for the kernel alone."""

    line: str
    kernel: str = ""


@dataclass(frozen=True)
class DiskIdentity:
    """The volumes a payload names."""

    system: str
    preboot: str
    group: str


def boot_line(
    profile: Profile,
    *,
    local_network: bool = False,
    second_screen: bool = False,
    split: bool = False,
) -> BootLine:
    """The profile's arguments with the user's choices.

    A kernel that reads ``/chosen/dtv-kernel-args`` gets those that only it looks at there
    (``split``). For another one everything is on one line, and what only measures makes room when
    the line is over the 1,023 bytes that the kernel takes.
    """
    from tools.bootline import (
        BOOT_LINE_MAX,
        BootlineError,
        apply_edits,
        load_profile,
        render_arguments,
        split_arguments,
    )

    settings = ["dtvnet_open=0"] if local_network else []
    settings += ["dtvscreen2=1"] if second_screen else []
    kernel: list = []
    try:
        arguments = apply_edits(load_profile(profile.line), settings, [], [])
        if split:
            arguments, kernel = split_arguments(arguments)
        names = {argument.name for argument in arguments}
        for name in MEASURES:
            if len(render_arguments(arguments)) <= BOOT_LINE_MAX:
                break
            if name in names:
                arguments = apply_edits(arguments, [], [name], [])
    except BootlineError as error:
        raise InstallError(f"the boot line: {error}", code=EXIT_USAGE) from None
    line = render_arguments(arguments)
    if len(line) > BOOT_LINE_MAX:
        raise InstallError(
            f"the boot line has {len(line)} bytes and the kernel takes {BOOT_LINE_MAX}",
            code=EXIT_USAGE,
        )
    return BootLine(line, render_arguments(kernel))


def has_feature(manifest: Mapping[str, object], part: str, feature: str) -> bool:
    """What the maker of the kit saw in its kernel or its loader."""
    said = manifest.get(part)
    return feature in (said.get("features", []) if isinstance(said, dict) else [])


def can_compress(manifest: Mapping[str, object]) -> bool:
    """Whether the kit's loader takes a compressed payload, and the kit's packer makes one."""
    known = importlib.util.find_spec("tools.payload.lz4") is not None
    return has_feature(manifest, "loader", "compressed-payload") and known


def make_payload(
    out: Path,
    *,
    kernel: Path,
    cache: Path,
    line: BootLine,
    sip_off: int,
    disk: DiskIdentity,
    firmware: Mapping[str, Path] | None = None,
    blobs: Mapping[str, Path] | None = None,
    compress: bool = False,
    when: int | None = None,
) -> None:
    """Pack a payload for the board. The arguments are the bench's (docs/installer-factory.md)."""
    from tools.payload.payload import main

    arguments: list[object] = ["pack", "--board", "pi5", "--kernel", kernel, "--out", out]
    arguments += ["--phys-base", hex(PHYS_BASE), "--upper-bank", "--pcie-brcm"]
    arguments += ["--machine-identifier", "--sleep-disabled", "--max-vnodes", MAX_VNODES]
    arguments += ["--utc-time", "now" if when is None else when]
    arguments += ["--boot-uuid", disk.group, "--root-volume-uuid", disk.system]
    arguments += ["--preboot-volume-uuid", disk.preboot, "--apfs-route"]
    arguments += ["--lp-sip0", sip_off, "--lp-sip1", 1, "--trust-cache", cache]
    for name, path in (firmware or {}).items():
        arguments += ["--blob", f"{name}={path}"]
        if name.endswith("-bt"):
            arguments.append("--bluetooth")  # the chip's port, in the kernel's device tree
    for name, path in (blobs or {}).items():
        arguments += ["--blob", f"{name}={path}"]
    arguments += ["--cmdline", line.line]
    if line.kernel:
        arguments += ["--kernel-args", line.kernel]
    _tool(main, arguments, f"packing {out.name}")
    if out.stat().st_size > PAYLOAD_CAP:
        raise InstallError(f"{out.name} is larger than the loader takes", code=EXIT_CHECK)
    if compress:
        whole = out.with_name(out.name + ".whole")
        out.replace(whole)
        _tool(main, ["compress", whole, out], f"compressing {out.name}")
        whole.unlink()
