"""Small Mach-O files and property lists for the tests of the installer. Nothing of Apple's."""

from __future__ import annotations

import plistlib
import struct

MH_EXECUTE, MH_BUNDLE, MH_FILESET = 2, 8, 12


def _directory(identifier: str, team: str, platform: int) -> bytes:
    name = identifier.encode() + b"\0"
    team_name = team.encode() + b"\0" if team else b""
    fixed = bytearray(88)
    size = len(fixed) + len(name) + len(team_name)
    struct.pack_into(">IIII", fixed, 0, 0xFADE0C02, size, 0x20400, 0x2)
    struct.pack_into(">I", fixed, 20, len(fixed))
    fixed[36], fixed[37], fixed[38], fixed[39] = 32, 2, platform, 14
    struct.pack_into(">I", fixed, 48, len(fixed) + len(name) if team else 0)
    return bytes(fixed) + name + team_name


def signature(
    identifier: str, *, team: str = "", platform: int = 0, certificate: bytes = b""
) -> bytes:
    """An embedded signature: ad hoc unless a certificate is given."""
    directory = _directory(identifier, team, platform)
    cms = struct.pack(">II", 0xFADE0B01, 8 + len(certificate)) + certificate
    first = 12 + 2 * 8
    index = struct.pack(">IIII", 0, first, 0x10000, first + len(directory))
    size = first + len(directory) + len(cms)
    return struct.pack(">III", 0xFADE0CC0, size, 2) + index + directory + cms


def mach_o(
    *,
    kind: int = MH_EXECUTE,
    text: bytes = b"",
    signed: bytes = b"",
    install_name: str = "",
    prelinked: bool = False,
) -> bytes:
    """A 64-bit arm64 Mach-O with the load commands that the checks read."""
    commands = []
    if prelinked:
        segment = struct.pack(
            "<II16sQQQQIIII", 0x19, 72, b"__PRELINK_TEXT", 0, 64, 0, 64, 5, 5, 0, 0
        )
        commands.append(segment)
    if install_name:
        name = install_name.encode() + b"\0"
        size = -(-(24 + len(name)) // 8) * 8
        commands.append((struct.pack("<IIIIII", 0xD, size, 24, 0, 0, 0) + name).ljust(size, b"\0"))
    size = sum(map(len, commands)) + (16 if signed else 0)
    start = 32 + size + len(text)
    if signed:
        commands.append(struct.pack("<IIII", 0x1D, 16, start, len(signed)))
    header = struct.pack(
        "<4sIIIIIII", b"\xcf\xfa\xed\xfe", 0x0100000C, 0, kind, len(commands), size, 0, 0
    )
    return header + b"".join(commands) + text + signed


def info_plist(identifier: str) -> bytes:
    return plistlib.dumps({"CFBundleIdentifier": identifier})
