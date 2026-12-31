"""An Apple Encrypted Archive of profile 1, read as a stream.

The format, as Apple's own ``aea`` makes it (measured on this Mac, 2026-12-30, with archives of
random and of compressible data, of 0 byte and of several clusters):

* the prologue: ``AEA1``, the profile (u32), the length of the *auth data* (u32), the auth data;
* the root header, 144 bytes: a salt (32), the MAC of the root (32), the root (48, encrypted),
  the MAC of the first cluster's header (32);
* clusters: a header, then the segments' encrypted bytes. The header is the table of the
  segments (``8 + checksum`` bytes each, encrypted), then the MAC of the next cluster's header
  (32), then one MAC per segment (32 each). The whole header is authenticated by the MAC the
  previous cluster (or the root) gave: a chain, so a run that stopped can go on at the last
  cluster it finished and trust nothing it has not checked;
* padding to ``packed`` bytes, then nothing: ``packed`` is in the root, and authenticated.

Every key is HKDF-SHA256 of the main key with a label: ``AEA_AMK``, ``AEA_RHEK`` (root),
``AEA_CK`` + cluster (cluster), ``AEA_CHEK`` (its header), ``AEA_SK`` + segment (a segment), each
80 bytes: 32 for the HMAC, 32 for AES-256-CTR, 16 for its counter. A MAC is HMAC-SHA256 of
``salt || data || len(salt)`` with the length as a little-endian u64.

What is checked, and when: the root before anything; a cluster's header before a byte of it is
decrypted; a segment's MAC before it is decoded; its size and checksum after. A wrong byte is an
``InstallError`` that names the archive and the cluster, never a traceback and never a short
file. The padding's own authentication (Apple refuses a changed byte of it) is not reproduced
here: its construction was not found, and the content is whole without it; the length of the
archive is authenticated by the root.

The structure follows Project Malum's ``aea.py`` and ``ipsw_stream.py``
(https://github.com/Cam396/ProjectMalum, 8bb9bed), MIT, Copyright (c) 2026 cam396: the chain of
clusters, the cursor that resumes, the keys and the MACs. The stream reader, the pool of threads
with its bound, the checks by cluster and the errors are ours.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import queue
import struct
import threading
import zlib
from collections.abc import Callable
from concurrent.futures import Future, ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path
from typing import IO

from tools.installer import lzfse
from tools.installer.common import CHUNK, EXIT_CHECK, InstallError
from tools.installer.crypto import Crypto, _candidates, _load, picked

PROFILE = 1
ROOT_BYTES = 144
_STREAM: Crypto | None = None


def stream_crypto() -> Crypto:
    """The way for a stream: the library when one loads, on a Mac too. The program is right for
    the one call that unwraps a key, and wrong for a stream: one process per HMAC and per AES
    call, 12 MB/s where the library gives 2 GB/s (measured here, 2026-12-30). Every libcrypto
    has CTR, which is all a segment needs."""
    global _STREAM
    if _STREAM is None:
        _STREAM = picked()
        if _STREAM.kind == "program":
            for place in _candidates():
                found = _load(place)
                if found is not None:
                    _STREAM = found
                    break
    return _STREAM


CHECKSUM_BYTES = {0: 0, 1: 8, 2: 32}  # none, murmur64, SHA-256
COMPRESSION = {"-": "stored", "e": "lzfse", "z": "zlib"}
# at most this many bytes of segments are decoded and waiting to be written, or being read
MEM_BOUND = 256 << 20
WORKERS = min(8, os.cpu_count() or 1)


@dataclass(frozen=True)
class Cursor:
    """Where the next cluster starts in the archive, and the MAC its header must have: one link
    of the chain. A run that was interrupted goes on from there."""

    cluster: int
    archive_offset: int
    offset: int  # in the decrypted data
    mac: str  # hex


@dataclass(frozen=True)
class Header:
    """What the root says, once it is checked."""

    size: int  # of the decrypted data
    packed: int  # of the archive
    segment: int  # bytes of a segment
    segments: int  # in a cluster
    compression: str
    checksum: int
    auth: bytes
    start: Cursor
    amk: bytes  # the main key of the archive (never shown)

    def __repr__(self) -> str:  # the key must not be printed
        return (
            f"Header(size={self.size}, packed={self.packed}, segment={self.segment}, "
            f"segments={self.segments}, compression={self.compression!r}, checksum={self.checksum})"
        )


def _mac(crypto: Crypto, key: bytes, data: bytes, salt: bytes = b"") -> bytes:
    return crypto.hmac(key, data, salt=salt)


def read_header(source: IO[bytes] | Callable[[int], bytes], key: bytes, name: str) -> Header:
    """The root of the archive, checked against ``key``. ``source`` is ``read(n)``."""
    read = source if callable(source) else source.read
    head = _take(read, 12, name, "the prologue")
    magic, profile, length = struct.unpack_from("<4sII", head)
    if magic != b"AEA1" or profile & 0xFFFFFF != PROFILE:
        raise InstallError(f"{name}: not an Apple Encrypted Archive of profile 1", code=EXIT_CHECK)
    auth = _take(read, length, name, "the auth data")
    root_bytes = _take(read, ROOT_BYTES, name, "the root header")
    salt, root_mac, root, first = (
        root_bytes[0:32],
        root_bytes[32:64],
        root_bytes[64:112],
        root_bytes[112:144],
    )
    crypto = stream_crypto()
    amk = crypto.hkdf(key, salt, b"AEA_AMK" + struct.pack("<I", PROFILE), 32)
    root_key = crypto.hkdf(amk, b"", b"AEA_RHEK", 80)
    if not crypto.same(_mac(crypto, root_key[:32], root, first + auth), root_mac):
        raise InstallError(f"{name}: the key does not open this archive", code=EXIT_CHECK)
    plain = crypto.ctr(root_key[32:64], root_key[64:80], root)
    size, packed, segment, segments, compression, checksum = struct.unpack_from("<QQIIBB", plain)
    try:
        kind = COMPRESSION[chr(compression)]
    except KeyError:
        raise InstallError(
            f"{name}: compression {compression} is not known", code=EXIT_CHECK
        ) from None
    if checksum not in CHECKSUM_BYTES or not (0 < segment <= 1 << 26 and 0 < segments <= 1 << 16):
        raise InstallError(
            f"{name}: a layout this reader does not take (checksum {checksum}, {segments} "
            f"segments of {segment})",
            code=EXIT_CHECK,
        )
    return Header(
        size,
        packed,
        segment,
        segments,
        kind,
        checksum,
        auth,
        Cursor(0, 12 + length + ROOT_BYTES, 0, first.hex()),
        amk,
    )


def _take(read: Callable[[int], bytes], count: int, name: str, what: str) -> bytes:
    """Exactly ``count`` bytes of the stream, or an error that names the archive."""
    data = bytearray()
    while len(data) < count:
        more = read(min(count - len(data), CHUNK))
        if not more:
            raise InstallError(
                f"{name}: the archive is cut off in {what} ({len(data)} of {count} bytes)",
                code=EXIT_CHECK,
            )
        data += more
    return bytes(data)


def _skip(read: Callable[[int], bytes], count: int, name: str) -> None:
    _take(read, count, name, "the padding")


class Archive:
    """One archive, opened: its header, its key, and the way to walk its clusters."""

    def __init__(self, header: Header, name: str = "the archive") -> None:
        self.header, self.name = header, name
        self.crypto = stream_crypto()
        self._entry = 8 + CHECKSUM_BYTES[header.checksum]
        self._start = header.start

    @property
    def size(self) -> int:
        return self.header.size

    def cluster_key(self, cluster: int) -> bytes:
        return self.crypto.hkdf(self.header.amk, b"", b"AEA_CK" + struct.pack("<I", cluster), 32)

    def header_key(self, cluster_key: bytes) -> bytes:
        return self.crypto.hkdf(cluster_key, b"", b"AEA_CHEK", 80)

    def segment_key(self, cluster_key: bytes, index: int) -> bytes:
        """HKDF-SHA256 of the cluster key: one extract, one expand (as every key here)."""
        return self.crypto.hkdf(cluster_key, b"", b"AEA_SK" + struct.pack("<I", index), 80)

    def read_cluster_header(
        self, read: Callable[[int], bytes], cursor: Cursor
    ) -> tuple[bytes, bytes, bytes, Cursor]:
        """The decrypted table, the MACs, the raw header, and the cursor of the next cluster.
        The header is checked against ``cursor.mac`` before anything is given out."""
        h = self.header
        entry = self._entry
        head = _take(read, (entry + 32) * h.segments + 32, self.name, f"cluster {cursor.cluster}")
        table, macs = head[: entry * h.segments], head[entry * h.segments :]
        cluster_key = self.cluster_key(cursor.cluster)
        hkey = self.header_key(cluster_key)
        if not self.crypto.same(
            _mac(self.crypto, hkey[:32], table, macs), bytes.fromhex(cursor.mac)
        ):
            raise InstallError(
                f"{self.name}: cluster {cursor.cluster} does not pass its check", code=EXIT_CHECK
            )
        table = self.crypto.ctr(hkey[32:64], hkey[64:80], table)
        following = macs[:32].hex()
        return (
            table,
            macs,
            head,
            Cursor(
                cursor.cluster + 1,
                cursor.archive_offset + len(head),
                cursor.offset,  # fixed by the caller once the sizes are known
                following,
            ),
        )

    def sizes(self, table: bytes, cursor: Cursor) -> list[tuple[int, int, int]]:
        """(index, size, packed) of the segments that hold data, checked for the possible."""
        h, entry = self.header, self._entry
        found = []
        for index in range(h.segments):
            size, packed = struct.unpack_from("<II", table, index * entry)
            if size:
                found.append((index, size, packed))
        if not found or any(size > h.segment or packed > size for _, size, packed in found):
            raise InstallError(
                f"{self.name}: cluster {cursor.cluster} has sizes that cannot be", code=EXIT_CHECK
            )
        if sum(size for _, size, _ in found) > h.size - cursor.offset:
            raise InstallError(
                f"{self.name}: cluster {cursor.cluster} holds more than the archive says",
                code=EXIT_CHECK,
            )
        return found

    def open_segment(
        self, cluster_key: bytes, index: int, packed: bytes, mac: bytes, size: int, checksum: bytes
    ) -> bytes:
        """One segment: its MAC is checked before it is decoded, its size and checksum after."""
        skey = self.segment_key(cluster_key, index)
        if not self.crypto.same(_mac(self.crypto, skey[:32], packed), mac):
            raise InstallError(
                f"{self.name}: segment {index} does not pass its check", code=EXIT_CHECK
            )
        data = self.crypto.ctr(skey[32:64], skey[64:80], packed)
        if len(packed) != size:
            if self.header.compression == "lzfse":
                data = lzfse.decode(data, size)
            elif self.header.compression == "zlib":
                try:
                    data = zlib.decompress(data)
                except zlib.error as error:
                    raise InstallError(
                        f"{self.name}: a zlib segment does not decode ({error})", code=EXIT_CHECK
                    ) from None
        if len(data) != size or (
            self.header.checksum == 2 and hashlib.sha256(data).digest() != checksum
        ):
            raise InstallError(
                f"{self.name}: segment {index} does not have the contents it should",
                code=EXIT_CHECK,
            )
        return data


# ---- the stream: read, decode by a pool, write in order ----


class _Bounded:
    """How many bytes of segments are in flight; the reader waits at the bound."""

    def __init__(self, bound: float) -> None:
        self.bound = bound
        self.held = 0
        self._condition = threading.Condition()

    def take(self, count: int) -> None:
        with self._condition:
            while self.held + count > self.bound:
                self._condition.wait()
            self.held += count

    def give(self, count: int) -> None:
        with self._condition:
            self.held -= count
            self._condition.notify_all()

    def release(self) -> None:
        """Let the reader go, whatever is held: the run is over."""
        with self._condition:
            self.bound = float("inf")
            self._condition.notify_all()


Job = tuple["Future[bytes] | _Failed", int, "Cursor | None"]  # the segment, its size, the link


def extract(
    read: Callable[[int], bytes],
    key: bytes,
    out: IO[bytes] | Callable[[bytes], None],
    *,
    name: str = "the archive",
    workers: int = WORKERS,
    bound: int = MEM_BOUND,
    finished: Callable[[Cursor], None] | None = None,
    cursor: Cursor | None = None,
) -> tuple[Header, Cursor]:
    """Write the decrypted content of the archive to ``out`` (a binary file, or a callable that
    takes each piece), from ``cursor`` on or from the start. ``finished`` is told each cursor as
    its cluster is written whole: what a later run goes on from. Returns the header and the last
    cursor.

    ``read`` gives the archive from its first byte, seekable or not: the root is read and checked
    again at each run, and on a resumption the reader skips to ``cursor``. A thread reads: it
    checks each cluster's header, then reads its segments one by one, each checked before it is
    decoded, and hands them to ``workers`` threads (``ctypes`` and ``hashlib`` let the GIL go).
    The caller's thread writes them in the order of the archive. At most ``bound`` bytes of
    segments are between the two: the reader waits there. A failure of either thread is raised
    by the caller's thread once everything before it is written.
    """
    header = read_header(read, key, name)
    archive = Archive(header, name)
    if cursor is not None:
        _check_cursor(archive, cursor)
        _skip(read, cursor.archive_offset - header.start.archive_offset, name)
    else:
        cursor = header.start
    write = out if callable(out) else out.write
    pool = ThreadPoolExecutor(max_workers=max(1, workers))
    room = _Bounded(bound)
    jobs: queue.Queue[Job | None] = queue.Queue()

    def produce() -> None:
        """The reader: one cluster at a time, the segments of each in a row."""
        nonlocal cursor
        entry = archive._entry  # noqa: SLF001 -- the module's own
        h = header
        try:
            while cursor.offset < h.size:
                cluster = cursor.cluster
                table, macs, head, following = archive.read_cluster_header(read, cursor)
                found = archive.sizes(table, cursor)
                cluster_key = archive.cluster_key(cluster)
                following = Cursor(
                    cluster + 1,
                    cursor.archive_offset + len(head) + sum(p for _, _, p in found),
                    cursor.offset + sum(size for _, size, _ in found),
                    following.mac,
                )
                for position, (index, size, packed_size) in enumerate(found):
                    room.take(packed_size)
                    data = _take(read, packed_size, name, f"cluster {cluster}, segment {index}")
                    future = pool.submit(
                        archive.open_segment,
                        cluster_key,
                        index,
                        data,
                        macs[32 + 32 * index : 64 + 32 * index],
                        size,
                        table[index * entry + 8 : (index + 1) * entry],
                    )
                    link = following if position == len(found) - 1 else None
                    jobs.put((future, packed_size, link))
                cursor = following
            if cursor.offset != h.size:
                raise InstallError(
                    f"{name}: the archive gives {cursor.offset} bytes, not the {h.size} it says",
                    code=EXIT_CHECK,
                )
            # the padding: its length is in the root, authenticated; its bytes are not checked here
            _skip(read, h.packed - cursor.archive_offset, name)
        except BaseException as error:  # noqa: BLE001 -- carried to the writer by the queue
            jobs.put((_Failed(error), 0, None))
        finally:
            jobs.put(None)

    reader = threading.Thread(target=produce, name="aea-reader", daemon=True)
    reader.start()
    last = cursor
    try:
        while (job := jobs.get()) is not None:
            future, packed_size, link = job
            content = future.result() if isinstance(future, Future) else future.raise_it()
            write(content)
            room.give(packed_size)
            if link is not None:
                last = link
                if finished is not None:
                    finished(link)
    finally:
        room.release()  # a reader waiting for room must not keep the process alive
        reader.join(timeout=5)
        pool.shutdown(wait=True, cancel_futures=True)  # type: ignore[call-arg]
    return header, last


class _Failed:
    """An exception of the reader, carried in the queue to the writer."""

    def __init__(self, error: BaseException) -> None:
        self.error = error

    def raise_it(self) -> bytes:
        if isinstance(self.error, InstallError):
            raise self.error
        if isinstance(self.error, OSError):
            raise InstallError(f"{self.error}", code=EXIT_CHECK) from None
        raise self.error


def _check_cursor(archive: Archive, cursor: Cursor) -> None:
    h = archive.header
    if not (cursor.cluster >= 0 and 0 <= cursor.offset <= h.size and len(cursor.mac) == 64):
        raise InstallError(
            f"{archive.name}: the place to go on from is not of this archive", code=EXIT_CHECK
        )
    if cursor.archive_offset < h.start.archive_offset or cursor.archive_offset > h.packed:
        raise InstallError(
            f"{archive.name}: the place to go on from is outside the archive", code=EXIT_CHECK
        )


# ---- the command line: archive, key file, output ----


def read_key(path: Path) -> bytes:
    """The symmetric key a file holds: its raw bytes, or ``hex:``/``base64:`` as Apple's ``aea``
    reads them."""
    content = path.read_bytes()
    for prefix, decode in (("hex:", bytes.fromhex), ("base64:", base64.b64decode)):
        if content.startswith(prefix.encode()):
            return decode(content[len(prefix) :].strip().decode("ascii"))
    return content


def main(arguments: list[str] | None = None) -> int:
    """``python -m tools.installer.aea ARCHIVE KEY_FILE OUTPUT``: the archive is decrypted into
    OUTPUT (``-``: stdout) as it is read, and the SHA-256 of what came out is said on stderr."""
    import argparse
    import sys

    from tools.installer.common import say

    parser = argparse.ArgumentParser(prog="python -m tools.installer.aea")
    parser.add_argument("archive", type=Path)
    parser.add_argument("key", type=Path)
    parser.add_argument("output")
    parser.add_argument("--cursor", help="go on from this cluster (the JSON of a Cursor)")
    given = parser.parse_args(arguments)
    cursor = None
    if given.cursor:
        values = json.loads(given.cursor)
        cursor = Cursor(
            values["cluster"], values["archive_offset"], values["offset"], values["mac"]
        )
    digest = hashlib.sha256()
    target = sys.stdout.buffer if given.output == "-" else open(given.output, "wb")  # noqa: SIM115
    try:
        with given.archive.open("rb") as source:

            def write(piece: bytes) -> None:
                target.write(piece)
                digest.update(piece)

            header, last = extract(
                source.read, read_key(given.key), write, name=str(given.archive), cursor=cursor
            )
    finally:
        if target is not sys.stdout.buffer:
            target.close()
    say(
        f"{given.archive}: {header.size} bytes, SHA-256 {digest.hexdigest()}, "
        f"through cluster {last.cluster}"
    )
    return 0


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
