"""Tests for ``tools.pacstrip.cache`` with a synthetic dyld shared cache.

The fixtures are built here, byte by byte: a main cache file with a mapping
table, an image table and one or two images, plus a sub-cache file with its own
mapping table and one image in it.  ``write_cache27`` builds the macOS 27 split
layout instead: a main file whose only mapping holds the header, five sub-cache
files (composite suffixes included) with mapping-with-slide tables and slide
info v5 blobs, and junk ``.map``/``.atlas`` files next to them.  ``write_cache_stubs``
builds a cache whose ``.02`` sub-cache is a single text-stubs mapping (flag 0x8)
holding auth stubs.  No Apple byte enters the test.
"""

from __future__ import annotations

import json
import struct
from pathlib import Path

import pytest

from tools.pacstrip.cache import (
    CACHE_HEADER_SIZE,
    DEFAULT_REGION_SIZE,
    MAPPING_FLAG_TEXT_STUBS,
    CacheError,
    DyldCache,
    audit_cache,
    cache_files,
    census_cache,
    layout_cache,
    rewrite_cache,
)
from tools.pacstrip.cache import (
    main as cli_main,
)
from tools.pacstrip.census import CENSUS_CLASSES
from tools.pacstrip.rewrite import Category

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 0x80000002
LC_SEGMENT_64 = 0x19
S_ATTR_PURE_INSTRUCTIONS = 0x80000000

RETAA = 0xD65F0BFF
RET = 0xD65F03C0
BRAZ = 0xD61F0CFF  # brabz x7 -> br x7
BR = 0xD61F00E0
BLRAA = 0xD73F0821  # blraa x1, x1 -> blr x1
BLR = 0xD63F0020
PACGA = 0x9AC630A4
MOV_X4_XZR = 0xAA1F03E4
PACDA = 0xDAC109AC
XPACD = 0xDAC147E3
NOP = 0xD503201F
LDRAA = 0xF8200420  # ldraa x0, [x1]: left to the EL0 fallback
MSR_DIT = 0xD51B42A2
ADD = 0x8B010020
PACIBSP = 0xD50323DF  # hint-space: a NOP on the A76, left alone

MAIN = "dyld_shared_cache_arm64e"
CODE_OFFSET = 0x200  # where __TEXT,__text starts inside an image of the fixture


def image_blob(address: int, words: list[int], data_words: list[int] | None = None) -> bytes:
    """A thin arm64e Mach-O whose __TEXT,__text holds ``words`` at address + 0x100.

    ``data_words`` go to a second section, __TEXT,__const, which carries no
    instruction flag and must never be touched.
    """
    text = b"".join(struct.pack("<I", w) for w in words)
    data = b"".join(struct.pack("<I", w) for w in data_words or [])
    nsects = 2 if data_words is not None else 1
    sizeofcmds = 72 + 80 * nsects
    body = text + data
    section_bytes = len(body)
    const_addr = address + CODE_OFFSET + len(text)
    sections = [
        struct.pack(
            "<16s16sQQIIIIIIII",
            b"__text",
            b"__TEXT",
            address + CODE_OFFSET,
            len(text),
            CODE_OFFSET,
            2,
            0,
            0,
            S_ATTR_PURE_INSTRUCTIONS,
            0,
            0,
            0,
        )
    ]
    if data_words is not None:
        sections.append(
            struct.pack(
                "<16s16sQQIIIIIIII",
                b"__const",
                b"__TEXT",
                const_addr,
                len(data),
                CODE_OFFSET + len(text),
                2,
                0,
                0,
                0,
                0,
                0,
                0,
            )
        )
    segment = struct.pack(
        "<II16sQQQQIIII",
        LC_SEGMENT_64,
        72 + 80 * nsects,
        b"__TEXT",
        address,
        CODE_OFFSET + section_bytes,
        0,
        CODE_OFFSET + section_bytes,
        5,
        5,
        nsects,
        0,
    )
    header = struct.pack(
        "<IIIIIIII", MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E, 2, 1, sizeofcmds, 0, 0
    )
    blob = header + segment + b"".join(sections)
    assert len(blob) <= CODE_OFFSET
    return blob.ljust(CODE_OFFSET, b"\0") + body


def _header(
    mapping_count: int,
    images_offset: int,
    images_count: int,
    sub_offset: int,
    sub_count: int,
) -> bytes:
    buf = bytearray(0x400)
    buf[0:16] = b"dyld_v1  arm64e "  # 16 bytes, as the cache header
    struct.pack_into("<II", buf, 0x10, 0x200, mapping_count)
    struct.pack_into("<II", buf, 0x18, 0, 0)  # the older layout stays empty
    struct.pack_into("<II", buf, 0x188, sub_offset, sub_count)
    struct.pack_into("<II", buf, 0x1C0, images_offset, images_count)
    return bytes(buf)


def _layout(blobs: list[bytes], start: int = 0x1000) -> tuple[list[int], int]:
    offsets = []
    position = start
    for blob in blobs:
        offsets.append(position)
        position += (len(blob) + 0xFFF) & ~0xFFF
    return offsets, position


def write_cache(
    directory: Path,
    main_images: list[tuple[str, list[int], list[int] | None]],
    sub_images: list[tuple[str, list[int], list[int] | None]] | None = None,
    main_base: int = 0x180000000,
    sub_base: int = 0x190000000,
) -> Path:
    """Write a synthetic cache: a main file, and one sub-cache when asked.

    Every image is listed in the main file's image table, as a real cache does;
    the images of ``sub_images`` simply live in the sub-cache's address range
    and file.
    """
    directory.mkdir(parents=True, exist_ok=True)
    sub_images = sub_images or []
    sub_suffixes = [".01"] if sub_images else []

    main_offsets, main_total = _layout([image_blob(0x100000000, w, d) for _, w, d in main_images])
    main_blobs = [
        image_blob(main_base + offset, w, d)
        for offset, (_, w, d) in zip(main_offsets, main_images, strict=False)
    ]
    sub_offsets, sub_total = _layout([image_blob(0x100000000, w, d) for _, w, d in sub_images])
    sub_blobs = [
        image_blob(sub_base + offset, w, d)
        for offset, (_, w, d) in zip(sub_offsets, sub_images, strict=False)
    ]

    entries = [
        (main_base + o, path) for o, (path, _, _) in zip(main_offsets, main_images, strict=False)
    ]
    entries += [
        (sub_base + o, path) for o, (path, _, _) in zip(sub_offsets, sub_images, strict=False)
    ]
    strings = b"".join(path.encode() + b"\0" for _, path in entries)
    strings_offset = 0x500
    table = b""
    position = strings_offset
    for address, path in entries:
        table += struct.pack("<QQQII", address, 0, 0, position, 0)
        position += len(path.encode()) + 1

    data = bytearray(_header(1, 0x400, len(entries), 0x300, len(sub_suffixes)))
    struct.pack_into("<QQQII", data, 0x200, main_base, main_total, 0, 5, 5)
    for i, suffix in enumerate(sub_suffixes):
        entry = bytearray(56)
        entry[24 : 24 + len(suffix)] = suffix.encode()
        data[0x300 + 56 * i : 0x300 + 56 * (i + 1)] = entry
    data = data.ljust(0x400, b"\0") + table
    data = data.ljust(strings_offset, b"\0") + strings
    data = data.ljust(main_total, b"\0")
    for offset, blob in zip(main_offsets, main_blobs, strict=False):
        data[offset : offset + len(blob)] = blob
    (directory / MAIN).write_bytes(bytes(data))

    if sub_images:
        sub = bytearray(_header(1, 0x400, 0, 0, 0))
        struct.pack_into("<QQQII", sub, 0x200, sub_base, sub_total, 0, 5, 5)
        sub = sub.ljust(sub_total, b"\0")
        for offset, blob in zip(sub_offsets, sub_blobs, strict=False):
            sub[offset : offset + len(blob)] = blob
        (directory / (MAIN + ".01")).write_bytes(bytes(sub))
    return directory


@pytest.fixture
def cache(tmp_path: Path) -> Path:
    return write_cache(
        tmp_path / "cache",
        [
            (
                "/usr/lib/libSystem.B.dylib",
                [RETAA, ADD, BRAZ, PACGA, MSR_DIT, LDRAA, PACIBSP, XPACD],
                [RETAA],  # data that looks like an instruction: never touched
            ),
            ("/usr/lib/libobjc.A.dylib", [RETAA, BLRAA, PACDA, ADD], None),
        ],
        [("/usr/lib/dyld", [RETAA, RETAA, ADD], None)],
    )


def test_cache_files_follow_the_sub_cache_array(cache: Path) -> None:
    main, subs = cache_files(cache)
    assert main.name == MAIN
    assert [p.name for p in subs] == [MAIN + ".01"]


def test_images_and_mappings(cache: Path) -> None:
    parsed = DyldCache(cache)
    assert len(parsed.files) == 2
    assert len(parsed.mappings) == 2
    assert [image.path for image in parsed.images()] == [
        "/usr/lib/libSystem.B.dylib",
        "/usr/lib/libobjc.A.dylib",
        "/usr/lib/dyld",
    ]
    assert parsed.translate(0x180000400) == (MAIN, 0x400)
    assert parsed.translate(0x190000010) == (MAIN + ".01", 0x10)


def test_code_ranges_are_the_instruction_sections(cache: Path) -> None:
    parsed = DyldCache(cache)
    first = parsed.code_ranges(parsed.images()[0])
    assert len(first) == 1
    assert first[0].label == "/usr/lib/libSystem.B.dylib:__TEXT,__text"
    assert first[0].offset == 0x1000 + CODE_OFFSET
    assert first[0].size == 8 * 4


def test_rewrite_counts_and_replaces(cache: Path) -> None:
    report = rewrite_cache(cache)
    assert report.images == 3
    assert report.sections == 3
    assert report.instructions == 8 + 4 + 3
    assert report.count(Category.RET) == 1 + 1 + 2
    assert report.count(Category.BR) == 1
    assert report.count(Category.BLR) == 1
    assert report.count(Category.PACGA) == 1
    assert report.count(Category.PAC_REG) == 2
    assert report.count(Category.PSTATE) == 1
    assert report.count(Category.LDRAA) == 1
    assert report.count(Category.HINT_PAC) == 1
    assert report.pac_total == 4 + 1 + 1 + 1 + 2 + 1


def test_rewrite_leaves_ldraa_and_data_alone(cache: Path) -> None:
    rewrite_cache(cache)
    words = struct.unpack_from("<8I", (cache / MAIN).read_bytes(), 0x1000 + CODE_OFFSET)
    assert words[0] == RET  # retab
    assert words[1] == ADD
    assert words[2] == BR  # brabz x7
    assert words[3] == MOV_X4_XZR  # pacga x4
    assert words[4] == NOP  # msr DIT
    assert words[5] == LDRAA  # left for the EL0 fallback
    assert words[6] == PACIBSP  # hint space: a NOP on the A76
    assert words[7] == NOP  # xpacd
    const = struct.unpack_from("<I", (cache / MAIN).read_bytes(), 0x1000 + CODE_OFFSET + 8 * 4)[0]
    assert const == RETAA  # __const is not an instruction section


def test_ldraa_option_rewrites_the_words_an_ldur_reaches(cache: Path) -> None:
    rewrite_cache(cache, ldraa=True)
    words = struct.unpack_from("<8I", (cache / MAIN).read_bytes(), 0x1000 + CODE_OFFSET)
    assert words[5] == 0xF8400020  # ldraa x0, [x1] -> ldur x0, [x1]
    assert words[0] == RET and words[2] == BR  # the rest as without the option


def test_audit_is_clean_after_the_rewrite(cache: Path) -> None:
    rewrite_cache(cache)
    report = rewrite_cache(cache, rewrite=False)
    assert report.pac_total == 0
    assert report.count(Category.LDRAA) == 1
    assert report.count(Category.RET) == 0


def test_audit_of_a_raw_cache_reports_the_residual(cache: Path) -> None:
    report = rewrite_cache(cache, rewrite=False)
    assert report.residual == 10
    assert report.changed_pages == {}


def test_file_sizes_never_change(cache: Path) -> None:
    before = {p.name: p.stat().st_size for p in cache.iterdir()}
    report = rewrite_cache(cache)
    after = {p.name: p.stat().st_size for p in cache.iterdir()}
    assert before == after == report.sizes


def test_changed_pages_counts_the_touched_4k_pages(cache: Path) -> None:
    report = rewrite_cache(cache)
    assert report.changed_pages == {MAIN: 2, MAIN + ".01": 1}


def test_rewrite_is_idempotent(cache: Path) -> None:
    rewrite_cache(cache)
    second = rewrite_cache(cache)
    assert second.pac_total == 0
    assert second.changed_pages == {}


def test_not_a_cache(tmp_path: Path) -> None:
    (tmp_path / MAIN).write_bytes(b"not a cache at all")
    with pytest.raises(CacheError):
        cache_files(tmp_path)


def test_missing_sub_cache(tmp_path: Path) -> None:
    directory = write_cache(
        tmp_path / "cache",
        [("/usr/lib/libSystem.B.dylib", [RETAA], None)],
        [("/usr/lib/dyld", [RETAA], None)],
    )
    (directory / (MAIN + ".01")).unlink()
    with pytest.raises(CacheError):
        DyldCache(directory)


def test_a_main_cache_without_sub_caches_is_one_file(tmp_path: Path) -> None:
    directory = write_cache(tmp_path / "cache", [("/usr/lib/libSystem.B.dylib", [RETAA], None)])
    assert len(DyldCache(directory).files) == 1


def test_translate_outside_every_mapping(cache: Path) -> None:
    parsed = DyldCache(cache)
    with pytest.raises(CacheError):
        parsed.translate(0x17FFFFFF0)
    with pytest.raises(CacheError):
        parsed.translate(0x190000000 + 0x400000)


def test_a_section_outside_its_mapping_is_refused(tmp_path: Path) -> None:
    directory = write_cache(tmp_path / "cache", [("/usr/lib/libSystem.B.dylib", [RETAA], None)])
    main = directory / MAIN
    data = bytearray(main.read_bytes())
    # the section table of the first image: __TEXT segment at 0x1000, +72
    struct.pack_into("<Q", data, 0x1000 + 32 + 72 + 32, 0x17FFFF000)
    main.write_bytes(bytes(data))
    with pytest.raises(CacheError):
        DyldCache(directory).code_ranges(DyldCache(directory).images()[0])


def test_cli_reports_and_audits(cache: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert cli_main([str(cache), "--check"]) == 1
    assert "PAC encodings remain" in capsys.readouterr().err
    assert cli_main([str(cache)]) == 0
    out = capsys.readouterr().out
    assert "3 images" in out
    assert cli_main([str(cache), "--check", "--json"]) == 0
    report = json.loads(capsys.readouterr().out)
    assert report["pac_total"] == 0
    assert report["images"] == 3
    assert len(report["files"]) == 2


def test_cli_refuses_a_directory_that_is_not_a_cache(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert cli_main([str(tmp_path)]) == 2
    assert "error:" in capsys.readouterr().err


def test_cli_limit_stops_after_n_images(cache: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert cli_main([str(cache), "--limit", "1"]) == 0
    assert "1 images" in capsys.readouterr().out


def test_jobs_agree_with_one_process(cache: Path) -> None:
    serial = rewrite_cache(
        write_cache(
            cache.parent / "serial",
            [
                ("/usr/lib/libSystem.B.dylib", [RETAA, BRAZ, PACGA], None),
                ("/usr/lib/libobjc.A.dylib", [BLRAA, RETAA], None),
            ],
        )
    )
    parallel = rewrite_cache(
        write_cache(
            cache.parent / "parallel",
            [
                ("/usr/lib/libSystem.B.dylib", [RETAA, BRAZ, PACGA], None),
                ("/usr/lib/libobjc.A.dylib", [BLRAA, RETAA], None),
            ],
        ),
        jobs=2,
    )
    assert serial.counts == parallel.counts
    assert serial.changed_pages == parallel.changed_pages


# The ARMv8.3+ classes the census counts, from the host assembler (2026-12-10).
FJCVTZS = 0x1E7E0020  # fjcvtzs w0, d1
LDAPUR = 0xD9400020  # ldapur x0, [x1]
LDAPURB = 0x195FF0E6  # ldapurb w6, [x7, #-1]
STLUR = 0xD9000020  # stlur x0, [x1]
FCMLA = 0x6E82C420  # fcmla v0.4s, v1.4s, v2.4s, #0
SHA512H = 0xCE628020  # sha512h q0, q1, v2.2d
FMOV_D0_D1 = 0x1E604020  # fmov d0, d1: not FJCVTZS, the old loose mask said so
SQRDMLAH = 0x6E828420  # sqrdmlah v0.4s, v1.4s, v2.4s: not FCMLA, bit 14 is clear


def test_census_counts_the_v83_classes_by_section(tmp_path: Path) -> None:
    directory = write_cache(
        tmp_path / "cache",
        [
            ("/usr/lib/libSystem.B.dylib", [FJCVTZS, LDAPUR, FMOV_D0_D1], [STLUR]),
            ("/usr/lib/libcrypto.dylib", [SHA512H, LDAPURB, FCMLA, FJCVTZS], [SQRDMLAH]),
        ],
    )
    report = census_cache(directory)
    assert report.sections == 2
    assert report.total(Category.V83_FJCVTZS) == 2
    assert report.total(Category.V83_LDAPUR) == 2
    assert report.total(Category.V83_STLUR) == 0  # __const is not code
    assert report.total(Category.V83_CRYPTO) == 1
    assert report.total(Category.V83_FCMLA) == 1
    assert report.top_images(Category.V83_FJCVTZS) == [
        ("/usr/lib/libSystem.B.dylib", 1),
        ("/usr/lib/libcrypto.dylib", 1),
    ]


def test_census_cli_prints_the_totals(cache: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert cli_main([str(cache), "--census"]) == 0
    out = capsys.readouterr().out
    assert "3 sections" in out
    assert "v83_fjcvtzs: 0" in out


# ---------------------------------------------------------------------------
# The macOS 27 split layout: a main file whose only mapping holds the header,
# several sub-cache files (composite suffixes included) with mapping-with-slide
# tables (0x138) and slide info v5 blobs, plus junk .map/.atlas files.

CACHE27_SUFFIXES = (".02", ".01", ".05.dyldlinkedit", ".03.dylddata", ".04.dyldreadonly")
CACHE27_START = 0x180000000
CACHE27_REGION_SIZE = 0x40000000
CACHE27_MAX_SLIDE = 0x20000000

# One assembler-verified word per census class (the words and the assembler
# command are the ones of tests/test_pacstrip_census.py).
CENSUS_WORDS = [
    0x9AC630A4,  # pacga x4, x5, x6
    0x1E7E0020,  # fjcvtzs w0, d1
    0x6E82C420,  # fcmla v0.4s, v1.4s, v2.4s, #0
    0x6E82E420,  # fcadd v0.4s, v1.4s, v2.4s, #90
    0xD53BE0A0,  # mrs x0, CNTPCTSS_EL0
    0xD53BE0C1,  # mrs x1, CNTVCTSS_EL0
    0xD50330FF,  # sb
    0xCE020C20,  # eor3 v0.16b, v1.16b, v2.16b, v3.16b
    0xCE220C20,  # bcax v0.16b, v1.16b, v2.16b, v3.16b
    0xCE628C20,  # rax1 v0.2d, v1.2d, v2.2d
    0xCE820420,  # xar v0.2d, v1.2d, v2.2d, #1
    0xCE628020,  # sha512h q0, q1, v2.2d
    0xCE62C020,  # sm3partw1 v0.4s, v1.4s, v2.4s
    0xCEC08420,  # sm4e v0.4s, v1.4s
    0xD503477F,  # smstart
    0xD53B4240,  # mrs x0, SVCR
    0xC00800FF,  # zero { za }
    0x04A00000,  # add z0.s, z0.s, z0.s
    0x1E684020,  # frint32z d0, d1
    0x1E634020,  # bfcvt h0, s1
    0x4E82A420,  # smmla v0.4s, v1.16b, v2.16b
    0x4E22EC20,  # fmlal v0.4s, v1.4h, v2.4h
    0xD500401F,  # cfinv
    0xDAC02020,  # abs x0, x1
    0x19000443,  # cpyfp [x3]!, [x0]!, x2!
    0xD5031000,  # wfet x0
    0xF83FD020,  # ld64b x0, [x1]
]
PAC27_WORDS = [RETAA, BRAZ, BLRAA, MSR_DIT, LDRAA, PACIBSP, XPACD]


def _slide_info_v5() -> bytes:
    """A version 5 slide info blob header: {version, page_size, count, pad}."""
    return struct.pack("<IIII", 5, 0x4000, 0, 0)


def _header27(
    slide_offset: int,
    slide_count: int,
    mapping_offset: int = 0x200,
    mapping_count: int = 0,
    sub_offset: int = 0,
    sub_count: int = 0,
    images_offset: int = 0,
    images_count: int = 0,
) -> bytes:
    buf = bytearray(CACHE_HEADER_SIZE)
    buf[0:16] = b"dyld_v1  arm64e".ljust(16, b"\0")
    struct.pack_into("<II", buf, 0x10, mapping_offset, mapping_count)
    struct.pack_into("<II", buf, 0x18, 0, 0)  # the older layout stays empty
    struct.pack_into("<QQ", buf, 0xE0, CACHE27_START, CACHE27_REGION_SIZE)
    struct.pack_into("<Q", buf, 0xF0, CACHE27_MAX_SLIDE)
    struct.pack_into("<II", buf, 0x138, slide_offset, slide_count)
    struct.pack_into("<II", buf, 0x188, sub_offset, sub_count)
    struct.pack_into("<II", buf, 0x1C0, images_offset, images_count)
    return bytes(buf)


def _slide_entry(
    address: int,
    size: int,
    file_offset: int,
    slide_offset: int,
    slide_size: int,
    flags: int,
    max_prot: int,
    init_prot: int,
) -> bytes:
    return struct.pack(
        "<QQQQQQII",
        address,
        size,
        file_offset,
        slide_offset,
        slide_size,
        flags,
        max_prot,
        init_prot,
    )


def _plain_entry(address: int, size: int, file_offset: int, max_prot: int, init_prot: int) -> bytes:
    return struct.pack("<QQQII", address, size, file_offset, max_prot, init_prot)


def _sub_entry(suffix: str) -> bytes:
    entry = bytearray(56)  # uuid[16], cacheVMOffset u64, fileSuffix[32]
    entry[24 : 24 + len(suffix)] = suffix.encode()
    return bytes(entry)


def write_cache27(
    directory: Path,
    liba_words: list[int] | None = None,
    libb_words: list[int] | None = None,
    dyld_words: list[int] | None = None,
) -> Path:
    """Write a synthetic macOS 27 style split cache.

    The main file holds the header, the sub-cache array (in a deliberately
    unsorted order), the image table and one mapping covering itself.  ``.01``
    uses the plain mapping table and holds two images; ``.02`` uses a
    mapping-with-slide table with a v5 blob and holds one image; ``.03.dylddata``
    has three rw- mappings, two with v5 blobs and one without;
    ``.04.dyldreadonly`` and ``.05.dyldlinkedit`` have one mapping each.  A
    ``.map`` and an ``.atlas`` file of junk sit next to them and must be ignored.
    """
    directory.mkdir(parents=True, exist_ok=True)
    liba_words = CENSUS_WORDS[:14] if liba_words is None else liba_words
    libb_words = CENSUS_WORDS[14:] + PAC27_WORDS if libb_words is None else libb_words
    dyld_words = [ADD, NOP] if dyld_words is None else dyld_words

    sub01_base, sub01_size = 0x180001000, 0x8000
    sub02_base, sub02_size = 0x180010000, 0x4000
    images = [
        (sub01_base + 0x1000, "/usr/lib/libA.dylib"),
        (sub01_base + 0x4000, "/usr/lib/libB.dylib"),
        (sub02_base + 0x1000, "/usr/lib/dyld"),
    ]

    # the main file: header, its one mapping-with-slide entry at 0x200, the
    # sub-cache array at 0x400, the image table at 0x600, the paths at 0x700
    main = bytearray(
        _header27(
            0x200,
            1,
            sub_offset=0x400,
            sub_count=len(CACHE27_SUFFIXES),
            images_offset=0x600,
            images_count=len(images),
        )
    )
    main = main.ljust(0x1000, b"\0")
    main[0x200:0x238] = _slide_entry(CACHE27_START, 0x1000, 0, 0, 0, 0, 5, 5)
    for i, suffix in enumerate(CACHE27_SUFFIXES):
        main[0x400 + 56 * i : 0x400 + 56 * (i + 1)] = _sub_entry(suffix)
    strings = b"".join(path.encode() + b"\0" for _addr, path in images)
    position = 0x700
    for i, (address, path) in enumerate(images):
        main[0x600 + 32 * i : 0x600 + 32 * (i + 1)] = struct.pack(
            "<QQQII", address, 0, 0, position, 0
        )
        position += len(path.encode()) + 1
    main[0x700 : 0x700 + len(strings)] = strings
    (directory / MAIN).write_bytes(bytes(main))

    # .01: plain mapping table, two images
    sub01 = bytearray(_header27(0, 0, mapping_offset=0x200, mapping_count=1))
    sub01[0x200:0x220] = _plain_entry(sub01_base, sub01_size, 0, 5, 5)
    sub01 = sub01.ljust(sub01_size, b"\0")
    blob = image_blob(sub01_base + 0x1000, liba_words)
    sub01[0x1000 : 0x1000 + len(blob)] = blob
    blob = image_blob(sub01_base + 0x4000, libb_words)
    sub01[0x4000 : 0x4000 + len(blob)] = blob
    (directory / (MAIN + ".01")).write_bytes(bytes(sub01))

    # .02: one mapping-with-slide entry, its v5 blob at 0x500, one image at 0x1000
    sub02 = bytearray(_header27(0x200, 1))
    sub02[0x200:0x238] = _slide_entry(sub02_base, sub02_size, 0, 0x500, 16, 0, 5, 5)
    sub02 = sub02.ljust(sub02_size, b"\0")
    sub02[0x500:0x510] = _slide_info_v5()
    blob = image_blob(sub02_base + 0x1000, dyld_words)
    sub02[0x1000 : 0x1000 + len(blob)] = blob
    (directory / (MAIN + ".02")).write_bytes(bytes(sub02))

    # .03.dylddata: three rw- mappings, the first and third with a v5 blob
    sub03 = bytearray(_header27(0x200, 3))
    sub03[0x200:0x238] = _slide_entry(0x180020000, 0x1000, 0x0000, 0x3000, 16, 0x2, 3, 3)
    sub03[0x238:0x270] = _slide_entry(0x180021000, 0x1000, 0x1000, 0, 0, 0x2, 3, 3)
    sub03[0x270:0x2A8] = _slide_entry(0x180022000, 0x1000, 0x2000, 0x3100, 16, 0x2, 3, 3)
    sub03 = sub03.ljust(0x4000, b"\0")
    sub03[0x3000:0x3010] = _slide_info_v5()
    sub03[0x3100:0x3110] = _slide_info_v5()
    (directory / (MAIN + ".03.dylddata")).write_bytes(bytes(sub03))

    # .04.dyldreadonly and .05.dyldlinkedit: one mapping each, no slide info
    sub04 = bytearray(_header27(0x200, 1))
    sub04[0x200:0x238] = _slide_entry(0x180030000, 0x1000, 0, 0, 0, 0x20, 1, 1)
    (directory / (MAIN + ".04.dyldreadonly")).write_bytes(sub04.ljust(0x1000, b"\0"))
    sub05 = bytearray(_header27(0x200, 1))
    sub05[0x200:0x238] = _slide_entry(0x180031000, 0x1000, 0, 0, 0, 0, 1, 1)
    (directory / (MAIN + ".05.dyldlinkedit")).write_bytes(sub05.ljust(0x1000, b"\0"))

    # junk that is not a cache file
    (directory / (MAIN + ".map")).write_bytes(b"junk map, not a cache\n")
    (directory / (MAIN + ".atlas")).write_bytes(b"junk atlas, not a cache\n")
    return directory


@pytest.fixture
def cache27(tmp_path: Path) -> Path:
    return write_cache27(tmp_path / "cache27")


def test_cache27_files_follow_the_sub_cache_array(cache27: Path) -> None:
    main, subs = cache_files(cache27)
    assert main.name == MAIN
    # the order is the sub-cache array's, not the alphabet's, and the junk
    # .map/.atlas files are ignored
    assert [p.name for p in subs] == [MAIN + s for s in CACHE27_SUFFIXES]
    assert (cache27 / (MAIN + ".map")).is_file()
    assert (cache27 / (MAIN + ".atlas")).is_file()


def test_cache27_an_unlisted_cache_file_is_refused(cache27: Path) -> None:
    extra = cache27 / (MAIN + ".99")
    extra.write_bytes(b"dyld_v1  arm64e".ljust(CACHE_HEADER_SIZE, b"\0"))
    with pytest.raises(CacheError, match="dyld_shared_cache_arm64e.99"):
        cache_files(cache27)


def test_cache27_a_listed_sub_cache_that_is_absent_is_refused(cache27: Path) -> None:
    (cache27 / (MAIN + ".04.dyldreadonly")).unlink()
    with pytest.raises(CacheError, match="dyld_shared_cache_arm64e.04.dyldreadonly"):
        cache_files(cache27)


def test_cache27_mappings_come_from_the_slide_table(cache27: Path) -> None:
    parsed = DyldCache(cache27)
    assert len(parsed.files) == 6
    assert len(parsed.mappings) == 8
    per_file = {path.name: mappings for path, mappings in parsed.per_file}
    main_map = per_file[MAIN]
    assert len(main_map) == 1
    assert main_map[0].address == CACHE27_START and main_map[0].size == 0x1000
    assert main_map[0].slide_info_version is None
    one = per_file[MAIN + ".01"]  # the plain table is the fallback
    assert len(one) == 1
    assert one[0].address == 0x180001000 and one[0].max_prot == 5
    assert one[0].slide_info_version is None and one[0].flags == 0
    two = per_file[MAIN + ".02"]
    assert len(two) == 1 and two[0].slide_info_version == 5
    assert two[0].slide_info_offset == 0x500 and two[0].slide_info_size == 16
    data = per_file[MAIN + ".03.dylddata"]
    assert [m.address for m in data] == [0x180020000, 0x180021000, 0x180022000]
    assert [m.slide_info_version for m in data] == [5, None, 5]
    assert [m.flags for m in data] == [0x2, 0x2, 0x2]
    assert [m.init_prot for m in data] == [3, 3, 3]
    assert data[0].flag_names == "dirty"
    readonly = per_file[MAIN + ".04.dyldreadonly"][0]
    assert readonly.flags == 0x20 and readonly.init_prot == 1
    assert readonly.slide_info_version is None and readonly.flag_names == "readonly"
    linkedit = per_file[MAIN + ".05.dyldlinkedit"][0]
    assert linkedit.address == 0x180031000 and linkedit.slide_info_version is None
    assert [i.path for i in parsed.images()] == [
        "/usr/lib/libA.dylib",
        "/usr/lib/libB.dylib",
        "/usr/lib/dyld",
    ]
    assert parsed.translate(0x180011000) == (MAIN + ".02", 0x1000)
    assert parsed.translate(0x180002000) == (MAIN + ".01", 0x1000)


def test_cache27_a_bad_slide_info_version_is_refused(tmp_path: Path) -> None:
    directory = write_cache27(tmp_path / "cache", [ADD], [ADD], [ADD])
    path = directory / (MAIN + ".02")
    data = bytearray(path.read_bytes())
    struct.pack_into("<I", data, 0x500, 9)  # not a version of the format
    path.write_bytes(bytes(data))
    with pytest.raises(CacheError, match="version 9"):
        DyldCache(directory)


def test_cache27_a_slide_blob_beyond_the_file_is_refused(tmp_path: Path) -> None:
    directory = write_cache27(tmp_path / "cache", [ADD], [ADD], [ADD])
    path = directory / (MAIN + ".02")
    data = bytearray(path.read_bytes())
    # the slideInfoFileOffset field of the mapping-with-slide entry at 0x200
    struct.pack_into("<Q", data, 0x200 + 24, 0x7FFFFFFF)
    path.write_bytes(bytes(data))
    with pytest.raises(CacheError, match="beyond the end"):
        DyldCache(directory)


def test_layout_of_the_27_style_cache(cache27: Path) -> None:
    report = layout_cache(cache27)
    assert report.magic == "dyld_v1  arm64e"
    assert report.file_count == 6
    assert report.sub_cache_count == 5
    assert report.images == 3
    assert len(report.mappings) == 8
    assert report.shared_region_start == CACHE27_START
    assert report.shared_region_size == CACHE27_REGION_SIZE
    assert report.max_slide == CACHE27_MAX_SLIDE
    assert report.slide_versions == {5: 3}
    assert report.lowest_address == CACHE27_START
    assert report.highest_end == 0x180032000
    assert report.span == 0x32000
    assert report.requested_excess == CACHE27_REGION_SIZE - DEFAULT_REGION_SIZE
    assert report.span_excess == 0x32000 - DEFAULT_REGION_SIZE
    assert report.requested_with_slide_excess == (
        CACHE27_REGION_SIZE + CACHE27_MAX_SLIDE - DEFAULT_REGION_SIZE
    )
    assert report.span_with_slide_excess == 0x32000 + CACHE27_MAX_SLIDE - DEFAULT_REGION_SIZE
    small = layout_cache(cache27, region_size=0x20000)
    assert small.requested_excess == CACHE27_REGION_SIZE - 0x20000
    assert small.span_excess == 0x12000
    assert small.requested_with_slide_excess == CACHE27_REGION_SIZE + CACHE27_MAX_SLIDE - 0x20000
    assert small.span_with_slide_excess == 0x32000 + CACHE27_MAX_SLIDE - 0x20000
    files = {f.name: f for f in report.files}
    assert files[MAIN + ".03.dylddata"].size == 0x4000
    assert len(files[MAIN + ".03.dylddata"].mappings) == 3
    assert files[MAIN].size == 0x1000


def test_cli_layout_of_the_27_style_cache(
    cache27: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert cli_main([str(cache27), "--layout"]) == 0
    out = capsys.readouterr().out
    assert "6 files (1 main + 5 sub-caches), 3 images, 8 mappings" in out
    assert "start 0x180000000 size 0x40000000 maxSlide 0x20000000" in out
    assert "span 0x180000000..0x180032000 (0x32000 bytes of the region)" in out
    assert "slide info: v5 x3" in out
    assert f"{MAIN}.03.dylddata" in out and "slide=v5" in out and "no-slide" in out
    assert cli_main([str(cache27), "--layout", "--json"]) == 0
    report = json.loads(capsys.readouterr().out)
    assert report["file_count"] == 6 and report["sub_cache_count"] == 5
    assert report["slide_versions"] == {"5": 3}
    assert report["shared_region_size"] == CACHE27_REGION_SIZE
    assert report["span"] == 0x32000
    assert len(report["files"]) == 6
    assert cli_main([str(cache27), "--layout", "--region-size", "0x20000"]) == 0
    out = capsys.readouterr().out
    assert "requested exceeds by 0x3ffe0000, span by 0x12000" in out
    assert cli_main([str(cache27), "--layout", "--region-size", "8G"]) == 0
    assert "exceeds by -0x1c0000000" in capsys.readouterr().out


def test_census_of_the_27_style_cache_counts_every_class(cache27: Path) -> None:
    report = census_cache(cache27)
    assert report.sections == 3
    assert report.instructions == 14 + 20 + 2
    totals = report.totals()
    for name in CENSUS_CLASSES:
        assert totals.get(name, 0) == 1, name
    # the PAC words are still counted through classify_word, unchanged
    assert report.total(Category.RET) == 1
    assert report.total(Category.BR) == 1
    assert report.total(Category.BLR) == 1
    assert report.total(Category.PSTATE) == 1
    assert report.total(Category.LDRAA) == 1
    assert report.total(Category.HINT_PAC) == 1
    assert report.top_images("pacga") == [("/usr/lib/libA.dylib", 1)]
    assert report.top_images("ls64") == [("/usr/lib/libB.dylib", 1)]


def test_census_jobs_agree_on_the_27_style_cache(cache27: Path) -> None:
    serial = census_cache(cache27, jobs=1)
    parallel = census_cache(cache27, jobs=2)
    assert serial.instructions == parallel.instructions == 36
    assert serial.totals() == parallel.totals()
    assert serial.by_section == parallel.by_section


def test_census_cli_on_the_27_style_cache(
    cache27: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    assert cli_main([str(cache27), "--census", "--jobs", "2"]) == 0
    out = capsys.readouterr().out
    assert "3 sections, 36 instructions" in out
    assert "  pacga: 1" in out
    assert "  ls64: 1" in out
    assert "        1  /usr/lib/libA.dylib" in out
    assert cli_main([str(cache27), "--census", "--json"]) == 0
    data = json.loads(capsys.readouterr().out)
    assert data["sections"] == 3 and data["instructions"] == 36
    assert data["totals"]["pacga"] == 1
    assert data["totals"]["mops"] == 1


def test_rewrite_and_audit_on_the_27_style_cache(cache27: Path) -> None:
    before = {p.name: p.stat().st_size for p in cache27.iterdir()}
    report = rewrite_cache(cache27)
    assert report.images == 3 and report.sections == 3
    assert report.instructions == 36
    assert report.count(Category.RET) == 1
    assert report.count(Category.BR) == 1
    assert report.count(Category.BLR) == 1
    assert report.count(Category.PACGA) == 1
    assert report.count(Category.PAC_REG) == 1
    assert report.count(Category.PSTATE) == 1
    assert report.count(Category.LDRAA) == 1
    assert report.count(Category.HINT_PAC) == 1
    assert report.pac_total == 6
    assert {p.name: p.stat().st_size for p in cache27.iterdir()} == before
    audit = audit_cache(cache27)
    assert audit.pac_total == 0
    assert audit.count(Category.LDRAA) == 1
    assert audit.instructions == 36


# ---------------------------------------------------------------------------
# The stub islands: a sub-cache whose only mapping is flagged text-stubs
# (0x8) and holds auth stubs (adrp x17 / add x17 / ldr x16, [x17] /
# braa x16, x17) plus zero padding.

ADRP_X17 = 0xB0000011  # adrp x17, ...: any adrp word
ADD_X17_X17_0 = 0x91000231  # add x17, x17, #0
LDR_X16_X17 = 0xF9400230  # ldr x16, [x17]
BRAA_X16_X17 = 0xD71F0A11  # braa x16, x17 -> br x16
BR_X16 = 0xD61F0200
ISLAND_WORDS = [ADRP_X17, ADD_X17_X17_0, LDR_X16_X17, BRAA_X16_X17] * 2 + [0, 0]

SUB01_BASE = 0x180001000
STUB_BASE = 0x180020000
STUB_FILE_OFFSET = 0x1000
STUB_SIZE = 0x1000
STUB_IMAGE_FILE_OFFSET = 0x1800  # where an image inside the stub mapping lands in .02


def write_cache_stubs(
    directory: Path,
    image_words: list[int] | None = None,
    island_words: list[int] | None = None,
    second_image_words: list[int] | None = None,
    stub_image_words: list[int] | None = None,
) -> Path:
    """A macOS 27 style cache whose ``.02`` sub-cache is one text-stubs mapping.

    ``.01`` holds the images (``image_words``, and ``second_image_words`` when
    given); ``.02`` has a single mapping-with-slide entry with flag 0x8
    covering file offsets 0x1000..0x2000, where ``island_words`` sit.  With
    ``stub_image_words`` an image is placed inside that mapping, so that its
    instruction section overlaps the stub island.
    """
    directory.mkdir(parents=True, exist_ok=True)
    image_words = [RETAA, BRAA_X16_X17] if image_words is None else image_words
    island_words = ISLAND_WORDS if island_words is None else island_words

    images = [(SUB01_BASE + 0x1000, "/usr/lib/libA.dylib")]
    if second_image_words is not None:
        images.append((SUB01_BASE + 0x4000, "/usr/lib/libB.dylib"))
    if stub_image_words is not None:
        images.append(
            (STUB_BASE + (STUB_IMAGE_FILE_OFFSET - STUB_FILE_OFFSET), "/usr/lib/libStub.dylib")
        )

    main = bytearray(
        _header27(
            0x200,
            1,
            sub_offset=0x400,
            sub_count=2,
            images_offset=0x600,
            images_count=len(images),
        )
    )
    main = main.ljust(0x1000, b"\0")
    main[0x200:0x238] = _slide_entry(CACHE27_START, 0x1000, 0, 0, 0, 0, 5, 5)
    main[0x400:0x438] = _sub_entry(".01")
    main[0x438:0x470] = _sub_entry(".02")
    strings = b"".join(path.encode() + b"\0" for _addr, path in images)
    position = 0x700
    for i, (address, path) in enumerate(images):
        main[0x600 + 32 * i : 0x600 + 32 * (i + 1)] = struct.pack(
            "<QQQII", address, 0, 0, position, 0
        )
        position += len(path.encode()) + 1
    main[0x700 : 0x700 + len(strings)] = strings
    (directory / MAIN).write_bytes(bytes(main))

    sub01 = bytearray(_header27(0, 0, mapping_offset=0x200, mapping_count=1))
    sub01[0x200:0x220] = _plain_entry(SUB01_BASE, 0x8000, 0, 5, 5)
    sub01 = sub01.ljust(0x8000, b"\0")
    blob = image_blob(SUB01_BASE + 0x1000, image_words)
    sub01[0x1000 : 0x1000 + len(blob)] = blob
    if second_image_words is not None:
        blob = image_blob(SUB01_BASE + 0x4000, second_image_words)
        sub01[0x4000 : 0x4000 + len(blob)] = blob
    (directory / (MAIN + ".01")).write_bytes(bytes(sub01))

    sub02 = bytearray(_header27(0x200, 1))
    sub02[0x200:0x238] = _slide_entry(
        STUB_BASE, STUB_SIZE, STUB_FILE_OFFSET, 0, 0, MAPPING_FLAG_TEXT_STUBS, 5, 5
    )
    sub02 = sub02.ljust(STUB_FILE_OFFSET + STUB_SIZE, b"\0")
    island = b"".join(struct.pack("<I", w) for w in island_words)
    sub02[STUB_FILE_OFFSET : STUB_FILE_OFFSET + len(island)] = island
    if stub_image_words is not None:
        blob = image_blob(STUB_BASE + (STUB_IMAGE_FILE_OFFSET - STUB_FILE_OFFSET), stub_image_words)
        sub02[STUB_IMAGE_FILE_OFFSET : STUB_IMAGE_FILE_OFFSET + len(blob)] = blob
    (directory / (MAIN + ".02")).write_bytes(bytes(sub02))
    return directory


def _island_words(directory: Path) -> tuple[int, ...]:
    blob = (directory / (MAIN + ".02")).read_bytes()
    return struct.unpack_from(f"<{STUB_SIZE // 4}I", blob, STUB_FILE_OFFSET)


def test_stub_island_is_rewritten_and_then_clean(tmp_path: Path) -> None:
    directory = write_cache_stubs(tmp_path / "cache")
    sizes_before = {p.name: p.stat().st_size for p in directory.iterdir()}
    island_before = (directory / (MAIN + ".02")).read_bytes()[
        STUB_FILE_OFFSET : STUB_FILE_OFFSET + STUB_SIZE
    ]

    audit = audit_cache(directory)
    assert audit.stub_mappings == 1
    assert audit.stub_bytes == STUB_SIZE
    assert audit.count(Category.BR) == 3  # one braa in the image, two in the island
    assert audit.residual == 4  # those three plus the image's retaa

    report = rewrite_cache(directory)
    assert report.stub_mappings == 1 and report.stub_bytes == STUB_SIZE
    assert {p.name: p.stat().st_size for p in directory.iterdir()} == sizes_before

    island_after = (directory / (MAIN + ".02")).read_bytes()[
        STUB_FILE_OFFSET : STUB_FILE_OFFSET + STUB_SIZE
    ]
    expected = b"".join(struct.pack("<I", BR_X16 if w == BRAA_X16_X17 else w) for w in ISLAND_WORDS)
    # the braa words became br x16; adrp/add/ldr/zero are unchanged byte for byte
    assert island_after[: len(expected)] == expected
    assert island_after[len(expected) :] == island_before[len(expected) :]

    clean = audit_cache(directory)
    assert clean.pac_total == 0
    assert clean.count(Category.BR) == 0
    assert clean.stub_mappings == 1


def test_report_counts_the_stub_islands_separately(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    directory = write_cache_stubs(tmp_path / "cache")
    report = rewrite_cache(directory)
    assert report.sections == 1  # image sections only
    assert report.code_bytes == 2 * 4
    assert report.stub_mappings == 1
    assert report.stub_bytes == STUB_SIZE
    data = report.as_dict()
    assert data["sections"] == 1
    assert data["code_bytes"] == 2 * 4
    assert data["stub_mappings"] == 1
    assert data["stub_bytes"] == STUB_SIZE
    assert cli_main([str(directory), "--check", "--json"]) == 0
    printed = json.loads(capsys.readouterr().out)
    assert printed["stub_mappings"] == 1 and printed["stub_bytes"] == STUB_SIZE
    assert cli_main([str(directory)]) == 0
    assert f"stub islands: 1 mappings, {STUB_SIZE} bytes" in capsys.readouterr().out


def test_limit_still_rewrites_the_stub_island(tmp_path: Path) -> None:
    directory = write_cache_stubs(tmp_path / "cache", second_image_words=[RETAA, BLRAA])
    report = rewrite_cache(directory, limit=1)
    assert report.images == 1
    assert report.sections == 1
    assert report.stub_mappings == 1 and report.stub_bytes == STUB_SIZE
    words = _island_words(directory)
    assert words[3] == BR_X16 and words[7] == BR_X16  # the island was rewritten
    # the second image was not reached: limit applies to images only
    second = struct.unpack_from(
        "<2I", (directory / (MAIN + ".01")).read_bytes(), 0x4000 + CODE_OFFSET
    )
    assert second == (RETAA, BLRAA)


def test_stub_island_jobs_agree_with_one_process(tmp_path: Path) -> None:
    serial_dir = write_cache_stubs(tmp_path / "serial", second_image_words=[RETAA, BLRAA])
    parallel_dir = write_cache_stubs(tmp_path / "parallel", second_image_words=[RETAA, BLRAA])
    serial = rewrite_cache(serial_dir, jobs=1)
    parallel = rewrite_cache(parallel_dir, jobs=2)
    assert serial.counts == parallel.counts
    assert serial.changed_pages == parallel.changed_pages
    assert serial.stub_mappings == parallel.stub_mappings == 1
    assert serial.stub_bytes == parallel.stub_bytes == STUB_SIZE
    for path in sorted(serial_dir.iterdir()):
        assert path.read_bytes() == (parallel_dir / path.name).read_bytes()


def test_an_image_section_inside_a_stub_island_is_refused(tmp_path: Path) -> None:
    directory = write_cache_stubs(tmp_path / "cache", stub_image_words=[RETAA])
    with pytest.raises(CacheError, match=r"text-stubs mapping at 0x180020000.*libStub\.dylib"):
        rewrite_cache(directory)


def test_census_reports_the_stub_island_under_its_label(tmp_path: Path) -> None:
    directory = write_cache_stubs(tmp_path / "cache")
    report = census_cache(directory)
    label = f"{MAIN}.02:text-stubs"
    assert report.sections == 2  # the image section and the island
    assert report.by_section[label] == {Category.BR.value: 2}
    assert report.by_image()[MAIN + ".02"] == {Category.BR.value: 2}
    assert report.top_images(Category.BR, count=8) == [
        (MAIN + ".02", 2),
        ("/usr/lib/libA.dylib", 1),
    ]


def test_a_cache_without_stub_islands_has_zero_stub_counts(cache27: Path) -> None:
    report = rewrite_cache(cache27)
    assert report.stub_mappings == 0
    assert report.stub_bytes == 0
    data = report.as_dict()
    assert data["stub_mappings"] == 0 and data["stub_bytes"] == 0
    audit = audit_cache(cache27)
    assert audit.stub_mappings == 0 and audit.stub_bytes == 0
    census = census_cache(cache27)
    assert census.sections == 3
    assert all(not label.endswith(":text-stubs") for label in census.by_section)
