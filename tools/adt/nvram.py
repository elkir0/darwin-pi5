"""The Apple CHRP NVRAM banks of the boot: ``/chosen/nvram-proxy-data``, ``/chosen/dtv-nvram-banks``
of the ADT, and ``nvram.bin``, the file of the BOOT partition that keeps them from one start to
the next.

Upstream: Cam396/ProjectMalum main malum-xlate/nvram.py (MIT, Copyright (c) 2026 cam396).  Two
banks written in turn, and the file of 32 KiB that holds them, after Pectin
(https://github.com/Cosmo/pectin), platform/device-tree/nvram.py and drivers/nvram/nvram_bank.hpp
of commit 9648529 (MIT).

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

Two banks are written in turn, as on a Mac: the loader hands the newest whole one to the kernel
in ``nvram-proxy-data`` and both to the driver (``DtvNvram``, from ``dtv-nvram-banks``), which
writes a change into the bank that is not the current one first.  A power cut while one is
written leaves the other.  ``nvram.bin``, on the FAT32 partition BOOT, is the same 32 KiB: the
firmware loads it behind the payload (``ramfsfile=payload-strict.bin,nvram.bin`` in
``config.txt``) and the loader copies it into the tree (``bootloader/src/nvram.c``).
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
# image, which is one bank: ``IONVRAMCHRPHandler::init()`` requires its length to be the size of
# a bank.  The fifth, ``nvram-total-size``, is the size of every bank together: no code of
# XNU's reads it, iBoot writes it and this module keeps it for that reason.
BANK_SIZE_PROP = "nvram-bank-size"
BANK_COUNT_PROP = "nvram-bank-count"
CURRENT_BANK_PROP = "nvram-current-bank"
PROXY_DATA_PROP = "nvram-proxy-data"
TOTAL_SIZE_PROP = "nvram-total-size"
# The sixth is ours: every bank, the current one and the one the kernel writes next.  No code of
# XNU's reads it; ``DtvNvram`` (kexts/DtvGraphics/DtvNvram.cpp) starts from it, and the loader
# fills it from ``nvram.bin``.  Without it the driver is off.
BANKS_PROP = "dtv-nvram-banks"


@dataclass(frozen=True)
class NVRAMBootSpec:
    """The geometry of the NVRAM the boot hands to XNU, as iBoot describes it.

    ``format`` is ``"chrp-v1"`` or ``"chrp-v2"``, the two headers
    ``validateNVRAMVersion()`` accepts; ``bank_size`` is the size of one bank, which
    ``IONVRAMCHRPHandler::init()`` requires to equal the length of the image of one bank;
    ``bank_count`` is how many banks there are, which ``nvram-bank-count`` says and
    ``IONVRAMCHRPHandler::serializeVariables()`` counts modulo; ``common_end`` is where the
    common partition ends and the system partition begins, from the start of a bank.
    """

    format: str = "chrp-v2"
    bank_size: int = 0x4000
    bank_count: int = 2  # as on a Mac, so that a power cut while one is written leaves the other
    common_end: int = 0x2000


# What Malum's packer sets, and what the trees of this repository carry.
DEFAULT_SPEC = NVRAMBootSpec()

# The size of ``nvram.bin``: every bank together.
NVRAM_FILE_SIZE = DEFAULT_SPEC.bank_size * DEFAULT_SPEC.bank_count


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
    """One empty bank of ``spec.bank_size`` bytes: the image ``nvram-proxy-data`` carries.

    The adler32 covers the bank from its generation field onwards
    (``adler32_with_version()``: ``offsetof(struct apple_nvram_header, generation)``), so
    of the bytes from offset 0x14 to the end of the bank, and the bank carries its own:
    the standard sum that ``zlib.adler32()`` computes is the one the kernel computes.
    ``generation`` counts the writes of the bank; the kernel refuses no value but starts
    from 0, and 1 is what iBoot leaves in a bank it has not written.

    One bank, whatever ``spec.bank_count``: ``IONVRAMCHRPHandler::init()`` requires the
    length of the image to be the size of one bank.  Every bank is ``empty_banks()``.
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
    return bytes(bank)


def empty_banks(spec: NVRAMBootSpec = DEFAULT_SPEC) -> bytes:
    """Every bank as they are before macOS writes: one empty, the rest blank.

    The 32 KiB of a new ``nvram.bin``, and of ``/chosen/dtv-nvram-banks`` as the packer writes
    it.  A blank bank is all zeros: no signature, so neither the kernel nor the loader takes it
    for one.
    """
    return empty_bank(spec).ljust(spec.bank_size * spec.bank_count, b"\0")


def chosen_properties(spec: NVRAMBootSpec = DEFAULT_SPEC) -> tuple[tuple[str, bytes], ...]:
    """The properties iBoot writes in ``/chosen`` for the NVRAM of the boot, and ours.

    In this order: the size of one bank, the count of banks and the bank in use, as
    little-endian u32; the image of one bank, the current one; the total size of them; and
    ``dtv-nvram-banks``, every bank, which is ours.  The three u32 are what
    ``IODTNVRAMFormatHandler::getNVRAMProperties()`` reads by name, and it wants all three:
    ``IONVRAMCHRPHandler::init()`` fails, and the kernel then panics
    ``IONVRAMCHRPHandler creation failed``, without any of them.
    """
    return (
        (BANK_SIZE_PROP, _u32(spec.bank_size)),
        (BANK_COUNT_PROP, _u32(spec.bank_count)),
        (CURRENT_BANK_PROP, _u32(0)),
        (PROXY_DATA_PROP, empty_bank(spec)),
        (TOTAL_SIZE_PROP, _u32(spec.bank_size * spec.bank_count)),
        (BANKS_PROP, empty_banks(spec)),
    )


def nvram_file() -> bytes:
    """The ``nvram.bin`` of a new disk: exactly 32,768 bytes, one empty bank and one blank."""
    data = empty_banks()
    if len(data) != NVRAM_FILE_SIZE:
        raise ValueError(f"nvram.bin is {len(data)} bytes, not {NVRAM_FILE_SIZE}")
    return data


def _u32(value: int) -> bytes:
    """Encode a little-endian 32-bit value."""
    return struct.pack("<I", value)
