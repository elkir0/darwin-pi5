"""Tests for ``tools.uuidtext``: synthetic Mach-O files, a synthetic dyld cache, and the CLI.

Every fixture is built here with ``struct``; nothing of Apple's enters the repository.
"""

from __future__ import annotations

import os
import struct
import subprocess
import sys
from collections.abc import Callable
from pathlib import Path

import pytest

from tools.uuidtext import (
    DSC_HEADER,
    DSC_RANGE,
    DSC_UUID,
    IMAGE_ENTRY,
    IMAGE_HEADER,
    DscImage,
    DscRange,
    Lookup,
    build_dsc,
    build_image_file,
    image_file_parts,
    parse_dsc,
    parse_image_file,
    resolve,
    resolve_dsc,
    resolve_image_file,
    uuid_hex,
)
from tools.uuidtext.__main__ import main
from tools.uuidtext.build import (
    Slice,
    arch_matches,
    build_dsc_from_cache,
    build_dsc_from_cache_dir,
    build_store,
    find_main_cache,
    mach_slices,
    open_cache,
)

MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
LC_UUID = 0x1B
LC_SEGMENT_64 = 0x19
CPU_TYPE_ARM64 = 0x0100000C
CPU_TYPE_X86_64 = 0x01000007
CPU_SUBTYPE_ARM64E = 0x80000002
CPU_SUBTYPE_ARM64_ALL = 0x00000000
MH_EXECUTE = 2
MH_DYLIB = 6

UUID_A = bytes.fromhex("00112233445566778899aabbccddeeff")
UUID_B = bytes.fromhex("ffeeddccbbaa99887766554433221100")
UUID_C = bytes.fromhex("0123456789abcdeffedcba9876543210")
UUID_D = bytes.fromhex("deadbeefdeadbeefdeadbeefdeadbeef")

CACHE_BASE = 0x180000000
CACHE_UUID = bytes.fromhex("cafebabedeadbeef0011223344556677")


def _section(name: bytes, segment: bytes, address: int, size: int, offset: int) -> bytes:
    return struct.pack(
        "<16s16sQQIIIIIIII",
        name.ljust(16, b"\0"),
        segment.ljust(16, b"\0"),
        address,
        size,
        offset,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    )


def make_thin_macho(
    uuid: bytes,
    cstring: bytes = b"",
    oslog: bytes = b"",
    *,
    vmaddr: int = 0x100000000,
    cputype: int = CPU_TYPE_ARM64,
    cpusubtype: int = CPU_SUBTYPE_ARM64E,
    filetype: int = MH_EXECUTE,
    vmsize: int = 0x10000,
    file_base: int = 0,
) -> bytes:
    """A minimal thin arm64 Mach-O with an LC_UUID and a __TEXT segment holding two sections.

    The ``__cstring`` section lives at file offset ``file_base + 0x1000`` (vmaddr+0x1000), the
    ``__oslogstring`` one at ``file_base + 0x2000`` (vmaddr+0x2000); either may be empty, which
    leaves a zero-size section in the file.  ``file_base`` is what the load commands count from:
    0 for a thin file, and 0 in a real slice of a fat file too, whose load commands count from
    the slice (lipo writes ``__TEXT`` at fileoff 0 in every slice); it is the slice's offset only
    for an image that declares file offsets absolute in the whole file, which no real one does.
    """
    file_size = 0x2000 + len(oslog)
    lc_uuid = struct.pack("<II16s", LC_UUID, 24, uuid)
    segment = struct.pack(
        "<II16sQQQQIIII",
        LC_SEGMENT_64,
        72 + 2 * 80,
        b"__TEXT",
        vmaddr,
        vmsize,
        file_base,
        file_size,
        7,
        5,
        2,
        0,
    )
    sect_cstring = _section(
        b"__cstring", b"__TEXT", vmaddr + 0x1000, len(cstring), file_base + 0x1000
    )
    sect_oslog = _section(
        b"__oslogstring", b"__TEXT", vmaddr + 0x2000, len(oslog), file_base + 0x2000
    )
    commands = lc_uuid + segment + sect_cstring + sect_oslog
    header = struct.pack(
        "<IIIIIIII", MH_MAGIC_64, cputype, cpusubtype, filetype, 2, len(commands), 0, 0
    )
    body = bytearray(file_size)
    body[0 : len(header)] = header
    body[32 : 32 + len(commands)] = commands
    body[0x1000 : 0x1000 + len(cstring)] = cstring
    body[0x2000 : 0x2000 + len(oslog)] = oslog
    return bytes(body)


def make_fat(slices: list[tuple[int, int, Callable[[int], bytes]]], align: int = 0x1000) -> bytes:
    """A fat file (big-endian header) of ``(cputype, cpusubtype, macho factory)`` slices.

    Each factory is called with the offset its slice gets in the fat file, and each slice is
    padded to ``align`` (lipo aligns the slices of an arm64 file to 16 KiB). A slice made with
    the default ``file_base`` counts its file offsets from itself, as real slices do.
    """
    count = len(slices)
    header_size = 8 + 20 * count
    offsets: list[int] = []
    offset = (header_size + align - 1) & ~(align - 1)
    for _cputype, _cpusubtype, factory in slices:
        offsets.append(offset)
        offset += len(factory(offset))
    entries = bytearray()
    body = bytearray()
    for (cputype, cpusubtype, factory), slice_offset in zip(slices, offsets, strict=True):
        blob = factory(slice_offset)
        entries += struct.pack(">5I", cputype, cpusubtype, slice_offset, len(blob), 0)
        body += b"\0" * (slice_offset - header_size - len(body))
        body += blob
    return struct.pack(">II", FAT_MAGIC, count) + bytes(entries) + bytes(body)


def _write_cache_image(
    main: bytearray, uuid: bytes, address: int, cstring: bytes, oslog: bytes
) -> None:
    """Write one cache image into the main cache file's buffer at ``address``."""
    delta_cstring, delta_oslog = 0x100, 0x400
    lc_uuid = struct.pack("<II16s", LC_UUID, 24, uuid)
    segment = struct.pack(
        "<II16sQQQQIIII",
        LC_SEGMENT_64,
        72 + 2 * 80,
        b"__TEXT",
        address,
        0x800,
        0,
        0x800,
        7,
        5,
        2,
        0,
    )
    sect_cstring = _section(
        b"__cstring", b"__TEXT", address + delta_cstring, len(cstring), delta_cstring
    )
    sect_oslog = _section(
        b"__oslogstring", b"__TEXT", address + delta_oslog, len(oslog), delta_oslog
    )
    commands = lc_uuid + segment + sect_cstring + sect_oslog
    header = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        CPU_SUBTYPE_ARM64E,
        MH_DYLIB,
        2,
        len(commands),
        0,
        0,
    )
    off = address - CACHE_BASE
    main[off : off + len(header)] = header
    main[off + 32 : off + 32 + len(commands)] = commands
    main[off + delta_cstring : off + delta_cstring + len(cstring)] = cstring
    main[off + delta_oslog : off + delta_oslog + len(oslog)] = oslog


def build_fake_cache(root: Path) -> bytes:
    """Write a minimal split cache (main file only) into ``root``; return its header UUID.

    Two images: liba at CACHE_BASE+0x1000 with a cstring and an oslogstring, libb at
    CACHE_BASE+0x4000 with an oslogstring only.
    """
    from tools.dyldcache import MAIN_CACHE_NAME

    root.mkdir(parents=True)
    main = bytearray(0x8000)
    main[0:16] = b"dyld_v1  arm64\0"
    struct.pack_into("<II", main, 0x10, 0x100, 1)  # mappingOffset, mappingCount
    main[0x58:0x68] = CACHE_UUID
    struct.pack_into("<QQ", main, 0x88, 0x140, 2)  # imagesTextOffset, imagesTextCount
    struct.pack_into("<QQQII", main, 0x100, CACHE_BASE, 0x8000, 0, 5, 5)
    path_a = b"/usr/lib/liba.dylib\0"
    path_b = b"/usr/lib/libb.dylib\0"
    path_a_off = 0x200
    path_b_off = path_a_off + len(path_a)
    main[path_a_off : path_a_off + len(path_a)] = path_a
    main[path_b_off : path_b_off + len(path_b)] = path_b
    struct.pack_into("<16sQII", main, 0x140, UUID_A, CACHE_BASE + 0x1000, 0x800, path_a_off)
    struct.pack_into("<16sQII", main, 0x140 + 32, UUID_B, CACHE_BASE + 0x4000, 0x800, path_b_off)
    _write_cache_image(
        main, UUID_A, CACHE_BASE + 0x1000, b"cache hello %d\0cache bye\0", b"cache oslog\0"
    )
    _write_cache_image(main, UUID_B, CACHE_BASE + 0x4000, b"", b"oslog only\0")
    (root / MAIN_CACHE_NAME).write_bytes(bytes(main))
    return CACHE_UUID


def test_record_sizes() -> None:
    assert (IMAGE_HEADER.size, IMAGE_ENTRY.size) == (16, 8)
    assert (DSC_HEADER.size, DSC_RANGE.size, DSC_UUID.size) == (16, 24, 32)


def test_image_file_layout_is_byte_exact() -> None:
    blob = build_image_file([(0x2000, b"second\0"), (0x1000, b"first\0")], "/usr/libexec/x")
    expected = (
        struct.pack("<IIII", 0x66778899, 2, 1, 2)
        + struct.pack("<II", 0x1000, 6)
        + struct.pack("<II", 0x2000, 7)
        + b"first\0second\0"
        + b"/usr/libexec/x\0"
    )
    assert blob == expected


def test_image_file_roundtrip_and_resolve() -> None:
    blob = build_image_file(
        [(0x1000, b"hello %d\0bye\0"), (0x2000, b"oslog\0")], "/usr/lib/x.dylib"
    )
    store = parse_image_file(blob)
    assert (store.major, store.minor) == (2, 1)
    assert store.path == "/usr/lib/x.dylib"
    assert [(entry.offset, entry.size) for entry in store.entries] == [(0x1000, 13), (0x2000, 6)]
    assert store.entries[0].data_offset == 16 + 2 * 8
    assert resolve_image_file(store, 0x1000) == Lookup("hello %d", "/usr/lib/x.dylib")
    assert resolve_image_file(store, 0x1009).text == "bye"
    assert resolve_image_file(store, 0x2000).text == "oslog"
    assert resolve_image_file(store, 0x3000) is None
    assert resolve(store, 0x1000).text == "hello %d"


def test_parse_image_file_rejects_other_signatures() -> None:
    with pytest.raises(ValueError, match="signature"):
        parse_image_file(struct.pack("<IIII", 0x11223344, 2, 1, 0) + b"/x\0")


def test_dsc_layout_is_byte_exact() -> None:
    images = [
        DscImage(
            UUID_A, 0x180004000, 0x2000, "/usr/lib/liba.dylib", (DscRange(0x180005000, b"aaa\0"),)
        ),
        DscImage(
            UUID_B,
            0x180008000,
            0x1000,
            "/usr/lib/libb.dylib",
            (DscRange(0x180008200, b"cc\0"), DscRange(0x180008100, b"bb\0")),
        ),
    ]
    blob = build_dsc(bytes(range(16)), 0x180000000, images)
    data_start = 16 + 3 * 24 + 2 * 32
    path_a = b"/usr/lib/liba.dylib\0"
    path_b = b"/usr/lib/libb.dylib\0"
    expected = bytearray()
    expected += struct.pack("<IHHII", 0x64736368, 2, 0, 3, 2)
    expected += struct.pack("<QIIQ", 0x5000, data_start, 4, 0)
    expected += struct.pack("<QIIQ", 0x8100, data_start + 4, 3, 1)
    expected += struct.pack("<QIIQ", 0x8200, data_start + 7, 3, 1)
    expected += struct.pack("<QI16sI", 0x4000, 0x2000, UUID_A, data_start + 10)
    expected += struct.pack("<QI16sI", 0x8000, 0x1000, UUID_B, data_start + 10 + len(path_a))
    expected += b"aaa\0" + b"bb\0" + b"cc\0" + path_a + path_b
    assert blob == bytes(expected)


def test_dsc_roundtrip_and_resolve() -> None:
    images = [
        DscImage(
            UUID_A, 0x180004000, 0x2000, "/usr/lib/liba.dylib", (DscRange(0x180005000, b"aaa\0"),)
        ),
        DscImage(
            UUID_B, 0x180008000, 0x1000, "/usr/lib/libb.dylib", (DscRange(0x180008100, b"bb\0"),)
        ),
    ]
    store = parse_dsc(build_dsc(CACHE_UUID, 0x180000000, images))
    assert (store.major, store.minor) == (2, 0)
    assert [entry.range_offset for entry in store.ranges] == [0x5000, 0x8100]
    assert [(u.text_offset, u.text_size) for u in store.uuids] == [
        (0x4000, 0x2000),
        (0x8000, 0x1000),
    ]
    hit = resolve_dsc(store, 0x5000)
    assert hit == Lookup("aaa", "/usr/lib/liba.dylib", UUID_A)
    assert resolve_dsc(store, 0x8101).text == "b"
    assert resolve_dsc(store, 0x9000) is None
    assert resolve(store, 0x5000).path == "/usr/lib/liba.dylib"


def test_uuid_hex_and_file_parts() -> None:
    assert uuid_hex(UUID_A) == "00112233445566778899AABBCCDDEEFF"
    assert image_file_parts("00112233445566778899AABBCCDDEEFF") == (
        "00",
        "112233445566778899AABBCCDDEEFF",
    )
    with pytest.raises(ValueError, match="32"):
        image_file_parts("xyz")
    with pytest.raises(ValueError, match="16 bytes"):
        uuid_hex(b"\0" * 15)


def test_mach_slices_and_arch_filter() -> None:
    thin = make_thin_macho(UUID_A, b"x\0")
    assert mach_slices(thin) == [Slice(0, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E)]
    fat = make_fat(
        [
            (
                CPU_TYPE_ARM64,
                CPU_SUBTYPE_ARM64E,
                lambda _off: make_thin_macho(UUID_A, b"e\0"),
            ),
            (
                CPU_TYPE_ARM64,
                CPU_SUBTYPE_ARM64_ALL,
                lambda _off: make_thin_macho(UUID_B, b"p\0"),
            ),
            (CPU_TYPE_X86_64, 3, lambda off: b"not a macho slice"),
        ]
    )
    slices = mach_slices(fat)
    assert [(s.cputype, s.cpusubtype) for s in slices] == [
        (CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E),
        (CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL),
        (CPU_TYPE_X86_64, 3),
    ]
    assert arch_matches(CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E, "arm64e")
    assert not arch_matches(CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, "arm64e")
    assert arch_matches(CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, "arm64")
    assert not arch_matches(CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E, "arm64")
    assert not arch_matches(CPU_TYPE_X86_64, 3, "any")
    assert mach_slices(b"not a macho file at all") == []


def test_build_store_from_root(tmp_path: Path) -> None:
    root = tmp_path / "os"
    (root / "usr" / "libexec").mkdir(parents=True)
    (root / "usr" / "libexec" / "runningboardd").write_bytes(
        make_thin_macho(UUID_A, b"rb %d\0", oslog=b"rb log\0")
    )
    (root / "usr" / "lib").mkdir()
    (root / "usr" / "lib" / "fat.dylib").write_bytes(
        make_fat(
            [
                (
                    CPU_TYPE_ARM64,
                    CPU_SUBTYPE_ARM64E,
                    lambda _off: make_thin_macho(UUID_B, b"fat e\0"),
                ),
                (
                    CPU_TYPE_ARM64,
                    CPU_SUBTYPE_ARM64_ALL,
                    lambda _off: make_thin_macho(UUID_C, b"fat p\0"),
                ),
            ]
        )
    )
    (root / "plain.txt").write_bytes(b"hello")
    outside = tmp_path / "outside.dylib"
    outside.write_bytes(make_thin_macho(UUID_D, b"outside\0"))
    (root / "link.dylib").symlink_to(outside)

    out = tmp_path / "store"
    stats = build_store([root], out, only_arch="arm64e", jobs=1)
    assert (stats.scanned, stats.images, stats.skipped, stats.duplicates, stats.unreadable) == (
        3,
        2,
        1,
        0,
        0,
    )

    dir_a, name_a = image_file_parts(uuid_hex(UUID_A))
    store_a = parse_image_file((out / dir_a / name_a).read_bytes())
    assert store_a.path == "/usr/libexec/runningboardd"
    assert resolve_image_file(store_a, 0x1000).text == "rb %d"
    assert resolve_image_file(store_a, 0x2000).text == "rb log"

    dir_b, name_b = image_file_parts(uuid_hex(UUID_B))
    store_b = parse_image_file((out / dir_b / name_b).read_bytes())
    assert store_b.path == "/usr/lib/fat.dylib"
    assert resolve_image_file(store_b, 0x1000).text == "fat e"
    dir_c, name_c = image_file_parts(uuid_hex(UUID_C))
    assert not (out / dir_c / name_c).exists()  # the arm64-only slice is not taken
    assert not (out / image_file_parts(uuid_hex(UUID_D))[0]).exists()  # symlinks not followed

    out_arm64 = tmp_path / "store-arm64"
    assert build_store([root], out_arm64, only_arch="arm64", jobs=1).images == 1
    assert (out_arm64 / dir_c / name_c).is_file()
    out_any = tmp_path / "store-any"
    assert build_store([root], out_any, only_arch="any", jobs=1).images == 3


def test_fat_slices_are_read_from_their_slice(tmp_path: Path) -> None:
    """A fat file's load commands count from its slice, not from the file.

    With the first slice at 16 KiB, as lipo writes it, the strings used to come from 0x4000 bytes
    below their address: 103 of the 116 messages of `loginwindow` were rendered with another
    string in `m27-b66`.
    """
    root = tmp_path / "os"
    root.mkdir()
    (root / "fat").write_bytes(
        make_fat(
            [
                (
                    CPU_TYPE_ARM64,
                    CPU_SUBTYPE_ARM64E,
                    lambda _off: make_thin_macho(UUID_B, b"fat e\0", oslog=b"fat e log\0"),
                ),
                (
                    CPU_TYPE_ARM64,
                    CPU_SUBTYPE_ARM64_ALL,
                    lambda _off: make_thin_macho(UUID_C, b"fat p\0", oslog=b"fat p log\0"),
                ),
                # an image that counts from the whole file is read at its place too
                (
                    CPU_TYPE_ARM64,
                    CPU_SUBTYPE_ARM64_ALL,
                    lambda off: make_thin_macho(
                        UUID_D,
                        b"abs\0",
                        b"abs log\0",
                        cpusubtype=CPU_SUBTYPE_ARM64_ALL,
                        file_base=off,
                    ),
                ),
            ],
            align=0x4000,
        )
    )
    out = tmp_path / "store"
    assert build_store([root], out, only_arch="any", jobs=1).images == 3
    expected = (
        (UUID_B, "fat e", "fat e log"),
        (UUID_C, "fat p", "fat p log"),
        (UUID_D, "abs", "abs log"),
    )
    for uuid, text, log in expected:
        directory, name = image_file_parts(uuid_hex(uuid))
        store = parse_image_file((out / directory / name).read_bytes())
        assert resolve_image_file(store, 0x1000).text == text
        assert resolve_image_file(store, 0x2000).text == log


def test_zero_size_sections_are_skipped(tmp_path: Path) -> None:
    root = tmp_path / "os"
    root.mkdir()
    (root / "empty").write_bytes(make_thin_macho(UUID_A, cstring=b"", oslog=b"log\0"))
    out = tmp_path / "store"
    build_store([root], out, jobs=1)
    dir_a, name_a = image_file_parts(uuid_hex(UUID_A))
    store = parse_image_file((out / dir_a / name_a).read_bytes())
    assert [entry.offset for entry in store.entries] == [0x2000]


def test_duplicate_uuid_keeps_the_first_file(tmp_path: Path) -> None:
    root1 = tmp_path / "r1"
    root1.mkdir()
    (root1 / "a").write_bytes(make_thin_macho(UUID_A, b"first\0"))
    root2 = tmp_path / "r2"
    root2.mkdir()
    (root2 / "b").write_bytes(make_thin_macho(UUID_A, b"second\0"))
    out = tmp_path / "store"
    stats = build_store([root1, root2], out, jobs=1)
    assert (stats.images, stats.duplicates) == (1, 1)
    dir_a, name_a = image_file_parts(uuid_hex(UUID_A))
    store = parse_image_file((out / dir_a / name_a).read_bytes())
    assert store.path == "/a"
    assert resolve_image_file(store, 0x1000).text == "first"


@pytest.mark.skipif(os.geteuid() == 0, reason="root reads anything")
def test_unreadable_directories_are_counted(tmp_path: Path) -> None:
    root = tmp_path / "os"
    (root / "secret").mkdir(parents=True)
    (root / "secret" / "x").write_bytes(make_thin_macho(UUID_A, b"x\0"))
    (root / "ok").mkdir()
    (root / "ok" / "y").write_bytes(make_thin_macho(UUID_B, b"y\0"))
    os.chmod(root / "secret", 0)
    try:
        stats = build_store([root], tmp_path / "store", jobs=1)
    finally:
        os.chmod(root / "secret", 0o755)
    assert (stats.unreadable, stats.images) == (1, 1)


def test_out_must_not_exist_or_be_empty(tmp_path: Path) -> None:
    out = tmp_path / "store"
    out.mkdir()
    (out / "junk").write_bytes(b"x")
    with pytest.raises(ValueError, match="empty"):
        build_store([tmp_path], out, jobs=1)
    as_file = tmp_path / "afile"
    as_file.write_bytes(b"x")
    with pytest.raises(ValueError, match="empty"):
        build_store([tmp_path], as_file, jobs=1)
    with pytest.raises(ValueError, match="not a directory"):
        build_store([tmp_path / "missing"], tmp_path / "store2", jobs=1)
    with pytest.raises(ValueError, match="jobs"):
        build_store([tmp_path], tmp_path / "store3", jobs=0)


def test_dsc_from_synthetic_cache(tmp_path: Path) -> None:
    cache_dir = tmp_path / "dyld"
    cache_uuid = build_fake_cache(cache_dir)
    blob, uuid, n_ranges, n_uuids = build_dsc_from_cache_dir(cache_dir)
    assert uuid == cache_uuid
    assert (n_ranges, n_uuids) == (3, 2)
    store = parse_dsc(blob)
    assert [entry.range_offset for entry in store.ranges] == [0x1100, 0x1400, 0x4400]
    assert [(u.text_offset, u.text_size) for u in store.uuids] == [(0x1000, 0x800), (0x4000, 0x800)]
    hit = resolve_dsc(store, 0x1100)
    assert hit == Lookup("cache hello %d", "/usr/lib/liba.dylib", UUID_A)
    assert resolve_dsc(store, 0x1100 + 15).text == "cache bye"
    hit_b = resolve_dsc(store, 0x4400)
    assert hit_b.text == "oslog only"
    assert hit_b.path == "/usr/lib/libb.dylib"
    assert resolve_dsc(store, 0x9000) is None


def test_open_cache_accepts_arm64e_named_files(tmp_path: Path) -> None:
    cache_dir = tmp_path / "dyld"
    cache_uuid = build_fake_cache(cache_dir)
    e_dir = tmp_path / "dyld-e"
    e_dir.mkdir()
    for entry in cache_dir.iterdir():
        renamed = entry.name.replace("dyld_shared_cache_arm64", "dyld_shared_cache_arm64e")
        os.symlink(entry.resolve(), e_dir / renamed)
    handle = open_cache(e_dir)
    try:
        assert handle.uuid == cache_uuid
        assert len(handle.cache.images) == 2
        assert handle.farm is not None and handle.farm.is_dir()
        _blob, n_ranges, n_uuids = build_dsc_from_cache(handle.cache, handle.uuid)
        assert (n_ranges, n_uuids) == (3, 2)
    finally:
        handle.close()
    assert handle.farm is not None and not handle.farm.exists()
    with pytest.raises(FileNotFoundError):
        find_main_cache(tmp_path / "nowhere")


def test_cli_build_and_lookup(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    root = tmp_path / "os"
    (root / "usr").mkdir(parents=True)
    (root / "usr" / "x.dylib").write_bytes(make_thin_macho(UUID_A, b"cli %s\0", oslog=b"cli log\0"))
    cache_dir = tmp_path / "dyld"
    cache_uuid = build_fake_cache(cache_dir)
    out = tmp_path / "store"

    assert (
        main(
            [
                "build",
                "--root",
                str(root),
                "--cache",
                str(cache_dir),
                "--out",
                str(out),
                "--jobs",
                "1",
            ]
        )
        == 0
    )
    printed = capsys.readouterr().out
    assert "images: 1" in printed
    assert "duplicates: 0" in printed
    assert "unreadable: 0" in printed
    assert f"dsc: {uuid_hex(cache_uuid)} ranges=3 uuids=2" in printed

    dir_a, name_a = image_file_parts(uuid_hex(UUID_A))
    assert (out / dir_a / name_a).is_file()
    assert (out / "dsc" / uuid_hex(cache_uuid)).is_file()

    hex_id = uuid_hex(UUID_A)
    assert main(["lookup", str(out), "--uuid", hex_id, "--offset", "0x1000"]) == 0
    printed = capsys.readouterr().out
    assert "image: /usr/x.dylib" in printed
    assert "format: cli %s" in printed
    # a dashed, lower-case UUID is accepted too
    assert (
        main(
            [
                "lookup",
                str(out),
                "--uuid",
                "00112233-4455-6677-8899-aabbccddeeff",
                "--offset",
                "0x2000",
            ]
        )
        == 0
    )
    assert "format: cli log" in capsys.readouterr().out
    # dsc lookup
    assert main(["lookup", str(out), "--dsc", uuid_hex(cache_uuid), "--offset", "0x1100"]) == 0
    printed = capsys.readouterr().out
    assert "image: /usr/lib/liba.dylib" in printed
    assert "format: cache hello %d" in printed
    # offset in no entry, unknown UUID, bad usage, non-empty --out
    assert main(["lookup", str(out), "--uuid", hex_id, "--offset", "0x9000"]) == 1
    capsys.readouterr()
    assert main(["lookup", str(out), "--uuid", uuid_hex(UUID_B), "--offset", "0x1000"]) == 2
    capsys.readouterr()
    assert main(["lookup", str(out)]) == 2
    assert main(["lookup", str(out), "--uuid", hex_id]) == 2
    assert main(["bogus"]) == 2
    assert main(["build", "--root", str(root), "--out", str(out)]) == 2
    capsys.readouterr()


def test_module_help() -> None:
    for args in (["build", "--help"], ["lookup", "--help"]):
        proc = subprocess.run(
            [sys.executable, "-m", "tools.uuidtext", *args],
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 0
        assert "usage:" in proc.stdout
