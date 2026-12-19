"""The empty CHRP NVRAM bank of ``/chosen`` (``tools/adt/nvram.py``) and its validation.

The readers reimplemented here are the ones of ``iokit/Kernel/IONVRAMCHRPHandler.cpp`` and
``IONVRAMV3Handler.cpp`` of the tree: ``validateNVRAMVersion()`` and ``chrp_checksum()``
for the header, ``adler32_with_version()`` for the adler, and the walk of
``unserializeImage()`` over the partitions.  A bank of this module's must pass them
without a patch: a boot that does not ends in the panic ``IONVRAMCHRPHandler creation
failed`` (m27-g3-06, m27-g3-07; docs/open-questions.md, Q172).
"""

import struct
import zlib
from collections.abc import Callable

import pytest

from tools.adt.adt import PI5, QEMU_VIRT, build_adt, read_prop, u32
from tools.adt.nvram import (
    BANK_COUNT_PROP,
    BANK_HEADER_SIZE,
    BANK_SIZE_PROP,
    BLOCK_SIZE,
    CHRP_HEADER_SIZE,
    CURRENT_BANK_PROP,
    DEFAULT_SPEC,
    PROXY_DATA_PROP,
    SIG_HEADER,
    SIG_PARTITION,
    TOTAL_SIZE_PROP,
    NVRAMBootSpec,
    chosen_properties,
    chrp_header,
    empty_bank,
)

# ``VARIABLE_STORE_SIGNATURE`` of ``IONVRAMV3Handler.cpp`` as the u32 its store header
# carries at offset 0, which is what ``isValidImage()`` compares before it looks further.
V3_SIGNATURE = 0x4E565633


def xnu_chrp_checksum(header: bytes) -> int:
    """``chrp_checksum()``: the signature byte, then the bytes from ``len`` on, folded."""
    total = header[0]
    for byte in header[2:CHRP_HEADER_SIZE]:
        total += byte
    while total > 0xFF:
        total = (total & 0xFF) + (total >> 8)
    return total & 0xFF


def xnu_adler32(bank: bytes) -> int:
    """``adler32_with_version()`` for the two CHRP versions: the bank from offset 0x14 on."""
    low, high = 1, 0
    for index, byte in enumerate(bank[20:]):
        if index % 5000 == 0:
            low %= 65521
            high %= 65521
        low += byte
        high += low
    return ((high % 65521) << 16) | (low % 65521)


def xnu_version(bank: bytes) -> str | None:
    """``validateNVRAMVersion()``: the CHRP version whose header name and checksum fit."""
    header = bank[:CHRP_HEADER_SIZE]
    for version, name in (("chrp-v1", b"nvram"), ("chrp-v2", b"2nvram")):
        if header[4 : 4 + len(name)] != name:
            continue
        if xnu_chrp_checksum(header) == header[1]:
            return version
    return None


def xnu_partitions(bank: bytes, bank_size: int) -> dict[str, tuple[int, int]]:
    """The walk of ``unserializeImage()``: the (offset, size) of the two partitions."""
    found: dict[str, tuple[int, int]] = {}
    offset = 0
    while offset < bank_size:
        length = struct.unpack_from("<H", bank, offset + 2)[0] * BLOCK_SIZE
        if length < CHRP_HEADER_SIZE or offset + length > bank_size:
            break
        name = bank[offset + 4 : offset + CHRP_HEADER_SIZE].rstrip(b"\0").decode()
        if name in ("common", "2common", "system", "2system"):
            found[name] = (offset + CHRP_HEADER_SIZE, length - CHRP_HEADER_SIZE)
        offset += length
    return found


def test_an_empty_bank_is_one_bank_of_the_spec() -> None:
    assert len(empty_bank()) == DEFAULT_SPEC.bank_size == 0x4000
    assert len(empty_bank(NVRAMBootSpec(bank_count=2))) == 2 * 0x4000
    # The image of a pair of banks is the bank twice, each with its own adler.
    pair = empty_bank(NVRAMBootSpec(bank_count=2))
    assert pair[:0x4000] == pair[0x4000:]


@pytest.mark.parametrize("version", ["chrp-v1", "chrp-v2"])
def test_the_bank_header_names_the_bank_for_its_chrp_version(version: str) -> None:
    bank = empty_bank(NVRAMBootSpec(format=version))
    header = bank[:CHRP_HEADER_SIZE]

    assert header[0] == SIG_HEADER
    assert header[1] == xnu_chrp_checksum(header)
    # The bank's own partition holds its CHRP header and the adler, generation and padding.
    assert struct.unpack_from("<H", header, 2)[0] * BLOCK_SIZE == BANK_HEADER_SIZE
    name = b"nvram" if version == "chrp-v1" else b"2nvram"
    assert header[4:CHRP_HEADER_SIZE] == name.ljust(12, b"\0")


@pytest.mark.parametrize("version", ["chrp-v1", "chrp-v2"])
def test_the_partition_headers_have_their_signed_lengths(version: str) -> None:
    bank = empty_bank(NVRAMBootSpec(format=version))
    prefix = "" if version == "chrp-v1" else "2"
    common = DEFAULT_SPEC.common_end
    for name, offset, length in (
        (f"{prefix}common", BANK_HEADER_SIZE, common - BANK_HEADER_SIZE),
        (f"{prefix}system", common, DEFAULT_SPEC.bank_size - common),
    ):
        header = bank[offset : offset + CHRP_HEADER_SIZE]
        assert header[0] == SIG_PARTITION
        assert header[1] == xnu_chrp_checksum(header)
        assert header[4:CHRP_HEADER_SIZE] == name.encode().ljust(12, b"\0")
        assert struct.unpack_from("<H", header, 2)[0] * BLOCK_SIZE == length


def test_the_adler_is_the_one_the_kernel_computes_over_the_bank() -> None:
    bank = empty_bank()

    stored, generation = struct.unpack_from("<II", bank, 16)
    assert stored == xnu_adler32(bank)
    # The kernel's sum is the standard one over the same range, which is what Malum writes.
    assert stored == zlib.adler32(bank[20:])
    assert generation == 1
    assert bank[24:BANK_HEADER_SIZE] == bytes(8)  # the padding of apple_nvram_header


def test_a_written_bank_still_passes_the_adler() -> None:
    bank = empty_bank(generation=7)

    assert struct.unpack_from("<I", bank, 20)[0] == 7
    assert struct.unpack_from("<I", bank, 16)[0] == xnu_adler32(bank)


def test_the_empty_bank_passes_the_chrp_validation_of_xnu() -> None:
    bank = empty_bank()

    # IONVRAMV3Handler::isValidImage() answers no: the store header is not there, so the
    # kernel takes the CHRP handler.
    assert struct.unpack_from("<I", bank, 0)[0] != V3_SIGNATURE
    # IONVRAMCHRPHandler::init() wants one bank of the bank size of /chosen, and this is one.
    assert len(bank) == DEFAULT_SPEC.bank_size
    assert xnu_version(bank) == "chrp-v2"
    # The partitions the walk of unserializeImage() finds, and the sizes it gives them.
    assert xnu_partitions(bank, DEFAULT_SPEC.bank_size) == {
        "2common": (0x30, 0x1FD0),
        "2system": (0x2010, 0x1FF0),
    }


def test_a_broken_header_or_a_broken_data_area_is_seen() -> None:
    bank = bytearray(empty_bank())

    bank[4] ^= 0xFF  # the name of the bank
    assert xnu_version(bytes(bank)) is None

    bank = bytearray(empty_bank())
    bank[0x100] = 0x41  # one variable, somewhere in the common partition
    assert struct.unpack_from("<I", bank, 16)[0] != xnu_adler32(bytes(bank))


def test_the_packing_refuses_what_the_kernel_would_walk_off() -> None:
    with pytest.raises(ValueError, match="blocks"):
        chrp_header(SIG_PARTITION, "2common", CHRP_HEADER_SIZE + 1)

    with pytest.raises(ValueError, match="12 bytes"):
        chrp_header(SIG_PARTITION, "2" * 13, BLOCK_SIZE)

    with pytest.raises(ValueError, match="unsupported NVRAM format"):
        empty_bank(NVRAMBootSpec(format="chrp-v3"))

    with pytest.raises(ValueError, match="holds no bank"):
        empty_bank(NVRAMBootSpec(bank_count=0))

    with pytest.raises(ValueError, match="outside the bank"):
        empty_bank(NVRAMBootSpec(bank_size=0x4000, common_end=0x4000))


def test_the_properties_of_chosen_are_the_five_of_iboot() -> None:
    properties = chosen_properties()

    assert [name for name, _ in properties] == [
        BANK_SIZE_PROP,
        BANK_COUNT_PROP,
        CURRENT_BANK_PROP,
        PROXY_DATA_PROP,
        TOTAL_SIZE_PROP,
    ]
    assert dict(properties) == {
        "nvram-bank-size": u32(0x4000),
        "nvram-bank-count": u32(1),
        "nvram-current-bank": u32(0),
        "nvram-proxy-data": empty_bank(),
        "nvram-total-size": u32(0x4000),
    }


@pytest.mark.parametrize(
    "build",
    [
        lambda: build_adt(PI5),
        lambda: build_adt(QEMU_VIRT),
        lambda: build_adt(QEMU_VIRT, apfs_route=True),
    ],
    ids=["pi5", "virt", "virt-apfs"],
)
def test_the_tree_carries_the_nvram_of_the_boot(build: Callable[[], bytes]) -> None:
    """/chosen: the five properties of the NVRAM, and an image the kernel accepts.

    iBoot writes them in every tree of a Mac; with the node /options the kernel builds an
    IODTNVRAM of the tree and IODTNVRAM::initImageFormat() reads the size and the image
    there (iokit/Kernel/IONVRAM.cpp).  It panics IONVRAMCHRPHandler creation failed without
    a bank of that size, and IONVRAMCHRPHandler::init() fails without the three u32 of the
    banks (getNVRAMProperties()).
    """
    tree = build()

    bank_size = read_prop(tree, "/chosen", BANK_SIZE_PROP)
    image = read_prop(tree, "/chosen", PROXY_DATA_PROP)

    assert bank_size == u32(0x4000)
    assert read_prop(tree, "/chosen", BANK_COUNT_PROP) == u32(1)
    assert read_prop(tree, "/chosen", CURRENT_BANK_PROP) == u32(0)
    assert read_prop(tree, "/chosen", TOTAL_SIZE_PROP) == u32(0x4000)
    assert image == empty_bank()

    # What the kernel asks of the image once it has read /chosen.
    assert image is not None
    assert struct.unpack("<I", bank_size)[0] == len(image)
    assert xnu_version(image) == "chrp-v2"
    assert xnu_partitions(image, len(image))["2system"][1] != 0  # a system partition
