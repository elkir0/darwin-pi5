"""Read and set the role of a volume in a small bare APFS container image.

On the host, without root, ``diskutil`` refuses to give a volume the xART role (``0x100``):
``-69624``, the user client gets EPERM.  This is the offline fallback: it writes the role field
of the volume superblock (``APSB``) directly in a **small** raw container image (a plain file,
no partition map) and recomputes the block's checksum, so the image can be attached read-only
and Apple's own parser reports the new role.

Layout of a volume superblock, measured on this Mac's images (a block is 4096 bytes):

- the magic ``APSB`` is at byte 32;
- ``oid`` (u64 LE) at byte 8, ``xid`` (u64 LE) at byte 16, the volume index (u32 LE) at byte 36;
- the volume name is a NUL-terminated UTF-8 string at byte 704;
- the role (``apfs_role``, u16 LE) is at byte **964**.

Every APFS object carries in its first 8 bytes (``o_cksum``) a Fletcher-64 of the rest of the
block (bytes 8..4095), as 32-bit little-endian words with sums modulo ``2**32 - 1``:
``sum1 += w; sum2 += sum1``, then ``c1 = 0xFFFFFFFF - ((sum1 + sum2) % 0xFFFFFFFF)``,
``c2 = 0xFFFFFFFF - ((sum1 + c1) % 0xFFFFFFFF)``, ``o_cksum = (c2 << 32) | c1``.

Usage::

    python -m tools.rootimage.apfsrole show IMG
    python -m tools.rootimage.apfsrole set IMG --volume-name NAME --role ROLE

``show`` prints one line per ``APSB`` block found: block number, ``oid``, ``xid``, volume index,
name, role in hexadecimal, and whether the stored checksum is correct.  ``set`` refuses a file
larger than 2 GiB, a size that is not a multiple of 4096, an absent name and a role outside
``0..0xFFFF`` (decimal or ``0x…``).  Before any write it verifies the stored checksum of **every**
``APSB`` block of the requested name — one wrong and it refuses without writing anything — then
writes the role at byte 964 and the new checksum in each of those blocks (all copies: the omap
designates the current one, the others are older versions) and prints what it wrote.  It writes
nothing else.

Exit codes:

- 0 — success;
- 2 — usage error: unknown arguments, or ``--role`` neither decimal nor ``0x…`` nor in
  ``0..0xFFFF``;
- 3 — the image is unusable: unreadable, larger than 2 GiB, or not a multiple of 4096 bytes;
- 4 — no ``APSB`` block of the image carries ``--volume-name``;
- 5 — an ``APSB`` block of that volume has a wrong stored checksum; nothing was written.
"""

from __future__ import annotations

import argparse
import struct
import sys
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO

BLOCK_SIZE = 4096
MAX_IMAGE_BYTES = 2 * 1024**3  # 2 GiB

CHECKSUM_OFFSET = 0  # o_cksum, u64 LE, Fletcher-64 of bytes 8..4095
OID_OFFSET = 8  # u64 LE
XID_OFFSET = 16  # u64 LE
MAGIC_OFFSET = 32  # "APSB"
VOLUME_INDEX_OFFSET = 36  # u32 LE
NAME_OFFSET = 704  # NUL-terminated UTF-8
ROLE_OFFSET = 964  # apfs_role, u16 LE

APSB_MAGIC = b"APSB"
FLETCHER_MODULUS = 0xFFFFFFFF  # 2**32 - 1

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_IMAGE = 3
EXIT_NO_VOLUME = 4
EXIT_BAD_CHECKSUM = 5


class ImageError(Exception):
    """The image file cannot be used as a small bare container."""


def fletcher64(data: bytes) -> int:
    """The Fletcher-64 of ``data`` (a multiple of 4 bytes), as APFS stores it in ``o_cksum``."""
    sum1 = 0
    sum2 = 0
    for (word,) in struct.iter_unpack("<I", data):
        sum1 = (sum1 + word) % FLETCHER_MODULUS
        sum2 = (sum2 + sum1) % FLETCHER_MODULUS
    c1 = FLETCHER_MODULUS - ((sum1 + sum2) % FLETCHER_MODULUS)
    c2 = FLETCHER_MODULUS - ((sum1 + c1) % FLETCHER_MODULUS)
    return (c2 << 32) | c1


def checksum_ok(block: bytes) -> bool:
    """Whether the ``o_cksum`` stored in the first 8 bytes of ``block`` matches its content."""
    stored = struct.unpack_from("<Q", block, CHECKSUM_OFFSET)[0]
    return stored == fletcher64(block[CHECKSUM_OFFSET + 8 :])


@dataclass(frozen=True)
class VolumeBlock:
    """One ``APSB`` block of the image, as found by :func:`iter_volume_blocks`."""

    number: int  # the block number in the image
    offset: int  # the byte offset of the block in the image
    oid: int
    xid: int
    index: int
    name: bytes  # the raw NUL-terminated UTF-8 name, without the terminator
    role: int
    checksum_ok: bool


def iter_volume_blocks(stream: BinaryIO) -> Iterator[VolumeBlock]:
    """Yield every full 4096-byte block of ``stream`` whose magic at byte 32 is ``APSB``."""
    number = 0
    while True:
        offset = stream.tell()
        block = stream.read(BLOCK_SIZE)
        if len(block) < BLOCK_SIZE:
            return
        if block[MAGIC_OFFSET : MAGIC_OFFSET + 4] == APSB_MAGIC:
            yield VolumeBlock(
                number=number,
                offset=offset,
                oid=struct.unpack_from("<Q", block, OID_OFFSET)[0],
                xid=struct.unpack_from("<Q", block, XID_OFFSET)[0],
                index=struct.unpack_from("<I", block, VOLUME_INDEX_OFFSET)[0],
                name=block[NAME_OFFSET:].split(b"\0", 1)[0],
                role=struct.unpack_from("<H", block, ROLE_OFFSET)[0],
                checksum_ok=checksum_ok(block),
            )
        number += 1


def check_image_size(path: Path) -> int:
    """The size of ``path``, after the refusals of ``set``: at most 2 GiB, a multiple of 4096."""
    try:
        size = path.stat().st_size
    except OSError as error:
        raise ImageError(f"{path}: {error.strerror or error}") from error
    if size > MAX_IMAGE_BYTES:
        raise ImageError(f"{path}: {size} bytes is more than 2 GiB ({MAX_IMAGE_BYTES} bytes)")
    if size % BLOCK_SIZE != 0:
        raise ImageError(f"{path}: size {size} is not a multiple of {BLOCK_SIZE}")
    return size


def parse_role(text: str) -> int:
    """``--role``: a decimal or ``0x…`` integer in ``0..0xFFFF``."""
    try:
        value = int(text, 16) if text.lower().startswith("0x") else int(text, 10)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a role (decimal or 0x…): {text!r}") from None
    if not 0 <= value <= 0xFFFF:
        raise argparse.ArgumentTypeError(f"role outside 0..0xFFFF: {text!r}")
    return value


def cmd_show(path: Path) -> int:
    """Print one line per ``APSB`` block of the image."""
    try:
        with path.open("rb") as stream:
            for block in iter_volume_blocks(stream):
                name = block.name.decode("utf-8", errors="replace")
                print(
                    f"block {block.number} oid 0x{block.oid:x} xid 0x{block.xid:x} "
                    f"index {block.index} name {name} role 0x{block.role:04x} "
                    f"checksum {'ok' if block.checksum_ok else 'bad'}"
                )
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_IMAGE
    return EXIT_OK


def cmd_set(path: Path, volume_name: str, role: int) -> int:
    """Write ``role`` and a fresh checksum in every ``APSB`` block of ``volume_name``."""
    check_image_size(path)
    wanted = volume_name.encode("utf-8")
    try:
        with path.open("r+b") as stream:
            matches = [block for block in iter_volume_blocks(stream) if block.name == wanted]
            if not matches:
                print(
                    f"error: {path}: no APSB block names a volume {volume_name!r}",
                    file=sys.stderr,
                )
                return EXIT_NO_VOLUME
            wrong = [block for block in matches if not block.checksum_ok]
            if wrong:
                for block in wrong:
                    print(
                        f"error: {path}: block {block.number} of volume {volume_name!r} has a "
                        "wrong stored checksum; nothing written",
                        file=sys.stderr,
                    )
                return EXIT_BAD_CHECKSUM
            for block in matches:
                stream.seek(block.offset)
                data = bytearray(stream.read(BLOCK_SIZE))
                old_role = struct.unpack_from("<H", data, ROLE_OFFSET)[0]
                struct.pack_into("<H", data, ROLE_OFFSET, role)
                checksum = fletcher64(data[CHECKSUM_OFFSET + 8 :])
                struct.pack_into("<Q", data, CHECKSUM_OFFSET, checksum)
                stream.seek(block.offset)
                stream.write(data)
                name = block.name.decode("utf-8", errors="replace")
                print(
                    f"block {block.number} name {name} "
                    f"role 0x{old_role:04x} -> 0x{role:04x} checksum 0x{checksum:016x}"
                )
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_IMAGE
    return EXIT_OK


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.apfsrole",
        description="Read and set the role of a volume in a small bare APFS container image.",
    )
    commands = parser.add_subparsers(dest="command", required=True)
    show = commands.add_parser("show", help="print one line per APSB block of the image")
    show.add_argument("image", type=Path, help="the raw container image (no partition map)")
    setter = commands.add_parser("set", help="write the role of every APSB block of one volume")
    setter.add_argument("image", type=Path, help="the raw container image (no partition map)")
    setter.add_argument("--volume-name", required=True, help="the volume's name, as in its APSB")
    setter.add_argument(
        "--role",
        required=True,
        type=parse_role,
        help="the role to write, decimal or 0x… (0..0xFFFF)",
    )
    args = parser.parse_args(argv)
    try:
        if args.command == "show":
            return cmd_show(args.image)
        return cmd_set(args.image, args.volume_name, args.role)
    except ImageError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_IMAGE


if __name__ == "__main__":
    raise SystemExit(main())
