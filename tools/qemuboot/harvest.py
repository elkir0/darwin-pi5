"""Read a guest's root back out of QEMU's RAM file after a boot, and build its unified-log archive.

    python -m tools.qemuboot harvest --ram RAM --meta META --out ROOT.img [--partition N]
    python -m tools.qemuboot logarchive --root DIR --out NAME.logarchive

A ``card`` boot copies the whole card image into the RAM file at
``ramdisk_file_offset()`` (guest address ``RAMDISK_BASE``). The card is a master
boot record with two primary entries, p1 FAT32 and p2 the HFS+ root; after QEMU
exits, the region holds the card as the guest left it. :func:`read_mbr_partition`
finds a partition in it and :func:`carve` copies it out, sparse, into a file that
``hdiutil attach -shadow`` mounts (``scripts/harvest-boot.sh``): macOS replays the
volume's journal into the shadow file, the carved image is never written.

:func:`build_logarchive` lays the guest's ``private/var/db/diagnostics`` and
``private/var/db/uuidtext`` out as a ``.logarchive`` the host's
``/usr/bin/log show --archive`` reads, with the ``Info.plist`` it requires.

Nothing here boots anything or touches a disk image other than the files named.
"""

from __future__ import annotations

import argparse
import plistlib
import re
import shutil
import struct
import sys
import uuid
from pathlib import Path

from tools.qemuboot.layout import ramdisk_file_offset

SECTOR = 512
MBR_TABLE = 0x1BE
MBR_ENTRY = 16
MBR_SIGNATURE_AT = 0x1FE
MBR_SIGNATURE = b"\x55\xaa"
CARVE_CHUNK = 1 << 20

# The ``# image:`` line of a NAME.meta.txt (tools.qemuboot.meta.build_meta). The
# path may hold spaces, so the size is the last `` size=N sha256=`` of the line.
_RE_IMAGE = re.compile(r"^# image: .* size=(?P<size>\d+) sha256=")
_MODE_CARD = "# mode: card"

ZERO_UUID = "00000000-0000-0000-0000-000000000000"
# The end of time as `log show` takes it from an archive whose end it does not know.
END_OF_TIME = 2**62
METADATA_KEYS = (
    "HighVolumeMetadata",
    "LiveMetadata",
    "PersistMetadata",
    "SignpostMetadata",
    "SpecialMetadata",
)


def card_size_from_meta(meta: Path) -> int:
    """The card image's size in bytes, from the ``# image:`` line of a ``card`` boot's meta file.

    Raises ValueError naming ``meta`` when its mode line is not ``# mode: card`` or it has
    no ``# image: ... size=N sha256=...`` line.
    """
    lines = meta.read_text(errors="replace").splitlines()
    if _MODE_CARD not in (line.rstrip() for line in lines):
        raise ValueError(f"{meta}: not the meta file of a card boot (no {_MODE_CARD!r} line)")
    for line in lines:
        match = _RE_IMAGE.match(line)
        if match:
            return int(match.group("size"))
    raise ValueError(f"{meta}: no '# image: ... size=N sha256=...' line")


def read_mbr_partition(
    ram: Path, offset: int, number: int, *, card_size: int | None = None
) -> tuple[int, int]:
    """``(byte_offset_in_card, byte_length)`` of primary partition ``number`` (1..4).

    The master boot record is read at byte ``offset`` of ``ram``. Raises ValueError
    when ``number`` is out of 1..4, the record is short or lacks its ``55 AA``
    signature, the entry is empty (type 0 or no sectors), or, with ``card_size``,
    the partition runs past the end of the card.
    """
    if not 1 <= number <= 4:
        raise ValueError(f"partition {number}: an MBR has primary partitions 1 to 4 only")
    if offset < 0:
        raise ValueError(f"negative MBR offset {offset:#x}")
    with ram.open("rb") as handle:
        handle.seek(offset)
        record = handle.read(SECTOR)
    if len(record) < SECTOR:
        raise ValueError(f"{ram}: no 512-byte MBR at offset {offset:#x} (file too short)")
    if record[MBR_SIGNATURE_AT : MBR_SIGNATURE_AT + 2] != MBR_SIGNATURE:
        raise ValueError(f"{ram}: no MBR signature 55 AA at offset {offset:#x}")
    entry = record[MBR_TABLE + MBR_ENTRY * (number - 1) : MBR_TABLE + MBR_ENTRY * number]
    kind = entry[4]
    first_lba, sectors = struct.unpack_from("<II", entry, 8)
    if kind == 0 or sectors == 0:
        raise ValueError(
            f"{ram}: partition {number} of the MBR at {offset:#x} is empty "
            f"(type {kind:#04x}, {sectors} sectors)"
        )
    start = first_lba * SECTOR
    length = sectors * SECTOR
    if card_size is not None and start + length > card_size:
        raise ValueError(
            f"{ram}: partition {number} ({start:#x} + {length:#x}) runs past the card's "
            f"{card_size:#x} bytes"
        )
    return start, length


def carve(ram: Path, offset: int, length: int, out: Path, chunk: int = CARVE_CHUNK) -> int:
    """Copy ``length`` bytes of ``ram`` from ``offset`` into a new sparse file ``out``.

    A chunk of zero bytes only is skipped with a seek, and ``out`` is truncated to
    ``length`` at the end, so the holes read back as zeros. Returns the number of
    bytes written (the non-zero chunks). Raises ValueError when ``out`` exists, when
    the range is negative, or when it runs past the end of ``ram``.
    """
    if chunk <= 0:
        raise ValueError(f"chunk must be positive, got {chunk}")
    if offset < 0 or length < 0:
        raise ValueError(f"bad range: offset {offset:#x}, length {length:#x}")
    if out.exists() or out.is_symlink():
        raise ValueError(f"{out}: exists already; carve never overwrites a file")
    size = ram.stat().st_size
    if offset + length > size:
        raise ValueError(
            f"{ram}: {offset:#x} + {length:#x} runs past the end of the file ({size:#x} bytes)"
        )
    written = 0
    with ram.open("rb") as src, out.open("xb") as dst:
        src.seek(offset)
        done = 0
        while done < length:
            block = src.read(min(chunk, length - done))
            if not block:
                raise ValueError(f"{ram}: short read at {offset + done:#x}")
            if block.count(0) != len(block):
                dst.seek(done)
                dst.write(block)
                written += len(block)
            done += len(block)
        dst.truncate(length)
    return written


def logarchive_info() -> dict[str, object]:
    """The ``Info.plist`` of a ``.logarchive`` the host's ``log show --archive`` accepts."""
    info: dict[str, object] = {
        "OSArchiveVersion": 4,
        "ArchiveIdentifier": str(uuid.uuid4()).upper(),
        "EndTimeRef": {"ContinuousTime": END_OF_TIME, "UUID": ZERO_UUID, "WallTime": END_OF_TIME},
    }
    for key in METADATA_KEYS:
        info[key] = {"OldestTimeRef": {"ContinuousTime": 0, "UUID": ZERO_UUID, "WallTime": 0}}
    return info


def _copy_entry(src: Path, dst: Path) -> None:
    """Copy one directory entry: a tree with its symlinks kept, or one file."""
    if dst.exists() or dst.is_symlink():
        raise ValueError(f"{dst}: two sources of the archive have an entry of that name")
    if src.is_dir() and not src.is_symlink():
        shutil.copytree(src, dst, symlinks=True)
    else:
        shutil.copy2(src, dst, follow_symlinks=False)


def _count_files(top: Path, suffix: str = "") -> int:
    if not top.is_dir():
        return 0
    return sum(1 for p in top.rglob("*") if p.is_file() and p.name.endswith(suffix))


def build_logarchive(root: Path, out: Path) -> dict[str, int]:
    """Lay the unified-log store of a guest tree out as ``out``, a ``.logarchive``.

    ``root`` holds the guest's ``private/var/db/diagnostics`` (required) and
    ``private/var/db/uuidtext`` (optional). Every entry of ``diagnostics`` goes to
    ``out/<entry>`` (``Persist/``, ``Special/``, ``timesync/``, loose files such as
    ``logd.0.log``), every entry of ``uuidtext`` (``00``..``FF``, ``dsc``) too, and
    ``out/Info.plist`` is written (:func:`logarchive_info`). Returns the counts of
    ``.tracev3`` files, of files under ``uuidtext`` and of files in ``timesync``.
    Raises ValueError when ``diagnostics`` is missing or ``out`` exists.
    """
    diagnostics = root / "private/var/db/diagnostics"
    uuidtext = root / "private/var/db/uuidtext"
    if not diagnostics.is_dir():
        raise ValueError(f"{root}: no private/var/db/diagnostics directory")
    if out.exists() or out.is_symlink():
        raise ValueError(f"{out}: exists already; the archive is always built afresh")
    out.mkdir(parents=True)
    for entry in sorted(diagnostics.iterdir()):
        _copy_entry(entry, out / entry.name)
    if uuidtext.is_dir():
        for entry in sorted(uuidtext.iterdir()):
            _copy_entry(entry, out / entry.name)
    with (out / "Info.plist").open("wb") as handle:
        plistlib.dump(logarchive_info(), handle, fmt=plistlib.FMT_XML)
    return {
        "tracev3": _count_files(diagnostics, ".tracev3"),
        "uuidtext": _count_files(uuidtext),
        "timesync": _count_files(diagnostics / "timesync"),
    }


def run_harvest(args: argparse.Namespace) -> int:
    """``harvest``: carve partition N of the card in the RAM file. Exit 1 on an error."""
    try:
        card_size = card_size_from_meta(args.meta) if args.meta is not None else args.card_size
        mbr = ramdisk_file_offset(args.ramdisk_base)
        start, length = read_mbr_partition(args.ram, mbr, args.partition, card_size=card_size)
        written = carve(args.ram, mbr + start, length, args.out)
    except (ValueError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    print(
        f"harvest: partition {args.partition} at card+{start:#x} length {length:#x} "
        f"-> {args.out} ({written} bytes written)",
        flush=True,
    )
    return 0


def run_logarchive(args: argparse.Namespace) -> int:
    """``logarchive``: build the archive of a harvested guest tree. Exit 1 on an error."""
    try:
        counts = build_logarchive(args.root, args.out)
    except (ValueError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    print(
        f"logarchive: {args.out} (tracev3 {counts['tracev3']}, uuidtext {counts['uuidtext']}, "
        f"timesync {counts['timesync']})",
        flush=True,
    )
    return 0
