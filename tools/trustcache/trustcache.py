"""Decode Apple trust caches and merge them with local Mach-O CDHashes.

XNU reads the static trust cache container from ``/chosen/memory-map/TrustCache``
in ``load_static_trust_cache()`` (``bsd/kern/kern_trustcache.c``)::

    trust_cache_offsets_t = { u32 num_caches, u32 offsets[num_caches] }

Each offset points to a packed trust cache module whose format is defined in
``TrustCache/RawTypes.h``:

- version 0: 24-byte header ``<I16sI`` + 20-byte entries ``cdhash[20]``
- version 1: 24-byte header ``<I16sI`` + 22-byte entries ``cdhash[20], hash_type, flags``
- version 2: 24-byte header ``<I16sI`` + 24-byte entries
  ``cdhash[20], hash_type, flags, constraint_category, reserved``

On a RELEASE kernel, external modules past the static slot(s) are treated as
``kTCTypeEngineering`` and skipped. Merging every Apple cache and every local
binary into a single sorted, de-duplicated version-2 module at index 0 guarantees
the kernel loads all of them as static platform trust.

Upstream: onepluspad-2pro-macos 5c7882b image/apple_trust.py (BSD-2-Clause-Patent)
Upstream: onepluspad-2pro-macos 5c7882b image/trust_gate.py (BSD-2-Clause-Patent)
Upstream: ProjectMalum fbeba67 malum-xlate/malum_pack.py (MIT)
Upstream: ProjectMalum fbeba67 _open-prs/pr13_malum_pack.py (MIT)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
import uuid
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

CDHASH_SIZE = 20
UUID_SIZE = 16
MODULE_HEADER_SIZE = 24
MAX_VERSION = 2
ENTRY_SIZES: dict[int, int] = {0: 20, 1: 22, 2: 24}

# Mach-O / FAT / CodeSignature constants.
MH_MAGIC = 0xFEEDFACE
MH_CIGAM = 0xCEFAEDFE
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
LC_CODE_SIGNATURE = 0x1D

SUPERBLOB_MAGIC = 0xFADE0CC0
CODEDIRECTORY_MAGIC = 0xFADE0C02

# CodeDirectory hashType -> hashlib algorithm name and display name.
# Type 3 is SHA-256 truncated to 20 bytes; trust-cache CDHashes are always 20 bytes.
HASH_ALGORITHMS: dict[int, str] = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}
HASH_NAMES: dict[int, str] = {1: "sha1", 2: "sha256", 3: "sha256-truncated", 4: "sha384"}
# XNU prefers SHA-384 over SHA-256 over SHA-256-truncated over SHA-1.
HASH_RANK: dict[int, int] = {1: 1, 3: 2, 2: 3, 4: 4}


@dataclass(frozen=True)
class TrustCacheEntry:
    """One entry in a trust cache module."""

    cdhash: bytes
    hash_type: int
    flags: int = 0
    constraint_category: int = 0
    reserved: int = 0

    def __post_init__(self) -> None:
        if len(self.cdhash) != CDHASH_SIZE:
            raise ValueError(f"CDHash must be {CDHASH_SIZE} bytes, got {len(self.cdhash)}")
        for field_name, val in (
            ("hash_type", self.hash_type),
            ("flags", self.flags),
            ("constraint_category", self.constraint_category),
            ("reserved", self.reserved),
        ):
            if not 0 <= val <= 0xFF:
                raise ValueError(f"{field_name} out of byte range: {val}")


@dataclass(frozen=True)
class TrustCacheModule:
    """One decoded trust cache module (version 0, 1 or 2)."""

    version: int
    uuid: bytes
    entries: tuple[TrustCacheEntry, ...]
    im4p_tag: str | None = None

    def __post_init__(self) -> None:
        if self.version not in ENTRY_SIZES:
            raise ValueError(f"unsupported trust cache version {self.version}")
        if len(self.uuid) != UUID_SIZE:
            raise ValueError(f"module UUID must be {UUID_SIZE} bytes, got {len(self.uuid)}")

    @property
    def uuid_str(self) -> str:
        return str(uuid.UUID(bytes=self.uuid))


@dataclass(frozen=True)
class BuildReport:
    """Summary of a merged static trust cache build."""

    version: int
    uuid: str
    total_entries: int
    duplicates_dropped: int
    constraints_cleared: int
    size_bytes: int
    sources: tuple[dict[str, object], ...]

    def to_dict(self) -> dict[str, object]:
        return {
            "version": self.version,
            "uuid": self.uuid,
            "total_entries": self.total_entries,
            "duplicates_dropped": self.duplicates_dropped,
            "constraints_cleared": self.constraints_cleared,
            "size_bytes": self.size_bytes,
            "sources": list(self.sources),
        }


def _der_tlv(blob: bytes, offset: int) -> tuple[int, int, int]:
    """Read one DER tag-length-value item starting at ``offset``."""
    if offset + 2 > len(blob):
        raise ValueError("truncated DER header")
    tag = blob[offset]
    length = blob[offset + 1]
    pos = offset + 2
    if length & 0x80:
        nbytes = length & 0x7F
        if not 1 <= nbytes <= 4 or pos + nbytes > len(blob):
            raise ValueError("invalid DER length encoding")
        length = int.from_bytes(blob[pos : pos + nbytes], "big")
        pos += nbytes
    end = pos + length
    if end > len(blob):
        raise ValueError("truncated DER value")
    return tag, pos, end


def _parse_der_sequence(blob: bytes, offset: int = 0) -> tuple[list[tuple[int, bytes]], int]:
    tag, pos, end = _der_tlv(blob, offset)
    if tag != 0x30:
        raise ValueError(f"expected DER SEQUENCE (0x30), got {tag:#x}")
    items: list[tuple[int, bytes]] = []
    while pos < end:
        item_tag, start, item_end = _der_tlv(blob, pos)
        items.append((item_tag, blob[start:item_end]))
        pos = item_end
    return items, end


def unwrap_im4p(data: bytes) -> tuple[bytes, str | None]:
    """Unwrap an IM4P (or IMG4 containing IM4P) trust cache, or return bare bytes.

    Returns ``(payload_bytes, im4p_fourcc_or_none)``.
    """
    if not data or data[0] != 0x30:
        return data, None

    items, end = _parse_der_sequence(data, 0)
    if end != len(data) or not items:
        raise ValueError("malformed DER wrapper around trust cache")

    # IMG4 wrapper: SEQUENCE { IA5String "IMG4", SEQUENCE (IM4P), ... }
    if items[0] == (0x16, b"IMG4"):
        if len(items) < 2 or items[1][0] != 0x30:
            raise ValueError("IMG4 container has no nested IM4P sequence")
        # Rebuild the nested SEQUENCE header or parse directly from its raw bytes inside data.
        _, inner_pos, _ = _der_tlv(data, 0)
        _, _, after_magic = _der_tlv(data, inner_pos)
        items, _ = _parse_der_sequence(data, after_magic)

    if len(items) < 4 or items[0] != (0x16, b"IM4P"):
        raise ValueError("DER container is not an IM4P trust cache")
    if items[1][0] != 0x16 or items[3][0] != 0x04:
        raise ValueError("IM4P trust cache lacks tag or payload octet string")
    tag = items[1][1].decode("ascii", errors="replace")
    return items[3][1], tag


def parse_module(data: bytes, *, im4p_tag: str | None = None) -> TrustCacheModule:
    """Decode one raw trust cache module (version 0, 1 or 2)."""
    if len(data) < MODULE_HEADER_SIZE:
        raise ValueError(f"trust cache module too short ({len(data)} bytes)")
    version, raw_uuid, count = struct.unpack_from("<I16sI", data, 0)
    if version not in ENTRY_SIZES:
        raise ValueError(f"unsupported trust cache version {version}")
    entry_size = ENTRY_SIZES[version]
    expected_size = MODULE_HEADER_SIZE + count * entry_size
    if len(data) != expected_size:
        raise ValueError(
            f"trust cache v{version} length mismatch: {len(data)} bytes for {count} entries "
            f"(expected {expected_size})"
        )

    entries: list[TrustCacheEntry] = []
    pos = MODULE_HEADER_SIZE
    for _ in range(count):
        cdhash = data[pos : pos + CDHASH_SIZE]
        if version == 0:
            entries.append(TrustCacheEntry(cdhash=cdhash, hash_type=0))
        elif version == 1:
            entries.append(
                TrustCacheEntry(
                    cdhash=cdhash,
                    hash_type=data[pos + 20],
                    flags=data[pos + 21],
                )
            )
        else:
            entries.append(
                TrustCacheEntry(
                    cdhash=cdhash,
                    hash_type=data[pos + 20],
                    flags=data[pos + 21],
                    constraint_category=data[pos + 22],
                    reserved=data[pos + 23],
                )
            )
        pos += entry_size
    return TrustCacheModule(
        version=version,
        uuid=raw_uuid,
        entries=tuple(entries),
        im4p_tag=im4p_tag,
    )


def _parse_module_prefix(data: bytes) -> TrustCacheModule:
    """Decode a module from a container slice that may carry trailing zero alignment bytes."""
    if len(data) < MODULE_HEADER_SIZE:
        raise ValueError(f"trust cache module too short ({len(data)} bytes)")
    version, _, count = struct.unpack_from("<I16sI", data, 0)
    if version not in ENTRY_SIZES:
        raise ValueError(f"unsupported trust cache version {version}")
    expected_size = MODULE_HEADER_SIZE + count * ENTRY_SIZES[version]
    if expected_size > len(data):
        raise ValueError(
            f"trust cache v{version} truncated: need {expected_size} bytes, have {len(data)}"
        )
    if any(data[expected_size:]):
        raise ValueError("unexpected non-zero trailing bytes after trust cache module")
    return parse_module(data[:expected_size])


def parse_container(data: bytes) -> list[TrustCacheModule]:
    """Decode a ``trust_cache_offsets_t`` container as XNU reads from ``TrustCache``."""
    if len(data) < 8:
        raise ValueError("trust cache container is truncated")
    (num_caches,) = struct.unpack_from("<I", data, 0)
    header_size = 4 + 4 * num_caches
    if num_caches == 0 or header_size > len(data):
        raise ValueError(f"invalid trust cache module count {num_caches}")
    offsets = struct.unpack_from(f"<{num_caches}I", data, 4)
    if offsets[0] < header_size:
        raise ValueError("first trust cache module overlaps offset table")
    for prev, cur in zip(offsets, offsets[1:], strict=False):
        if cur <= prev:
            raise ValueError("trust cache module offsets are not strictly increasing")
    if offsets[-1] >= len(data):
        raise ValueError("trust cache module offset points past end of container")

    bounds = [*offsets[1:], len(data)]
    return [
        _parse_module_prefix(data[start:end]) for start, end in zip(offsets, bounds, strict=True)
    ]


def decode_trustcache(data: bytes) -> list[TrustCacheModule]:
    """Decode an IM4P/IMG4 trust cache, a bare module or a serialized container."""
    payload, tag = unwrap_im4p(data)
    if tag is not None:
        return [parse_module(payload, im4p_tag=tag)]

    # Bare bytes may be either a trust_cache_offsets_t container or a single module.
    # Try the container layout first when its header looks structurally plausible.
    if len(payload) >= 8:
        num_caches, first_off = struct.unpack_from("<II", payload, 0)
        if num_caches >= 1 and 4 + 4 * num_caches <= first_off < len(payload):
            try:
                return parse_container(payload)
            except ValueError:
                pass
    return [parse_module(payload)]


def serialize_module(module: TrustCacheModule) -> bytes:
    """Serialize one trust cache module to its packed on-disk/in-memory representation."""
    entry_size = ENTRY_SIZES[module.version]
    out = bytearray(MODULE_HEADER_SIZE + len(module.entries) * entry_size)
    struct.pack_into("<I16sI", out, 0, module.version, module.uuid, len(module.entries))
    pos = MODULE_HEADER_SIZE
    for entry in module.entries:
        out[pos : pos + CDHASH_SIZE] = entry.cdhash
        if module.version == 1:
            out[pos + 20] = entry.hash_type
            out[pos + 21] = entry.flags
        elif module.version == 2:
            out[pos + 20] = entry.hash_type
            out[pos + 21] = entry.flags
            out[pos + 22] = entry.constraint_category
            out[pos + 23] = entry.reserved
        pos += entry_size
    return bytes(out)


def serialize_static_container(modules: Sequence[TrustCacheModule]) -> bytes:
    """Serialize modules behind a ``trust_cache_offsets_t`` header for XNU."""
    if not modules:
        raise ValueError("at least one trust cache module is required")
    blobs = [serialize_module(mod) for mod in modules]
    cursor = 4 + 4 * len(blobs)
    offsets: list[int] = []
    for blob in blobs:
        offsets.append(cursor)
        cursor += len(blob)
    header = struct.pack(f"<{len(blobs) + 1}I", len(blobs), *offsets)
    return header + b"".join(blobs)


def _slice_cdhash(slice_data: bytes, name: str) -> tuple[bytes, int] | None:
    """Return ``(cdhash, hash_type)`` for one Mach-O slice, or ``None`` if unsigned."""
    if len(slice_data) < 28:
        raise ValueError(f"{name}: Mach-O slice is truncated")
    (magic,) = struct.unpack_from("<I", slice_data, 0)
    if magic == MH_MAGIC_64:
        endian, header_size = "<", 32
    elif magic == MH_MAGIC:
        endian, header_size = "<", 28
    elif magic == MH_CIGAM_64:
        endian, header_size = ">", 32
    elif magic == MH_CIGAM:
        endian, header_size = ">", 28
    else:
        raise ValueError(f"{name}: unsupported Mach-O slice magic {magic:#x}")

    if len(slice_data) < header_size:
        raise ValueError(f"{name}: Mach-O header is truncated")
    ncmds, sizeofcmds = struct.unpack_from(f"{endian}II", slice_data, 16)
    if header_size + sizeofcmds > len(slice_data):
        raise ValueError(f"{name}: Mach-O load commands extend past slice")

    cs_off = 0
    cs_size = 0
    pos = header_size
    for _ in range(ncmds):
        if pos + 8 > len(slice_data):
            raise ValueError(f"{name}: truncated load command")
        cmd, cmdsize = struct.unpack_from(f"{endian}II", slice_data, pos)
        if cmdsize < 8 or pos + cmdsize > len(slice_data):
            raise ValueError(f"{name}: invalid load command size {cmdsize}")
        if cmd == LC_CODE_SIGNATURE:
            if cmdsize < 16:
                raise ValueError(f"{name}: LC_CODE_SIGNATURE is truncated")
            cs_off, cs_size = struct.unpack_from(f"{endian}II", slice_data, pos + 8)
            break
        pos += cmdsize

    if cs_size == 0:
        return None
    if cs_off + cs_size > len(slice_data) or cs_size < 12:
        raise ValueError(f"{name}: LC_CODE_SIGNATURE range is invalid")

    sb_magic, sb_len, sb_count = struct.unpack_from(">III", slice_data, cs_off)
    if sb_magic != SUPERBLOB_MAGIC or sb_len > cs_size or 12 + sb_count * 8 > sb_len:
        raise ValueError(f"{name}: invalid embedded code signature SuperBlob")

    candidates: list[tuple[int, bytes]] = []
    for index in range(sb_count):
        _slot, blob_off = struct.unpack_from(">II", slice_data, cs_off + 12 + index * 8)
        if blob_off + 8 > sb_len:
            raise ValueError(f"{name}: invalid SuperBlob entry offset {blob_off:#x}")
        cd_pos = cs_off + blob_off
        cd_magic, cd_len = struct.unpack_from(">II", slice_data, cd_pos)
        if cd_magic != CODEDIRECTORY_MAGIC:
            continue
        if cd_len < 44 or blob_off + cd_len > sb_len:
            raise ValueError(f"{name}: invalid CodeDirectory length {cd_len}")
        hash_type = slice_data[cd_pos + 37]
        if hash_type not in HASH_ALGORITHMS:
            raise ValueError(f"{name}: unsupported CodeDirectory hashType {hash_type}")
        cd_bytes = slice_data[cd_pos : cd_pos + cd_len]
        digest = hashlib.new(HASH_ALGORITHMS[hash_type], cd_bytes).digest()
        candidates.append((hash_type, digest[:CDHASH_SIZE]))

    if not candidates:
        raise ValueError(f"{name}: LC_CODE_SIGNATURE has no CodeDirectory")
    best_type, best_hash = max(candidates, key=lambda item: HASH_RANK[item[0]])
    return best_hash, best_type


def macho_cdhashes(data: bytes, *, name: str = "<macho>") -> list[tuple[bytes, int]]:
    """Compute ``(cdhash, hash_type)`` for every signed slice of a thin or fat Mach-O."""
    if len(data) < 8:
        raise ValueError(f"{name}: file is too short to be a Mach-O")
    (be_magic,) = struct.unpack_from(">I", data, 0)
    slices: list[bytes] = []
    if be_magic == FAT_MAGIC:
        (nfat,) = struct.unpack_from(">I", data, 4)
        if 8 + nfat * 20 > len(data):
            raise ValueError(f"{name}: truncated FAT header")
        for index in range(nfat):
            _cpu, _sub, off, size, _align = struct.unpack_from(">IIIII", data, 8 + index * 20)
            if off + size > len(data):
                raise ValueError(f"{name}: FAT slice {index} extends past file")
            slices.append(data[off : off + size])
    elif be_magic == FAT_MAGIC_64:
        (nfat,) = struct.unpack_from(">I", data, 4)
        if 8 + nfat * 32 > len(data):
            raise ValueError(f"{name}: truncated FAT64 header")
        for index in range(nfat):
            _cpu, _sub, off, size, _align, _res = struct.unpack_from(
                ">IIQQII", data, 8 + index * 32
            )
            if off + size > len(data):
                raise ValueError(f"{name}: FAT64 slice {index} extends past file")
            slices.append(data[off : off + size])
    else:
        slices.append(data)

    results: list[tuple[bytes, int]] = []
    for slice_data in slices:
        parsed = _slice_cdhash(slice_data, name)
        if parsed is not None:
            results.append(parsed)
    return results


def build_trustcache(
    *,
    apple_paths: Sequence[Path] = (),
    macho_paths: Sequence[Path] = (),
    keep_constraints: bool = False,
) -> tuple[bytes, BuildReport]:
    """Merge Apple trust caches and local Mach-O CDHashes into static module 0."""
    if not apple_paths and not macho_paths:
        raise ValueError("give at least one --apple trust cache or --macho binary")

    by_hash: dict[bytes, TrustCacheEntry] = {}
    duplicates = 0
    constraints_cleared = 0
    sources: list[dict[str, object]] = []

    for path in apple_paths:
        modules = decode_trustcache(path.read_bytes())
        total_in_source = 0
        added = 0
        for module in modules:
            for entry in module.entries:
                total_in_source += 1
                if entry.cdhash in by_hash:
                    duplicates += 1
                    continue
                constraint = entry.constraint_category
                if not keep_constraints and constraint != 0:
                    constraints_cleared += 1
                    constraint = 0
                by_hash[entry.cdhash] = TrustCacheEntry(
                    cdhash=entry.cdhash,
                    hash_type=entry.hash_type,
                    flags=entry.flags,
                    constraint_category=constraint,
                    reserved=0,
                )
                added += 1
        sources.append(
            {
                "kind": "apple",
                "path": str(path),
                "modules": len(modules),
                "versions": [mod.version for mod in modules],
                "entries": total_in_source,
                "added": added,
            }
        )

    for path in macho_paths:
        hashes = macho_cdhashes(path.read_bytes(), name=str(path))
        added = 0
        for cdhash, hash_type in hashes:
            if cdhash in by_hash:
                duplicates += 1
                continue
            by_hash[cdhash] = TrustCacheEntry(
                cdhash=cdhash,
                hash_type=hash_type,
                flags=0,
                constraint_category=0,
                reserved=0,
            )
            added += 1
        sources.append(
            {
                "kind": "macho",
                "path": str(path),
                "entries": len(hashes),
                "added": added,
            }
        )

    sorted_entries = tuple(by_hash[key] for key in sorted(by_hash))
    digest = hashlib.sha256()
    for entry in sorted_entries:
        digest.update(entry.cdhash)
        digest.update(
            bytes((entry.hash_type, entry.flags, entry.constraint_category, entry.reserved))
        )
    module_uuid = uuid.uuid5(uuid.NAMESPACE_URL, f"darwintv:trustcache:{digest.hexdigest()}")
    merged = TrustCacheModule(
        version=MAX_VERSION,
        uuid=module_uuid.bytes,
        entries=sorted_entries,
    )
    blob = serialize_static_container((merged,))
    report = BuildReport(
        version=merged.version,
        uuid=merged.uuid_str,
        total_entries=len(sorted_entries),
        duplicates_dropped=duplicates,
        constraints_cleared=constraints_cleared,
        size_bytes=len(blob),
        sources=tuple(sources),
    )
    return blob, report


def format_dump(modules: Sequence[TrustCacheModule], *, limit: int = 5) -> str:
    """Format decoded trust cache modules for human inspection."""
    lines: list[str] = []
    for index, module in enumerate(modules):
        tag_part = f" im4p={module.im4p_tag}" if module.im4p_tag is not None else ""
        lines.append(
            f"module[{index}]: version={module.version}{tag_part} "
            f"uuid={module.uuid_str} entries={len(module.entries)}"
        )
        shown = module.entries if limit <= 0 else module.entries[:limit]
        for entry in shown:
            hash_label = HASH_NAMES.get(entry.hash_type, str(entry.hash_type))
            lines.append(
                f"  {entry.cdhash.hex()}  hash={entry.hash_type}({hash_label}) "
                f"flags=0x{entry.flags:02x} constraint={entry.constraint_category}"
            )
        remaining = len(module.entries) - len(shown)
        if remaining > 0:
            lines.append(f"  ... ({remaining} more entries)")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.trustcache",
        description="Decode Apple trust caches and build merged static module 0 for XNU",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    dump = sub.add_parser("dump", help="decode and print a trust cache file")
    dump.add_argument("file", type=Path, help="IM4P-wrapped, IMG4-wrapped, bare or container file")
    dump.add_argument(
        "--limit",
        type=int,
        default=5,
        help="entries to print per module (default: 5; 0 prints all)",
    )

    build = sub.add_parser("build", help="merge Apple trust caches and local Mach-Os into module 0")
    build.add_argument(
        "--apple",
        action="extend",
        nargs="+",
        type=Path,
        default=[],
        metavar="FILE",
        help="Apple .trustcache file(s) (IM4P-wrapped or bare); repeatable",
    )
    build.add_argument(
        "--macho",
        action="extend",
        nargs="+",
        type=Path,
        default=[],
        metavar="PATH",
        help="Mach-O binary(ies) whose signed slices are hashed and included; repeatable",
    )
    build.add_argument("--out", type=Path, required=True, help="output static trust cache file")
    build.add_argument(
        "--keep-constraints",
        action="store_true",
        help="preserve Apple constraint_category bytes (default: clear to 0 for unsealed root)",
    )
    build.add_argument(
        "--json",
        dest="as_json",
        action="store_true",
        help="print per-source counts and merged metadata as JSON",
    )

    args = parser.parse_args(argv)
    try:
        if args.command == "dump":
            modules = decode_trustcache(args.file.read_bytes())
            print(format_dump(modules, limit=args.limit))
            return 0

        blob, report = build_trustcache(
            apple_paths=args.apple,
            macho_paths=args.macho,
            keep_constraints=args.keep_constraints,
        )
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(blob)
    if args.as_json:
        print(json.dumps(report.to_dict(), indent=2))
    else:
        print(
            f"wrote {args.out} (v{report.version}, {report.total_entries} entries, "
            f"{report.duplicates_dropped} duplicates dropped, "
            f"{report.constraints_cleared} constraints cleared, {report.size_bytes} bytes)"
        )
    return 0
