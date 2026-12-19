"""Build a uuidtext store from a mounted macOS root and a dyld shared cache directory.

``build_store`` walks every regular file under the given roots (symlinks are not followed),
takes the Mach-O ones -- thin, or the slices of the wanted architecture of a fat file -- and
writes one per-image file per slice ``LC_UUID`` under the output directory, named ``XX/YYYY...``
and holding the image's ``__TEXT,__cstring`` and ``__TEXT,__oslogstring`` sections.  With a
``--cache`` directory it also writes the shared cache's ``dsc/`` file, built from the images of
the cache through :class:`tools.dyldcache.DyldCache`.

Nothing of Apple's enters the repository: the tools only read the directories passed by the
caller, and the tests use synthetic fixtures.
"""

from __future__ import annotations

import mmap
import os
import shutil
import struct
import tempfile
from collections.abc import Iterable, Iterator, Sequence
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

from tools.dyldcache.cache import MAIN_CACHE_NAME, DyldCache
from tools.prelink.errors import MachOError, UnsupportedFormat
from tools.prelink.macho import MH_MAGIC_64, MachO
from tools.uuidtext.store import (
    DscImage,
    DscRange,
    build_dsc,
    build_image_file,
    image_file_parts,
    uuid_hex,
)

CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_CAPABILITY_MASK = 0xFF000000  # bit 31 set marks an arm64e slice
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
TEXT_SEGMENT = "__TEXT"
STRING_SECTIONS = ("__cstring", "__oslogstring")
ARCHES = ("arm64e", "arm64", "any")
CACHE_NAME_VARIANTS = (MAIN_CACHE_NAME, "dyld_shared_cache_arm64e")
HEADER_UUID_OFFSET = 0x58  # the uuid field of dyld_cache_header


@dataclass
class BuildStats:
    """What one ``build`` run did."""

    scanned: int = 0
    images: int = 0
    bytes: int = 0
    duplicates: int = 0
    unreadable: int = 0
    skipped: int = 0
    dsc_uuid: str | None = None
    dsc_ranges: int = 0
    dsc_uuids: int = 0

    def lines(self) -> list[str]:
        """The summary lines the CLI prints."""
        out = [
            f"scanned: {self.scanned}",
            f"images: {self.images}",
            f"bytes: {self.bytes}",
            f"duplicates: {self.duplicates}",
            f"unreadable: {self.unreadable}",
            f"skipped: {self.skipped}",
        ]
        if self.dsc_uuid is not None:
            out.append(f"dsc: {self.dsc_uuid} ranges={self.dsc_ranges} uuids={self.dsc_uuids}")
        return out


@dataclass(frozen=True)
class Slice:
    """One Mach-O slice of a file: where its header is and what CPU it is for."""

    offset: int
    cputype: int
    cpusubtype: int


@dataclass(frozen=True)
class FileJob:
    """One file to process: its path and its guest path (relative to its root, with a ``/``)."""

    path: Path
    guest_path: str


@dataclass(frozen=True)
class FileResult:
    """What processing one file produced.

    ``status`` is one of ``written``, ``duplicate``, ``unreadable``, ``skipped`` or the
    internal ``planned`` (read and built in memory, not yet written).
    """

    job: FileJob
    status: str
    uuid: str = ""  # upper-case hex, when the slice carried an LC_UUID
    size: int = 0  # bytes written, when status is "written"
    detail: str = ""
    blob: bytes = b""  # the built file, when status is "planned"


def arch_matches(cputype: int, cpusubtype: int, only_arch: str) -> bool:
    """Whether a slice is of the architecture ``only_arch`` asks for."""
    if cputype != CPU_TYPE_ARM64:
        return False
    if only_arch == "any":
        return True
    is_arm64e = bool(cpusubtype & CPU_SUBTYPE_CAPABILITY_MASK)
    return is_arm64e if only_arch == "arm64e" else not is_arm64e


def mach_slices(data: bytes | mmap.mmap) -> list[Slice]:
    """The Mach-O slices of ``data``: one for a thin file, one per entry for a fat file."""
    if len(data) < 8:
        return []
    if struct.unpack_from("<I", data, 0)[0] == MH_MAGIC_64:
        cputype, cpusubtype = struct.unpack_from("<2I", data, 4)
        return [Slice(0, cputype, cpusubtype)]
    magic_be = struct.unpack_from(">I", data, 0)[0]
    if magic_be not in (FAT_MAGIC, FAT_MAGIC_64):
        return []
    nfat = struct.unpack_from(">I", data, 4)[0]
    entry_size = 32 if magic_be == FAT_MAGIC_64 else 20
    slices: list[Slice] = []
    for index in range(nfat):
        base = 8 + index * entry_size
        if base + entry_size > len(data):
            break
        cputype, cpusubtype = struct.unpack_from(">2I", data, base)
        if magic_be == FAT_MAGIC_64:
            offset = struct.unpack_from(">Q", data, base + 8)[0]
        else:
            offset = struct.unpack_from(">I", data, base + 8)[0]
        slices.append(Slice(offset, cputype, cpusubtype))
    return slices


def file_image_ranges(macho: MachO, data: bytes | mmap.mmap) -> list[tuple[int, bytes]]:
    """The ``__TEXT`` string sections of a file image as ``(offset, bytes)``, sorted by offset.

    The offset is the section's address minus the vmaddr of the image's ``__TEXT`` segment;
    the bytes are the section's bytes from the file.
    """
    text = macho.segment(TEXT_SEGMENT)
    # The load commands count file offsets from where the image's __TEXT begins: the file for a
    # thin image, the slice for one of a fat file (a real slice declares __TEXT at fileoff 0, and
    # the loader adds the slice's offset). The header sits at the first byte of __TEXT, so this
    # moves a section to the whole file. Without it the strings of every fat image came from
    # 0x4000 bytes below their address (m27-b66: 103 of the 116 messages of loginwindow).
    base = macho.offset - text.file_offset
    ranges: list[tuple[int, bytes]] = []
    for section in macho.sections:
        if section.segment != TEXT_SEGMENT or section.name not in STRING_SECTIONS:
            continue
        if section.size == 0:
            continue
        blob = bytes(data[base + section.file_offset : base + section.file_offset + section.size])
        if len(blob) != section.size:
            raise MachOError(
                f"section {section.segment},{section.name} at file offset "
                f"{section.file_offset:#x} is truncated in its file"
            )
        ranges.append((section.address - text.address, blob))
    ranges.sort(key=lambda item: item[0])
    return ranges


def iter_files(root: Path, stats: BuildStats) -> Iterator[tuple[Path, str]]:
    """Every regular file under ``root`` as ``(path, guest_path)``; symlinks are not followed.

    A directory that cannot be read is skipped and counted in ``stats.unreadable``.
    """
    yield from _walk(Path(root), "", stats)


def _walk(directory: Path, prefix: str, stats: BuildStats) -> Iterator[tuple[Path, str]]:
    try:
        entries = list(os.scandir(directory))
    except OSError:
        stats.unreadable += 1
        return
    for entry in entries:
        try:
            if entry.is_dir(follow_symlinks=False):
                yield from _walk(Path(entry.path), prefix + entry.name + "/", stats)
            elif entry.is_file(follow_symlinks=False):
                yield Path(entry.path), "/" + prefix + entry.name
        except OSError:
            stats.unreadable += 1


def write_image_file(out_dir: Path, hex_id: str, blob: bytes) -> bool:
    """Write ``out_dir/XX/YYYY...``; ``False`` when a file for that UUID already exists.

    The exclusive create is what keeps the first file of a UUID when two files carry it.
    """
    directory_name, file_name = image_file_parts(hex_id)
    directory = out_dir / directory_name
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / file_name
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
    except FileExistsError:
        return False
    with os.fdopen(fd, "wb") as handle:
        handle.write(blob)
    return True


def process_file(job: FileJob, only_arch: str, out_dir: Path) -> list[FileResult]:
    """Turn one file into zero or more per-image files under ``out_dir``."""
    try:
        with open(job.path, "rb") as handle:
            try:
                mm = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
            except ValueError:  # the file is empty
                return [FileResult(job, "skipped", detail="empty file")]
            with mm:
                planned = _plan_slices(job, mm, only_arch)
    except OSError as exc:
        return [FileResult(job, "unreadable", detail=str(exc))]
    results: list[FileResult] = []
    for item in planned:
        if item.status != "planned":
            results.append(item)
        elif write_image_file(out_dir, item.uuid, item.blob):
            results.append(FileResult(item.job, "written", item.uuid, item.size))
        else:
            results.append(FileResult(item.job, "duplicate", item.uuid, item.size))
    return results


def _plan_slices(job: FileJob, mm: mmap.mmap, only_arch: str) -> list[FileResult]:
    """Read the mapped file and build each wanted slice's image file in memory."""
    slices = [
        item for item in mach_slices(mm) if arch_matches(item.cputype, item.cpusubtype, only_arch)
    ]
    if not slices:
        return [FileResult(job, "skipped", detail="no slice of the wanted arch")]
    return [_plan_slice(job, mm, item) for item in slices]


def _plan_slice(job: FileJob, mm: mmap.mmap, slice_: Slice) -> FileResult:
    if slice_.offset + 32 > len(mm):
        return FileResult(job, "skipped", detail=f"slice at {slice_.offset:#x} is truncated")
    try:
        macho = MachO(mm, slice_.offset)  # an mmap answers the buffer protocol MachO reads
    except (MachOError, UnsupportedFormat) as exc:
        return FileResult(job, "skipped", detail=str(exc))
    uuid = macho.uuid()
    if uuid is None:
        return FileResult(job, "skipped", detail="no LC_UUID")
    try:
        ranges = file_image_ranges(macho, mm)
    except MachOError as exc:
        return FileResult(job, "skipped", detail=str(exc))
    hex_id = uuid_hex(uuid)
    blob = build_image_file(ranges, job.guest_path)
    return FileResult(job, "planned", hex_id, len(blob), blob=blob)


def build_store(
    roots: Sequence[Path],
    out: Path,
    *,
    cache_dir: Path | None = None,
    only_arch: str = "arm64e",
    jobs: int = 8,
) -> BuildStats:
    """Walk ``roots`` and write the uuidtext store under ``out``.

    One per-image file is written per slice UUID; a UUID seen twice keeps the first file and
    counts a duplicate.  With ``cache_dir``, the cache's dsc file is written under ``out/dsc``.
    ``out`` must not exist or be empty.
    """
    if only_arch not in ARCHES:
        raise ValueError(f"unknown architecture {only_arch!r}, expected one of {ARCHES}")
    if jobs < 1:
        raise ValueError(f"jobs must be at least 1, got {jobs}")
    out = Path(out)
    if out.exists():
        if not out.is_dir() or any(out.iterdir()):
            raise ValueError(f"--out {out} exists and is not an empty directory")
    else:
        out.mkdir(parents=True)

    stats = BuildStats()
    file_jobs: list[FileJob] = []
    for root in roots:
        root = Path(root)
        if not root.is_dir():
            raise ValueError(f"--root {root} is not a directory")
        for path, guest_path in iter_files(root, stats):
            file_jobs.append(FileJob(path, guest_path))
    stats.scanned = len(file_jobs)

    def run(job: FileJob) -> list[FileResult]:
        return process_file(job, only_arch, out)

    if jobs == 1:
        for results in map(run, file_jobs):
            _absorb(stats, results)
    else:
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            for results in pool.map(run, file_jobs, chunksize=16):
                _absorb(stats, results)

    if cache_dir is not None:
        blob, cache_uuid, n_ranges, n_uuids = build_dsc_from_cache_dir(Path(cache_dir))
        dsc_dir = out / "dsc"
        dsc_dir.mkdir()
        (dsc_dir / uuid_hex(cache_uuid)).write_bytes(blob)
        stats.dsc_uuid = uuid_hex(cache_uuid)
        stats.dsc_ranges = n_ranges
        stats.dsc_uuids = n_uuids
    return stats


def _absorb(stats: BuildStats, results: Iterable[FileResult]) -> None:
    for result in results:
        if result.status == "written":
            stats.images += 1
            stats.bytes += result.size
        elif result.status == "duplicate":
            stats.duplicates += 1
        elif result.status == "unreadable":
            stats.unreadable += 1
        else:
            stats.skipped += 1


@dataclass
class CacheHandle:
    """An open dyld cache.

    The reader, the cache UUID of its main file, and the temporary symlink farm, if one was
    built because the cache is named ``dyld_shared_cache_arm64e``.
    """

    cache: DyldCache
    uuid: bytes
    main_path: Path
    farm: Path | None = None

    def close(self) -> None:
        """Close the cache and remove the symlink farm, if one was built."""
        self.cache.close()
        if self.farm is not None:
            shutil.rmtree(self.farm, ignore_errors=True)


def find_main_cache(directory: Path) -> Path:
    """The main cache file of ``directory``, under either name an arm64 cache comes in."""
    directory = Path(directory)
    for name in CACHE_NAME_VARIANTS:
        candidate = directory / name
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(f"{directory} holds none of {', '.join(CACHE_NAME_VARIANTS)}")


def open_cache(directory: Path) -> CacheHandle:
    """Open the split cache in ``directory`` with :class:`DyldCache`.

    ``DyldCache`` reads a main file named ``dyld_shared_cache_arm64``; an arm64e cache names
    it ``dyld_shared_cache_arm64e``, so in that case a temporary directory of symlinks under
    the expected names is built and removed again by :meth:`CacheHandle.close`.
    """
    directory = Path(directory)
    main_path = find_main_cache(directory)
    with open(main_path, "rb") as handle:
        head = handle.read(HEADER_UUID_OFFSET + 16)
    if len(head) < HEADER_UUID_OFFSET + 16 or not head.startswith(b"dyld_v1"):
        raise ValueError(f"{main_path} does not start with a dyld cache header")
    cache_uuid = head[HEADER_UUID_OFFSET : HEADER_UUID_OFFSET + 16]
    farm: Path | None = None
    if main_path.name != MAIN_CACHE_NAME:
        farm = Path(tempfile.mkdtemp(prefix="uuidtext-dsc-"))
        for entry in directory.iterdir():
            rest = entry.name[len(main_path.name) :]
            if rest and not (rest.startswith(".") and rest[1:2].isdigit()):
                continue  # .map and .atlas files are not cache files
            os.symlink(os.path.abspath(entry), farm / (MAIN_CACHE_NAME + rest))
        open_dir = farm
    else:
        open_dir = directory
    return CacheHandle(DyldCache(open_dir), cache_uuid, main_path, farm)


def build_dsc_from_cache(cache: DyldCache, cache_uuid: bytes) -> tuple[bytes, int, int]:
    """Build the dsc file of ``cache``: ``(bytes, n_ranges, n_uuids)``.

    One UUID descriptor per image of the cache (its ``LC_UUID``, ``__TEXT`` vmaddr and vmsize,
    its path); one range per non-empty ``__TEXT,__cstring`` / ``__TEXT,__oslogstring`` section.
    """
    if not cache.mappings:
        raise ValueError("the cache has no mappings")
    base = cache.mappings[0].address
    images: list[DscImage] = []
    for image in cache.images:
        try:
            head = cache.read(image.address, 32)
            if struct.unpack_from("<I", head, 0)[0] != MH_MAGIC_64:
                continue
            sizeofcmds = struct.unpack_from("<I", head, 20)[0]
            macho = MachO(cache.read(image.address, 32 + sizeofcmds), 0)
            uuid = macho.uuid()
            if uuid is None:
                continue
            text = macho.segment(TEXT_SEGMENT)
            ranges = tuple(
                DscRange(section.address, cache.read(section.address, section.size))
                for section in macho.sections
                if section.segment == TEXT_SEGMENT
                and section.name in STRING_SECTIONS
                and section.size
            )
        except (ValueError, MachOError, UnsupportedFormat):
            continue
        images.append(DscImage(uuid, text.address, text.size, image.path, ranges))
    blob = build_dsc(cache_uuid, base, images)
    n_ranges = sum(len(image.ranges) for image in images)
    return blob, n_ranges, len(images)


def build_dsc_from_cache_dir(directory: Path) -> tuple[bytes, bytes, int, int]:
    """Open the cache in ``directory`` and build its dsc file.

    Returns ``(bytes, cache UUID, n_ranges, n_uuids)``.
    """
    handle = open_cache(directory)
    try:
        blob, n_ranges, n_uuids = build_dsc_from_cache(handle.cache, handle.uuid)
    finally:
        handle.close()
    return blob, handle.uuid, n_ranges, n_uuids


__all__ = [
    "ARCHES",
    "BuildStats",
    "CacheHandle",
    "FileJob",
    "FileResult",
    "Slice",
    "arch_matches",
    "build_dsc_from_cache",
    "build_dsc_from_cache_dir",
    "build_store",
    "file_image_ranges",
    "find_main_cache",
    "iter_files",
    "mach_slices",
    "open_cache",
    "process_file",
    "write_image_file",
]
