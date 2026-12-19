"""Tests for ``tools.pacstrip.codesign`` with a synthetic dyld shared cache.

The fixtures are built here, byte by byte: a main cache file and a sub-cache
file, each with a ``dyld_cache_header`` whose code signature holds a SuperBlob
of CodeDirectory blobs with correct page hashes, plus dummy requirements and
CMS blobs.  No Apple byte enters the test.
"""

from __future__ import annotations

import hashlib
import struct
from pathlib import Path

import pytest

from tools.pacstrip.cache import CacheError
from tools.pacstrip.codesign import (
    CODEDIRECTORY_MAGIC,
    SUPERBLOB_MAGIC,
    plan_file,
    resign_cache,
    resign_file,
)
from tools.pacstrip.codesign import (
    main as cli_main,
)

MAIN = "dyld_shared_cache_arm64e"
HEADER_SIZE = 0x400
DATA_OFFSET = 0x400
PAGE_LOG2 = 12
PAGE = 1 << PAGE_LOG2
HASH_ALGORITHMS = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}


def _cd_header_size(version: int) -> int:
    if version >= 0x20400:
        return 88
    if version >= 0x20300:
        return 64
    if version >= 0x20200:
        return 52
    if version >= 0x20100:
        return 48
    return 44


def build_cd(
    hashed: bytes,
    *,
    slot_type: int = 0,
    hash_type: int = 2,
    version: int = 0x20400,
    page_log2: int = PAGE_LOG2,
    hash_size: int | None = None,
    scatter: bool = False,
    code_limit: int | None = None,
    code_limit64: int | None = None,
    n_code_slots: int | None = None,
    magic: int = CODEDIRECTORY_MAGIC,
) -> bytes:
    """A CodeDirectory blob whose code slots hash ``hashed[0:limit]`` correctly."""
    page = 1 << page_log2
    limit = len(hashed) if code_limit is None else code_limit
    if version >= 0x20300 and code_limit64 is not None:
        limit = code_limit64
    algorithm = HASH_ALGORITHMS[hash_type]
    if hash_size is None:
        hash_size = 20 if hash_type == 3 else hashlib.new(algorithm).digest_size
    slots = n_code_slots if n_code_slots is not None else (limit + page - 1) // page
    ident = b"synthetic\0"
    header_size = _cd_header_size(version)
    hash_offset = header_size + len(ident)
    body = b"".join(
        hashlib.new(algorithm, hashed[i * page : min((i + 1) * page, limit)]).digest()[:hash_size]
        for i in range(slots)
    )
    length = hash_offset + len(body)
    buf = bytearray(length)
    struct.pack_into(
        ">IIIIIIIII",
        buf,
        0,
        magic,
        length,
        version,
        0,
        hash_offset,
        header_size,
        0,
        slots,
        (code_limit if code_limit is not None else limit) & 0xFFFFFFFF,
    )
    struct.pack_into(">BBBB", buf, 36, hash_size, hash_type, 0, page_log2)
    if version >= 0x20100:
        struct.pack_into(">I", buf, 44, 0x2000 if scatter else 0)
    if version >= 0x20200:
        struct.pack_into(">I", buf, 48, 0)  # teamOffset
    if version >= 0x20300:
        struct.pack_into(">I", buf, 52, 0)  # spare3
        struct.pack_into(">Q", buf, 56, code_limit64 if code_limit64 is not None else limit)
    buf[header_size : header_size + len(ident)] = ident
    buf[hash_offset:] = body
    return bytes(buf)


def build_superblob(entries: list[tuple[int, bytes]]) -> bytes:
    """A big-endian SuperBlob of ``(slot type, blob)`` entries."""
    count = len(entries)
    offset = 12 + 8 * count
    index = bytearray()
    body = bytearray()
    for slot_type, blob in entries:
        index += struct.pack(">II", slot_type, offset)
        body += blob
        offset += len(blob)
    return struct.pack(">III", SUPERBLOB_MAGIC, offset, count) + bytes(index) + bytes(body)


def write_cache_file(
    path: Path,
    data: bytes = b"",
    cds: list[dict] | None = None,
    extra_blobs: list[tuple[int, bytes]] | None = None,
    *,
    subs: list[str] | None = None,
    sig_offset: int | None = None,
    limit: int | None = None,
) -> Path:
    """Write one synthetic cache file: header, ``data``, then the code signature.

    Each dict of ``cds`` goes to :func:`build_cd` (plus its ``slot_type``); the
    code slots hash the file bytes ``[0, limit)``, the signature itself excluded.
    """
    specs = [dict(cd) for cd in (cds or [{}])]
    extra = list(extra_blobs or [])
    subs = subs or []
    if sig_offset is None:
        sig_offset = (DATA_OFFSET + len(data) + 0xF) & ~0xF
    if limit is None:
        limit = sig_offset
    # the signature's size depends only on the limits, not on the hashed bytes: probe it first
    probe = build_superblob(
        [
            (
                spec.get("slot_type", 0),
                build_cd(b"\0" * limit, **{k: v for k, v in spec.items() if k != "slot_type"}),
            )
            for spec in specs
        ]
        + extra
    )
    header = bytearray(HEADER_SIZE)
    header[0:16] = b"dyld_v1  arm64e "
    struct.pack_into("<QQ", header, 0x28, sig_offset, len(probe))
    struct.pack_into("<II", header, 0x188, 0x300, len(subs))
    for i, suffix in enumerate(subs):
        entry = bytearray(56)
        entry[24 : 24 + len(suffix)] = suffix.encode()
        header[0x300 + 56 * i : 0x300 + 56 * (i + 1)] = entry
    body = bytes(header) + data
    if len(body) > sig_offset:
        raise ValueError("the data overlaps the code signature")
    body = body.ljust(sig_offset, b"\0")
    hashed = body[:limit]
    entries = [
        (
            spec.get("slot_type", 0),
            build_cd(hashed, **{k: v for k, v in spec.items() if k != "slot_type"}),
        )
        for spec in specs
    ] + extra
    signature = build_superblob(entries)
    assert len(signature) == len(probe)
    path.write_bytes(body + signature)
    return path


def write_cache(directory: Path, main: dict | None = None, sub: dict | None = None) -> Path:
    """Write a synthetic cache directory: a main file and, unless ``sub`` is None, a .01 file."""
    main = dict(main or {})
    sub = {"data": bytes(range(256))} if sub is None else dict(sub)
    directory.mkdir(parents=True, exist_ok=True)
    write_cache_file(
        directory / MAIN,
        main.pop("data", bytes(range(256)) * 48),
        main.pop("cds", None),
        main.pop("extra", None),
        subs=[] if sub is None else [".01"],
        **main,
    )
    if sub is not None:
        write_cache_file(
            directory / (MAIN + ".01"),
            sub.pop("data", bytes(range(256))),
            sub.pop("cds", None),
            sub.pop("extra", None),
            **sub,
        )
    return directory


def dummy_blobs() -> list[tuple[int, bytes]]:
    """A requirements blob and a CMS blob, as a real signature carries them."""
    requirements = struct.pack(">II", 0xFADE0C01, 16) + b"(synthetic)"
    cms = struct.pack(">II", 0xFADE0B01, 16) + b"(synthetic)"
    return [(2, requirements), (0x10000, cms)]


def slot_ranges(path: Path) -> list[tuple[int, int]]:
    """The byte ranges of the code slots of every CodeDirectory of ``path``."""
    return [
        (cd.slot_offset, cd.slot_offset + cd.n_code_slots * cd.hash_size)
        for cd in plan_file(path).directories
    ]


def mask_slots(path: Path, buf: bytes) -> bytes:
    """``buf`` with every code-slot hash zeroed, to compare everything else."""
    out = bytearray(buf)
    for lo, hi in slot_ranges(path):
        out[lo:hi] = b"\0" * (hi - lo)
    return bytes(out)


def stale_slots(path: Path) -> list[int]:
    """The slots of the first CodeDirectory of ``path`` whose stored hash is stale."""
    plan = plan_file(path)
    directory = plan.directories[0]
    buf = path.read_bytes()
    return [
        slot
        for slot in range(directory.n_code_slots)
        if hashlib.new(
            HASH_ALGORITHMS[directory.hash_type],
            buf[slot * PAGE : min((slot + 1) * PAGE, directory.limit)],
        ).digest()[: directory.hash_size]
        != buf[
            directory.slot_offset + slot * directory.hash_size : directory.slot_offset
            + (slot + 1) * directory.hash_size
        ]
    ]


def flip(path: Path, offset: int) -> None:
    buf = bytearray(path.read_bytes())
    buf[offset] ^= 0xFF
    path.write_bytes(bytes(buf))


@pytest.fixture
def cache(tmp_path: Path) -> Path:
    # main: 0x3400 hashed bytes -> 4 slots (the last one partial); sub: 0x400+256 -> 1 slot
    return write_cache(tmp_path / "cache", main={"data": bytes(range(256)) * 48})


def test_a_fresh_cache_passes_check_and_writes_nothing(
    cache: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    before = {p.name: p.read_bytes() for p in cache.iterdir()}
    report = resign_cache(cache, check=True)
    assert report.changed == 0
    assert report.slots == 4 + 1
    assert {p.name: p.read_bytes() for p in cache.iterdir()} == before
    assert cli_main([str(cache), "--check"]) == 0
    out = capsys.readouterr().out
    assert f"{MAIN}: CD 0x0 sha256 page {PAGE}: 0 of 4 slots stale" in out
    assert f"{MAIN}.01: CD 0x0 sha256 page {PAGE}: 0 of 1 slots stale" in out
    assert "total: 2 files, 2 code directories, 0 of 5 slots stale" in out


def test_modified_pages_are_stale_then_rewritten(
    cache: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    main = cache / MAIN
    flip(main, DATA_OFFSET + 5)  # page 0
    flip(main, DATA_OFFSET + 2 * PAGE + 9)  # page 2
    before = {p.name: p.read_bytes() for p in cache.iterdir()}
    assert stale_slots(main) == [0, 2]

    assert cli_main([str(cache), "--check"]) == 1
    out = capsys.readouterr().out
    assert f"{MAIN}: CD 0x0 sha256 page {PAGE}: 2 of 4 slots stale" in out
    assert f"{MAIN}.01: CD 0x0 sha256 page {PAGE}: 0 of 1 slots stale" in out
    # --check writes nothing
    assert {p.name: p.read_bytes() for p in cache.iterdir()} == before

    assert cli_main([str(cache)]) == 0
    out = capsys.readouterr().out
    assert f"{MAIN}: CD 0x0 sha256 page {PAGE}: 2 of 4 slots rewritten" in out
    assert "total: 2 files, 2 code directories, 2 of 5 slots rewritten" in out

    # every byte outside the slot hashes is unchanged, and the slots now match the file
    after = {p.name: p.read_bytes() for p in cache.iterdir()}
    assert mask_slots(main, after[MAIN]) == mask_slots(main, before[MAIN])
    assert after[MAIN + ".01"] == before[MAIN + ".01"]
    assert stale_slots(main) == []
    assert cli_main([str(cache), "--check"]) == 0
    assert "0 of 5 slots stale" in capsys.readouterr().out


def test_the_last_partial_page_is_hashed_up_to_the_limit_only(tmp_path: Path) -> None:
    directory = write_cache(tmp_path / "cache", main={"data": bytes(range(256)) * 20})
    main = directory / MAIN
    plan = plan_file(main)
    directory_cd = plan.directories[0]
    assert directory_cd.limit == 0x1800  # 0x400 + 5120, not a multiple of the page
    assert directory_cd.n_code_slots == 2
    buf = main.read_bytes()
    last = directory_cd.slot_offset + directory_cd.hash_size
    assert buf[last : last + directory_cd.hash_size] == hashlib.sha256(buf[PAGE:0x1800]).digest()
    # a byte beyond the limit (inside the signature) is not hashed: still clean
    flip(main, directory_cd.blob_offset + 88)  # inside the ident of the CD
    assert resign_cache(directory, check=True).changed == 0
    assert cli_main([str(directory), "--check"]) == 0


def test_code_limit64_is_honoured_over_code_limit(tmp_path: Path) -> None:
    directory = write_cache(
        tmp_path / "cache",
        main={
            "data": bytes(range(256)) * 24,
            "sig_offset": 0x3000,
            "cds": [dict(code_limit=0, code_limit64=DATA_OFFSET + 2 * PAGE)],
        },
    )
    main = directory / MAIN
    plan = plan_file(main)
    directory_cd = plan.directories[0]
    assert directory_cd.limit == DATA_OFFSET + 2 * PAGE
    assert directory_cd.n_code_slots == 3
    flip(main, 0x2800)  # beyond codeLimit64, before the signature: not hashed
    assert resign_cache(directory, check=True).changed == 0
    flip(main, 0x2100)  # page 2, inside the limit (its slot ends at 0x2400)
    report = resign_cache(directory, check=True)
    assert report.files[0].directories[0].changed == 1
    assert stale_slots(main) == [2]


def test_sha1_truncated_sha256_and_alternate_code_directories(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    directory = write_cache(
        tmp_path / "cache",
        main={
            "data": bytes(range(256)) * 20,
            "cds": [
                dict(slot_type=0, hash_type=2),
                dict(slot_type=0x1000, hash_type=1),
                dict(slot_type=0x1001, hash_type=3),
            ],
            "extra": dummy_blobs(),
        },
    )
    main = directory / MAIN
    flip(main, DATA_OFFSET + 3)
    before = main.read_bytes()  # after the flip: only the slot hashes may move from here on
    assert cli_main([str(directory)]) == 0
    out = capsys.readouterr().out
    assert f"CD 0x0 sha256 page {PAGE}: 1 of 2 slots rewritten" in out
    assert f"CD 0x1000 sha1 page {PAGE}: 1 of 2 slots rewritten" in out
    assert f"CD 0x1001 sha256-truncated page {PAGE}: 1 of 2 slots rewritten" in out
    assert "total: 2 files, 4 code directories, 3 of 7 slots rewritten" in out

    plan = plan_file(main)
    assert {cd.slot_type: cd.hash_size for cd in plan.directories} == {
        0: 32,
        0x1000: 20,
        0x1001: 20,
    }
    buf = main.read_bytes()
    for cd in plan.directories:
        algorithm = HASH_ALGORITHMS[cd.hash_type]
        for slot in range(cd.n_code_slots):
            start = slot * PAGE
            digest = hashlib.new(algorithm, buf[start : min(start + PAGE, cd.limit)]).digest()[
                : cd.hash_size
            ]
            position = cd.slot_offset + slot * cd.hash_size
            assert buf[position : position + cd.hash_size] == digest
    # the requirements and CMS blobs were left untouched: only the slot hashes moved
    assert mask_slots(main, buf) == mask_slots(main, before)
    assert cli_main([str(directory), "--check"]) == 0


def test_a_refused_file_leaves_every_file_of_the_cache_untouched(tmp_path: Path) -> None:
    directory = write_cache(tmp_path / "cache")
    sub = directory / (MAIN + ".01")
    cd = plan_file(sub).directories[0]
    flip(sub, cd.blob_offset + 37)  # hashType 9: unknown
    before = {p.name: p.read_bytes() for p in directory.iterdir()}
    with pytest.raises(CacheError, match="hashType"):
        resign_cache(directory)
    with pytest.raises(CacheError, match="hashType"):
        resign_cache(directory, check=True)
    assert {p.name: p.read_bytes() for p in directory.iterdir()} == before


def test_bad_header_magic_is_refused(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    (tmp_path / MAIN).write_bytes(b"not a cache at all" * 64)
    with pytest.raises(CacheError):
        resign_cache(tmp_path)
    assert cli_main([str(tmp_path)]) == 1
    assert "error:" in capsys.readouterr().err


def test_a_signature_outside_the_file_is_refused(cache: Path) -> None:
    main = cache / MAIN
    size = main.stat().st_size
    buf = bytearray(main.read_bytes())
    struct.pack_into("<Q", buf, 0x30, size)  # codeSignatureSize: offset + size > the file
    main.write_bytes(bytes(buf))
    with pytest.raises(CacheError, match="outside"):
        plan_file(main)


def test_a_scatter_vector_is_refused(cache: Path) -> None:
    main = cache / MAIN
    cd = plan_file(main).directories[0]
    buf = bytearray(main.read_bytes())
    struct.pack_into(">I", buf, cd.blob_offset + 44, 0x1000)  # scatterOffset
    main.write_bytes(bytes(buf))
    with pytest.raises(CacheError, match="scatter"):
        plan_file(main)


def test_an_inconsistent_slot_count_is_refused(cache: Path) -> None:
    main = cache / MAIN
    cd = plan_file(main).directories[0]
    buf = bytearray(main.read_bytes())
    struct.pack_into(">I", buf, cd.blob_offset + 28, cd.n_code_slots + 1)  # nCodeSlots
    main.write_bytes(bytes(buf))
    with pytest.raises(CacheError, match="code slots"):
        plan_file(main)


def test_a_broken_superblob_is_refused(cache: Path) -> None:
    main = cache / MAIN
    plan = plan_file(main)
    cd = plan.directories[0]
    buf = bytearray(main.read_bytes())
    struct.pack_into(">I", buf, plan.signature_offset, 0xFADE0CC1)  # not a SuperBlob
    main.write_bytes(bytes(buf))
    with pytest.raises(CacheError, match="SuperBlob"):
        plan_file(main)
    buf = bytearray(main.read_bytes())
    struct.pack_into(">I", buf, plan.signature_offset, SUPERBLOB_MAGIC)  # restore the magic
    struct.pack_into(">I", buf, cd.blob_offset + 4, 0x100000)  # the CD overflows the SuperBlob
    main.write_bytes(bytes(buf))
    with pytest.raises(CacheError, match="overflows"):
        plan_file(main)


def test_a_code_directory_slot_with_another_magic_is_refused(tmp_path: Path) -> None:
    directory = write_cache(
        tmp_path / "cache",
        main={"cds": [dict(slot_type=0, magic=0xFADE0C01)]},
    )
    with pytest.raises(CacheError, match="not a CodeDirectory"):
        plan_file(directory / MAIN)


def test_a_limit_beyond_the_signature_is_refused(tmp_path: Path) -> None:
    directory = write_cache(
        tmp_path / "cache",
        main={"cds": [dict(version=0x20200)]},
    )
    main = directory / MAIN
    plan = plan_file(main)
    cd = plan.directories[0]
    buf = bytearray(main.read_bytes())
    new_limit = plan.signature_offset + PAGE
    struct.pack_into(">I", buf, cd.blob_offset + 32, new_limit)  # codeLimit
    struct.pack_into(">I", buf, cd.blob_offset + 28, cd.n_code_slots + 1)  # nCodeSlots
    main.write_bytes(bytes(buf))
    with pytest.raises(CacheError, match="beyond the code signature"):
        plan_file(main)


def test_jobs_two_gives_the_same_bytes_as_jobs_one(tmp_path: Path) -> None:
    def build(name: str) -> Path:
        directory = write_cache(
            tmp_path / name,
            main={"data": bytes(range(256)) * 40},
            sub={"data": bytes(range(7)) * 600},
        )
        for path in sorted(directory.iterdir()):
            flip(path, DATA_OFFSET + 11)
            flip(path, DATA_OFFSET + PAGE + 5)
        return directory

    serial = build("serial")
    parallel = build("parallel")
    report_serial = resign_cache(serial, jobs=1)
    report_parallel = resign_cache(parallel, jobs=2)
    assert report_serial.changed == report_parallel.changed == 4
    for name in (MAIN, MAIN + ".01"):
        assert (serial / name).read_bytes() == (parallel / name).read_bytes()
    assert resign_cache(parallel, check=True, jobs=2).changed == 0


def test_resign_file_of_a_single_file(tmp_path: Path) -> None:
    directory = write_cache(tmp_path / "cache")
    main = directory / MAIN
    flip(main, DATA_OFFSET + PAGE + 1)
    report = resign_file(main)
    assert [(cd.slot_type, cd.changed, cd.slots) for cd in report.directories] == [(0, 1, 4)]
    assert sum(cd.changed for cd in resign_file(main, check=True).directories) == 0


def test_cli_output_and_exit_codes(cache: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert cli_main([str(cache)]) == 0
    out = capsys.readouterr().out
    assert f"{MAIN}: CD 0x0 sha256 page {PAGE}: 0 of 4 slots rewritten" in out
    assert "total: 2 files, 2 code directories, 0 of 5 slots rewritten" in out
    flip(cache / MAIN, DATA_OFFSET)
    assert cli_main([str(cache), "--check", "--jobs", "2"]) == 1
    out = capsys.readouterr().out
    assert "1 of 4 slots stale" in out
    assert "total: 2 files, 2 code directories, 1 of 5 slots stale" in out
    assert cli_main([str(cache), "--jobs", "2"]) == 0
    assert cli_main([str(cache), "--check"]) == 0
