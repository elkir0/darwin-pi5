"""The loader's NVRAM code (``bootloader/src/nvram.c``), compiled for the host.

The firmware joins the files of ``ramfsfile`` into one ramdisk and names it in
``/chosen/linux,initrd-start`` and ``-end``.  With ``ramfsfile=payload-strict.bin,nvram.bin``
the last 32 KiB of that region is ``nvram.bin``, the file that keeps the NVRAM of macOS from
one start to the next.  The loader takes it off the region before anything else looks at the
region (``main.c``), keeps a copy of its banks in its own memory, and copies them into the
ADT before the kernel starts (``boot.c``): the newest whole bank into ``nvram-proxy-data``, its
number into ``nvram-current-bank``, and both into ``dtv-nvram-banks``, a torn one blanked.

``nvram.c``, the device tree reader (``fdt.c``) and the ADT walker (``adt.c``) are built
unchanged with ``tests/loader_nvram_host.c``, and the driver's core
(``kexts/DtvGraphics/dtv_nvram.c``) with them: the loader and the driver must read a bank the
same way, and the driver says whether they do for every file here.

The rules of a bank are xnu's (``iokit/Kernel/IONVRAMCHRPHandler.cpp``): ``chrp_checksum()``,
``adler32_with_version()`` and ``findCurrentBank()``, each redone here in Python as the
reference.  A payload alone must work exactly as before the file existed; a payload with the
file behind it must leave the loader nothing to mistake for a root image; and what the loader
copies must not depend on the region once it has been copied over.
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
import zlib
from pathlib import Path

import pytest

from tests.test_adt_nvram import CHRP_HEADER_SIZE, xnu_chrp_checksum
from tools.adt.adt import PI5, build_adt, read_prop, u32
from tools.adt.nvram import BANKS_PROP, empty_bank, nvram_file

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "loader_nvram_host.c"
LOADER_SOURCES = [ROOT / "bootloader" / "src" / name for name in ("nvram.c", "adt.c", "fdt.c")]
CORE_C = ROOT / "kexts" / "DtvGraphics" / "dtv_nvram.c"
INCLUDES = ROOT / "bootloader" / "include"
KEXT = ROOT / "kexts" / "DtvGraphics"

BANK = 0x4000
FILE = 2 * BANK
BLANK, VALID, TORN = 0, 1, 2
# The payload of these tests: not a real one, only 16 KiB of bytes that are no bank header.
PAYLOAD = (b"DTVPLD01" + bytes(range(256)) * 64)[:0x4000]
assert len(PAYLOAD) == 0x4000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def sanitizer_flags(cc: str, directory: Path) -> list[str]:
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    source = directory / "probe.c"
    source.write_text("int main(void)\n{\n\treturn 0;\n}\n")
    binary = directory / "probe"
    if subprocess.run([cc, *flags, str(source), "-o", str(binary)], check=False).returncode != 0:
        return []
    return (
        flags
        if subprocess.run([str(binary)], capture_output=True, check=False).returncode == 0
        else []
    )


@pytest.fixture(scope="module")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Driver:
    directory = tmp_path_factory.mktemp("loader-nvram")
    cc = compiler()
    binary = directory / "loader_nvram_host"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            *sanitizer_flags(cc, directory),
            f"-I{INCLUDES}",
            f"-I{KEXT}",
            str(DRIVER_SOURCE),
            *[str(source) for source in LOADER_SOURCES],
            str(CORE_C),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    return Driver(binary, directory)


class Driver:
    """The compiled loader code, run on one region at a time."""

    def __init__(self, binary: Path, directory: Path) -> None:
        self.binary = binary
        self.directory = directory
        self.count = 0

    def run(
        self, region: bytes, payload_bytes: int, padding: int, adt: bytes | None = None
    ) -> Result:
        self.count += 1
        region_file = self.directory / f"region{self.count}.bin"
        region_file.write_bytes(region)
        arguments = [str(self.binary), str(region_file), str(payload_bytes), str(padding)]
        if adt is not None:
            adt_file = self.directory / f"adt{self.count}.bin"
            adt_file.write_bytes(adt)
            arguments += ["--adt", str(adt_file)]
        done = subprocess.run(arguments, capture_output=True, text=True, timeout=10, check=False)
        assert done.returncode == 0, f"exit {done.returncode}: {done.stderr}"
        assert "runtime error" not in done.stderr, done.stderr
        fields: dict[str, list[str]] = {}
        line = None
        for text in done.stdout.splitlines():
            if text.startswith("line: "):
                line = text[len("line: ") :]
                continue
            if text.startswith("prop "):
                name, _, rest = text[len("prop ") :].partition(" ")
                fields[f"prop {name}"] = [rest]
                continue
            key, _, value = text.partition(" ")
            fields.setdefault(key, []).append(value)
        return Result(fields, line)


class Result:
    def __init__(self, fields: dict[str, list[str]], line: str | None) -> None:
        self.fields = fields
        self.line = line

    def one(self, key: str) -> str:
        return self.fields[key][0]

    def banks(self) -> list[tuple[int, int]]:
        """(state, generation) of the two banks of the loader's copy, bank 0 first."""
        found = []
        for text in self.fields["bank"]:
            index, state, generation = text.split()
            assert int(index) == len(found), text
            found.append((int(state), int(generation)))
        assert len(found) == 2
        return found

    def prop(self, name: str) -> tuple[int, str]:
        length, _, hexdigest = self.one(f"prop {name}").partition(" ")
        assert length.startswith("len=")
        return int(length[4:]), hexdigest

    def __repr__(self) -> str:
        return f"Result({self.fields}, line={self.line!r})"


# --- The reference, in Python: xnu's readers ---------------------------------------------------


def xnu_version(bank: bytes) -> str | None:
    """``validateNVRAMVersion()``: the CHRP version whose header name and checksum fit."""
    header = bank[:CHRP_HEADER_SIZE]
    for version, name in (("chrp-v1", b"nvram"), ("chrp-v2", b"2nvram")):
        if header[4 : 4 + len(name)] == name and xnu_chrp_checksum(header) == header[1]:
            return version
    return None


def xnu_adler32(bank: bytes) -> int:
    low, high = 1, 0
    for index, byte in enumerate(bank[20:]):
        if index % 5000 == 0:
            low %= 65521
            high %= 65521
        low += byte
        high += low
    return ((high % 65521) << 16) | (low % 65521)


def model_state(bank: bytes) -> int:
    """What a bank is by xnu's readers: the header, then the Adler-32 the kernel panics on."""
    if xnu_version(bank) != "chrp-v2":
        return BLANK
    return VALID if xnu_adler32(bank) == struct.unpack_from("<I", bank, 16)[0] else TORN


def model_newest(banks: bytes) -> int:
    """``findCurrentBank()``: the last valid bank whose generation is not below any seen."""
    found, last = -1, 0
    for index in range(2):
        bank = banks[index * BANK : (index + 1) * BANK]
        if model_state(bank) == VALID:
            generation = struct.unpack_from("<I", bank, 20)[0]
            if generation >= last:
                found, last = index, generation
    return found


def size_of(root_line: str) -> int:
    """The size in a "root ... 0xstart+0xsize" line; the start is wherever malloc put it."""
    assert root_line != "none"
    return int(root_line.split("+")[1], 16)


def bank(generation: int, fill: int = 0, variables: bytes = b"") -> bytes:
    """A bank as xnu's ``serializeVariables()`` leaves one, of the format 2."""
    data = bytearray(empty_bank())
    data[0x30 : 0x30 + len(variables)] = variables
    for index in range(0x30, BANK):
        data[index] = fill if index >= 0x30 + len(variables) else data[index]
    struct.pack_into("<I", data, 20, generation)
    struct.pack_into("<I", data, 16, zlib.adler32(bytes(data[20:])))
    assert model_state(bytes(data)) == VALID
    return bytes(data)


def torn(fresh: bytes, old: bytes, sectors: int) -> bytes:
    """A write of ``fresh`` over ``old`` that stopped after ``sectors`` sectors."""
    return fresh[: sectors * 512] + old[sectors * 512 :]


def expected_after_load(file: bytes) -> tuple[list[tuple[int, int]], int]:
    """What the loader must keep of a file: whole banks as they are, a torn one blanked, and
    the current bank by ``findCurrentBank()``."""
    newest = model_newest(file)
    kept = []
    for index in range(2):
        this = file[index * BANK : (index + 1) * BANK]
        kept.append(
            (VALID, struct.unpack_from("<I", this, 20)[0])
            if model_state(this) == VALID
            else (BLANK, 0)
        )
    return kept, max(newest, 0)


# --- The loader's line and the tree ------------------------------------------------------------


LINE_FROM_DISK = re.compile(r"nvram: {3}from the disk, bank ([01]), generation (\d+)\n?")


def test_the_loader_file_is_linked_and_takes_the_file_off_the_region() -> None:
    """Where the loader does it: in main.c, right after the firmware's region is read, before
    the MMU is turned on and before anything looks behind the payload; and in boot.c, in one
    place, when the ADT is built."""
    makefile = (ROOT / "bootloader" / "Makefile").read_text()
    assert "src/nvram.c" in makefile
    main = (ROOT / "bootloader" / "src" / "main.c").read_text()
    boot = (ROOT / "bootloader" / "src" / "boot.c").read_text()
    at_load = main.index("nvram_state = nvram_load(initrd.start, &initrd.size, &nvram);")
    at_mmu = main.index("mmu_enable(")
    at_root = main.index("fdt_initrd_root(")
    assert main.index("fdt_initrd(&fdt, &initrd)") < at_load < at_mmu < at_root
    # the region is made shorter at once: everything after sees a payload alone
    assert "region_size = initrd.size;" in main[at_load:at_mmu]
    assert main.count("nvram_adt(") == 0 and boot.count("nvram_adt(") == 1
    # the loader keeps its own copy, outside the region that is unpacked over and copied onto
    nvram_c = (ROOT / "bootloader" / "src" / "nvram.c").read_text()
    assert "struct nvram_file nvram;" in nvram_c


# --- The file at the end of the region ----------------------------------------------------------


def test_a_new_file_behind_the_payload_is_taken_and_the_root_it_was_is_gone(driver: Driver) -> None:
    """Without the loader's take-off, the 32 KiB behind the payload is a "root image" for
    fdt_initrd_root(): taken off, the region is the payload's alone, exactly as before the
    file existed."""
    file = nvram_file()
    region = PAYLOAD + file
    found = driver.run(region, len(PAYLOAD), 0)
    assert found.one("has-file") == "1"
    assert found.one("root-before") != "none"
    assert found.one("load") == "1"
    assert found.one("region") == found.one("trimmed") == f"0x{len(PAYLOAD):x}"
    assert found.one("root-after") == "none"
    assert found.line == "nvram:   from the disk, bank 0, generation 1"
    assert found.banks() == [(VALID, 1), (BLANK, 0)]
    assert found.one("current") == "0"
    assert found.one("same-as-driver") == "1"


def test_a_payload_alone_works_as_before(driver: Driver) -> None:
    """No file behind the payload: nothing is read, nothing changes, and the line says so."""
    found = driver.run(PAYLOAD, len(PAYLOAD), 0)
    assert found.one("has-file") == "0"
    assert found.one("load") == "0"
    assert found.one("region") == f"0x{len(PAYLOAD):x}"
    assert found.one("root-before") == found.one("root-after") == "none"
    assert found.line == "nvram:   empty (no file)"
    assert found.banks() == [(BLANK, 0), (BLANK, 0)]
    assert "same-as-driver" not in found.fields

    # ... with a root image behind it, as the card boots: the root is still handed over,
    # at the same place and of the same size, with or without the file after it.
    root = bytes(range(256)) * 300
    gap = (-len(PAYLOAD)) % 0x4000
    alone = driver.run(PAYLOAD + bytes(gap) + root, len(PAYLOAD), 0)
    assert alone.one("root-before") == alone.one("root-after") != "none"
    assert alone.one("load") == "0"
    with_file = driver.run(PAYLOAD + bytes(gap) + root + nvram_file(), len(PAYLOAD), 0)
    assert with_file.one("load") == "1"
    # the file passed for 32 KiB more root before the loader took it off
    assert size_of(with_file.one("root-before")) == len(root) + FILE
    assert size_of(with_file.one("root-after")) == size_of(alone.one("root-after")) == len(root)


@pytest.mark.parametrize("padding", [0, 1, 2, 3])
def test_the_firmware_may_pad_between_the_payload_and_the_file(
    driver: Driver, padding: int
) -> None:
    """The file is looked for at the very end of the region, so a padding of 0 to 3 bytes
    between the two changes nothing: the loader cuts the file, and what is left of the padding
    is below the 16 KiB boundary at which a root would begin."""
    file = nvram_file()
    found = driver.run(PAYLOAD + b"\xff" * padding + file, len(PAYLOAD), padding)
    assert found.one("has-file") == "1" and found.one("load") == "1"
    assert found.one("region") == f"0x{len(PAYLOAD) + padding:x}"
    # The payload of these tests is 16 KiB, a multiple of the boundary a root begins at:
    # the padding alone would pass for a root image.  It is taken off with the file.
    assert found.one("trimmed") == f"0x{len(PAYLOAD):x}"
    assert found.one("root-after") == "none"
    assert found.line == "nvram:   from the disk, bank 0, generation 1"


def test_a_root_image_behind_the_file_is_kept_whole(driver: Driver) -> None:
    """The padding is cut because it is less than a root; a root image behind where the file
    was is more, and is handed to the kernel as before, at its boundary and of its size."""
    root = bytes(range(256)) * 300  # 75 KiB: more than the 16 KiB a root begins at
    gap = (-len(PAYLOAD)) % 0x4000
    region = PAYLOAD + bytes(gap) + root + nvram_file()
    found = driver.run(region, len(PAYLOAD), 0)
    assert found.one("load") == "1"
    assert found.one("region") == f"0x{len(PAYLOAD) + gap + len(root):x}"
    assert found.one("trimmed") == found.one("region")
    assert size_of(found.one("root-after")) == len(root)


def test_a_file_is_looked_for_at_the_end_of_the_region_and_nowhere_else(driver: Driver) -> None:
    """The same 32 KiB one sector, or one file, before the end are not the file."""
    file = nvram_file()
    found = driver.run(PAYLOAD + file, len(PAYLOAD), 0)
    assert found.one("has-file-earlier") == "0 0"
    # A file with one sector of anything after it: not at the end any more.
    late = driver.run(PAYLOAD + file + bytes(512), len(PAYLOAD), 0)
    assert late.one("has-file") == "0" and late.one("load") == "0"
    assert late.line == "nvram:   empty (no file)"


@pytest.mark.parametrize(
    ("name", "file", "states", "current", "line"),
    [
        (
            "new: one empty bank, one blank",
            nvram_file(),
            [(VALID, 1), (BLANK, 0)],
            0,
            "bank 0, generation 1",
        ),
        (
            "two valid, the second newer",
            bank(5) + bank(9, 0x22),
            [(VALID, 5), (VALID, 9)],
            1,
            "bank 1, generation 9",
        ),
        (
            "two valid, the first newer",
            bank(9, 0x11) + bank(5),
            [(VALID, 9), (VALID, 5)],
            0,
            "bank 0, generation 9",
        ),
        (
            "two of one generation: the last wins",
            bank(7) + bank(7, 0x22),
            [(VALID, 7), (VALID, 7)],
            1,
            "bank 1, generation 7",
        ),
        (
            "the newer one torn: the whole one is taken",
            bank(4, 0x44) + torn(bank(5, 0x55), bank(3, 0x33), 20),
            [(VALID, 4), (BLANK, 0)],
            0,
            "bank 0, generation 4",
        ),
        (
            "the older one torn",
            torn(bank(3, 0x33), bank(2), 1) + bank(5, 0x55),
            [(BLANK, 0), (VALID, 5)],
            1,
            "bank 1, generation 5",
        ),
        (
            "both torn",
            torn(bank(3, 0x33), bank(2, 0x22), 3) + torn(bank(4, 0x44), bank(2, 0x22), 30),
            [(BLANK, 0), (BLANK, 0)],
            0,
            None,
        ),
        (
            "a generation above a thousand",
            bank(123456) + bank(7),
            [(VALID, 123456), (VALID, 7)],
            0,
            "bank 0, generation 123456",
        ),
        # findCurrentBank() compares the plain 32 bits: the bank at 0xffffffff stays the
        # current one when the other has come back to 0.  xnu's rule, wrong once in 2^32
        # saves, and the loader keeps to it because the kernel applies it again.
        (
            "the wrap: 0 against 0xffffffff, as xnu compares them",
            bank(0xFFFFFFFF) + bank(0, 0x22),
            [(VALID, 0xFFFFFFFF), (VALID, 0)],
            0,
            "bank 0, generation 4294967295",
        ),
    ],
)
def test_the_banks_of_the_file_as_xnu_reads_them(
    driver: Driver,
    name: str,
    file: bytes,
    states: list[tuple[int, int]],
    current: int,
    line: str | None,
) -> None:
    """Two valid banks and the newest wins; a torn newest bank; both torn; a blank second bank;
    the wrap of the generation.  The loader follows xnu's findCurrentBank(), which the model
    redoes, and blanks a torn bank: xnu picks the bank it overwrites next from the headers
    alone."""
    assert expected_after_load(file) == (states, current), name
    found = driver.run(PAYLOAD + file, len(PAYLOAD), 0)
    assert found.one("load") == ("2" if line is None else "1"), name
    assert found.banks() == states, name
    assert found.one("current") == str(current), name
    if line is None:
        assert found.line == "nvram:   empty (a file is there and no bank of it is whole)", name
    else:
        assert found.line == f"nvram:   from the disk, {line}", name
    if model_newest(file) >= 0:
        assert found.one("same-as-driver") == "1", name


@pytest.mark.parametrize("cut", range(0, 32))
def test_a_write_of_the_newer_bank_cut_at_any_sector_leaves_the_whole_one(
    driver: Driver, cut: int
) -> None:
    """The power goes while the newer bank is written: at each of the 32 sector boundaries of
    the bank the loader starts from the older whole one (or from the new one, whole), and
    never hands the kernel a bank whose Adler-32 is wrong, which it panics on."""
    older = bank(3, 0x33)
    file = bank(4, 0x44) + torn(bank(5, 0x55), older, cut)
    states, current = expected_after_load(file)
    assert states[1] == ((VALID, 5) if cut == 32 else (VALID, 3) if cut == 0 else (BLANK, 0))
    found = driver.run(PAYLOAD + file, len(PAYLOAD), 0)
    assert found.banks() == states and found.one("current") == str(current)
    for state, _ in found.banks():
        assert state in (VALID, BLANK)
    assert found.one("same-as-driver") == "1"


def test_what_is_not_the_file_is_left_alone(driver: Driver) -> None:
    """A region too short to hold a payload and the file, a file of another length at the end
    (one bank), and bytes at the end that are no header of a bank:
    none is nvram.bin, and the tree stays as it was packed."""
    one = empty_bank()
    for name, region, payload_bytes in [
        ("the file alone", one + bytes(BANK), 0),
        ("a payload and one bank", PAYLOAD + one, len(PAYLOAD)),
        (
            "a payload whose end is a bank of the format 1",
            PAYLOAD + bank(9, 1)[: BANK - 0x2000] + bytes(0x2000),
            len(PAYLOAD) + BANK,
        ),
        ("the end is 0xff", PAYLOAD + b"\xff" * FILE, len(PAYLOAD)),
        ("the end is 0x5a", PAYLOAD + b"\x5a" * FILE, len(PAYLOAD)),
    ]:
        found = driver.run(region, min(payload_bytes, len(region)), 0)
        assert found.one("load") == "0", name
        assert found.one("region") == f"0x{len(region):x}", name
        assert found.line == "nvram:   empty (no file)", name

    # The header of a bank with its checksum broken, or its name: not the file.
    broken = bytearray(nvram_file())
    broken[1] ^= 1
    assert driver.run(PAYLOAD + bytes(broken), len(PAYLOAD), 0).one("load") == "0"
    broken = bytearray(nvram_file())
    broken[5] = ord("x")
    assert driver.run(PAYLOAD + bytes(broken), len(PAYLOAD), 0).one("load") == "0"


@pytest.mark.parametrize("fill", [0x00, 0xFF, 0x5A])
@pytest.mark.parametrize("lost", [1, 8, 32])
def test_a_lost_header_never_keeps_the_board_from_starting(
    driver: Driver, lost: int, fill: int
) -> None:
    """On the board, a power cut in the write of the first bank took its first sectors, header
    and all: the file was not known, passed for a root image behind a compressed payload, and
    the loader stopped there at each start (2026-12-30)."""
    from tools.payload.lz4 import pack_container

    container = pack_container(PAYLOAD, pure_python=True)[0]
    gone = bytes([fill]) * (lost * 512)
    whole = [bank(20, 0x20), bank(21, 0x21)]
    for payload in (PAYLOAD, container):
        for torn_one in (0, 1):
            banks = list(whole)
            banks[torn_one] = gone + banks[torn_one][len(gone) :]
            found = driver.run(payload + b"\0" + b"".join(banks), len(payload), 1)
            assert found.one("load") == "1"
            assert found.one("trimmed") == f"0x{len(payload):x}"
            assert found.one("root-after") == "none"
            left = 1 - torn_one
            assert found.banks()[left] == (VALID, 20 + left)
            assert found.banks()[torn_one] == (BLANK, 0)
            assert found.one("current") == str(left)
            assert found.one("same-as-driver") == "1"
        # both headers lost: the file is not known, there is no NVRAM, and the start goes on
        both = b"".join(gone + b[len(gone) :] for b in whole)
        found = driver.run(payload + b"\0\0" + both, len(payload), 2)
        assert found.one("load") == "0"
        assert found.one("root-before") != "none"
        assert found.one("trimmed") == f"0x{len(payload):x}"
        assert found.one("root-after") == "none"


def test_a_bank_whose_adler_is_wrong_is_never_given_whole(driver: Driver) -> None:
    """The signature of the header is right and the data was changed: xnu would panic
    (unserializeImage()).  The loader sees it torn, wherever the change is."""
    for at in (0x30, 0x2000, BANK - 1):
        file = bytearray(nvram_file())
        file[at] ^= 0x80
        found = driver.run(PAYLOAD + bytes(file), len(PAYLOAD), 0)
        assert found.one("load") == "2", at
        assert found.banks() == [(BLANK, 0), (BLANK, 0)], at
        assert found.one("same-as-driver") == "1" or model_newest(bytes(file)) < 0, at
    # The same, with a whole bank behind: that one is taken, and the broken one blanked.
    broken = bytearray(empty_bank())
    broken[0x30] ^= 0x80
    assert model_state(bytes(broken)) == TORN
    found = driver.run(PAYLOAD + bytes(broken) + bank(2, 0x22), len(PAYLOAD), 0)
    assert found.one("load") == "1"
    assert found.banks() == [(BLANK, 0), (VALID, 2)] and found.one("current") == "1"
    assert found.one("same-as-driver") == "1"


# --- Into the tree ------------------------------------------------------------------------------


def packed_tree() -> bytes:
    return build_adt(PI5)


def test_the_banks_go_into_the_three_properties_of_chosen(driver: Driver) -> None:
    """nvram-proxy-data is the current bank, nvram-current-bank its number, dtv-nvram-banks
    both: in place, each of its size; nothing else in the node changes."""
    tree = packed_tree()
    before = read_prop(tree, "/chosen", "nvram-proxy-data")
    variables = b"SystemAudioVolume=7\0ldm=true\0"
    file = bank(4, 0x44) + bank(9, 0x55, variables)
    found = driver.run(PAYLOAD + file, len(PAYLOAD), 0, tree)
    assert found.one("adt-written") == "1"
    length, proxy = found.prop("nvram-proxy-data")
    assert length == BANK and proxy == file[BANK : BANK + 16].hex() + "..."
    assert found.prop("nvram-current-bank") == (4, "01000000")
    length, banks = found.prop("dtv-nvram-banks")
    assert length == FILE and banks == file[:16].hex() + "..."
    # the rest of the NVRAM of /chosen is as it was packed
    for name, value in (
        ("nvram-bank-size", u32(0x4000)),
        ("nvram-bank-count", u32(2)),
        ("nvram-total-size", u32(0x8000)),
    ):
        length, hexdigest = found.prop(name)
        assert (length, bytes.fromhex(hexdigest)) == (4, value)
    assert before == empty_bank()  # what the packer wrote, replaced in the loader's copy only


def test_without_a_whole_bank_or_the_property_the_tree_stays_as_packed(driver: Driver) -> None:
    """No valid bank, or an ADT without dtv-nvram-banks (one packed before the file existed):
    nothing is written, and the kernel starts with the empty bank it was packed with."""
    tree = packed_tree()
    packed = empty_bank()[:16].hex() + "..."
    none = driver.run(PAYLOAD, len(PAYLOAD), 0, tree)
    assert none.one("adt-written") == "0"
    assert none.prop("nvram-proxy-data") == (BANK, packed)
    assert none.prop("nvram-current-bank") == (4, "00000000")
    assert none.prop("dtv-nvram-banks") == (FILE, packed)

    both_torn = driver.run(
        PAYLOAD + torn(bank(3, 0x33), bank(2, 0x22), 3) + torn(bank(4, 0x44), bank(2, 0x22), 30),
        len(PAYLOAD),
        0,
        tree,
    )
    assert both_torn.one("adt-written") == "0"
    assert both_torn.prop("nvram-proxy-data")[1] == packed
    assert both_torn.prop("nvram-current-bank") == (4, "00000000")

    # A tree packed without the property of the driver: it is left whole, with a file or
    # without one.
    without = packed_tree().replace(b"dtv-nvram-banks", b"dtv-nvram-bankx")
    assert read_prop(without, "/chosen", BANKS_PROP) is None
    old = driver.run(PAYLOAD + nvram_file(), len(PAYLOAD), 0, without)
    assert old.one("adt-written") == "0"
    assert old.one("prop dtv-nvram-banks").endswith("absent")
    assert old.prop("nvram-proxy-data")[1] == packed
    assert old.prop("nvram-current-bank") == (4, "00000000")


def test_what_the_loader_copied_does_not_depend_on_the_region(driver: Driver) -> None:
    """The banks are copied into the loader's own memory before the MMU is turned on; the
    region is then unpacked over and the kernel copied, and the copy is read when the ADT is
    built.  The driver overwrites the whole region before it reads the copy again."""
    file = bank(4, 0x44) + bank(9, 0x55)
    found = driver.run(PAYLOAD + file, len(PAYLOAD), 0)
    assert found.one("kept") == "9 1"


def test_a_compressed_payload_with_the_file_behind_it(driver: Driver) -> None:
    """The LZ4 path refuses a root behind a compressed payload (main.c).  The file taken off,
    there is none to refuse: the decision is taken on the region as it is left, and it is the
    one taken for the container alone."""
    from tools.payload.lz4 import pack_container

    container, header, _ = pack_container(PAYLOAD, pure_python=True)
    assert container[:8] == b"DTVPLZ41"
    assert header.total_size == len(container)
    total = len(container)
    for padding in (0, 1, 2, 3):
        with_file = driver.run(container + b"\0" * padding + nvram_file(), total, padding)
        assert with_file.one("root-before") != "none"
        assert with_file.one("load") == "1" and with_file.one("region") == f"0x{total + padding:x}"
        assert with_file.one("root-after") == "none", padding
    alone = driver.run(container, total, 0)
    assert alone.one("root-after") == "none"
