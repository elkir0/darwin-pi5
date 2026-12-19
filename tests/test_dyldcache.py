"""Tests for ``tools.dyldcache`` using a synthetic split dyld shared cache in ``tmp_path``."""

from __future__ import annotations

import struct
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

import pytest

from tools.dyldcache import (
    MAIN_CACHE_NAME,
    DyldCache,
    exports,
    format_log,
    nearest,
    parse_trie,
    place_address,
    read_log,
)
from tools.dyldcache.__main__ import main
from tools.dyldcache.exports import (
    EXPORT_SYMBOL_FLAGS_REEXPORT,
    LC_DYLD_EXPORTS_TRIE,
    LC_DYLD_INFO_ONLY,
    LC_SEGMENT_64,
)

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_DYLIB = 6

TEXT_BASE = 0x180000000
TEXT_SIZE = 0x8000
LINKEDIT_BASE = TEXT_BASE + TEXT_SIZE
LINKEDIT_SIZE = 0x2000
LINKEDIT_FILEOFF = 0x10000

KERNEL_IMAGE_ADDR = 0x180001000
SERVICES_IMAGE_ADDR = 0x180005000


def _encode_uleb128(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


@dataclass
class _TrieNode:
    terminal: tuple[int, int] | None = None  # (flags, offset)
    children: list[tuple[bytes, _TrieNode]] = field(default_factory=list)


def _trie_insert(node: _TrieNode, key: bytes, flags: int, offset: int) -> None:
    if not key:
        node.terminal = (flags, offset)
        return
    for idx, (edge, child) in enumerate(node.children):
        common = 0
        limit = min(len(edge), len(key))
        while common < limit and edge[common] == key[common]:
            common += 1
        if common == 0:
            continue
        if common == len(edge):
            _trie_insert(child, key[common:], flags, offset)
            return
        mid = _TrieNode(children=[(edge[common:], child)])
        node.children[idx] = (edge[:common], mid)
        _trie_insert(mid, key[common:], flags, offset)
        return
    leaf = _TrieNode(terminal=(flags, offset))
    node.children.append((key, leaf))


def encode_export_trie(entries: list[tuple[str, int, int]]) -> bytes:
    """Encode ``(name, offset, flags)`` entries into a Mach-O export trie."""
    root = _TrieNode()
    for name, offset, flags in entries:
        _trie_insert(root, name.encode("latin-1"), flags, offset)

    nodes: list[_TrieNode] = []
    node_ids: dict[int, int] = {}

    def collect(n: _TrieNode) -> None:
        node_ids[id(n)] = len(nodes)
        nodes.append(n)
        for _edge, child in n.children:
            collect(child)

    collect(root)

    def encode_node(n: _TrieNode, offsets: list[int]) -> bytes:
        buf = bytearray()
        if n.terminal is None:
            buf.append(0)
        else:
            flags, sym_off = n.terminal
            if flags & EXPORT_SYMBOL_FLAGS_REEXPORT:
                payload = _encode_uleb128(flags) + _encode_uleb128(1) + b"_reexported_orig\0"
            else:
                payload = _encode_uleb128(flags) + _encode_uleb128(sym_off)
            buf.extend(_encode_uleb128(len(payload)))
            buf.extend(payload)
        buf.append(len(n.children))
        for edge, child in n.children:
            buf.extend(edge)
            buf.append(0)
            buf.extend(_encode_uleb128(offsets[node_ids[id(child)]]))
        return bytes(buf)

    offsets = [0] * len(nodes)
    for _ in range(10):
        next_offsets: list[int] = []
        cursor = 0
        for n in nodes:
            next_offsets.append(cursor)
            cursor += len(encode_node(n, offsets))
        if next_offsets == offsets:
            break
        offsets = next_offsets

    return b"".join(encode_node(n, offsets) for n in nodes)


def _macho_header(
    linkedit_vmaddr: int,
    linkedit_vmsize: int,
    linkedit_fileoff: int,
    export_off: int,
    export_size: int,
    *,
    use_dyld_info_only: bool = False,
) -> bytes:
    segname = b"__LINKEDIT".ljust(16, b"\0")
    lc_linkedit = struct.pack(
        "<II16sQQQQIIII",
        LC_SEGMENT_64,
        72,
        segname,
        linkedit_vmaddr,
        linkedit_vmsize,
        linkedit_fileoff,
        linkedit_vmsize,
        1,
        1,
        0,
        0,
    )
    if use_dyld_info_only:
        lc_exports = struct.pack(
            "<IIIIIIIIIIII",
            LC_DYLD_INFO_ONLY,
            48,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            export_off,
            export_size,
        )
    else:
        lc_exports = struct.pack("<IIII", LC_DYLD_EXPORTS_TRIE, 16, export_off, export_size)

    cmds = lc_linkedit + lc_exports
    header = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        0,
        MH_DYLIB,
        2,
        len(cmds),
        0,
        0,
    )
    return header + cmds


def build_synthetic_cache(root: Path, *, second_uses_dyld_info_only: bool = False) -> Path:
    """Write a two-file synthetic split dyld cache into ``root``."""
    root.mkdir(parents=True, exist_ok=True)

    # Trie 0: multi-level split edges (_recv -> from -> _nocancel, _recv -> msg)
    # plus a re-export at 0x2b40 that must be skipped so +0x2b44 resolves to _recvfrom+0x8.
    trie0 = encode_export_trie(
        [
            ("_recv", 0x2B00, 0),
            ("_recvfrom", 0x2B3C, 0),
            ("_reexported_recv", 0x2B40, EXPORT_SYMBOL_FLAGS_REEXPORT),
            ("_recvfrom_nocancel", 0x2B60, 0),
            ("_recvmsg", 0x2B80, 0),
        ]
    )
    trie1 = encode_export_trie(
        [
            ("_CSStart", 0x100, 0),
            ("_CSStop", 0x240, 0),
            ("_CSAliasSkip", 0x120, EXPORT_SYMBOL_FLAGS_REEXPORT),
        ]
    )

    trie0_off_in_linkedit = 0x200
    trie1_off_in_linkedit = 0x800

    # Main cache file: header, one mapping covering [TEXT_BASE, TEXT_BASE + TEXT_SIZE),
    # imagesText table for two images, and their Mach-O headers.
    main_buf = bytearray(TEXT_SIZE)
    main_buf[0:16] = b"dyld_v1   arm64\0"
    mapping_offset = 0x100
    images_text_offset = 0x140
    struct.pack_into("<II", main_buf, 0x10, mapping_offset, 1)
    struct.pack_into("<QQ", main_buf, 0x88, images_text_offset, 2)
    struct.pack_into("<QQQII", main_buf, mapping_offset, TEXT_BASE, TEXT_SIZE, 0, 5, 5)

    path0 = b"/usr/lib/system/libsystem_kernel.dylib\0"
    path1 = b"/System/Library/Frameworks/CoreServices.framework/CoreServices\0"
    path0_off = 0x200
    path1_off = path0_off + len(path0)
    main_buf[path0_off : path0_off + len(path0)] = path0
    main_buf[path1_off : path1_off + len(path1)] = path1

    # Write imagesText entries intentionally unsorted to verify sorting by loadAddress.
    struct.pack_into(
        "<16sQII",
        main_buf,
        images_text_offset,
        b"\x02" * 16,
        SERVICES_IMAGE_ADDR,
        0x3000,
        path1_off,
    )
    struct.pack_into(
        "<16sQII",
        main_buf,
        images_text_offset + 32,
        b"\x01" * 16,
        KERNEL_IMAGE_ADDR,
        0x4000,
        path0_off,
    )

    mh0 = _macho_header(
        LINKEDIT_BASE,
        LINKEDIT_SIZE,
        LINKEDIT_FILEOFF,
        LINKEDIT_FILEOFF + trie0_off_in_linkedit,
        len(trie0),
    )
    mh1 = _macho_header(
        LINKEDIT_BASE,
        LINKEDIT_SIZE,
        LINKEDIT_FILEOFF,
        LINKEDIT_FILEOFF + trie1_off_in_linkedit,
        len(trie1),
        use_dyld_info_only=second_uses_dyld_info_only,
    )
    main_buf[KERNEL_IMAGE_ADDR - TEXT_BASE : KERNEL_IMAGE_ADDR - TEXT_BASE + len(mh0)] = mh0
    main_buf[SERVICES_IMAGE_ADDR - TEXT_BASE : SERVICES_IMAGE_ADDR - TEXT_BASE + len(mh1)] = mh1

    # Boundary markers at the tail of mapping 0 (last 8 bytes: 0x180003ff8..0x180004000).
    main_buf[TEXT_SIZE - 8 : TEXT_SIZE] = b"SPAN\x11\x22\x33\x44"
    (root / MAIN_CACHE_NAME).write_bytes(main_buf)

    # Subcache file: header + mapping covering [LINKEDIT_BASE, LINKEDIT_BASE + LINKEDIT_SIZE).
    sub_data_fileoff = 0x200
    sub_buf = bytearray(sub_data_fileoff + LINKEDIT_SIZE)
    sub_buf[0:16] = b"dyld_v1   arm64\0"
    struct.pack_into("<II", sub_buf, 0x10, 0x100, 1)
    struct.pack_into("<QQQII", sub_buf, 0x100, LINKEDIT_BASE, LINKEDIT_SIZE, sub_data_fileoff, 1, 1)

    # Continuation of boundary markers right at LINKEDIT_BASE (0x180004000).
    sub_buf[sub_data_fileoff : sub_data_fileoff + 12] = b"\x55\x66\x77\x88_END\0XXX"
    sub_buf[
        sub_data_fileoff + trie0_off_in_linkedit : sub_data_fileoff
        + trie0_off_in_linkedit
        + len(trie0)
    ] = trie0
    sub_buf[
        sub_data_fileoff + trie1_off_in_linkedit : sub_data_fileoff
        + trie1_off_in_linkedit
        + len(trie1)
    ] = trie1
    (root / f"{MAIN_CACHE_NAME}.dyldlinkedit").write_bytes(sub_buf)

    return root


def test_cache_images_and_cross_mapping_reads(tmp_path: Path) -> None:
    cache_dir = build_synthetic_cache(tmp_path / "cache")

    with DyldCache(cache_dir) as cache:
        assert [img.name for img in cache.images] == ["libsystem_kernel.dylib", "CoreServices"]
        assert [img.address for img in cache.images] == [KERNEL_IMAGE_ADDR, SERVICES_IMAGE_ADDR]
        assert cache.image_named("libsystem_kernel.dylib") == cache.images[0]
        assert cache.image_named("/usr/lib/system/libsystem_kernel.dylib") == cache.images[0]
        assert cache.image_named("nonexistent.dylib") is None
        assert cache.image_at(TEXT_BASE + 0x10) is None
        assert cache.image_at(KERNEL_IMAGE_ADDR + 0x123) == cache.images[0]
        assert cache.image_at(SERVICES_IMAGE_ADDR + 0x50) == cache.images[1]

        # Reads inside each file and spanning the boundary between the main file and .dyldlinkedit.
        assert cache.read(TEXT_BASE, 16) == b"dyld_v1   arm64\0"
        assert cache.read(LINKEDIT_BASE, 4) == b"\x55\x66\x77\x88"
        assert cache.read(LINKEDIT_BASE - 8, 16) == b"SPAN\x11\x22\x33\x44\x55\x66\x77\x88_END"
        assert cache.u64(LINKEDIT_BASE - 4) == 0x8877665544332211
        assert cache.cstring(LINKEDIT_BASE - 8) == "SPAN\x11\x22\x33\x44\x55\x66\x77\x88_END"

        assert cache.contains(TEXT_BASE)
        assert cache.contains(LINKEDIT_BASE + LINKEDIT_SIZE - 1)
        assert not cache.contains(TEXT_BASE - 1)
        assert not cache.contains(LINKEDIT_BASE + LINKEDIT_SIZE)

        with pytest.raises(ValueError, match="not in the cache"):
            cache.read(LINKEDIT_BASE + LINKEDIT_SIZE - 4, 8)


def test_exports_trie_reexports_split_edges_and_nearest(tmp_path: Path) -> None:
    cache_dir = build_synthetic_cache(tmp_path / "cache", second_uses_dyld_info_only=True)

    with DyldCache(cache_dir) as cache:
        kernel_img = cache.image_named("libsystem_kernel.dylib")
        services_img = cache.image_named("CoreServices")
        assert kernel_img is not None
        assert services_img is not None

        kernel_syms = exports(cache, kernel_img)
        assert kernel_syms == [
            (0x2B00, "_recv"),
            (0x2B3C, "_recvfrom"),
            (0x2B60, "_recvfrom_nocancel"),
            (0x2B80, "_recvmsg"),
        ]
        # Re-export must be absent even though it sat at 0x2b40.
        assert all(name != "_reexported_recv" for _, name in kernel_syms)

        # Nearest: before first export, exact hit, between two (skipping re-export), past last.
        assert nearest(kernel_syms, 0x2AFF) is None
        assert nearest(kernel_syms, 0x2B00) == ("_recv", 0)
        assert nearest(kernel_syms, 0x2B44) == ("_recvfrom", 0x8)
        assert nearest(kernel_syms, 0x2B60) == ("_recvfrom_nocancel", 0)
        assert nearest(kernel_syms, 0x2BA0) == ("_recvmsg", 0x20)
        assert nearest([], 0x10) is None

        # Second image uses LC_DYLD_INFO_ONLY instead of LC_DYLD_EXPORTS_TRIE.
        services_syms = exports(cache, services_img)
        assert services_syms == [(0x100, "_CSStart"), (0x240, "_CSStop")]

    assert parse_trie(b"") == []


def test_place_sample_and_crash_log(tmp_path: Path) -> None:
    cache_dir = build_synthetic_cache(tmp_path / "cache")
    slide = 0x10000000
    mh = 0x104000000

    # Addresses in the synthetic log:
    # - cache frames (slid): kernel+0x2b44 (_recvfrom+0x8), services+0x150 (_CSStart+0x50),
    #   services+0x40 (before first export)
    # - binary frame: mh + 0x31d5c
    # - unknown frames: 0xdeadbeef (below mh, outside cache) and TEXT_BASE + 0x40 + slide
    #   (inside cache mapping, before the first image)
    k_recvfrom_8 = KERNEL_IMAGE_ADDR + 0x2B44 + slide
    cs_start_50 = SERVICES_IMAGE_ADDR + 0x150 + slide
    cs_early = SERVICES_IMAGE_ADDR + 0x40 + slide
    bin_frame = mh + 0x31D5C
    unmapped = 0xDEADBEEF
    pre_image = TEXT_BASE + 0x40 + slide

    log_path = tmp_path / "serial.log"
    raw_log = (
        b"noise with non-utf8 bytes: \xff\xfe\x80\r\n"
        + f"dtv sample: PineBoard[42] slide {slide:#x} mh {mh:#x}\r\n".encode()
        + (
            f"dtv sample: PineBoard t0 pc {k_recvfrom_8:#x} lr {cs_start_50:#x}"
            f" sp 0x16fe00000 bt {bin_frame:#x} {unmapped:#x} {pre_image:#x} {cs_early:#x}\r\n"
        ).encode()
        + f"dtv crash: backboardd[99] sig 6 code 0x0 sub 0x0 slide {slide:#x} mh {mh:#x}\n".encode()
        + (
            f"dtv crash: backboardd pc {k_recvfrom_8:#x} lr {bin_frame:#x}"
            " sp 0x16fe00100 fp 0x16fe00120 far 0x0\n"
        ).encode()
        + f"dtv crash: backboardd bt {cs_start_50:#x} {bin_frame:#x} {unmapped:#x}\n".encode()
    )
    log_path.write_bytes(raw_log)

    text = read_log(log_path)
    with DyldCache(cache_dir) as cache:
        assert place_address(cache, k_recvfrom_8, slide, mh).format() == (
            "libsystem_kernel.dylib+0x2b44"
        )
        assert place_address(cache, bin_frame, slide, mh).format() == "binary+0x31d5c"
        assert place_address(cache, unmapped, slide, mh).format() == "?0xdeadbeef"
        assert place_address(cache, pre_image, slide, mh).format() == f"?{TEXT_BASE + 0x40:#x}"

        plain = format_log(cache, text)
        assert plain == [
            "",
            f"PineBoard[42] slide {slide:#x} mh {mh:#x}",
            (
                "  t0 pc libsystem_kernel.dylib+0x2b44 lr CoreServices+0x150"
                f" bt binary+0x31d5c ?0xdeadbeef ?{TEXT_BASE + 0x40:#x} CoreServices+0x40"
            ),
            "",
            f"backboardd[99] sig 6 slide {slide:#x} mh {mh:#x}",
            "  pc libsystem_kernel.dylib+0x2b44 lr binary+0x31d5c",
            "  bt CoreServices+0x150 binary+0x31d5c ?0xdeadbeef",
        ]

        named = format_log(cache, text, with_names=True)
        assert named == [
            "",
            f"PineBoard[42] slide {slide:#x} mh {mh:#x}",
            (
                "  t0 pc libsystem_kernel.dylib+0x2b44(_recvfrom+0x8)"
                " lr CoreServices+0x150(_CSStart+0x50)"
                f" bt binary+0x31d5c ?0xdeadbeef ?{TEXT_BASE + 0x40:#x} CoreServices+0x40"
            ),
            "",
            f"backboardd[99] sig 6 slide {slide:#x} mh {mh:#x}",
            "  pc libsystem_kernel.dylib+0x2b44(_recvfrom+0x8) lr binary+0x31d5c",
            "  bt CoreServices+0x150(_CSStart+0x50) binary+0x31d5c ?0xdeadbeef",
        ]


def test_cli_place_name_and_exit_codes(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    cache_dir = build_synthetic_cache(tmp_path / "cache")
    slide = 0x10000000
    mh = 0x104000000
    log_path = tmp_path / "boot.log"
    log_path.write_bytes(
        (
            f"dtv sample: PineBoard[7] slide {slide:#x} mh {mh:#x}\n"
            f"dtv sample: PineBoard t0 pc {KERNEL_IMAGE_ADDR + 0x2B44 + slide:#x}"
            f" lr {mh + 0x40:#x} sp 0x16f000000 bt {SERVICES_IMAGE_ADDR + 0x240 + slide:#x}\n"
        ).encode("latin-1")
    )

    assert main(["place", str(cache_dir), str(log_path)]) == 0
    out = capsys.readouterr().out
    assert "PineBoard[7] slide 0x10000000 mh 0x104000000" in out
    assert (
        "  t0 pc libsystem_kernel.dylib+0x2b44 lr binary+0x40 bt CoreServices+0x240"
        in out.splitlines()
    )

    assert main(["place", str(cache_dir), str(log_path), "--names"]) == 0
    out = capsys.readouterr().out
    assert (
        "  t0 pc libsystem_kernel.dylib+0x2b44(_recvfrom+0x8)"
        " lr binary+0x40 bt CoreServices+0x240(_CSStop+0x0)" in out.splitlines()
    )

    assert (
        main(
            [
                "name",
                str(cache_dir),
                "libsystem_kernel.dylib+0x2b44",
                "libsystem_kernel.dylib+0x2b00",
                "libsystem_kernel.dylib+0x10",
                "missing.dylib+0x4",
            ]
        )
        == 0
    )
    assert capsys.readouterr().out.splitlines() == [
        "libsystem_kernel.dylib+0x2b44: _recvfrom+0x8",
        "libsystem_kernel.dylib+0x2b00: _recv+0x0",
        "libsystem_kernel.dylib+0x10: before the first export",
        "missing.dylib+0x4: not an image of the cache",
    ]

    # Usage errors return exit code 2.
    assert main([]) == 2
    assert main(["bogus"]) == 2
    assert main(["place", str(cache_dir)]) == 2
    assert main(["name", str(cache_dir)]) == 2
    assert main(["name", str(cache_dir), "missing_plus"]) == 2
    assert main(["name", str(cache_dir), "libsystem_kernel.dylib+nothex"]) == 2
    assert main(["name", str(tmp_path / "no_such_dir"), "libsystem_kernel.dylib+0x1"]) == 2
    capsys.readouterr()

    # Verify ``python -m tools.dyldcache`` entrypoint end-to-end.
    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "tools.dyldcache",
            "name",
            str(cache_dir),
            "libsystem_kernel.dylib+0x2b44",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0
    assert proc.stdout.strip() == "libsystem_kernel.dylib+0x2b44: _recvfrom+0x8"


def test_the_companions_of_the_cache_are_not_opened(tmp_path: Path) -> None:
    """The text .map, the .atlas of macOS 27 and the .symbols sit beside the cache files."""
    cache_dir = build_synthetic_cache(tmp_path / "cache")
    atlas = b"AA01\x86\x00TY" + bytes(64)
    (cache_dir / f"{MAIN_CACHE_NAME}.atlas").write_bytes(atlas)
    (cache_dir / f"{MAIN_CACHE_NAME}.map").write_text("mapping  EX  720 KB 0x180000000 -\n")
    (cache_dir / f"{MAIN_CACHE_NAME}.symbols").write_bytes(bytes(64))
    with DyldCache(cache_dir) as cache:
        assert cache.main_name == MAIN_CACHE_NAME
        assert sorted({mapping.filename for mapping in cache.mappings}) == [
            MAIN_CACHE_NAME,
            f"{MAIN_CACHE_NAME}.dyldlinkedit",
        ]
        assert cache.read(TEXT_BASE, 16) == b"dyld_v1   arm64\0"


def test_a_directory_whose_main_file_is_arm64e_is_read(tmp_path: Path) -> None:
    """macOS 27.2.1's SystemOS cryptex ships dyld_shared_cache_arm64e and no arm64 file."""
    cache_dir = build_synthetic_cache(tmp_path / "cache")
    arm64e = "dyld_shared_cache_arm64e"
    for path in sorted(cache_dir.iterdir()):
        if path.name.startswith(MAIN_CACHE_NAME):
            path.rename(cache_dir / path.name.replace(MAIN_CACHE_NAME, arm64e, 1))
    with DyldCache(cache_dir) as cache:
        assert cache.main_name == arm64e
        assert [img.name for img in cache.images] == ["libsystem_kernel.dylib", "CoreServices"]
        assert cache.read(TEXT_BASE, 16) == b"dyld_v1   arm64\0"
        assert cache.read(LINKEDIT_BASE, 4) == b"\x55\x66\x77\x88"


def test_the_arm64_main_file_wins_and_no_main_file_is_an_error(tmp_path: Path) -> None:
    cache_dir = build_synthetic_cache(tmp_path / "cache")
    (cache_dir / "dyld_shared_cache_arm64e").write_bytes(b"not read")
    with DyldCache(cache_dir) as cache:
        assert cache.main_name == MAIN_CACHE_NAME
    (cache_dir / MAIN_CACHE_NAME).unlink()
    (cache_dir / "dyld_shared_cache_arm64e").unlink()
    (cache_dir / "dyld_shared_cache_arm64e.01").write_bytes(b"a sub-cache alone")
    with pytest.raises(FileNotFoundError, match="missing main cache file"):
        DyldCache(cache_dir)
