"""The two refusals of the kit: nothing of Apple's, nothing personal.

A kit is published. So before one is written, each of its files is read whole, archives opened, and

- :func:`apple_problems` says why a file could be Apple's: an Apple container (IM4P, IMG4, AEA, DMG,
  APFS, HFS+, dyld cache, Apple Archive, restore image), a Mach-O signed by a team or with a
  certificate, a Mach-O marked as a platform binary, one whose identifier or install name is
  Apple's, a kernel with kexts already in it, a bundle identifier of Apple's, or any Mach-O that
  the kit's list does not name as ours;
- :func:`personal_problems` says what in it points at a person: the home folder of a user, an e-mail
  address, an address of a private network, a private or public SSH key, a password or token header,
  and the words that the caller adds (the name of who builds, the name of the machine).

The kit's list says of each file what it is meant to be. A binary where text is meant is a problem,
so is a file that the list does not have. Both functions return lines, one a problem; none is a
pass.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import io
import plistlib
import re
import struct
import tarfile
import zipfile
from collections.abc import Callable, Iterable, Iterator
from dataclasses import dataclass

TEXT, MACHO, DATA = "text", "mach-o", "data"
KINDS = (TEXT, MACHO, DATA)

MH_MAGIC_64 = b"\xcf\xfa\xed\xfe"
FAT_MAGICS = (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf")
MH_EXECUTE, MH_FILESET = 0x2, 0xC
LC_SEGMENT_64, LC_CODE_SIGNATURE, LC_ID_DYLIB = 0x19, 0x1D, 0xD
CS_EMBEDDED, CS_CODE_DIRECTORY, CS_CMS = 0xFADE0CC0, 0xFADE0C02, 0xFADE0B01

APPLE_IDENTIFIER = re.compile(r"(?i)^com\.apple\.")
SYSTEM_PATH = re.compile(r"^(/usr/lib/|/System/|/usr/libexec/|/usr/bin/|/bin/|/sbin/|/usr/sbin/)")

# (what it is, where the magic is, the magic): a negative place counts from the end
CONTAINERS = (
    ("an Apple Encrypted Archive", 0, b"AEA1"),
    ("an Apple Archive", 0, b"AA01"),
    ("an Apple Archive", 0, b"YAA1"),
    ("an Apple disk image (UDIF)", -512, b"koly"),
    ("an encrypted disk image", 0, b"encrcdsa"),
    ("an APFS container", 32, b"NXSB"),
    ("an HFS+ volume", 1024, b"H+\x00\x04"),
    ("an HFSX volume", 1024, b"HX\x00\x05"),
    ("a dyld shared cache", 0, b"dyld_v1"),
    ("a compressed stream of Apple's (pbzx)", 0, b"pbzx"),
    ("a compressed stream of Apple's (LZFSE)", 0, b"bvx"),
    ("a kernel compressed by Apple", 0, b"complzss"),
    ("an installer package", 0, b"xar!"),
)
IMAGE4 = re.compile(rb"\x16\x04(IM4P|IMG4|IM4M|IM4R)")
MACH_O_INSIDE = re.compile(
    rb"\xcf\xfa\xed\xfe(?:\x0c\x00\x00\x01|\x07\x00\x00\x01).{4}[\x01-\x0c]\x00\x00\x00", re.S
)

HOME = re.compile(rb"/(?:Users|home)/([A-Za-z0-9_][A-Za-z0-9._-]{0,63})")
# folders of these names are examples or the system's own, not a person's
HOME_ALLOWED = {b"Shared", b"NAME", b"name", b"you", b"user", b"runner", b"daemon"}
EMAIL = re.compile(
    rb"(?<![A-Za-z0-9._%+/-])[A-Za-z0-9][A-Za-z0-9._%+-]*@"
    rb"((?:[A-Za-z0-9-]+\.)+(?:com|org|net|edu|gov|io|dev|me|fr|de|uk|eu|ch|info|co|us|jp|ca|name))"
    rb"(?![A-Za-z0-9-])"
)
EMAIL_ALLOWED_DOMAINS = {b"example.com", b"example.org", b"example.net", b"noreply.github.com"}
_OCTET = rb"(?:25[0-5]|2[0-4][0-9]|1[0-9][0-9]|[1-9]?[0-9])"
PRIVATE_ADDRESS = re.compile(
    rb"(?<![0-9.])(?:10\.%(o)s|172\.(?:1[6-9]|2[0-9]|3[01])|192\.168)\.%(o)s\.%(o)s(?![0-9.]*[0-9])"
    % {b"o": _OCTET}
)
SECRETS = (
    ("a private key", re.compile(rb"-----BEGIN (?:[A-Z]+ )*PRIVATE KEY-----")),
    (
        "an SSH public key",
        re.compile(rb"\b(?:ssh-(?:rsa|ed25519|dss)|ecdsa-sha2-\S+) AAAA[\w+/=]{16}"),
    ),
    ("a GitHub token", re.compile(rb"\bgh[pousr]_[A-Za-z0-9]{30,}")),
)


@dataclass(frozen=True)
class Subject:
    """One file of a kit: its path there, what the list says it is, its content."""

    path: str
    kind: str
    content: bytes
    allowed_addresses: frozenset[str] = frozenset()  # published notices that must stay whole


def _problems(
    subject: Subject, check: Callable[[Subject], Iterator[str]], depth: int = 0
) -> list[str]:
    found = [f"{subject.path}: {text}" for text in check(subject)]
    members, error = _members(subject.content)
    if error:
        found.append(f"{subject.path}: {error}")
    if members and depth >= 3:
        return [*found, f"{subject.path}: archives in archives, too deep to be read"]
    for name, content in members:
        inner = Subject(f"{subject.path}!{name}", DATA, content, subject.allowed_addresses)
        found += _problems(inner, check, depth + 1)
    return found


def _members(content: bytes) -> tuple[list[tuple[str, bytes]], str]:
    """The files in an archive, or an error: an archive that cannot be read is not let through."""
    if content[:4] == b"PK\x03\x04":
        try:
            with zipfile.ZipFile(io.BytesIO(content)) as archive:
                files = [i for i in archive.infolist() if not i.is_dir()]
                return [(i.filename, archive.read(i)) for i in files], ""
        except (zipfile.BadZipFile, RuntimeError, NotImplementedError) as error:
            return [], f"an archive that cannot be read ({error})"
    if content[:2] == b"\x1f\x8b" or content[:3] == b"BZh" or content[:6] == b"\xfd7zXZ\x00":
        try:
            with tarfile.open(fileobj=io.BytesIO(content)) as archive:
                return [
                    (member.name, handle.read())
                    for member in archive.getmembers()
                    if member.isfile() and (handle := archive.extractfile(member)) is not None
                ], ""
        except (tarfile.TarError, OSError, EOFError) as error:
            return [], f"a compressed file that is not an archive to look into ({error})"
    return [], ""


# ---- Apple's ----


def apple_problems(subject: Subject) -> list[str]:
    return _problems(subject, _apple)


def _apple(subject: Subject) -> Iterator[str]:
    content = subject.content
    for what, place, magic in CONTAINERS:
        start = place if place >= 0 else len(content) + place
        if start >= 0 and content[start : start + len(magic)] == magic:
            yield what
    if match := IMAGE4.search(content):
        yield f"an Image4 object ({match.group(1).decode()}) at byte {match.start()}"
    if content[:4] == b"PK\x03\x04" and b"BuildManifest.plist" in content:
        yield "a restore image (IPSW)"
    if content[:4] in FAT_MAGICS and len(content) > 8 and content[4:7] == b"\0\0\0":
        yield "a universal Mach-O: a kit holds single-architecture ones"
    if content[:4] == MH_MAGIC_64:
        if subject.kind != MACHO:
            yield "a Mach-O that the list does not name as ours"
        yield from _mach_o(content)
    else:
        if subject.kind == MACHO:
            yield "not a Mach-O, and the list says it is one"
        if match := MACH_O_INSIDE.search(content):
            yield f"a Mach-O inside another file, at byte {match.start()}"
    if subject.kind == TEXT and b"\0" in content:
        yield "binary data where the list says text"
    yield from _plist(content)


def _plist(content: bytes) -> Iterator[str]:
    if content[:8] != b"bplist00" and b"<plist" not in content[:512]:
        return
    try:
        value = plistlib.loads(content)
    except Exception:  # not a property list after all: the other checks have read it
        return
    if isinstance(value, dict):
        for key in ("CFBundleIdentifier", "Label"):
            name = value.get(key)
            if isinstance(name, str) and APPLE_IDENTIFIER.match(name):
                yield f"{key} is Apple's: {name}"


def _mach_o(content: bytes) -> Iterator[str]:
    if len(content) < 32:
        yield "a Mach-O cut short"
        return
    kind, count = struct.unpack_from("<II", content, 12)
    if kind == MH_FILESET:
        yield "a kernel collection (MH_FILESET)"
    place = 32
    for _ in range(count):
        if place + 8 > len(content):
            yield "a Mach-O whose load commands are cut short"
            return
        command, size = struct.unpack_from("<II", content, place)
        if size < 8:
            yield "a Mach-O with a broken load command"
            return
        if command == LC_ID_DYLIB:
            offset = struct.unpack_from("<I", content, place + 8)[0]
            name = content[place + offset : place + size].split(b"\0")[0].decode("utf-8", "replace")
            if SYSTEM_PATH.match(name) and not name.startswith("/usr/local/"):
                yield f"the install name is a system library's: {name}"
        elif command == LC_SEGMENT_64:
            segment = content[place + 8 : place + 24].rstrip(b"\0")
            in_file = struct.unpack_from("<Q", content, place + 48)[0]
            if segment == b"__PRELINK_TEXT" and in_file:
                yield "a kernel with kexts already in it (__PRELINK_TEXT)"
        elif command == LC_CODE_SIGNATURE:
            start, length = struct.unpack_from("<II", content, place + 8)
            yield from _signature(content[start : start + length])
        place += size


def _signature(blob: bytes) -> Iterator[str]:
    if len(blob) < 12 or struct.unpack_from(">I", blob)[0] != CS_EMBEDDED:
        yield "a code signature that cannot be read"
        return
    count = struct.unpack_from(">I", blob, 8)[0]
    for index in range(min(count, 64)):
        if 12 + index * 8 + 8 > len(blob):
            yield "a code signature cut short"
            return
        start = struct.unpack_from(">II", blob, 12 + index * 8)[1]
        if start + 8 > len(blob):
            yield "a code signature cut short"
            return
        magic, length = struct.unpack_from(">II", blob, start)
        if magic == CS_CMS and length > 8:
            yield "signed with a certificate: ours are signed ad hoc"
        if magic != CS_CODE_DIRECTORY or length < 44:
            continue
        directory = blob[start : start + length]
        version = struct.unpack_from(">I", directory, 8)[0]
        identifier = _text(directory, struct.unpack_from(">I", directory, 20)[0])
        if APPLE_IDENTIFIER.match(identifier):
            yield f"the signature's identifier is Apple's: {identifier}"
        if directory[38]:
            yield f"marked as a program of Apple's platform ({directory[38]})"
        if version >= 0x20200 and len(directory) >= 52:
            team = struct.unpack_from(">I", directory, 48)[0]
            if team:
                yield f"signed by the team {_text(directory, team)}"


def _text(blob: bytes, start: int) -> str:
    return blob[start:].split(b"\0", 1)[0].decode("utf-8", "replace")


# ---- personal ----


def personal_problems(subject: Subject, words: Iterable[str] = ()) -> list[str]:
    patterns = [
        (
            word,
            re.compile(rb"(?i)(?<![A-Za-z0-9])" + re.escape(word.encode()) + rb"(?![A-Za-z0-9])"),
        )
        for word in words
        if len(word) >= 3
    ]

    def check(inner: Subject) -> Iterator[str]:
        name = Subject(inner.path, inner.kind, inner.path.encode(), inner.allowed_addresses)
        yield from _personal(name, patterns)
        yield from _personal(inner, patterns)

    return _problems(subject, check)


def _personal(subject: Subject, words: list[tuple[str, re.Pattern[bytes]]]) -> Iterator[str]:
    content = subject.content
    homes = {match.group(0) for match in HOME.finditer(content) if match[1] not in HOME_ALLOWED}
    yield from _few("the home folder of a user", homes)
    mails = {
        match.group(0)
        for match in EMAIL.finditer(content)
        if match.group(1).lower() not in EMAIL_ALLOWED_DOMAINS
        and match.group(0).decode() not in subject.allowed_addresses
    }
    yield from _few("an e-mail address", mails)
    yield from _few("an address of a private network", set(PRIVATE_ADDRESS.findall(content)))
    for what, pattern in SECRETS:
        if pattern.search(content):
            yield what
    for word, pattern in words:
        if pattern.search(content):
            yield f"the word {word!r}"


def _few(what: str, found: set[bytes]) -> Iterator[str]:
    if found:
        first = sorted(found)[0].decode("utf-8", "replace")
        more = f" and {len(found) - 1} more" if len(found) > 1 else ""
        yield f"{what}: {first}{more}"
