"""The dyld shared cache, rewritten in place (mission M1).

A cache image lives at its cache address, not in a file of its own: the main
file carries the image table (address and path of every image) and its
mappings, each sub-cache file carries its own mapping table.  A section of an
image is translated address -> (file, file offset) through those tables and
rewritten four bytes for four bytes, exactly like ``tools.pacstrip`` does on a
Mach-O file; the file sizes never change.

``ldraa``/``ldrab`` are counted but left alone: the cache builder strips
``LC_DATA_IN_CODE``, so a jump table or a literal inside ``__text`` can look
like one, and patch 0084 emulates the real ones at EL0.  The audit therefore
asks for zero PAC encoding of every other class.

Every mapping flagged ``text-stubs`` (flag 0x8) is rewritten too, as one range
of its own file: those are the stub islands shared by all images, no image
section lies in them, and left alone every ``braa x16, x17`` there traps
into the kernel's slow EL0 emulation (about 693 million traps per boot on
the macOS 27 cache).  The audit and the census cover them as well.

Two layouts are read, both from dyld's public ``cache-format.h``: the macOS
13.5 two-file layout (a main file plus one ``.01`` sub-cache, plain mapping
table at 0x10) and the macOS 27 split layout (a main file whose only mapping
holds the header, plus the sub-caches its array at 0x188 lists -- ``.01`` ...
``.79`` and composite suffixes such as ``.25.dylddata`` or ``.79.dyldlinkedit``
-- each with its own mapping-with-slide table at 0x138).  Every structure is
read from the file; nothing is assumed beyond the field offsets, and a cache
whose fields do not parse is refused rather than half-rewritten.

No Apple binary enters the repository: the tool reads and writes the files
given on the command line, and the tests build a synthetic cache.
"""

from __future__ import annotations

import argparse
import json
import mmap
import struct
import sys
from array import array
from collections.abc import Sequence
from dataclasses import dataclass, field
from pathlib import Path

from tools.pacstrip.census import CENSUS_CLASSES, TOP_BYTE_INDEX, TOP_BYTE_TABLE
from tools.pacstrip.rewrite import (
    Category,
    MachOError,
    classify_word,
    rewrite_word,
)

CACHE_MAGIC_PREFIX = b"dyld_v1"
MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
LC_SEGMENT = 0x1
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

MAPPING_OFFSET_FIELD = 0x10
MAPPING_WITH_SLIDE_FIELD = 0x138
SHARED_REGION_START_FIELD = 0xE0
SHARED_REGION_SIZE_FIELD = 0xE8
MAX_SLIDE_FIELD = 0xF0
SUB_CACHE_FIELD = 0x188
IMAGES_OFFSET_FIELD = 0x1C0
IMAGES_OFFSET_FALLBACK = 0x18

MAPPING_ENTRY_SIZE = 32
MAPPING_SLIDE_ENTRY_SIZE = 56
SUB_CACHE_ENTRY_SIZE = 56
IMAGE_ENTRY_SIZE = 32
CACHE_HEADER_SIZE = 0x400

# The slide info blob starts with a u32 version; 5 is the layout of macOS 27
# ({u32 version; u32 page_size; u32 page_starts_count; u32 pad; u64 value_add;
# u16 page_starts[]}).  A mapping with slideInfoFileSize == 0 has none.
SLIDE_INFO_VERSIONS = frozenset((1, 2, 3, 4, 5))

# SHARED_REGION_SIZE_ARM64 of xnu-12377.121.6, the default of --region-size.
DEFAULT_REGION_SIZE = 0x180000000

# The flag of the stub islands: mappings shared by all images that hold the
# auth stubs (adrp x17 / add x17 / ldr x16, [x17] / braa x16, x17).
MAPPING_FLAG_TEXT_STUBS = 0x8

# Mapping flags of dyld_cache_mapping_and_slide_info.
MAPPING_FLAG_NAMES = (
    (0x1, "auth"),
    (0x2, "dirty"),
    (0x4, "const"),
    (MAPPING_FLAG_TEXT_STUBS, "text-stubs"),
    (0x10, "dyn-config"),
    (0x20, "readonly"),
    (0x40, "const-tpro"),
)

# Top byte of every encoding the classifier names, a cheap pre-filter before
# the full classification, which makes the scan of 437 M words affordable.
# 0x9A/0xD5-0xD7/0xDA/0xF8 are the PAC space; 0x1E (FJCVTZS), 0x19/0x59/0x99/
# 0xD9 (LDAPUR/STLUR and their sized and signed forms), 0x6E (FCMLA/FCADD) and
# 0xCE (SHA-3, SHA-512, SM3, SM4) are the ARMv8.3+ classes the census counts.
PREFIX = frozenset((0x19, 0x1E, 0x59, 0x6E, 0x99, 0x9A, 0xCE, 0xD5, 0xD6, 0xD7, 0xD9, 0xDA, 0xF8))

# The same pre-filter as a 256-entry lookup over the top byte, extended with
# the top bytes of the extended census classes of tools.pacstrip.census: the
# common word costs one lookup of this table.
_PREFIX_TABLE = bytes(top in PREFIX for top in range(256))
SCAN_TOP_BYTE = bytes(a | b for a, b in zip(_PREFIX_TABLE, TOP_BYTE_TABLE, strict=True))

# The PAC classes the census also reports, counted through the rewrite's
# classify_word (unchanged); the extended classes come from census.py.
CENSUS_PAC_CLASSES = (
    Category.RET,
    Category.BR,
    Category.BLR,
    Category.PAC_REG,
    Category.PSTATE,
    Category.LDRAA,
    Category.LDRAA_NO_EQUIV,
    Category.HINT_PAC,
)

# The legacy ARMv8.3+ categories of the rewrite, still reported by the census
# under their own names (ldapur/stlur included, as classify_word counts them).
CENSUS_V83_CLASSES = (
    Category.V83_FJCVTZS,
    Category.V83_LDAPUR,
    Category.V83_STLUR,
    Category.V83_FCMLA,
    Category.V83_CRYPTO,
)

# The classes a census reports, in the order of the report.
CENSUS_REPORT_CLASSES = (
    *(c.value for c in CENSUS_PAC_CLASSES),
    *CENSUS_CLASSES,
    *(c.value for c in CENSUS_V83_CLASSES),
)

# Classes the audit requires to be zero after a rewrite.  LDRAA stays.
RESIDUAL = (
    Category.RET,
    Category.ERET,
    Category.BR,
    Category.BLR,
    Category.PACGA,
    Category.PAC_REG,
    Category.PSTATE,
)


class CacheError(ValueError):
    """Raised when the directory is not a dyld shared cache we can rewrite."""


@dataclass(frozen=True)
class Mapping:
    """One mapping of one cache file.

    ``slide_info_version`` is None when the mapping has no slide info
    (``slide_info_size == 0``); otherwise it is the version of the slide
    info blob at ``slide_info_offset`` in the same file.
    """

    address: int
    size: int
    file_offset: int
    init_prot: int
    file: str
    max_prot: int = 0
    flags: int = 0
    slide_info_offset: int = 0
    slide_info_size: int = 0
    slide_info_version: int | None = None

    @property
    def end(self) -> int:
        return self.address + self.size

    @property
    def flag_names(self) -> str:
        names = [name for bit, name in MAPPING_FLAG_NAMES if self.flags & bit]
        return "|".join(names) if names else "-"


@dataclass(frozen=True)
class ImageEntry:
    """One image of the cache: its cache address and its path."""

    address: int
    path: str


@dataclass(frozen=True)
class CodeRange:
    """One instruction section of one image, as a file range."""

    file: str
    offset: int
    size: int
    label: str


@dataclass
class CacheReport:
    """What a rewrite pass or an audit saw."""

    files: list[str] = field(default_factory=list)
    mappings: int = 0
    images: int = 0
    sections: int = 0
    instructions: int = 0
    code_bytes: int = 0
    stub_mappings: int = 0
    stub_bytes: int = 0
    counts: dict[Category, int] = field(default_factory=dict)
    changed_pages: dict[str, int] = field(default_factory=dict)
    sizes: dict[str, int] = field(default_factory=dict)

    def count(self, category: Category) -> int:
        return self.counts.get(category, 0)

    @property
    def pac_total(self) -> int:
        """PAC instructions rewritten or to be rewritten (LDRAA excluded)."""
        return sum(self.counts.get(c, 0) for c in RESIDUAL)

    @property
    def residual(self) -> int:
        """PAC encodings the audit still finds in the sections and stub islands."""
        return self.pac_total

    def as_dict(self) -> dict[str, object]:
        out: dict[str, object] = {
            "files": self.files,
            "sizes": self.sizes,
            "mappings": self.mappings,
            "images": self.images,
            "sections": self.sections,
            "instructions": self.instructions,
            "code_bytes": self.code_bytes,
            "stub_mappings": self.stub_mappings,
            "stub_bytes": self.stub_bytes,
            "pac_total": self.pac_total,
            "counts": {
                c.value: n for c, n in sorted(self.counts.items(), key=lambda kv: kv[0].value)
            },
        }
        if self.changed_pages:
            out["changed_pages"] = self.changed_pages
        return out


def _read_header(path: Path) -> dict[str, int | str]:
    with path.open("rb") as handle:
        buf = handle.read(CACHE_HEADER_SIZE)
    if len(buf) < CACHE_HEADER_SIZE or not buf.startswith(CACHE_MAGIC_PREFIX):
        raise CacheError(f"{path}: not a dyld shared cache file")
    magic = bytes(buf[:16]).split(b"\0")[0].decode("latin-1")
    mapping_offset, mapping_count = struct.unpack_from("<II", buf, MAPPING_OFFSET_FIELD)
    slide_offset, slide_count = struct.unpack_from("<II", buf, MAPPING_WITH_SLIDE_FIELD)
    shared_start, shared_size = struct.unpack_from("<QQ", buf, SHARED_REGION_START_FIELD)
    (max_slide,) = struct.unpack_from("<Q", buf, MAX_SLIDE_FIELD)
    images_offset, images_count = struct.unpack_from("<II", buf, IMAGES_OFFSET_FIELD)
    if images_count == 0:
        images_offset, images_count = struct.unpack_from("<II", buf, IMAGES_OFFSET_FALLBACK)
    sub_offset, sub_count = struct.unpack_from("<II", buf, SUB_CACHE_FIELD)
    return {
        "magic": magic,
        "mapping_offset": mapping_offset,
        "mapping_count": mapping_count,
        "slide_offset": slide_offset,
        "slide_count": slide_count,
        "shared_region_start": shared_start,
        "shared_region_size": shared_size,
        "max_slide": max_slide,
        "images_offset": images_offset,
        "images_count": images_count,
        "sub_cache_offset": sub_offset,
        "sub_cache_count": sub_count,
    }


def _read_slide_version(path: Path, offset: int, size: int) -> int:
    """The version word of the slide info blob at ``offset`` in ``path``."""
    if size == 0:
        raise CacheError(f"{path}: slide info of size 0 at {offset:#x}")
    file_size = path.stat().st_size
    if offset + 4 > file_size:
        raise CacheError(f"{path}: slide info at {offset:#x} is beyond the end of the file")
    with path.open("rb") as handle:
        handle.seek(offset)
        raw = handle.read(4)
    if len(raw) != 4:
        raise CacheError(f"{path}: slide info at {offset:#x} is truncated")
    version = struct.unpack("<I", raw)[0]
    if version not in SLIDE_INFO_VERSIONS:
        raise CacheError(f"{path}: slide info at {offset:#x} has version {version}")
    return version


def _read_mappings(path: Path) -> list[Mapping]:
    """The mappings of one cache file.

    The mapping-with-slide table (0x138/0x13C) is preferred when its count is
    non-zero, as in the macOS 27 split layout; the plain table (0x10/0x14)
    is the fallback of the older layouts.  The slide info version of each
    mapping is read from the blob in the same file.
    """
    header = _read_header(path)
    slide_count = int(header["slide_count"])
    with path.open("rb") as handle:
        if slide_count:
            handle.seek(int(header["slide_offset"]))
            raw = handle.read(slide_count * MAPPING_SLIDE_ENTRY_SIZE)
            if len(raw) != slide_count * MAPPING_SLIDE_ENTRY_SIZE:
                raise CacheError(f"{path}: mapping-with-slide table truncated")
            entries = [
                struct.unpack_from("<QQQQQQII", raw, i * MAPPING_SLIDE_ENTRY_SIZE)
                for i in range(slide_count)
            ]
        else:
            count = int(header["mapping_count"])
            handle.seek(int(header["mapping_offset"]))
            raw = handle.read(count * MAPPING_ENTRY_SIZE)
            if len(raw) != count * MAPPING_ENTRY_SIZE:
                raise CacheError(f"{path}: mapping table truncated")
            entries = [
                (a, s, fo, 0, 0, 0, maxp, initp)
                for a, s, fo, maxp, initp in (
                    struct.unpack_from("<QQQII", raw, i * MAPPING_ENTRY_SIZE) for i in range(count)
                )
            ]
    out: list[Mapping] = []
    for address, size, file_offset, slide_off, slide_size, flags, max_prot, init_prot in entries:
        version = None
        if slide_size:
            version = _read_slide_version(path, slide_off, slide_size)
        out.append(
            Mapping(
                address,
                size,
                file_offset,
                init_prot,
                path.name,
                max_prot=max_prot,
                flags=flags,
                slide_info_offset=slide_off,
                slide_info_size=slide_size,
                slide_info_version=version,
            )
        )
    return out


def _has_numeric_sub_suffix(name: str) -> bool:
    """Whether ``name`` carries a numeric sub-cache suffix (``.01``, ``.25.dylddata``)."""
    return any(part.isdigit() for part in name.split(".")[1:])


def cache_files(directory: Path) -> tuple[Path, list[Path]]:
    """The main cache file of ``directory`` and its sub-cache files, in order.

    The main file is the one ``dyld_shared_cache_*`` file without a numeric
    sub-cache suffix; ``.map``, ``.atlas`` and ``.symbols`` are ignored.  The
    sub-cache files are returned in the order of the main file's sub-cache
    array (0x188), by suffix: any number of them, with composite suffixes
    (``.25.dylddata``) included.  A sub-cache listed but absent is a
    CacheError, and so is a ``dyld_shared_cache_*`` file that is neither the
    main file nor listed.
    """
    directory = Path(directory)
    if not directory.is_dir():
        raise CacheError(f"{directory}: not a directory")
    candidates = [
        p
        for p in sorted(directory.iterdir())
        if p.is_file()
        and p.name.startswith("dyld_shared_cache_")
        and p.suffix not in (".map", ".atlas", ".symbols")
    ]
    mains = [p for p in candidates if not _has_numeric_sub_suffix(p.name)]
    if not mains:
        raise CacheError(f"{directory}: no dyld_shared_cache_* main cache file")
    if len(mains) > 1:
        raise CacheError(f"{directory}: several main cache files: {[p.name for p in mains]}")
    main = mains[0]
    header = _read_header(main)
    subs: list[Path] = []
    listed: set[str] = set()
    if int(header["sub_cache_count"]):
        with main.open("rb") as handle:
            handle.seek(int(header["sub_cache_offset"]))
            raw = handle.read(int(header["sub_cache_count"]) * SUB_CACHE_ENTRY_SIZE)
        if len(raw) != int(header["sub_cache_count"]) * SUB_CACHE_ENTRY_SIZE:
            raise CacheError(f"{main}: sub-cache table truncated")
        for i in range(int(header["sub_cache_count"])):
            entry = raw[i * SUB_CACHE_ENTRY_SIZE : (i + 1) * SUB_CACHE_ENTRY_SIZE]
            suffix = entry[24:56].split(b"\0")[0].decode("latin-1")
            if not suffix:
                raise CacheError(f"{main}: sub-cache entry {i} has no suffix")
            sub = main.with_name(main.name + suffix)
            if not sub.is_file():
                raise CacheError(f"{main}: sub-cache {sub.name} is missing")
            listed.add(sub.name)
            subs.append(sub)
    for p in candidates:
        if p != main and p.name not in listed:
            raise CacheError(
                f"{directory}: {p.name} is neither the main cache file "
                "nor listed in its sub-cache array"
            )
    return main, subs


def _parse_image_sections(path: Path, offset: int) -> list[tuple[str, int, int, int]]:
    """(label, address, size, flags) of every section of the image at ``offset``."""
    with path.open("rb") as handle:
        handle.seek(offset)
        head = handle.read(32)
        if len(head) != 32:
            raise CacheError(f"{path}: truncated Mach-O header at {offset:#x}")
        magic, _cputype, _cpusub, _filetype, ncmds, sizeofcmds = struct.unpack_from("<IiiIII", head)
        if magic != MH_MAGIC_64:
            raise CacheError(f"{path}: no Mach-O at {offset:#x} (magic {magic:#x})")
        commands = handle.read(sizeofcmds)
    if len(commands) != sizeofcmds:
        raise CacheError(f"{path}: truncated load commands at {offset:#x}")
    out: list[tuple[str, int, int, int]] = []
    pos = 0
    for _ in range(ncmds):
        if pos + 8 > len(commands):
            raise CacheError(f"{path}: truncated load command at {offset:#x}")
        cmd, cmdsize = struct.unpack_from("<II", commands, pos)
        if cmdsize < 8 or pos + cmdsize > len(commands):
            raise CacheError(f"{path}: malformed load command at {offset:#x}")
        if cmd in (LC_SEGMENT_64, LC_SEGMENT):
            if cmd != LC_SEGMENT_64:
                raise CacheError(f"{path}: 32-bit segment in an arm64 cache image")
            segname = commands[pos + 8 : pos + 24].split(b"\0")[0].decode("latin-1")
            nsects = struct.unpack_from("<I", commands, pos + 64)[0]
            for i in range(nsects):
                start = pos + 72 + 80 * i
                if start + 80 > pos + cmdsize:
                    raise CacheError(f"{path}: truncated section table at {offset:#x}")
                sectname = commands[start : start + 16].split(b"\0")[0].decode("latin-1")
                address, size = struct.unpack_from("<QQ", commands, start + 32)
                flags = struct.unpack_from("<I", commands, start + 64)[0]
                out.append((f"{segname},{sectname}", address, size, flags))
        pos += cmdsize
    return out


class DyldCache:
    """The files, mappings and images of one dyld shared cache directory."""

    def __init__(self, directory: Path):
        self.directory = Path(directory)
        self.main, self.subcaches = cache_files(self.directory)
        self.files = [self.main, *self.subcaches]
        self.per_file: list[tuple[Path, list[Mapping]]] = [
            (path, _read_mappings(path)) for path in self.files
        ]
        self.mappings: list[Mapping] = []
        for _path, mappings in self.per_file:
            self.mappings.extend(mappings)
        self.mappings.sort(key=lambda m: m.address)
        for previous, current in zip(self.mappings, self.mappings[1:], strict=False):
            if current.address < previous.end:
                raise CacheError(
                    f"{current.file}: mapping at {current.address:#x} overlaps "
                    f"{previous.file} ending at {previous.end:#x}"
                )

    def translate(self, address: int, size: int = 1) -> tuple[str, int]:
        """The (file, file offset) of ``[address, address + size)``."""
        lo, hi = 0, len(self.mappings)
        while lo < hi:
            middle = (lo + hi) // 2
            if self.mappings[middle].address <= address:
                lo = middle + 1
            else:
                hi = middle
        if lo == 0:
            raise CacheError(f"address {address:#x} is below every mapping")
        mapping = self.mappings[lo - 1]
        if address + size > mapping.end:
            raise CacheError(
                f"[{address:#x}, {address + size:#x}) crosses the mapping at {mapping.address:#x}"
            )
        return mapping.file, mapping.file_offset + (address - mapping.address)

    def images(self) -> list[ImageEntry]:
        header = _read_header(self.main)
        offset, count = int(header["images_offset"]), int(header["images_count"])
        entries: list[ImageEntry] = []
        with self.main.open("rb") as handle:
            handle.seek(offset)
            raw = handle.read(count * IMAGE_ENTRY_SIZE)
            if len(raw) != count * IMAGE_ENTRY_SIZE:
                raise CacheError(f"{self.main}: image table truncated")
            for i in range(count):
                address, _mod_time, _inode, path_offset, _pad = struct.unpack_from(
                    "<QQQII", raw, i * IMAGE_ENTRY_SIZE
                )
                handle.seek(path_offset)
                path = handle.read(1024).split(b"\0")[0].decode("latin-1")
                entries.append(ImageEntry(address, path))
        return entries

    def code_ranges(self, image: ImageEntry) -> list[CodeRange]:
        """The instruction sections of ``image``, as ranges of their cache files."""
        file, offset = self.translate(image.address, 32)
        ranges: list[CodeRange] = []
        for label, address, size, flags in _parse_image_sections(self.main.with_name(file), offset):
            if not size or not flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS):
                continue
            if size % 4:
                raise CacheError(
                    f"{image.path}:{label}: {size} bytes is not a whole number of words"
                )
            section_file, section_offset = self.translate(address, size)
            ranges.append(CodeRange(section_file, section_offset, size, f"{image.path}:{label}"))
        return ranges

    def stub_ranges(self) -> list[tuple[Mapping, CodeRange]]:
        """The text-stubs mappings (flag 0x8) of the cache, as code ranges.

        Each is returned once, as one range covering its whole extent in its
        own file, labelled ``<file>:text-stubs``: the stub islands are shared
        by all images and no image section lies in them.
        """
        out: list[tuple[Mapping, CodeRange]] = []
        seen: set[tuple[str, int, int]] = set()
        for mapping in self.mappings:
            if not mapping.flags & MAPPING_FLAG_TEXT_STUBS:
                continue
            key = (mapping.file, mapping.file_offset, mapping.size)
            if key in seen:
                continue  # the same mapping is never added twice
            seen.add(key)
            out.append(
                (
                    mapping,
                    CodeRange(
                        mapping.file,
                        mapping.file_offset,
                        mapping.size,
                        f"{mapping.file}:text-stubs",
                    ),
                )
            )
        return out


def _with_stub_ranges(
    image_ranges: Sequence[CodeRange], stubs: Sequence[tuple[Mapping, CodeRange]]
) -> list[CodeRange]:
    """The image ranges plus the text-stubs ranges, overlaps refused.

    A text-stubs range that overlaps a range already present -- an image
    section or another stub island of the same file -- is a CacheError
    naming both.
    """
    out = list(image_ranges)
    spans: dict[str, list[tuple[int, int, str]]] = {}
    for code in image_ranges:
        spans.setdefault(code.file, []).append(
            (code.offset, code.offset + code.size, f"the image section {code.label}")
        )
    for mapping, stub in stubs:
        description = f"the text-stubs mapping at {mapping.address:#x} of {stub.file}"
        for start, end, other in spans.get(stub.file, ()):
            if stub.offset < end and start < stub.offset + stub.size:
                raise CacheError(f"{stub.file}: {description} overlaps {other}")
        spans.setdefault(stub.file, []).append((stub.offset, stub.offset + stub.size, description))
        out.append(stub)
    return out


@dataclass(frozen=True)
class FileLayout:
    """One cache file of a layout report: its name, size and mappings."""

    name: str
    size: int
    mappings: tuple[Mapping, ...]


@dataclass
class LayoutReport:
    """What ``--layout`` reports about one cache directory."""

    magic: str
    shared_region_start: int
    shared_region_size: int
    max_slide: int
    files: list[FileLayout]
    images: int
    slide_versions: dict[int, int]
    region_size: int = DEFAULT_REGION_SIZE

    @property
    def file_count(self) -> int:
        return len(self.files)

    @property
    def sub_cache_count(self) -> int:
        return len(self.files) - 1

    @property
    def mappings(self) -> list[Mapping]:
        return [m for file in self.files for m in file.mappings]

    @property
    def lowest_address(self) -> int:
        return min((m.address for m in self.mappings), default=0)

    @property
    def highest_end(self) -> int:
        return max((m.end for m in self.mappings), default=0)

    @property
    def span(self) -> int:
        """The extent the mappings reach inside the shared region."""
        return self.highest_end - self.shared_region_start

    @property
    def requested_excess(self) -> int:
        """sharedRegionSize minus the region size (negative when it fits)."""
        return self.shared_region_size - self.region_size

    @property
    def span_excess(self) -> int:
        """The mapping span minus the region size (negative when it fits)."""
        return self.span - self.region_size

    @property
    def requested_with_slide_excess(self) -> int:
        return self.shared_region_size + self.max_slide - self.region_size

    @property
    def span_with_slide_excess(self) -> int:
        return self.span + self.max_slide - self.region_size

    def as_dict(self) -> dict[str, object]:
        return {
            "magic": self.magic,
            "shared_region_start": self.shared_region_start,
            "shared_region_size": self.shared_region_size,
            "max_slide": self.max_slide,
            "region_size": self.region_size,
            "files": [
                {
                    "name": f.name,
                    "size": f.size,
                    "mappings": [
                        {
                            "address": m.address,
                            "size": m.size,
                            "file_offset": m.file_offset,
                            "max_prot": m.max_prot,
                            "init_prot": m.init_prot,
                            "flags": m.flags,
                            "slide_info_offset": m.slide_info_offset,
                            "slide_info_size": m.slide_info_size,
                            "slide_info_version": m.slide_info_version,
                        }
                        for m in f.mappings
                    ],
                }
                for f in self.files
            ],
            "file_count": self.file_count,
            "sub_cache_count": self.sub_cache_count,
            "images": self.images,
            "mapping_count": len(self.mappings),
            "lowest_address": self.lowest_address,
            "highest_end": self.highest_end,
            "span": self.span,
            "slide_versions": {str(v): n for v, n in sorted(self.slide_versions.items())},
            "requested_excess": self.requested_excess,
            "span_excess": self.span_excess,
            "requested_with_slide_excess": self.requested_with_slide_excess,
            "span_with_slide_excess": self.span_with_slide_excess,
        }


def layout_cache(directory: Path, region_size: int = DEFAULT_REGION_SIZE) -> LayoutReport:
    """The layout of one cache directory: region, files, mappings, slide info.

    A measurement only: nothing is written.  ``region_size`` is the size the
    cache is compared against (``SHARED_REGION_SIZE_ARM64`` by default).
    """
    cache = DyldCache(directory)
    header = _read_header(cache.main)
    files = [
        FileLayout(path.name, path.stat().st_size, tuple(mappings))
        for path, mappings in cache.per_file
    ]
    versions: dict[int, int] = {}
    for mapping in cache.mappings:
        if mapping.slide_info_version is not None:
            versions[mapping.slide_info_version] = versions.get(mapping.slide_info_version, 0) + 1
    return LayoutReport(
        magic=str(header["magic"]),
        shared_region_start=int(header["shared_region_start"]),
        shared_region_size=int(header["shared_region_size"]),
        max_slide=int(header["max_slide"]),
        files=files,
        images=len(cache.images()),
        slide_versions=versions,
        region_size=region_size,
    )


def _rewrite_ranges(
    path: str, ranges: Sequence[tuple[int, int]], rewrite: bool, ldraa: bool = False
) -> tuple[str, dict[Category, int], int, set[int]]:
    """Rewrite (or only count) the words of ``ranges`` in ``path``.

    Returns the file name, the per-class counts, the number of words seen and
    the 4 KiB pages that changed.
    """
    counts: dict[Category, int] = {}
    words_seen = 0
    changed: set[int] = set()
    with open(path, "r+b" if rewrite else "rb") as handle:
        mapped = mmap.mmap(
            handle.fileno(), 0, access=mmap.ACCESS_WRITE if rewrite else mmap.ACCESS_READ
        )
        try:
            for start, size in ranges:
                words = array("I")
                words.frombytes(mapped[start : start + size])
                words_seen += len(words)
                dirty = False
                for index, word in enumerate(words):
                    if (word >> 24) not in PREFIX:
                        continue
                    category = classify_word(word)
                    if category is Category.OTHER:
                        continue
                    counts[category] = counts.get(category, 0) + 1
                    if not rewrite or category is Category.LDRAA_NO_EQUIV:
                        continue  # no LDUR reaches it: left to the EL0 trap fallback (patch 0084)
                    if category is Category.LDRAA and not ldraa:
                        continue  # by default the whole family goes to that fallback too
                    new_word, _ = rewrite_word(word)
                    if new_word != word:
                        words[index] = new_word
                        changed.add((start + index * 4) >> 12)
                        dirty = True
                if dirty:
                    mapped[start : start + size] = words.tobytes()
        finally:
            if rewrite:
                mapped.flush()
            mapped.close()
    return path, counts, words_seen, changed


def rewrite_cache(
    directory: Path,
    rewrite: bool = True,
    jobs: int = 1,
    limit: int = 0,
    ldraa: bool = False,
) -> CacheReport:
    """Rewrite (or audit) the instruction sections and the stub islands of the cache.

    Every instruction section of every image is rewritten, and so is every
    mapping flagged ``text-stubs`` (0x8), as one range of its own file through
    the same pass: the stub islands are shared by all images and no image
    section lies in them, so without them every ``braa x16, x17`` there would
    trap into the kernel's EL0 emulation.  A stub island belongs to no image,
    so ``limit`` (only the first N images) does not exclude them.

    With ``ldraa`` the LDRAA/LDRAB words whose offset fits an LDUR are rewritten too (the others,
    and all of them without it, are emulated at EL0 by the kernel, patch 0084 and 0099).

    ``rewrite=False`` only counts, and the caller audits the result.  ``jobs``
    above one hands the ranges of each file to a pool of processes: the ranges
    of one file never overlap, so the writes commute.
    """
    cache = DyldCache(directory)
    images = cache.images()
    if limit:
        images = images[:limit]
    image_ranges: list[CodeRange] = []
    for image in images:
        image_ranges.extend(cache.code_ranges(image))
    stubs = cache.stub_ranges()
    _with_stub_ranges(image_ranges, stubs)  # refuses an image section lying in a stub island
    per_file: dict[str, list[tuple[int, int]]] = {}
    report = CacheReport(files=[p.name for p in cache.files], mappings=len(cache.mappings))
    report.images = len(images)
    sizes_before = {p.name: p.stat().st_size for p in cache.files}
    for code in image_ranges:
        per_file.setdefault(code.file, []).append((code.offset, code.size))
        report.sections += 1
        report.code_bytes += code.size
    for _mapping, stub in stubs:
        per_file.setdefault(stub.file, []).append((stub.offset, stub.size))
        report.stub_mappings += 1
        report.stub_bytes += stub.size
    jobs_list: list[tuple[str, list[tuple[int, int]]]] = []
    for name, ranges in per_file.items():
        ranges.sort()
        chunk = max(1, len(ranges) // max(1, jobs) + 1) if jobs > 1 else len(ranges)
        for start in range(0, len(ranges), chunk):
            jobs_list.append((str(cache.directory / name), ranges[start : start + chunk]))

    results: list[tuple[str, dict[Category, int], int, set[int]]] = []
    if jobs > 1 and len(jobs_list) > 1:
        from multiprocessing import Pool

        with Pool(min(jobs, len(jobs_list))) as pool:
            results = pool.starmap(_rewrite_ranges, [(p, r, rewrite, ldraa) for p, r in jobs_list])
    else:
        results = [_rewrite_ranges(path, ranges, rewrite, ldraa) for path, ranges in jobs_list]

    for path, counts, words_seen, changed in results:
        report.instructions += words_seen
        for category, number in counts.items():
            report.counts[category] = report.counts.get(category, 0) + number
        name = Path(path).name
        if changed:
            report.changed_pages[name] = len(changed)

    sizes_after = {p.name: p.stat().st_size for p in cache.files}
    if sizes_after != sizes_before:
        raise CacheError(
            f"{cache.directory}: a rewrite changed a file size: {sizes_before} -> {sizes_after}"
        )
    report.sizes = sizes_after
    return report


def audit_cache(directory: Path, jobs: int = 1) -> CacheReport:
    """Count the PAC encodings that remain in the sections and the stub islands."""
    return rewrite_cache(directory, rewrite=False, jobs=jobs)


@dataclass
class CensusReport:
    """The instruction classes a Cortex-A76 lacks, per instruction section.

    ``by_section`` is keyed by ``<image path>:<segment>,<section>``, the label
    ``DyldCache.code_ranges()`` gives, or by ``<file>:text-stubs`` for a stub
    island; the class keys are the PAC category
    names of the rewrite (counted through ``classify_word``, unchanged), the
    extended class names of ``tools.pacstrip.census``, and the legacy v83
    category names.  ``by_image`` aggregates it by dropping the part after
    the last colon.
    """

    sections: int = 0
    instructions: int = 0
    by_section: dict[str, dict[str, int]] = field(default_factory=dict)

    def _bump(self, label: str, name: str) -> None:
        counts = self.by_section.setdefault(label, {})
        counts[name] = counts.get(name, 0) + 1

    def total(self, category: Category | str) -> int:
        name = category.value if isinstance(category, Category) else category
        return sum(counts.get(name, 0) for counts in self.by_section.values())

    def totals(self) -> dict[str, int]:
        out: dict[str, int] = {}
        for counts in self.by_section.values():
            for name, number in counts.items():
                out[name] = out.get(name, 0) + number
        return out

    def by_image(self) -> dict[str, dict[str, int]]:
        out: dict[str, dict[str, int]] = {}
        for label, counts in self.by_section.items():
            image = label.rsplit(":", 1)[0]
            merged = out.setdefault(image, {})
            for name, number in counts.items():
                merged[name] = merged.get(name, 0) + number
        return out

    def top_images(self, category: Category | str, count: int = 8) -> list[tuple[str, int]]:
        name = category.value if isinstance(category, Category) else category
        images = self.by_image()
        ranked = sorted(
            ((path, counts.get(name, 0)) for path, counts in images.items()),
            key=lambda item: (-item[1], item[0]),
        )
        return [(path, number) for path, number in ranked[:count] if number]


def _census_word(word: int, counts: dict[str, int]) -> None:
    """Count one word: the rewrite's classes first, then the census classes.

    A word that lands in both (fjcvtzs is v83_fjcvtzs for the rewrite and
    fjcvtzs for the census) is counted under both names; pacga shares its
    name and is counted once.
    """
    category = classify_word(word)
    if category is not Category.OTHER:
        counts[category.value] = counts.get(category.value, 0) + 1
    for mask, value, name in TOP_BYTE_INDEX.get(word >> 24, ()):
        if (word & mask) == value:
            if category is Category.OTHER or category.value != name:
                counts[name] = counts.get(name, 0) + 1
            return


def _census_ranges(
    directory: Path, ranges: list[CodeRange]
) -> tuple[int, int, dict[str, dict[str, int]]]:
    """Scan ``ranges`` of ``directory`` and return (sections, words, counts)."""
    mapped: dict[str, mmap.mmap] = {}
    handles: list[object] = []
    sections = 0
    instructions = 0
    by_section: dict[str, dict[str, int]] = {}
    try:
        for code in ranges:
            if code.file not in mapped:
                handle = open(Path(directory) / code.file, "rb")  # noqa: SIM115
                handles.append(handle)
                mapped[code.file] = mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ)
            body = mapped[code.file][code.offset : code.offset + code.size]
            words = array("I")
            words.frombytes(body)
            sections += 1
            instructions += len(words)
            counts: dict[str, int] = {}
            for word in words:
                if SCAN_TOP_BYTE[word >> 24]:
                    _census_word(word, counts)
            if counts:
                by_section[code.label] = counts
    finally:
        for mapping in mapped.values():
            mapping.close()
        for handle in handles:
            handle.close()  # type: ignore[attr-defined]
    return sections, instructions, by_section


def census_cache(directory: Path, jobs: int = 1, progress: bool = False) -> CensusReport:
    """Count the instruction classes of every instruction section and stub island.

    One pass, section by section: the census is a measurement, not a rewrite,
    and the section a hit belongs to is part of the answer (a crypto routine
    in one library is not the same finding as one in libSystem).  The
    text-stubs mappings (flag 0x8) are counted too, each under its
    ``<file>:text-stubs`` label.  With
    ``jobs`` above one the sections are split across processes; the counts
    are the same as with one process.  ``progress`` reports words per second
    on stderr.
    """
    import time

    cache = DyldCache(directory)
    work: list[CodeRange] = []
    for image in cache.images():
        work.extend(cache.code_ranges(image))
    work = _with_stub_ranges(work, cache.stub_ranges())
    report = CensusReport()
    started = time.monotonic()
    if jobs > 1 and len(work) > 1:
        from multiprocessing import Pool

        chunk = max(1, len(work) // jobs)
        chunks = [work[i : i + chunk] for i in range(0, len(work), chunk)]
        with Pool(min(jobs, len(chunks))) as pool:
            if progress:
                done = 0
                results = pool.imap_unordered(
                    _census_worker, [(cache.directory, c) for c in chunks]
                )
                for done, (sections, instructions, by_section) in enumerate(results, start=1):
                    report.sections += sections
                    report.instructions += instructions
                    _merge_census(report.by_section, by_section)
                    elapsed = time.monotonic() - started
                    if elapsed > 0:
                        print(
                            f"census: {report.instructions} words in {elapsed:.1f}s "
                            f"({report.instructions / elapsed:.0f} words/s), "
                            f"{done}/{len(chunks)} chunks",
                            file=sys.stderr,
                        )
            else:
                for sections, instructions, by_section in pool.map(
                    _census_worker, [(cache.directory, c) for c in chunks]
                ):
                    report.sections += sections
                    report.instructions += instructions
                    _merge_census(report.by_section, by_section)
    else:
        report.sections, report.instructions, by_section = _census_ranges(cache.directory, work)
        report.by_section = by_section
        if progress:
            elapsed = time.monotonic() - started
            if elapsed > 0:
                print(
                    f"census: {report.instructions} words in {elapsed:.1f}s "
                    f"({report.instructions / elapsed:.0f} words/s)",
                    file=sys.stderr,
                )
    return report


def _census_worker(
    args: tuple[Path, list[CodeRange]],
) -> tuple[int, int, dict[str, dict[str, int]]]:
    directory, ranges = args
    return _census_ranges(directory, ranges)


def _merge_census(target: dict[str, dict[str, int]], source: dict[str, dict[str, int]]) -> None:
    for label, counts in source.items():
        merged = target.setdefault(label, {})
        for name, number in counts.items():
            merged[name] = merged.get(name, 0) + number


def _parse_size(text: str) -> int:
    """Parse a byte size: decimal, 0x hex, or with a K/M/G (1024) suffix."""
    value = text.strip().lower()
    multiplier = 1
    for suffix, factor in (
        ("kib", 1 << 10),
        ("mib", 1 << 20),
        ("gib", 1 << 30),
        ("kb", 1 << 10),
        ("mb", 1 << 20),
        ("gb", 1 << 30),
        ("k", 1 << 10),
        ("m", 1 << 20),
        ("g", 1 << 30),
    ):
        if value.endswith(suffix):
            multiplier = factor
            value = value[: -len(suffix)]
            break
    return int(value, 0) * multiplier


def _print_layout(report: LayoutReport, directory: Path) -> None:
    print(
        f"{directory}: magic {report.magic!r}, {report.file_count} files "
        f"(1 main + {report.sub_cache_count} sub-caches), {report.images} images, "
        f"{len(report.mappings)} mappings"
    )
    print(
        f"  shared region: start {report.shared_region_start:#x} "
        f"size {report.shared_region_size:#x} maxSlide {report.max_slide:#x}"
    )
    print(
        f"  mappings span {report.lowest_address:#x}..{report.highest_end:#x} "
        f"({report.span:#x} bytes of the region)"
    )
    versions = ", ".join(f"v{v} x{n}" for v, n in sorted(report.slide_versions.items())) or "none"
    print(f"  slide info: {versions}")
    print(
        f"  region size {report.region_size:#x}: requested exceeds by "
        f"{report.requested_excess:#x}, span by {report.span_excess:#x}; "
        f"with maxSlide: {report.requested_with_slide_excess:#x}, "
        f"{report.span_with_slide_excess:#x}"
    )
    for file in report.files:
        for m in file.mappings:
            slide = (
                f"slide=v{m.slide_info_version}" if m.slide_info_version is not None else "no-slide"
            )
            print(
                f"  {file.name}  {file.size} bytes  {m.address:#x}..{m.end:#x} "
                f"({m.size:#x}) maxprot={m.max_prot} initprot={m.init_prot} "
                f"flags={m.flags:#x}({m.flag_names}) {slide}"
            )
        if not file.mappings:
            print(f"  {file.name}  {file.size} bytes  (no mappings)")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.pacstrip.cache",
        description="Rewrite (or audit) the instruction sections and stub islands of a dyld "
        "shared cache.",
    )
    parser.add_argument("directory", type=Path, help="directory holding dyld_shared_cache_*")
    parser.add_argument(
        "--check", action="store_true", help="audit only: fail if a PAC encoding remains"
    )
    parser.add_argument("--json", action="store_true", help="print the report as one JSON object")
    parser.add_argument(
        "--jobs", type=int, default=1, help="processes used for the scan (default 1)"
    )
    parser.add_argument("--limit", type=int, default=0, help="only the first N images (testing)")
    parser.add_argument(
        "--ldraa",
        action="store_true",
        help="also rewrite the LDRAA/LDRAB words an LDUR can reach (default: leave them to the "
        "kernel's EL0 fallback)",
    )
    parser.add_argument(
        "--census",
        action="store_true",
        help="count the instruction classes a Cortex-A76 lacks, per section, change nothing",
    )
    parser.add_argument(
        "--layout",
        action="store_true",
        help="report the cache layout (region, files, mappings, slide info), change nothing",
    )
    parser.add_argument(
        "--region-size",
        type=_parse_size,
        default=DEFAULT_REGION_SIZE,
        help="region size the layout is compared against (default 0x180000000)",
    )
    parser.add_argument(
        "--progress", action="store_true", help="report words per second on stderr while scanning"
    )
    args = parser.parse_args(argv)

    if args.layout:
        try:
            report = layout_cache(args.directory, region_size=args.region_size)
        except (CacheError, MachOError, OSError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
        if args.json:
            print(json.dumps(report.as_dict(), sort_keys=True))
            return 0
        _print_layout(report, args.directory)
        return 0

    if args.census:
        try:
            census = census_cache(args.directory, jobs=args.jobs, progress=args.progress)
        except (CacheError, MachOError, OSError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
        if args.json:
            print(
                json.dumps(
                    {
                        "sections": census.sections,
                        "instructions": census.instructions,
                        "totals": census.totals(),
                        "by_section": census.by_section,
                    },
                    sort_keys=True,
                )
            )
            return 0
        print(f"{args.directory}: {census.sections} sections, {census.instructions} instructions")
        for name in CENSUS_REPORT_CLASSES:
            total = census.total(name)
            print(f"  {name}: {total}")
            for path, number in census.top_images(name):
                print(f"    {number:>8}  {path}")
        return 0

    try:
        report = rewrite_cache(
            args.directory,
            rewrite=not args.check,
            jobs=args.jobs,
            limit=args.limit,
            ldraa=args.ldraa,
        )
    except (CacheError, MachOError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2

    if args.check and report.residual:
        print(
            f"{args.directory}: {report.residual} PAC encodings remain "
            f"in {report.sections} sections and {report.stub_mappings} stub islands",
            file=sys.stderr,
        )
        return 1
    if args.json:
        print(json.dumps(report.as_dict(), sort_keys=True))
        return 0
    counts = ", ".join(
        f"{c.value}={n}" for c, n in sorted(report.counts.items(), key=lambda kv: kv[0].value)
    )
    print(
        f"{args.directory}: {len(report.files)} files, {report.mappings} mappings, "
        f"{report.images} images, {report.sections} sections, "
        f"{report.instructions} instructions, {report.code_bytes >> 20} MiB of code"
    )
    print(f"  stub islands: {report.stub_mappings} mappings, {report.stub_bytes} bytes")
    print(f"  {counts}")
    print(
        f"  pac_total={report.pac_total} "
        f"ldraa_left={report.count(Category.LDRAA) + report.count(Category.LDRAA_NO_EQUIV)} "
        f"hint_pac={report.count(Category.HINT_PAC)} "
        + " ".join(f"{c.value}={report.count(c)}" for c in CENSUS_V83_CLASSES)
    )
    if report.changed_pages:
        print(f"  changed pages: {report.changed_pages}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
