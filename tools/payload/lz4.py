"""LZ4 raw block codec and DTVPLZ41 compressed payload container.

Container layout, little-endian::

    header      64 bytes
                  magic[8]      b"DTVPLZ41"
                  header_size   u32 (64)
                  nblocks       u32
                  total_size    u64 (container, header and block table included)
                  raw_size      u64 (uncompressed DTVPLD01 payload size)
                  block_size    u32 (raw bytes in every block except the last)
                  crc32         u32 (CRC32 of the whole container with this field zeroed)
                  reserved[24]  24 zero bytes
    table       nblocks * { u32 comp_size, u32 raw_size }
    blocks      independent raw LZ4 blocks (no LZ4 frame header)

A block whose ``comp_size == raw_size`` is stored uncompressed.
"""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass, replace

CONTAINER_MAGIC = b"DTVPLZ41"
CONTAINER_HEADER_SIZE = 64
CONTAINER_HEADER_FORMAT = "<8sIIQQII24s"
CONTAINER_CRC_OFFSET = 36
CONTAINER_ENTRY_SIZE = 8
DEFAULT_BLOCK_SIZE = 1024 * 1024  # 1 MiB
# Default bootloader cap (64 MiB); host inspection allows larger payloads unless capped.
PAYLOAD_CAP_DEFAULT = 0x04000000
CONTAINER_MAX_RAW_SIZE = 0x10000000  # 256 MiB

_MIN_MATCH = 4
_LAST_LITERALS = 5
_MFLIMIT = 12
_MAX_DISTANCE = 65535


@dataclass(frozen=True)
class ContainerHeader:
    magic: bytes
    header_size: int
    nblocks: int
    total_size: int
    raw_size: int
    block_size: int
    crc32: int = 0
    reserved: bytes = b"\0" * 24

    def pack(self) -> bytes:
        return struct.pack(
            CONTAINER_HEADER_FORMAT,
            self.magic,
            self.header_size,
            self.nblocks,
            self.total_size,
            self.raw_size,
            self.block_size,
            self.crc32,
            self.reserved,
        )

    @classmethod
    def unpack(cls, data: bytes) -> ContainerHeader:
        if len(data) < CONTAINER_HEADER_SIZE:
            raise ValueError("compressed container header is truncated")
        return cls(*struct.unpack_from(CONTAINER_HEADER_FORMAT, data, 0))


@dataclass(frozen=True)
class ContainerBlock:
    comp_size: int
    raw_size: int

    def pack(self) -> bytes:
        return struct.pack("<II", self.comp_size, self.raw_size)

    @classmethod
    def unpack_from(cls, data: bytes, offset: int) -> ContainerBlock:
        return cls(*struct.unpack_from("<II", data, offset))


def is_container(data: bytes) -> bool:
    """Return True if data begins with the DTVPLZ41 container magic."""
    return len(data) >= len(CONTAINER_MAGIC) and data[: len(CONTAINER_MAGIC)] == CONTAINER_MAGIC


def compute_container_crc(data: bytes) -> int:
    """CRC32 of the whole container with the 4-byte crc32 field zeroed."""
    if len(data) < CONTAINER_HEADER_SIZE:
        raise ValueError("compressed container is shorter than the header")
    raw = bytearray(data)
    raw[CONTAINER_CRC_OFFSET : CONTAINER_CRC_OFFSET + 4] = b"\0\0\0\0"
    return zlib.crc32(raw) & 0xFFFFFFFF


def _emit_length_ext(out: bytearray, extra: int) -> None:
    while extra >= 255:
        out.append(255)
        extra -= 255
    out.append(extra)


def _emit_last_literals(out: bytearray, literals: bytes | memoryview) -> None:
    lit_len = len(literals)
    out.append((min(lit_len, 15) << 4) & 0xF0)
    if lit_len >= 15:
        _emit_length_ext(out, lit_len - 15)
    out.extend(literals)


def compress_block_pure(data: bytes) -> bytes:
    """Small greedy pure-Python LZ4 raw block compressor (fallback when lz4 is unavailable)."""
    n = len(data)
    if n == 0:
        return b""
    out = bytearray()
    if n < _MFLIMIT:
        _emit_last_literals(out, data)
        return bytes(out)

    view = memoryview(data)
    table: dict[bytes, int] = {}
    anchor = 0
    pos = 0
    mf_limit = n - _MFLIMIT
    match_limit = n - _LAST_LITERALS

    while pos <= mf_limit:
        key = data[pos : pos + 4]
        prev = table.get(key)
        table[key] = pos
        if prev is not None and 0 < pos - prev <= _MAX_DISTANCE:
            mlen = _MIN_MATCH
            while pos + mlen < match_limit and data[prev + mlen] == data[pos + mlen]:
                mlen += 1
            lit_len = pos - anchor
            ml_code = mlen - _MIN_MATCH
            out.append((min(lit_len, 15) << 4) | min(ml_code, 15))
            if lit_len >= 15:
                _emit_length_ext(out, lit_len - 15)
            out.extend(view[anchor:pos])
            offset = pos - prev
            out.append(offset & 0xFF)
            out.append((offset >> 8) & 0xFF)
            if ml_code >= 15:
                _emit_length_ext(out, ml_code - 15)
            pos += mlen
            anchor = pos
        else:
            pos += 1

    _emit_last_literals(out, view[anchor:])
    return bytes(out)


def compress_block(data: bytes, *, pure_python: bool = False) -> bytes:
    """Compress one raw LZ4 block using python-lz4 HC(12) if importable, else pure Python."""
    if not pure_python:
        try:
            import lz4.block
        except ImportError:
            pass
        else:
            return lz4.block.compress(
                data,
                mode="high_compression",
                compression=12,
                store_size=False,
            )
    return compress_block_pure(data)


def decompress_block(src: bytes, expected_size: int) -> bytes:
    """Pure-Python bounds-checked decoder for a single raw LZ4 block."""
    if expected_size < 0:
        raise ValueError("expected LZ4 output size cannot be negative")
    src_len = len(src)
    if src_len == 0:
        if expected_size != 0:
            raise ValueError(f"empty LZ4 block cannot produce {expected_size} bytes")
        return b""

    ip = 0
    out = bytearray()
    while ip < src_len:
        token = src[ip]
        ip += 1
        lit_len = token >> 4
        match_len = token & 0x0F

        if lit_len == 15:
            while True:
                if ip >= src_len:
                    raise ValueError("truncated LZ4 literal length")
                extra = src[ip]
                ip += 1
                lit_len += extra
                if len(out) + lit_len > expected_size:
                    raise ValueError("LZ4 literal length exceeds output buffer")
                if extra != 255:
                    break

        if ip + lit_len > src_len:
            raise ValueError("truncated LZ4 literals")
        if len(out) + lit_len > expected_size:
            raise ValueError("LZ4 literals overflow output buffer")
        if lit_len:
            out.extend(src[ip : ip + lit_len])
            ip += lit_len

        if ip == src_len:
            if match_len != 0:
                raise ValueError("non-zero match length nibble at end of LZ4 block")
            break

        if ip + 2 > src_len:
            raise ValueError("truncated LZ4 match offset")
        offset = src[ip] | (src[ip + 1] << 8)
        ip += 2
        if offset == 0 or offset > len(out):
            raise ValueError(f"invalid LZ4 match offset {offset}")

        if match_len == 15:
            while True:
                if ip >= src_len:
                    raise ValueError("truncated LZ4 match length")
                extra = src[ip]
                ip += 1
                match_len += extra
                if len(out) + match_len + _MIN_MATCH > expected_size:
                    raise ValueError("LZ4 match length exceeds output buffer")
                if extra != 255:
                    break
        match_len += _MIN_MATCH
        if len(out) + match_len > expected_size:
            raise ValueError("LZ4 match overflows output buffer")

        start = len(out) - offset
        if offset >= match_len:
            out.extend(out[start : start + match_len])
        else:
            chunk = bytes(out[start:])
            full, rem = divmod(match_len, offset)
            out.extend(chunk * full)
            if rem:
                out.extend(chunk[:rem])

        if ip == src_len:
            raise ValueError("LZ4 block ended after a match without final literals")

    if len(out) != expected_size:
        raise ValueError(f"LZ4 block decoded {len(out)} bytes, expected {expected_size}")
    return bytes(out)


def pack_container(
    raw: bytes,
    *,
    block_size: int = DEFAULT_BLOCK_SIZE,
    pure_python: bool = False,
) -> tuple[bytes, ContainerHeader, tuple[ContainerBlock, ...]]:
    """Wrap raw payload bytes in a DTVPLZ41 container."""
    if not raw:
        raise ValueError("cannot compress an empty payload")
    if block_size <= 0 or block_size >= (1 << 32):
        raise ValueError(f"invalid block size {block_size}")

    blocks: list[ContainerBlock] = []
    chunks: list[bytes] = []
    for off in range(0, len(raw), block_size):
        piece = raw[off : off + block_size]
        comp = compress_block(piece, pure_python=pure_python)
        if len(comp) >= len(piece):
            # Incompressible block: store verbatim (comp_size == raw_size).
            blocks.append(ContainerBlock(comp_size=len(piece), raw_size=len(piece)))
            chunks.append(piece)
        else:
            blocks.append(ContainerBlock(comp_size=len(comp), raw_size=len(piece)))
            chunks.append(comp)

    nblocks = len(blocks)
    table_bytes = b"".join(b.pack() for b in blocks)
    payload_bytes = b"".join(chunks)
    total_size = CONTAINER_HEADER_SIZE + len(table_bytes) + len(payload_bytes)
    header = ContainerHeader(
        magic=CONTAINER_MAGIC,
        header_size=CONTAINER_HEADER_SIZE,
        nblocks=nblocks,
        total_size=total_size,
        raw_size=len(raw),
        block_size=block_size,
        crc32=0,
    )
    out = bytearray(header.pack())
    out.extend(table_bytes)
    out.extend(payload_bytes)
    crc = compute_container_crc(bytes(out))
    header = replace(header, crc32=crc)
    out[0:CONTAINER_HEADER_SIZE] = header.pack()
    return bytes(out), header, tuple(blocks)


def unpack_container(
    data: bytes,
    *,
    max_raw_size: int = CONTAINER_MAX_RAW_SIZE,
) -> tuple[ContainerHeader, tuple[ContainerBlock, ...], bytes]:
    """Validate and unpack a DTVPLZ41 container. Raises ValueError on any error."""
    header = ContainerHeader.unpack(data)
    if header.magic != CONTAINER_MAGIC:
        raise ValueError(f"bad container magic: {header.magic!r}")
    if header.header_size != CONTAINER_HEADER_SIZE:
        raise ValueError(f"invalid container header size {header.header_size}")
    if header.total_size != len(data):
        raise ValueError(
            f"compressed container size mismatch: header {header.total_size}, file {len(data)}"
        )
    if header.raw_size == 0 or header.raw_size > max_raw_size:
        raise ValueError(
            f"compressed container raw_size {header.raw_size} exceeds limit {max_raw_size}"
        )
    if header.block_size == 0 or header.nblocks == 0:
        raise ValueError("compressed container has invalid block geometry")
    expected_blocks = (header.raw_size - 1) // header.block_size + 1
    if header.nblocks != expected_blocks:
        raise ValueError(
            f"compressed container block count {header.nblocks} != expected {expected_blocks}"
        )
    table_end = header.header_size + header.nblocks * CONTAINER_ENTRY_SIZE
    if table_end > header.total_size:
        raise ValueError("compressed container block table is truncated")
    if compute_container_crc(data) != header.crc32:
        raise ValueError("compressed container CRC mismatch")

    blocks: list[ContainerBlock] = []
    pos = table_end
    raw_sum = 0
    for i in range(header.nblocks):
        entry = ContainerBlock.unpack_from(data, header.header_size + i * CONTAINER_ENTRY_SIZE)
        if entry.raw_size == 0:
            raise ValueError(f"compressed container block {i} has zero raw size")
        if i + 1 < header.nblocks and entry.raw_size != header.block_size:
            raise ValueError(f"compressed container block {i} raw size != block_size")
        if i + 1 == header.nblocks and entry.raw_size > header.block_size:
            raise ValueError("compressed container last block raw size > block_size")
        if entry.comp_size == 0 or entry.comp_size > entry.raw_size:
            raise ValueError(f"compressed container block {i} has invalid comp_size")
        if pos + entry.comp_size > header.total_size:
            raise ValueError(f"compressed container block {i} is truncated")
        blocks.append(entry)
        pos += entry.comp_size
        raw_sum += entry.raw_size

    if pos != header.total_size or raw_sum != header.raw_size:
        raise ValueError("compressed container block table does not match container sizes")

    out = bytearray()
    pos = table_end
    for entry in blocks:
        chunk = data[pos : pos + entry.comp_size]
        pos += entry.comp_size
        if entry.comp_size == entry.raw_size:
            out.extend(chunk)
        else:
            out.extend(decompress_block(chunk, entry.raw_size))
    return header, tuple(blocks), bytes(out)
