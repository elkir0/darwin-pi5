"""An empty Apple CHRP NVRAM bank for ``/chosen/nvram-proxy-data`` of the ADT.

Upstream: Cam396/ProjectMalum main malum-xlate/nvram.py (MIT, Copyright (c) 2026 cam396)

XNU's ``IODTNVRAM::initImageFormat()`` (``iokit/Kernel/IONVRAM.cpp``) builds the NVRAM of
the boot from two properties of ``/chosen``: ``nvram-bank-size``, the size of one bank,
and ``nvram-proxy-data``, the image of the banks.  It asks ``IONVRAMV3Handler::
isValidImage()`` first, which wants the magic ``NVV3`` of a variable store, then
``IONVRAMCHRPHandler::init()``, which panics ``IONVRAMCHRPHandler creation failed`` when
the image is not one CHRP bank of that size.

The bank, as ``struct chrp_nvram_header`` and ``struct apple_nvram_header`` of
``IONVRAMCHRPHandler.cpp`` lay it out::

    0x0000  16 bytes  CHRP header of the bank: signature 0x5A, checksum, length in blocks
                      of 16 bytes (32: its own header and the two words below), name
                      "nvram" (format 1) or "2nvram" (format 2)
    0x0010  u32       adler32 of the bank from its generation field onwards
    0x0014  u32       generation, 1 for a bank that was never written
    0x0018  8 bytes   padding, zero
    0x0020  16 bytes  CHRP header of the common partition, name "common" or "2common",
                      its length in blocks: from there to ``common_end``
    0x2000  16 bytes  CHRP header of the system partition, name "system" or "2system",
                      its length in blocks: from there to the end of the bank

A partition length counts 16-byte blocks and includes the partition's own 16-byte header
(``NVRAM_CHRP_LENGTH_BLOCK_SIZE``, ``IONVRAMCHRPHandler::unserializeImage()``).
"""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass

# ``struct chrp_nvram_header``: a signature byte, the checksum of the bytes from ``len``
# onwards, the length of the whole partition in blocks of 16 bytes and a name of 12 bytes,
# padded with NUL.
CHRP_HEADER_SIZE = 16
BLOCK_SIZE = 16
SIG_HEADER = 0x5A
SIG_PARTITION = 0x70

# What Apple's own headers carry: the bank is "nvram" in the format 1 and "2nvram" in the
# format 2, its partitions "common" and "system", "2common" and "2system".
NAME_PREFIX = {"chrp-v1": "", "chrp-v2": "2"}

# The partition the bank itself is: ``struct apple_nvram_header``, the CHRP header of
# ``CHRP_HEADER_SIZE`` bytes followed by the adler32 of the bank, its generation and eight
# bytes of padding.
BANK_HEADER_SIZE = 32

# The properties that ``/chosen`` carries for the NVRAM of the boot.  ``IODTNVRAMFormatHandler::
# getNVRAMProperties()`` reads the first three by name before the image, each as the first
# little-endian u32 of the property's value; ``initImageFormat()`` reads the fourth as the
# image.  The fifth, ``nvram-total-size``, is the size of every bank together: no code of
# XNU's reads it, iBoot writes it and this module keeps it for that reason.
BANK_SIZE_PROP = "nvram-bank-size"
BANK_COUNT_PROP = "nvram-bank-count"
CURRENT_BANK_PROP = "nvram-current-bank"
PROXY_DATA_PROP = "nvram-proxy-data"
TOTAL_SIZE_PROP = "nvram-total-size"


@dataclass(frozen=True)
class NVRAMBootSpec:
    """The geometry of the NVRAM the boot hands to XNU, as iBoot describes it.

    ``format`` is ``"chrp-v1"`` or ``"chrp-v2"``, the two headers
    ``validateNVRAMVersion()`` accepts; ``bank_size`` is the size of one bank, which
    ``IONVRAMCHRPHandler::init()`` requires to equal the length of the image of one bank;
    ``bank_count`` is how many banks the image holds; ``common_end`` is where the common
    partition ends and the system partition begins, from the start of a bank.
    """

    format: str = "chrp-v2"
    bank_size: int = 0x4000
    bank_count: int = 1
    common_end: int = 0x2000


# What Malum's packer sets, and what the trees of this repository carry.
DEFAULT_SPEC = NVRAMBootSpec()


def chrp_checksum(header: bytes) -> int:
    """The ``cksum`` byte of a ``CHRP_HEADER_SIZE`` header: an 8-bit sum that carries round.

    ``IONVRAMCHRPHandler.cpp``'s ``chrp_checksum()`` sums the signature byte and the bytes
    from ``len`` to the end of the header, the checksum byte itself left out, and folds
    the carry back in; what it computes is an end-around-carry sum, and so is this.
    """
    total = 0
    for byte in header[:1] + header[2:CHRP_HEADER_SIZE]:
        total += byte
        if total > 0xFF:
            total = (total & 0xFF) + 1
    return total


def chrp_header(sig: int, name: str, size: int) -> bytes:
    """One CHRP header of a partition of ``size`` bytes, its checksum in place.

    ``size`` counts the partition's own header and must be a whole number of 16-byte
    blocks of at most 0xFFFF of them, the length field being a u16 of blocks.
    """
    if size % BLOCK_SIZE or not BLOCK_SIZE <= size <= 0xFFFF * BLOCK_SIZE:
        raise ValueError(f"partition {name!r} of {size:#x} bytes is not a count of blocks")
    raw_name = name.encode("ascii")
    if len(raw_name) > 12:
        raise ValueError(f"partition name {name!r} is longer than 12 bytes")
    header = bytearray(struct.pack("<BBH12s", sig, 0, size // BLOCK_SIZE, raw_name))
    header[1] = chrp_checksum(bytes(header))
    return bytes(header)


def empty_bank(spec: NVRAMBootSpec = DEFAULT_SPEC, generation: int = 1) -> bytes:
    """``spec.bank_count`` empty banks of ``spec.bank_size`` bytes each, as one image.

    The adler32 covers the bank from its generation field onwards
    (``adler32_with_version()``: ``offsetof(struct apple_nvram_header, generation)``), so
    of the bytes from offset 0x14 to the end of the bank, and each bank carries its own:
    the standard sum that ``zlib.adler32()`` computes is the one the kernel computes.
    ``generation`` counts the writes of the bank; the kernel refuses no value but starts
    from 0, and 1 is what iBoot leaves in a bank it has not written.
    """
    if spec.format not in NAME_PREFIX:
        raise ValueError(f"unsupported NVRAM format {spec.format!r}")
    if spec.bank_count < 1:
        raise ValueError(f"a count of {spec.bank_count} banks holds no bank")
    if not BANK_HEADER_SIZE + CHRP_HEADER_SIZE <= spec.common_end < spec.bank_size:
        raise ValueError(
            f"common partition end {spec.common_end:#x} outside the bank of {spec.bank_size:#x}"
        )
    prefix = NAME_PREFIX[spec.format]
    bank = bytearray(spec.bank_size)
    bank[0:CHRP_HEADER_SIZE] = chrp_header(SIG_HEADER, f"{prefix}nvram", BANK_HEADER_SIZE)
    bank[BANK_HEADER_SIZE : BANK_HEADER_SIZE + CHRP_HEADER_SIZE] = chrp_header(
        SIG_PARTITION, f"{prefix}common", spec.common_end - BANK_HEADER_SIZE
    )
    bank[spec.common_end : spec.common_end + CHRP_HEADER_SIZE] = chrp_header(
        SIG_PARTITION, f"{prefix}system", spec.bank_size - spec.common_end
    )
    struct.pack_into("<I", bank, 20, generation)
    struct.pack_into("<I", bank, 16, zlib.adler32(bytes(bank[20:])))
    return bytes(bank) * spec.bank_count


def chosen_properties(spec: NVRAMBootSpec = DEFAULT_SPEC) -> tuple[tuple[str, bytes], ...]:
    """The five properties iBoot writes in ``/chosen`` for the NVRAM of the boot.

    In this order: the size of one bank, the count of banks and the bank in use, as
    little-endian u32; the image of every bank; the total size of them.  The three u32 are
    what ``IODTNVRAMFormatHandler::getNVRAMProperties()`` reads by name, and it wants all
    three: ``IONVRAMCHRPHandler::init()`` fails, and the kernel then panics
    ``IONVRAMCHRPHandler creation failed``, without any of them.
    """
    return (
        (BANK_SIZE_PROP, _u32(spec.bank_size)),
        (BANK_COUNT_PROP, _u32(spec.bank_count)),
        (CURRENT_BANK_PROP, _u32(0)),
        (PROXY_DATA_PROP, empty_bank(spec)),
        (TOTAL_SIZE_PROP, _u32(spec.bank_size * spec.bank_count)),
    )


def _u32(value: int) -> bytes:
    """Encode a little-endian 32-bit value."""
    return struct.pack("<I", value)
