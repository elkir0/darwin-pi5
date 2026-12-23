"""Write the image of a card: a master boot record, a FAT boot volume, a root.

The image is a file, never a device: writing it to a card is the bench's
gesture, made by hand, and this tool stops at the file. It refuses a name that
already exists, because an experiment whose card image was silently replaced
measures nothing.

The boot volume is made by ``newfs_msdos -F 32`` on a raw file that is then
mounted at a mount point this tool owns -- never by volume name, which on a
machine with the bench card mounted would write onto that card -- and copied
into place byte for byte. macOS writes an AppleDouble (``._name``) and a
Spotlight directory onto a FAT volume it mounts; both are removed before the
volume is copied, so the firmware's partition holds the files it is meant to
hold and nothing else.

No Apple byte is produced here: the root is an input, made by
``tools.rootimage.build`` from a tree and a dyld shared cache that live outside
the repository.
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

from tools.cardimage.mbr import (
    SECTOR_SIZE,
    MbrError,
    Slice,
    digest,
    plan,
    read_table,
    table,
)

DEFAULT_BOOT_BYTES = 1 << 30
DEFAULT_LABEL = "BOOT"

# What macOS leaves on a FAT volume it has mounted, and what must not reach the card.
JUNK = (".fseventsd", ".Spotlight-V100", ".Trashes")


class BuildError(Exception):
    """The image was not written, and nothing on the disk was changed."""


def _run(command: list[str], timeout: float = 300.0) -> str:
    result = subprocess.run(command, check=False, capture_output=True, text=True, timeout=timeout)
    if result.returncode != 0:
        raise BuildError(
            f"{' '.join(command)}: exit {result.returncode}: "
            f"{(result.stderr or result.stdout).strip()}"
        )
    return result.stdout


def attach(image: Path) -> str:
    """Attach a raw volume image without mounting it, and return its device node."""
    for line in _run(["diskutil", "image", "attach", "--noMount", str(image)]).splitlines():
        if line.startswith("/dev/"):
            return line.split()[0]
    raise BuildError(f"{image}: no device node in the attachment")


def detach(device: str) -> None:
    subprocess.run(
        ["hdiutil", "detach", device, "-quiet"], check=False, capture_output=True, timeout=120
    )


def _populate_boot_volume(source: Path, mount: Path) -> None:
    """Copy ``source`` into ``mount``, remove macOS mount junk, and keep Spotlight out."""
    shutil.copytree(source, mount, dirs_exist_ok=True, symlinks=False)
    # macOS adds these when it mounts a FAT volume; the firmware must not see them.
    for name in JUNK:
        shutil.rmtree(mount / name, ignore_errors=True)
    for apple_double in list(mount.rglob("._*")):
        apple_double.unlink()
    # Keep Spotlight from indexing the boot card whenever macOS mounts it.
    (mount / ".metadata_never_index").write_bytes(b"")


def make_boot_volume(source: Path, out: Path, label: str = DEFAULT_LABEL) -> None:
    """A FAT32 volume of ``out``'s size holding what ``source`` holds, and nothing else."""
    device = ""
    mounted = False
    mount = Path(tempfile.mkdtemp(prefix="dtv-cardimage-mnt."))
    try:
        device = attach(out)
        _run(["newfs_msdos", "-F", "32", "-v", label, "-S", str(SECTOR_SIZE), device])
        _run(["diskutil", "mount", "-mountPoint", str(mount), device])
        mounted = True
        _populate_boot_volume(source, mount)
        _run(["diskutil", "unmount", device])
        mounted = False
        _run(["fsck_msdos", "-n", device])
    finally:
        if device and mounted:
            subprocess.run(
                ["diskutil", "unmount", device], check=False, capture_output=True, timeout=120
            )
        if device:
            detach(device)
        shutil.rmtree(mount, ignore_errors=True)


@dataclass(frozen=True)
class Written:
    """What was written, for the caller to say out loud."""

    image: Path
    slices: list[Slice]
    digests: list[str]

    def report(self) -> list[str]:
        return [
            f"{self.image}: {self.image.stat().st_size} bytes",
            *[
                f"  p{index + 1} {entry.name} {entry.first_lba}+{entry.sectors} "
                f"{entry.size} bytes  {hash_}"
                for index, (entry, hash_) in enumerate(zip(self.slices, self.digests, strict=True))
            ],
        ]


def verify(image: Path) -> list[str]:
    """Read ``image`` back: its table, the size of each slice, and each slice's SHA-256.

    ``image`` is the file the tool wrote, a copy of it, or the device the card is
    in -- a device answers no size, so the overflow test is skipped for it.
    """
    if not image.exists():
        raise BuildError(f"{image}: no such file or device")
    entries = read_table(image)
    if not entries:
        raise BuildError(f"{image}: the master boot record names no slice")
    size = image.stat().st_size if image.is_file() else 0
    lines = [f"{image}: {size} bytes" if size else f"{image}: a device, no size to compare"]
    for index, entry in enumerate(entries, start=1):
        lines.append(
            f"  p{index} {entry.name} {entry.first_lba}+{entry.sectors} "
            f"{entry.size} bytes at byte {entry.offset}"
        )
        if size and entry.offset + entry.size > size:
            raise BuildError(
                f"{image}: p{index} ends at byte {entry.offset + entry.size}, "
                f"past the end of the {size} bytes there"
            )
    for index, entry in enumerate(entries, start=1):
        lines.append(f"  p{index} sha256 {digest(image, entry)}")
    return lines


def build(
    root: Path,
    boot: Path,
    out: Path,
    total: int | None = None,
    boot_bytes: int = DEFAULT_BOOT_BYTES,
    label: str = DEFAULT_LABEL,
) -> Written:
    """Write ``out``: the boot volume from ``boot``, the root from ``root``."""
    if out.exists():
        raise BuildError(f"{out}: exists already; this recipe never overwrites an image")
    if not boot.is_dir():
        raise BuildError(f"{boot}: not a directory")
    if not root.is_file():
        raise BuildError(f"{root}: not a file")

    boot_slice, root_slice = plan(root.stat().st_size, boot_bytes)
    size = total or root_slice.size + root_slice.offset
    if size < root_slice.offset + root_slice.size:
        raise BuildError(
            f"{size} bytes cannot hold {root.stat().st_size} bytes of root "
            f"behind {boot_bytes} bytes of boot volume"
        )
    if size % SECTOR_SIZE:
        raise BuildError(f"{size} bytes is not a whole number of sectors")

    work = Path(tempfile.mkdtemp(prefix="dtv-cardimage."))
    boot_image = work / "boot.img"
    try:
        with boot_image.open("wb") as handle:
            handle.truncate(boot_slice.size)
        make_boot_volume(boot, boot_image, label)

        with out.open("x+b") as handle:
            handle.truncate(size)
            handle.write(table([boot_slice, root_slice]))
        with out.open("r+b") as handle:
            handle.seek(boot_slice.offset)
            copy_in_position(handle, boot_image)
            handle.seek(root_slice.offset)
            copy_in_position(handle, root)

        slices = read_table(out)
        return Written(out, slices, [digest(out, entry) for entry in slices])
    finally:
        shutil.rmtree(work, ignore_errors=True)
        if out.exists() and out.stat().st_size == 0:
            out.unlink()


def copy_in_position(handle, source: Path) -> None:
    with source.open("rb") as reader:
        while chunk := reader.read(32 * 1024 * 1024):
            handle.write(chunk)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.cardimage",
        description="Write the image of a card: MBR, a FAT boot volume, a root.",
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=None,
        help="the HFS+ image of the root (tools.rootimage.build)",
    )
    parser.add_argument(
        "--boot", type=Path, default=None, help="the directory the firmware's volume holds"
    )
    parser.add_argument("--out", type=Path, default=None, help="the image to write; must be new")
    parser.add_argument(
        "--verify",
        type=Path,
        default=None,
        metavar="IMAGE",
        help="read an image or a device back, instead of writing one: its table, its hashes",
    )
    parser.add_argument(
        "--size",
        type=lambda value: int(value, 0),
        default=None,
        help="the image's size in bytes (default: the root, rounded up)",
    )
    parser.add_argument(
        "--boot-size",
        type=lambda value: int(value, 0),
        default=DEFAULT_BOOT_BYTES,
        help="the boot volume's size (default 1 GiB)",
    )
    parser.add_argument("--label", default=DEFAULT_LABEL, help="the boot volume's name")
    args = parser.parse_args(argv)
    if args.verify is not None:
        if args.root or args.boot or args.out:
            parser.error("--verify reads an image: it takes neither --root, --boot nor --out")
        try:
            lines = verify(args.verify)
        except (BuildError, MbrError, OSError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
        for line in lines:
            print(line)
        return 0
    for name in ("root", "boot", "out"):
        if getattr(args, name) is None:
            parser.error(f"--{name} is required unless --verify is given")
    try:
        written = build(args.root, args.boot, args.out, args.size, args.boot_size, args.label)
    except (BuildError, MbrError, OSError, subprocess.TimeoutExpired) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    for line in written.report():
        print(line)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
