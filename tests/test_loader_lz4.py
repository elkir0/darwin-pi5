"""Host tests for the loader's raw LZ4 block decoder (bootloader/src/lz4.c).

Compiles ``bootloader/src/lz4.c`` unchanged with ``tests/loader_lz4_host.c``
under ``-fsanitize=address,undefined`` and verifies:
- round-trips over random, zero, incompressible, repeating, misaligned and
  short data against both python-lz4 (when importable) and our pure-Python
  compressor/decoder (``tools.payload.lz4``),
- prefix decoding (``lz4_decompress_prefix``) across literal and match
  boundaries,
- at least 20,000 mutated and truncated blocks under ASan/UBSan with exact-size
  allocations, verifying zero out-of-bounds reads or writes.
"""

from __future__ import annotations

import os
import random
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

from tools.payload.lz4 import (
    compress_block,
    compress_block_pure,
    decompress_block,
)

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "loader_lz4_host.c"
LZ4_SOURCE = ROOT / "bootloader" / "src" / "lz4.c"
INCLUDES = ROOT / "bootloader" / "include"


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


@pytest.fixture(scope="module")
def lz4_host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = compiler()
    out = tmp_path_factory.mktemp("lz4_host") / "loader_lz4_host"
    subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            f"-I{INCLUDES}",
            str(DRIVER_SOURCE),
            str(LZ4_SOURCE),
            "-o",
            str(out),
        ],
        check=True,
    )
    return out


def c_decode(host: Path, tmp_path: Path, comp: bytes, cap: int) -> tuple[int, bytes]:
    in_file = tmp_path / "in.lz4"
    out_file = tmp_path / "out.raw"
    in_file.write_bytes(comp)
    if out_file.exists():
        out_file.unlink()
    proc = subprocess.run(
        [str(host), "decode", str(in_file), str(cap), str(out_file)],
        check=True,
        capture_output=True,
        text=True,
    )
    got = int(proc.stdout.strip())
    data = out_file.read_bytes() if got >= 0 and out_file.exists() else b""
    return got, data


def c_prefix(
    host: Path, tmp_path: Path, comp: bytes, cap: int, prefix_len: int
) -> tuple[int, bytes]:
    in_file = tmp_path / "in_pref.lz4"
    out_file = tmp_path / "out_pref.raw"
    in_file.write_bytes(comp)
    if out_file.exists():
        out_file.unlink()
    proc = subprocess.run(
        [str(host), "prefix", str(in_file), str(cap), str(prefix_len), str(out_file)],
        check=True,
        capture_output=True,
        text=True,
    )
    got = int(proc.stdout.strip())
    data = out_file.read_bytes() if got >= 0 and out_file.exists() else b""
    return got, data


def sample_payloads() -> list[tuple[str, bytes]]:
    rng = random.Random(20261223)
    cases: list[tuple[str, bytes]] = [
        ("empty", b""),
        ("len-1", b"X"),
        ("len-2", b"AB"),
        ("len-4", b"ABCD"),
        ("len-5", b"12345"),
        ("len-11", b"hello world"),
        ("len-12", b"0123456789ab"),
        ("len-13", b"aaaaaaaaaaaaa"),
        ("zero-16", b"\0" * 16),
        ("zero-4k", b"\0" * 4096),
        ("zero-100k", b"\0" * 100_000),
        ("incompressible-64", rng.randbytes(64)),
        ("incompressible-4k", rng.randbytes(4096)),
        ("incompressible-64k", rng.randbytes(65536)),
    ]
    # Repeating patterns of periods 1..33 to stress every match overlap path.
    for period in (1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 32, 33):
        pat = bytes((i * 37 + 11) & 0xFF for i in range(period))
        cases.append((f"repeat-{period}", (pat * (1024 // period + 2))[:1024]))

    # Mixed kernel-like data: zeros, text, structured tables, random chunks.
    mixed = bytearray()
    for i in range(64):
        mixed.extend(b"\0" * (i * 17 % 300))
        mixed.extend(struct.pack("<QQ", 0xFFFFFFF007000000 + i * 0x4000, i))
        mixed.extend(b"DarwinTV-LZ4-kernel-segment-" * (i % 7 + 1))
        mixed.extend(rng.randbytes(i * 13 % 200))
    cases.append(("mixed-kernel", bytes(mixed)))

    # Exercise every (src_offset % 8, dst_offset % 8) literal alignment pair.
    aligned_stress = bytearray()
    for s_pad in range(8):
        aligned_stress.extend(b"A" * (16 + s_pad))
        aligned_stress.extend(rng.randbytes(41 + s_pad))
        aligned_stress.extend(b"\0" * (33 + s_pad))
    cases.append(("alignment-stress", bytes(aligned_stress)))

    # Exercise extended literal lengths (> 270 bytes) and extended match lengths (> 274 bytes).
    cases.append(("long-lit-and-match", rng.randbytes(600) + b"Z" * 1200 + rng.randbytes(300)))
    return cases


@pytest.mark.parametrize(
    ("name", "raw"),
    sample_payloads(),
    ids=lambda x: x if isinstance(x, str) else "",
)
def test_roundtrip_c_and_python(lz4_host: Path, tmp_path: Path, name: str, raw: bytes) -> None:
    """Both the default (lz4 HC if installed) and pure-Python compressors round-trip
    identically through the C loader decoder and the pure-Python decoder."""
    for pure in (False, True):
        comp = compress_block(raw, pure_python=pure)
        assert decompress_block(comp, len(raw)) == raw, f"{name} pure={pure} py decode"
        got, out = c_decode(lz4_host, tmp_path, comp, len(raw))
        assert got == len(raw), f"{name} pure={pure} c decode returned {got}"
        assert out == raw, f"{name} pure={pure} c decode bytes mismatch"

        # Output buffer too small by 1 byte must be rejected cleanly (when non-empty).
        if len(raw) > 0:
            got_small, _ = c_decode(lz4_host, tmp_path, comp, len(raw) - 1)
            assert got_small == -1, f"{name} pure={pure} accepted undersized cap"
            with pytest.raises(ValueError):
                decompress_block(comp, len(raw) - 1)


def test_prefix_decode_across_literal_and_match_runs(lz4_host: Path, tmp_path: Path) -> None:
    """lz4_decompress_prefix decodes an exact prefix even when a literal run or
    match extends well past dst_cap (as when peeking block 0's payload header)."""
    rng = random.Random(7)
    # Long literal run > 4096 bytes at start, plus long match > 4096 bytes right after header.
    big_lit = rng.randbytes(10_000)
    big_match = rng.randbytes(256) + b"\0" * 10_000 + rng.randbytes(128)
    for raw in (big_lit, big_match):
        comp = compress_block(raw)
        for pref in (128, 2688):
            got, out = c_prefix(lz4_host, tmp_path, comp, 4096, pref)
            assert got == pref
            assert out == raw[:pref]


def test_corrupt_and_truncated_edge_cases(lz4_host: Path, tmp_path: Path) -> None:
    """Hand-crafted malformed blocks are rejected by both C and Python decoders."""
    bad_blocks = [
        b"\x10",  # 1 literal claimed, 0 bytes available
        b"\x01",  # 0 literals, non-zero match nibble at end of block
        b"\xf0",  # extended literal length truncated
        b"\x40ABCD\x00",  # truncated 1-byte match offset
        b"\x40ABCD\x00\x00",  # zero match offset
        b"\x40ABCD\x05\x00\x00",  # match offset 5 > 4 bytes emitted
        b"\x40ABCD\x01\x00",  # match ends block with no trailing literal sequence
        b"\x4fABCD\x01\x00",  # extended match length truncated
        b"\x4fABCD\x01\x00\xff\xff",  # extended match length still truncated
    ]
    for block in bad_blocks:
        got, _ = c_decode(lz4_host, tmp_path, block, 4096)
        assert got == -1, f"C accepted malformed block {block!r}"
        with pytest.raises(ValueError):
            decompress_block(block, 4096)


def test_fuzz_25000_mutated_and_truncated_blocks(lz4_host: Path, tmp_path: Path) -> None:
    """Run 25,000 mutated and truncated blocks through C lz4_decompress_block under
    ASan + UBSan with exact-size malloc() buffers: zero out-of-bounds accesses."""
    corpus = bytearray()
    for _, raw in sample_payloads():
        for comp in (compress_block(raw), compress_block_pure(raw)):
            corpus.extend(struct.pack("<I", len(comp)))
            corpus.extend(comp)
    corpus_file = tmp_path / "corpus.bin"
    corpus_file.write_bytes(bytes(corpus))

    proc = subprocess.run(
        [str(lz4_host), "fuzz", str(corpus_file), "25000"],
        check=True,
        capture_output=True,
        text=True,
    )
    assert "fuzz ok: iterations=25000 " in proc.stdout
    assert "rejected=" in proc.stdout
