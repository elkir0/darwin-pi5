"""An Apple Encrypted Archive of profile 1 read as a stream, without Apple's tools.

Two sources of archives:

* ours, made here by :func:`archive` (the reverse of the reader, with the same keys and MACs),
  with the ``stored`` compression so that no LZFSE library is needed, or LZFSE when one loads;
* Apple's own ``/usr/bin/aea``, on a Mac, on random and on compressible data at sizes around
  every boundary: ours must give what Apple's gives, byte for byte (skipped elsewhere).

No file of Apple's is opened: the archives are made in the temporary folder of the test.
"""

from __future__ import annotations

import hashlib
import io
import os
import random
import struct
import subprocess
import zlib
from pathlib import Path

import pytest

from tools.installer import aea, lzfse
from tools.installer.common import InstallError

KEY = bytes(range(32))
SALT = bytes(range(32, 64))
AUTH = b"auth data of the test"
PROFILE = 1


def archive(
    data: bytes,
    *,
    key: bytes = KEY,
    segment: int = 4096,
    segments: int = 4,
    compression: str = "-",
    checksum: int = 2,
    auth: bytes = AUTH,
    pad: int = 0,
    salt: bytes = SALT,
) -> bytes:
    """An AEA profile 1 archive; the reverse of what ``aea.py`` reads (AES-CTR is its own
    inverse). The clusters are written from the last one back, as the chain goes forward."""
    c = aea.stream_crypto()
    main = c.hkdf(key, salt, b"AEA_AMK" + struct.pack("<I", PROFILE), 32)
    chunks = [data[at : at + segment] for at in range(0, len(data), segment)]
    clusters = [chunks[at : at + segments] for at in range(0, len(chunks), segments)]
    out, following = b"", os.urandom(32)  # the last cluster points at nothing
    for number, cluster in reversed(list(enumerate(clusters))):
        ck = c.hkdf(main, b"", b"AEA_CK" + struct.pack("<I", number), 32)
        hk = c.hkdf(ck, b"", b"AEA_CHEK", 80)
        table, macs, body = b"", following, b""
        for index in range(segments):
            chunk = cluster[index] if index < len(cluster) else b""
            sk = c.hkdf(ck, b"", b"AEA_SK" + struct.pack("<I", index), 80)
            packed = _compress(chunk, compression)
            packed = c.ctr(sk[32:64], sk[64:80], packed)
            table += struct.pack("<II", len(chunk), len(packed)) + _digest(chunk, checksum)
            macs += c.hmac(sk[:32], packed)
            body += packed
        table = c.ctr(hk[32:64], hk[64:80], table)
        following = c.hmac(hk[:32], table, salt=macs)
        out = table + macs + body + out
    hk = c.hkdf(main, b"", b"AEA_RHEK", 80)
    size = 12 + len(auth) + 144 + len(out) + pad
    root = struct.pack(
        "<QQIIBB", len(data), size, segment, segments, ord(compression), checksum
    ).ljust(48, b"\0")
    root = c.ctr(hk[32:64], hk[64:80], root)
    head = struct.pack("<4sII", b"AEA1", PROFILE, len(auth)) + auth
    return (
        head
        + salt
        + c.hmac(hk[:32], root, salt=following + auth)
        + root
        + following
        + out
        + os.urandom(pad)
    )


def _compress(chunk: bytes, compression: str) -> bytes:
    if compression == "z":
        packed = zlib.compress(chunk)
        return packed if len(packed) < len(chunk) else chunk
    if compression == "e":
        lib = lzfse.library()
        if lib is None:
            raise RuntimeError("no LZFSE library: the test needs one for 'e'")
        import ctypes

        target = ctypes.create_string_buffer(len(chunk) + 4096)
        if lib.kind == "lzfse":
            raise RuntimeError("the test packs with libcompression only")
        got = lib._lib.compression_encode_buffer(  # noqa: SLF001 -- the module's own
            target, len(chunk) + 4096, chunk, len(chunk), None, lzfse.COMPRESSION_LZFSE
        )
        packed = target.raw[:got]
        return packed if len(packed) < len(chunk) else chunk
    return chunk


def _digest(chunk: bytes, checksum: int) -> bytes:
    """The checksum of a segment's entry: SHA-256 is checked by the reader; murmur64 is not
    decoded here, and any 8 bytes do for it."""
    if checksum == 2:
        return hashlib.sha256(chunk).digest()
    if checksum == 1:
        return hashlib.sha1(chunk).digest()[:8]
    return b""


def unpack(
    packed: bytes, cursor: aea.Cursor | None = None, *, key: bytes = KEY
) -> tuple[bytes, list[aea.Cursor]]:
    """(the content, the cursors of the finished clusters)."""
    links: list[aea.Cursor] = []
    out = io.BytesIO()
    aea.extract(io.BytesIO(packed).read, key, out.write, finished=links.append, cursor=cursor)
    return out.getvalue(), links


# ---- the keys and the MACs, against the module's own HKDF ----


def test_the_keys_of_an_archive_are_hkdf_of_the_main_key() -> None:
    c = aea.stream_crypto()
    main = c.hkdf(KEY, SALT, b"AEA_AMK" + struct.pack("<I", 1), 32)
    assert len(main) == 32 and main != KEY
    assert (
        c.hkdf(main, b"", b"AEA_RHEK", 80)[:32] != c.hkdf(main, b"", b"AEA_CK" + bytes(4), 80)[:32]
    )


# ---- the whole archive, every layout ----


@pytest.mark.parametrize("compression", ["-", "z"])
@pytest.mark.parametrize(("checksum", "auth"), [(0, b""), (1, b"a"), (2, AUTH)])
def test_ours_reads_ours_whole_in_order(compression: str, checksum: int, auth: bytes) -> None:
    data = os.urandom(5768)  # 4 segments of 4096: one cluster, the last segment short
    packed = archive(data, compression=compression, checksum=checksum, auth=auth, pad=16)
    got, links = unpack(packed)
    assert got == data
    assert [link.offset for link in links] == [5768]  # one cursor, at the cluster's end
    assert links[-1].cluster == 1 and links[-1].archive_offset == len(packed) - 16


@pytest.mark.parametrize("size", [0, 1, 4095, 4096, 4097, 16384, 16385, 32768, 40000])
def test_the_boundaries_of_segments_and_clusters(size: int) -> None:
    data = os.urandom(size)
    assert unpack(archive(data))[0] == data


def test_an_empty_archive_has_no_cluster_and_is_read() -> None:
    packed = archive(b"", pad=1024)
    got, links = unpack(packed)
    assert got == b"" and links == []
    assert aea.read_header(io.BytesIO(packed).read, KEY, "e").size == 0


def test_a_stream_that_is_not_seekable_is_read(monkeypatch: pytest.MonkeyPatch) -> None:
    class Pipe:
        """read(n) only, as a pipe or a socket: never a seek."""

        def __init__(self, data: bytes) -> None:
            self._in = io.BytesIO(data)

        def read(self, n: int = -1) -> bytes:
            return self._in.read(n)

    data = os.urandom(9000)
    out = io.BytesIO()
    aea.extract(Pipe(archive(data)).read, KEY, out.write)
    assert out.getvalue() == data


def test_a_pool_of_one_worker_and_a_small_bound_read_the_same() -> None:
    """The bound and the number of workers change how, never what."""
    data = os.urandom(50000)
    packed = archive(data, segment=1024, segments=8)
    for workers, bound in ((1, 1024), (2, 4096), (16, 1 << 20)):
        out = io.BytesIO()
        aea.extract(io.BytesIO(packed).read, KEY, out.write, workers=workers, bound=bound)
        assert out.getvalue() == data


# ---- what is refused, and how it is named ----


def test_a_wrong_key_a_wrong_profile_and_a_short_header_are_refused() -> None:
    packed = archive(b"x" * 5000)
    for bad in (bytes(32), KEY[:-1] + b"\0"):
        with pytest.raises(InstallError, match="does not open"):
            aea.read_header(io.BytesIO(packed).read, bad, "the image")
    with pytest.raises(InstallError, match="not an Apple Encrypted Archive of profile 1"):
        aea.read_header(io.BytesIO(b"AEA2" + packed[4:]).read, KEY, "the image")
    with pytest.raises(InstallError, match="cut off"):
        aea.read_header(io.BytesIO(packed[:40]).read, KEY, "the image")
    with pytest.raises(InstallError, match="cut off"):
        unpack(packed[:100])


def test_a_changed_root_is_refused_before_anything_is_read() -> None:
    packed = bytearray(archive(b"x" * 5000))
    for at in (12 + len(AUTH) + 0, 12 + len(AUTH) + 32, 12 + len(AUTH) + 64, 12 + len(AUTH) + 112):
        packed[at] ^= 1
        with pytest.raises(InstallError, match="the image"):
            aea.read_header(io.BytesIO(bytes(packed)).read, KEY, "the image")
        packed[at] ^= 1


@pytest.mark.parametrize("at", [0, 1, 2, 3, 4, 11, 12 + len(AUTH) + 144 - 1])
def test_the_prologue_and_the_root_are_not_read_as_clusters(at: int) -> None:
    packed = bytearray(archive(b"x" * 5000))
    packed[at] ^= 0x80
    with pytest.raises(InstallError):
        unpack(bytes(packed))


def test_200_corruptions_are_refused_and_named_by_cluster() -> None:
    """Every byte of the content is authenticated: a changed one anywhere in the prologue, the
    root, a cluster header or a segment is an InstallError that names the archive, never a
    traceback, never a short file."""
    data = os.urandom(30000)
    packed = bytearray(archive(data, pad=64))
    body_end = len(packed) - 64
    random.seed(7)
    places = random.sample(range(body_end), 200)
    for at in places:
        changed = bytearray(packed)
        changed[at] ^= 0x10
        with pytest.raises(InstallError) as refused:
            unpack(bytes(changed))
        assert "the archive" in str(refused.value) or "cluster" in str(refused.value)


def test_the_padding_is_read_to_the_authenticated_length_only() -> None:
    """The length of the archive is in the root; the padding's own MAC is not reproduced here
    (said in the module): what is after the last cluster is skipped, and a byte changed there
    is not seen, as the module says."""
    packed = bytearray(archive(b"x" * 5000, pad=64))
    body_end = len(packed) - 64
    packed[body_end + 10] ^= 0xFF
    assert unpack(bytes(packed))[0] == b"x" * 5000
    packed[body_end - 1] ^= 0xFF  # the last byte of the last segment: refused
    with pytest.raises(InstallError, match="does not pass its check"):
        unpack(bytes(packed))


def test_an_archive_that_is_cut_inside_a_cluster_is_refused_not_short() -> None:
    packed = archive(os.urandom(20000), pad=0)
    for cut in (len(packed) - 1, len(packed) - 100, len(packed) // 2, len(packed) - 4100):
        with pytest.raises(InstallError, match="cut off"):
            unpack(packed[:cut])


def test_a_cursor_of_another_place_or_a_wrong_mac_is_refused() -> None:
    """A cursor is one link of the chain: it carries the MAC its own cluster's header must
    have. It opens that cluster; the MAC of another cluster, at any place, is refused."""
    packed = archive(os.urandom(40000))
    whole, links = unpack(packed)
    assert [link.cluster for link in links] == [1, 2, 3]
    for link in links:
        assert unpack(packed, link)[0] == whole[link.offset :]
    live = [link for link in links if link.offset < len(whole)]
    for here in live:
        for other in links:
            if other is not here:
                with pytest.raises(InstallError, match=f"cluster {here.cluster} does not pass"):
                    unpack(
                        packed,
                        aea.Cursor(here.cluster, here.archive_offset, here.offset, other.mac),
                    )
    with pytest.raises(InstallError, match="does not pass its check"):
        unpack(packed, aea.Cursor(2, links[0].archive_offset, links[0].offset, links[0].mac))
    # the cursor after the last cluster has nothing left to give: its MAC is never asked
    end = links[-1]
    assert (
        unpack(packed, aea.Cursor(end.cluster, end.archive_offset, end.offset, "00" * 32))[0] == b""
    )
    for bad in (
        aea.Cursor(-1, 0, 0, "00" * 32),
        aea.Cursor(0, 0, 0, "zz"),
        aea.Cursor(0, 10**9, 0, links[0].mac),
    ):
        with pytest.raises(InstallError, match="go on from"):
            unpack(packed, bad)


def test_sizes_that_cannot_be_are_refused(monkeypatch: pytest.MonkeyPatch) -> None:
    """A cluster whose table says more than a segment can hold, or more than the archive says."""
    packed = archive(os.urandom(9000))
    original = aea.Archive.sizes

    def lying(self: aea.Archive, table: bytes, cursor: aea.Cursor) -> list[tuple[int, int, int]]:
        found = original(self, table, cursor)
        return [(index, self.header.segment + 1, packed_size) for index, _, packed_size in found]

    monkeypatch.setattr(aea.Archive, "sizes", lying)
    with pytest.raises(InstallError, match="cannot be|does not have the contents"):
        unpack(packed)


# ---- going on after an interruption ----


def test_an_interruption_at_each_cluster_then_a_resumption_gives_the_same_file() -> None:
    data = os.urandom(60000)
    packed = archive(data, pad=32)
    whole, links = unpack(packed)
    assert [link.offset for link in links] == [16384, 32768, 49152, 60000]  # 4 clusters
    for stop_after in range(len(links)):
        got = io.BytesIO()
        count = [0]

        def stop(link: aea.Cursor, count: list[int] = count, stop_after: int = stop_after) -> None:
            count[0] += 1
            if count[0] > stop_after:
                raise KeyboardInterrupt  # the user stopped it

        with pytest.raises(KeyboardInterrupt):
            aea.extract(io.BytesIO(packed).read, KEY, got.write, finished=stop)
        where = links[stop_after]
        first = got.getvalue()
        rest, _ = unpack(packed, where)
        assert first == data[: where.offset] and rest == data[where.offset :]
        assert first + rest == whole == data


def test_a_resumption_from_the_end_gives_nothing_and_the_last_cursor() -> None:
    data = os.urandom(20000)
    packed = archive(data)
    whole, links = unpack(packed)
    again, more = unpack(packed, links[-1])
    assert again == b"" and more == []
    assert whole == data


def test_a_stream_that_lies_about_where_it_is_is_refused() -> None:
    """The reader skips to the cursor itself from the first byte: a stream that starts elsewhere
    is not an archive, and is refused as one."""
    packed = archive(os.urandom(40000))
    _, links = unpack(packed)
    with pytest.raises(InstallError, match="profile 1|cut off"):
        aea.extract(
            io.BytesIO(packed[links[0].archive_offset :]).read,
            KEY,
            io.BytesIO().write,
            cursor=links[0],
        )


# ---- the output is a callback or a file ----


def test_the_output_is_written_to_a_file_or_a_callback(tmp_path: Path) -> None:
    data = os.urandom(7000)
    packed = archive(data)
    pieces: list[bytes] = []
    aea.extract(io.BytesIO(packed).read, KEY, pieces.append)
    assert b"".join(pieces) == data
    out = tmp_path / "image"
    with out.open("wb") as target:
        aea.extract(io.BytesIO(packed).read, KEY, target)
    assert out.read_bytes() == data


# ---- the header never shows the key ----


def test_the_header_does_not_print_the_key() -> None:
    header = aea.read_header(io.BytesIO(archive(b"x")).read, KEY, "a")
    assert KEY.hex() not in repr(header) and header.amk.hex() not in repr(header)
    assert "size=" in repr(header)


# ---- against Apple's own aea, byte for byte (a Mac) ----

AEA = "/usr/bin/aea"
needs_apple = pytest.mark.skipif(not os.path.exists(AEA), reason="no /usr/bin/aea here")
BOUNDARIES = (
    0,
    1,
    2,
    16383,
    16384,
    16385,
    65536,
    65537,
    1 << 20,
    (1 << 20) + 1,
    4 << 20,
    (4 << 20) + 7,
)


def apple_archive(folder: Path, data: bytes, *options: str) -> tuple[bytes, bytes]:
    """(the archive, the key file) made by Apple's aea in the test's folder."""
    source, key, packed = folder / "in", folder / "key", folder / "out.aea"
    source.write_bytes(data)
    key.write_bytes(KEY)
    subprocess.run(
        [
            AEA,
            "encrypt",
            "-profile",
            "1",
            "-key",
            str(key),
            "-i",
            str(source),
            "-o",
            str(packed),
            *options,
        ],
        check=True,
        capture_output=True,
    )
    return packed.read_bytes(), key.read_bytes()


def kinds(n: int) -> dict[str, bytes]:
    return {
        "random": os.urandom(n),
        "zeros": bytes(n),
        "text": (b"the quick brown fox jumps over the lazy dog\n" * (n // 44 + 1))[:n],
    }


@needs_apple
@pytest.mark.parametrize("size", BOUNDARIES)
@pytest.mark.parametrize("kind", ["random", "text"])
def test_apple_s_archive_is_read_byte_for_byte(tmp_path: Path, size: int, kind: str) -> None:
    if size == 0 and kind == "text":
        pytest.skip("Apple's tool and an empty input: made once")
    data = kinds(size)[kind]
    assert len(data) == size
    packed, key = apple_archive(tmp_path, data)
    got, links = unpack(packed, key=key)
    assert got == data
    assert [link.offset for link in links] == ([size] if size else [])


@needs_apple
@pytest.mark.parametrize(
    "options",
    [
        ("-a", "none"),
        ("-a", "zlib"),
        ("-checksum", "none"),
        ("-checksum", "murmur64"),
        ("-b", "64k"),
        ("-b", "16k"),
        ("-padding", "none"),
        ("-padding", "32k"),
    ],
)
def test_every_layout_apple_makes_is_read(tmp_path: Path, options: tuple[str, ...]) -> None:
    data = kinds(70000)["text"]
    packed, key = apple_archive(tmp_path, data, *options)
    assert unpack(packed, key=key)[0] == data


@needs_apple
def test_an_interruption_at_each_cluster_of_apple_s_archive_then_a_resumption(
    tmp_path: Path,
) -> None:
    """256 segments of 16 KiB: a cluster is 4 MiB; 10 MiB gives three."""
    data = os.urandom(10 << 20)
    packed, key = apple_archive(tmp_path, data, "-b", "4096")
    whole, links = unpack(packed, key=key)
    assert whole == data and len(links) == 3
    for stop_after in range(len(links)):
        got = io.BytesIO()
        count = [0]

        def stop(link: aea.Cursor, count: list[int] = count, stop_after: int = stop_after) -> None:
            count[0] += 1
            if count[0] > stop_after:
                raise KeyboardInterrupt

        with pytest.raises(KeyboardInterrupt):
            aea.extract(io.BytesIO(packed).read, key, got.write, finished=stop)
        where = links[stop_after]
        rest, _ = unpack(packed, where, key=key)
        assert got.getvalue() == data[: where.offset] and rest == data[where.offset :]


@needs_apple
def test_200_corruptions_of_apple_s_archive_in_its_content_are_refused(tmp_path: Path) -> None:
    data = os.urandom(30000)
    packed, key = apple_archive(tmp_path, data)
    _, links = unpack(packed, key=key)
    body_end = links[-1].archive_offset
    random.seed(3)
    for at in random.sample(range(body_end), 200):
        changed = bytearray(packed)
        changed[at] ^= 0x10
        with pytest.raises(InstallError):
            unpack(bytes(changed), key=key)


# ---- the command line ----


def test_the_command_line_reads_an_archive_key_and_output(tmp_path: Path) -> None:
    packed = archive(b"hello" * 1000, pad=16)
    source, key, out = tmp_path / "a.aea", tmp_path / "key", tmp_path / "image"
    source.write_bytes(packed)
    key.write_bytes(b"hex:" + KEY.hex().encode())
    assert aea.main([str(source), str(key), str(out)]) == 0
    assert out.read_bytes() == b"hello" * 1000
