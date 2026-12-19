"""Tests for tools.trustcache: synthetic modules, Mach-O CDHashes and optional local Apple files."""

from __future__ import annotations

import hashlib
import json
import os
import struct
import uuid
from pathlib import Path

import pytest

from tools.trustcache import (
    MAX_VERSION,
    TrustCacheEntry,
    TrustCacheModule,
    build_trustcache,
    decode_trustcache,
    format_dump,
    macho_cdhashes,
    main,
    parse_container,
    parse_module,
    serialize_module,
    serialize_static_container,
)
from tools.trustcache.trustcache import (
    CODEDIRECTORY_MAGIC,
    LC_CODE_SIGNATURE,
    MH_MAGIC_64,
    SUPERBLOB_MAGIC,
)

# Apple's .trustcache files of 26B131, unpacked from the restore image outside the repository
# (no Apple file lives in the tree: tests/test_layout.py); DTV_APPLE_TRUSTCACHES names another.
APPLE_TC_DIR = Path(
    os.environ.get(
        "DTV_APPLE_TRUSTCACHES",
        Path.home() / "dev/darwintv-apple/macos27/apple-local/26B131/trustcache",
    )
)


def _der_len(length: int) -> bytes:
    if length < 0x80:
        return bytes([length])
    encoded = length.to_bytes((length.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(encoded)]) + encoded


def _der_tlv(tag: int, value: bytes) -> bytes:
    return bytes([tag]) + _der_len(len(value)) + value


def wrap_im4p(payload: bytes, *, tag: bytes = b"trst", desc: bytes = b"1") -> bytes:
    body = (
        _der_tlv(0x16, b"IM4P")
        + _der_tlv(0x16, tag)
        + _der_tlv(0x16, desc)
        + _der_tlv(0x04, payload)
    )
    return _der_tlv(0x30, body)


def wrap_img4(im4p: bytes) -> bytes:
    return _der_tlv(0x30, _der_tlv(0x16, b"IMG4") + im4p)


def make_code_directory(ident: bytes, hash_type: int) -> bytes:
    """Build a minimal valid CodeDirectory blob with the given hashType."""
    hash_size = {1: 20, 2: 32, 3: 20, 4: 48}[hash_type]
    ident_z = ident + b"\0"
    ident_offset = 44
    hash_offset = ident_offset + len(ident_z)
    length = hash_offset + hash_size
    header = struct.pack(
        ">IIIIIIIIIBBBBI",
        CODEDIRECTORY_MAGIC,
        length,
        0x20100,  # version
        0,  # flags
        hash_offset,
        ident_offset,
        0,  # nSpecialSlots
        1,  # nCodeSlots
        0x1000,  # codeLimit
        hash_size,
        hash_type,
        0,  # platform
        12,  # pageSize (4096)
        0,  # spare2
    )
    return header + ident_z + bytes(hash_size)


def make_signed_macho(
    *,
    hash_types: tuple[int, ...] = (2,),
    ident: bytes = b"com.darwintv.test",
    signed: bool = True,
) -> tuple[bytes, bytes | None]:
    """Build a minimal 64-bit arm64 Mach-O with optional LC_CODE_SIGNATURE.

    Returns ``(macho_bytes, expected_best_cdhash_or_none)``.
    """
    cs_off = 0x400
    if signed:
        cds = [make_code_directory(ident, ht) for ht in hash_types]
        sb_header_len = 12 + len(cds) * 8
        pos = sb_header_len
        index_entries = bytearray()
        for i, cd in enumerate(cds):
            slot = 0 if i == 0 else 0x1000 + (i - 1)
            index_entries += struct.pack(">II", slot, pos)
            pos += len(cd)
        superblob = struct.pack(">III", SUPERBLOB_MAGIC, pos, len(cds)) + bytes(index_entries)
        superblob += b"".join(cds)
        lc = struct.pack("<IIII", LC_CODE_SIGNATURE, 16, cs_off, len(superblob))
        ncmds = 1
        total_size = cs_off + len(superblob)
    else:
        superblob = b""
        lc = b""
        ncmds = 0
        total_size = 0x400

    mh = struct.pack("<IiiIIIII", MH_MAGIC_64, 0x0100000C, 0, 2, ncmds, len(lc), 0, 0)
    buf = bytearray(total_size)
    buf[:32] = mh
    buf[32 : 32 + len(lc)] = lc
    if signed:
        buf[cs_off : cs_off + len(superblob)] = superblob

    if not signed:
        return bytes(buf), None
    rank = {1: 1, 3: 2, 2: 3, 4: 4}
    best_idx = max(range(len(hash_types)), key=lambda i: rank[hash_types[i]])
    alg = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}[hash_types[best_idx]]
    expected = hashlib.new(alg, cds[best_idx]).digest()[:20]
    return bytes(buf), expected


def make_fat_macho(slices: list[bytes]) -> bytes:
    """Wrap Mach-O slices in a big-endian FAT binary."""
    header_len = 8 + len(slices) * 20
    offset = (header_len + 0xFFF) & ~0xFFF
    out = bytearray(offset)
    struct.pack_into(">II", out, 0, 0xCAFEBABE, len(slices))
    for i, sl in enumerate(slices):
        struct.pack_into(">IIIII", out, 8 + i * 20, 0x0100000C, i, offset, len(sl), 12)
        out += sl
        pad = (-len(out)) & 0xFFF
        out += bytes(pad)
        offset = len(out)
    return bytes(out)


def _h(seed: int) -> bytes:
    return hashlib.sha1(seed.to_bytes(4, "big")).digest()


def test_module_roundtrip_all_versions() -> None:
    uid = uuid.UUID("11223344-5566-7788-99aa-bbccddeeff00").bytes
    for version in (0, 1, 2):
        entries = tuple(
            TrustCacheEntry(
                cdhash=_h(i),
                hash_type=0 if version == 0 else 2,
                flags=0 if version == 0 else (i & 3),
                constraint_category=0 if version < 2 else (i + 1),
            )
            for i in range(3)
        )
        mod = TrustCacheModule(version=version, uuid=uid, entries=entries)
        raw = serialize_module(mod)
        decoded = parse_module(raw)
        assert decoded == mod


def test_im4p_and_img4_unwrap_and_decode() -> None:
    uid = uuid.uuid4().bytes
    mod = TrustCacheModule(
        version=2,
        uuid=uid,
        entries=(TrustCacheEntry(cdhash=_h(7), hash_type=2, flags=1, constraint_category=4),),
    )
    im4p = wrap_im4p(serialize_module(mod), tag=b"trst")
    decoded = decode_trustcache(im4p)
    assert len(decoded) == 1
    assert decoded[0].im4p_tag == "trst"
    assert decoded[0].entries == mod.entries

    img4 = wrap_img4(wrap_im4p(serialize_module(mod), tag=b"trbb"))
    decoded_img4 = decode_trustcache(img4)
    assert len(decoded_img4) == 1
    assert decoded_img4[0].im4p_tag == "trbb"
    assert decoded_img4[0].entries == mod.entries


def test_container_roundtrip_and_xnu_layout() -> None:
    uid = uuid.uuid4().bytes
    mod = TrustCacheModule(
        version=2,
        uuid=uid,
        entries=(TrustCacheEntry(cdhash=_h(1), hash_type=2),),
    )
    blob = serialize_static_container((mod,))
    num_caches, offset0 = struct.unpack_from("<II", blob, 0)
    assert (num_caches, offset0) == (1, 8)
    assert parse_container(blob) == [mod]
    assert decode_trustcache(blob) == [mod]


def test_build_merges_sorts_dedups_and_clears_constraints(tmp_path: Path) -> None:
    h_a = bytes([0x01]) * 20
    h_b = bytes([0x02]) * 20
    h_c = bytes([0x03]) * 20
    h_d = bytes([0x04]) * 20

    # v2 cache (IM4P-wrapped) with non-zero constraint categories and unsorted relative to v1.
    mod1 = TrustCacheModule(
        version=2,
        uuid=uuid.uuid4().bytes,
        entries=(
            TrustCacheEntry(cdhash=h_c, hash_type=2, flags=1, constraint_category=5),
            TrustCacheEntry(cdhash=h_a, hash_type=2, flags=0, constraint_category=2),
        ),
    )
    # v1 cache (bare) with one duplicate (h_a) and one new entry (h_d).
    mod2 = TrustCacheModule(
        version=1,
        uuid=uuid.uuid4().bytes,
        entries=(
            TrustCacheEntry(cdhash=h_a, hash_type=2, flags=2),
            TrustCacheEntry(cdhash=h_d, hash_type=1, flags=0),
        ),
    )
    p1 = tmp_path / "one.trustcache"
    p2 = tmp_path / "two.trustcache"
    p1.write_bytes(wrap_im4p(serialize_module(mod1), tag=b"trst"))
    p2.write_bytes(serialize_module(mod2))

    # Thin signed Mach-O whose CDHash is added as well.
    macho_bytes, expected_cdh = make_signed_macho(hash_types=(1, 2), ident=b"com.darwintv.tool")
    assert expected_cdh is not None
    mpath = tmp_path / "tool"
    mpath.write_bytes(macho_bytes)

    blob, report = build_trustcache(apple_paths=(p1, p2), macho_paths=(mpath,))
    assert report.version == MAX_VERSION == 2
    assert report.total_entries == 4  # h_a, h_c, h_d, expected_cdh
    assert report.duplicates_dropped == 1
    assert report.constraints_cleared == 2
    assert report.size_bytes == len(blob)

    # Single module at index 0, strictly sorted by CDHash, constraints zeroed.
    num_caches, offset0 = struct.unpack_from("<II", blob, 0)
    assert (num_caches, offset0) == (1, 8)
    modules = parse_container(blob)
    assert len(modules) == 1
    merged = modules[0]
    assert merged.version == 2
    hashes = [e.cdhash for e in merged.entries]
    assert hashes == sorted(hashes)
    assert len(set(hashes)) == len(hashes)
    assert all(e.constraint_category == 0 and e.reserved == 0 for e in merged.entries)
    by_h = {e.cdhash: e for e in merged.entries}
    # First-seen flags preserved for h_a (0 from mod1, not 2 from mod2) and h_c (1).
    assert by_h[h_a].flags == 0
    assert by_h[h_c].flags == 1
    assert by_h[h_d].hash_type == 1
    assert by_h[expected_cdh].hash_type == 2
    assert by_h[expected_cdh].flags == 0

    # --keep-constraints preserves Apple's constraint_category bytes.
    blob_keep, report_keep = build_trustcache(
        apple_paths=(p1, p2), macho_paths=(mpath,), keep_constraints=True
    )
    assert report_keep.constraints_cleared == 0
    kept = {e.cdhash: e for e in parse_container(blob_keep)[0].entries}
    assert kept[h_a].constraint_category == 2
    assert kept[h_c].constraint_category == 5
    assert kept[h_d].constraint_category == 0
    assert h_b not in kept

    # Deterministic output on repeat runs.
    blob2, _ = build_trustcache(apple_paths=(p1, p2), macho_paths=(mpath,))
    assert blob2 == blob


def test_macho_cdhashes_thin_and_fat() -> None:
    # Preference order: SHA-384 (4) > SHA-256 (2) > SHA-256-truncated (3) > SHA-1 (1).
    sha384_bin, exp384 = make_signed_macho(hash_types=(1, 3, 2, 4), ident=b"com.test.sha384")
    assert macho_cdhashes(sha384_bin) == [(exp384, 4)]

    sha256_bin, exp256 = make_signed_macho(hash_types=(1, 3, 2), ident=b"com.test.sha256")
    assert macho_cdhashes(sha256_bin) == [(exp256, 2)]

    unsigned_bin, _ = make_signed_macho(signed=False)
    assert macho_cdhashes(unsigned_bin) == []

    fat = make_fat_macho([sha256_bin, unsigned_bin, sha384_bin])
    assert macho_cdhashes(fat) == [(exp256, 2), (exp384, 4)]

    with pytest.raises(ValueError, match="unsupported Mach-O"):
        macho_cdhashes(b"NOTAMACHO" * 16)


def test_cli_dump_and_build_json(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    mod = TrustCacheModule(
        version=2,
        uuid=uuid.UUID("aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee").bytes,
        entries=tuple(
            TrustCacheEntry(cdhash=_h(i), hash_type=2, flags=0, constraint_category=2)
            for i in range(8)
        ),
    )
    src = tmp_path / "src.trustcache"
    src.write_bytes(wrap_im4p(serialize_module(mod), tag=b"trst"))
    out = tmp_path / "merged.tc"

    assert main(["dump", str(src), "--limit", "3"]) == 0
    dump_out = capsys.readouterr().out
    assert "version=2 im4p=trst" in dump_out
    assert "entries=8" in dump_out
    assert "5 more entries" in dump_out
    assert "constraint=2" in dump_out

    assert main(["build", "--apple", str(src), "--out", str(out), "--json"]) == 0
    data = json.loads(capsys.readouterr().out)
    assert data["version"] == 2
    assert data["total_entries"] == 8
    assert data["constraints_cleared"] == 8
    assert len(data["sources"]) == 1
    assert data["sources"][0]["entries"] == 8
    assert out.exists()

    # Format dump on the serialized container too.
    assert "entries=8" in format_dump(decode_trustcache(out.read_bytes()))


def test_build_rejects_empty_inputs(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["build", "--out", str(tmp_path / "empty.tc")]) == 1
    assert "at least one" in capsys.readouterr().err


@pytest.mark.skipif(not APPLE_TC_DIR.is_dir(), reason="local Apple trust caches not present")
def test_real_apple_trustcaches_decode_and_merge(tmp_path: Path) -> None:
    files = sorted(p for p in APPLE_TC_DIR.iterdir() if p.is_file())
    assert files
    for path in files:
        modules = decode_trustcache(path.read_bytes())
        assert len(modules) == 1
        assert modules[0].version in (1, 2)
        assert len(modules[0].entries) > 0

    static_tc = APPLE_TC_DIR / "141-12228-174.dmg.aea.trustcache"
    sys_tc = APPLE_TC_DIR / "141-12293-176.dmg.aea.trustcache"
    if static_tc.is_file() and sys_tc.is_file():
        blob, report = build_trustcache(apple_paths=(static_tc, sys_tc))
        modules = parse_container(blob)
        assert len(modules) == 1
        assert modules[0].version == 2
        assert len(modules[0].entries) == report.total_entries
        hashes = [e.cdhash for e in modules[0].entries]
        assert hashes == sorted(hashes)
        assert len(set(hashes)) == len(hashes)
        assert all(e.constraint_category == 0 for e in modules[0].entries)
