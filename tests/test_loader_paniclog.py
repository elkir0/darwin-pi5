"""The loader's keeping of the panic log, on the host.

``bootloader/src/paniclog.c`` is built unchanged with ``tests/loader_paniclog_host.c``,
with ``fdt.c`` and ``adt.c`` and the address and undefined sanitizers. The two MiB the
loader keeps are a file of 2 MiB, the firmware's tree is a flattened device tree built
here (the builders of ``tests/test_loader_fdt.py``), and the ADT is the packer's own
(``tools.adt.adt``). No hardware, QEMU or bench is needed.

What is checked, in the order a start makes it true:

- the ADT of a payload can be told the panic log, and an older payload's cannot
  (``paniclog_adt_has``);
- the two MiB are RAM the firmware reserved nothing of (``fdt_paniclog_ram``): on a
  Raspberry Pi 5 of 2, 4, 8 or 16 GB, not on one of 1 GB, and not where the firmware
  keeps something;
- what the start has in RAM keeps the feature off, and never stops the start
  (``paniclog_prepare``): a root image, the payload, the tree, the picture, the log of
  the firmware's bootloader; and the pair the kernel withholds is sorted, and refused
  when the eight are taken;
- the copy (``paniclog_keep``): nothing without the magic, a MiB copied with the magic
  cleared, and nothing more at the start that follows;
- what the kernel and the driver are told (``paniclog_enable``, ``paniclog_name_copy``):
  the node is ``pram`` for XNU only once the RAM is kept, and the tree of an older
  loader never names it.

``DTV_LOADER_PANICLOG_DRIVER`` names a prebuilt driver to test instead of the one
compiled here.
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
from collections.abc import Iterator, Sequence
from pathlib import Path
from typing import NamedTuple

import pytest

from tests.test_loader_fdt import Node, build, cells, reg, strings
from tools.adt.adt import PANIC_LOG_SIZE, PI5, build_adt, read_prop

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "loader_paniclog_host.c"
CORE_SOURCE = ROOT / "bootloader" / "src" / "paniclog.c"
INCLUDES = ROOT / "bootloader" / "include"
DRIVER_OVERRIDE = "DTV_LOADER_PANICLOG_DRIVER"

# bootloader/include/paniclog.h.
BASE = 0x7FE00000
COPY = 0x7FF00000
SIZE = PANIC_LOG_SIZE
REGION = 2 * SIZE
MAGIC = 0x46554E4B
OFF, READY, KEPT = 0, 1, 2
# bootloader/include/fdt.h: what became of the window.
NONE, WIDENED, NEAR_IMAGE, TOO_MANY = 0, 1, 2, 3
FDT_MAX_WITHHELD = 8
PAGE_16K = 0x4000
CLEARANCE = 0x4000000

# The board as its serial log shows it (logs/uart_20261228-173424.log): the loader at
# 0x80000, the kernel at 0x2f90000 with boot_args below 0x3a5c000, the compressed
# payload at 0x10000000 and the unpacked one behind it, the tree of the firmware, RAM to
# 4 GiB in two banks, and the hole between them as the one range withheld.
BENCH_BASE = 0x3000000
BENCH_IMAGE_END = 0x3A5C000
LOADER = (0x80000, 0x254000)
RAMDISK = (0x10000000, 0x14F6413)  # the compressed payload, as the firmware loaded it
PAYLOAD = (0x11600000, 0x4B94CB0)
DTB = (0x2EFEC100, 0x8000)
RAM_END = 0x100000000
HOLE = (0x3F400000, 0xC00000)

Region = tuple[int, int]


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def sanitizer_flags(cc: str, directory: Path) -> list[str]:
    """The sanitizer flags, when the compiler has a runtime that runs them."""
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    source = directory / "probe.c"
    source.write_text("int main(void)\n{\n\treturn 0;\n}\n")
    binary = directory / "probe"
    built = subprocess.run([cc, *flags, str(source), "-o", str(binary)], check=False)
    if built.returncode != 0:
        return []
    ran = subprocess.run([str(binary)], capture_output=True, check=False)
    return flags if ran.returncode == 0 else []


def compile_driver(binary: Path, directory: Path) -> None:
    cc = compiler()
    subprocess.run(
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
            str(DRIVER_SOURCE),
            str(CORE_SOURCE),
            str(ROOT / "bootloader" / "src" / "fdt.c"),
            str(ROOT / "bootloader" / "src" / "adt.c"),
            "-o",
            str(binary),
        ],
        check=True,
    )


class Plan(NamedTuple):
    """What ``plan`` answers: the status, the refusal, the status of the window,
    the ranges as the loader leaves them, whether a pair was taken for the two
    MiB, and the line the loader prints for it."""

    status: int
    refusal: str
    window: int
    ranges: list[Region]
    pair: int
    lines: str


class Driver:
    """The compiled core, run one tree, one start or one RAM at a time."""

    def __init__(self, binary: Path, directory: Path) -> None:
        self.binary = binary
        self.directory = directory

    def run(self, *args: str) -> str:
        result = subprocess.run(
            [str(self.binary), *args], capture_output=True, text=True, timeout=10, check=False
        )
        assert result.returncode == 0, f"exit {result.returncode}: {result.stderr}"
        return result.stdout.replace("\r\n", "\n")

    def has(self, adt: bytes) -> tuple[int, str]:
        """Whether the ADT can be told the panic log, and what is missing."""
        path = self.directory / "tree.adt"
        path.write_bytes(adt)
        found = re.fullmatch(r"has: ([01])(?:: (.*))?\n", self.run("has", str(path)))
        assert found is not None
        return int(found[1]), found[2] or ""

    def ram(self, tree: bytes) -> tuple[int, str]:
        """Whether the two MiB are RAM the firmware reserved nothing of, and why not."""
        path = self.directory / "tree.dtb"
        path.write_bytes(tree)
        found = re.fullmatch(r"ram: ([01])(?:: (.*))?\n", self.run("ram", str(path)))
        assert found is not None
        return int(found[1]), found[2] or ""

    def plan(self, tree: bytes, facts: Facts) -> Plan:
        """What the loader decides for a start."""
        path = self.directory / "tree.dtb"
        path.write_bytes(tree)
        boot = self.directory / "boot.txt"
        boot.write_text(facts.text())
        text = self.run("plan", str(path), str(boot))
        head, *lines = text.splitlines()
        found = re.fullmatch(r"paniclog: (\d): (.*)", head)
        assert found is not None, text
        pair = int(re.fullmatch(r"pair: ([01])", lines[0])[1])
        window = int(re.fullmatch(r"status: (\d+)", lines[1])[1])
        count = int(re.fullmatch(r"count: (\d+)", lines[2])[1])
        poison = "beyond: 0xffffffffffffffff+0xffffffffffffffff"
        kept = [
            (int(m[1], 16), int(m[2], 16))
            for m in (
                re.fullmatch(r"range: (0x[0-9a-f]+)\+(0x[0-9a-f]+)", line)
                for line in lines[3 : 3 + count]
            )
            if m is not None
        ]
        assert len(kept) == count, text
        # The pairs beyond the count are poisoned before the call: one that was read,
        # or written, shows. The driver prints every pair of the eight.
        rest = lines[3 + count :]
        assert rest[: Facts.RANGES - count] == [poison] * (Facts.RANGES - count), text
        return Plan(
            int(found[1]),
            found[2],
            window,
            kept,
            pair,
            "\n".join(rest[Facts.RANGES - count :]) + "\n",
        )

    def keep(self, ram: bytes) -> tuple[int, bytes]:
        """``paniclog_keep`` on the two MiB: whether a log was kept, and the RAM as it
        is left."""
        path = self.directory / "ram.bin"
        path.write_bytes(ram)
        ran = subprocess.run([str(self.binary), "keep", str(path)], capture_output=True, check=True)
        report, separator, left = ran.stdout.partition(b"\nram:\n")
        assert separator and re.fullmatch(rb"kept: [01]", report), ran.stdout
        assert len(left) == REGION, len(left)
        return int(report[-1:]), left

    def record(self, adt: bytes) -> tuple[int, int, bytes]:
        """``paniclog_enable`` and ``paniclog_name_copy``: what they answer, and the
        tree as it is left."""
        path = self.directory / "tree.adt"
        path.write_bytes(adt)
        ran = subprocess.run(
            [str(self.binary), "record", str(path)], capture_output=True, check=True
        )
        report, separator, tree = ran.stdout.partition(b"tree:\n")
        assert separator, ran.stdout
        found = re.fullmatch(rb"enable: ([01])\nnamed: ([01])\n", report)
        assert found is not None, report
        return int(found[1]), int(found[2]), tree


@pytest.fixture(scope="session")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Iterator[Driver]:
    directory = tmp_path_factory.mktemp("loader-paniclog")
    binary = os.environ.get(DRIVER_OVERRIDE)
    if binary is None:
        path = directory / "loader_paniclog_host"
        compile_driver(path, directory)
        binary = str(path)
    yield Driver(Path(binary), directory)


# --- What a start has ---


class Facts:
    """What a start has in RAM, as ``boot.txt`` says it. The defaults are the board's:
    nothing of the start in the two MiB, and the hole between the banks as the one range
    the kernel withholds in a widened window."""

    RANGES = 8

    def __init__(self) -> None:
        self.loader = LOADER
        self.base = BENCH_BASE
        self.image_end = BENCH_IMAGE_END
        self.ram_end = RAM_END
        self.payload = PAYLOAD
        self.dtb = DTB
        self.root: Region | None = None
        self.ramdisk: Region | None = RAMDISK
        self.fb: Region | None = None
        self.window = (WIDENED, [HOLE])

    def text(self) -> str:
        root = self.root or (0, 0)
        ramdisk = self.ramdisk or (0, 0)
        fb = self.fb or (0, 0)
        lines = [
            f"loader_start {self.loader[0]:#x}",
            f"loader_end {self.loader[1]:#x}",
            f"base {self.base:#x}",
            f"image_end {self.image_end:#x}",
            f"ram_end {self.ram_end:#x}",
            f"payload_start {self.payload[0]:#x}",
            f"payload_size {self.payload[1]:#x}",
            f"dtb {self.dtb[0]:#x}",
            f"dtb_size {self.dtb[1]:#x}",
            f"root_start {root[0]:#x}",
            f"root_size {root[1]:#x}",
            f"ramdisk_start {ramdisk[0]:#x}",
            f"ramdisk_size {ramdisk[1]:#x}",
            f"fb_base {fb[0]:#x}",
            f"fb_bytes {fb[1]:#x}",
            f"withheld {self.window[0]} {len(self.window[1])}",
        ]
        lines += [f"range {start:#x} {size:#x}" for start, size in self.window[1]]
        return "\n".join(lines) + "\n"


def firmware_tree(
    banks: Sequence[Region],
    reserved: Sequence[Region] = (),
    reservations: Sequence[Region] = (),
    log: Region | None = None,
) -> bytes:
    """The firmware's tree, on the shape of the bench's (bench_tree of
    tests/test_loader_fdt.py), with its banks, its /reserved-memory children, its
    memory reservations and, when it names one, /chosen/log."""
    root = Node(
        "",
        {
            "#address-cells": cells(2),
            "#size-cells": cells(1),
            "model": strings("Raspberry Pi 5 Model B Rev 1.1"),
        },
    )
    # Two cells for a size, as the firmware's tree gives its banks: 16 GB does not fit one.
    root.add(
        Node(
            "memory@0",
            {
                "device_type": strings("memory"),
                "#address-cells": cells(2),
                "#size-cells": cells(2),
                "reg": reg(*banks, size_cells=2),
            },
        )
    )
    rmem = root.add(Node("reserved-memory", {"#address-cells": cells(2), "#size-cells": cells(2)}))
    for i, region in enumerate(reserved):
        rmem.add(Node(f"r{i}@{region[0]:x}", {"reg": reg(region, size_cells=2)}))
    if log is not None:
        root.add(Node("chosen", {"log": cells(log[0], log[1])}))
    return build(root, reservations=reservations)


def pi5_tree(gb: int, **changes: Sequence[Region] | Region | None) -> bytes:
    """The firmware's tree of a Raspberry Pi 5 of ``gb`` GB: a first bank that ends at
    0x3f400000 and the rest in the upper bank (docs/facts.md, the bench)."""
    banks: tuple[Region, ...]
    if gb == 1:
        banks = ((0x0, 0x3F400000),)
    else:
        assert gb in (2, 4, 8, 16)
        banks = ((0x0, 0x3F400000), (0x40000000, (gb - 1) * 0x40000000))
    return firmware_tree(banks, **changes)  # type: ignore[arg-type]


# --- The ADT of the payload ---


def adt() -> bytes:
    """The packer's tree for the board, as ``tools.payload pack --upper-bank`` makes it."""
    return build_adt(PI5, dram_base=BENCH_BASE, dram_size=0xFD070000, reserved_ranges=True)


def without(tree: bytes, path: str, *names: str) -> bytes:
    """The ADT with the properties ``names`` of the node at ``path`` removed and the
    node's count of properties adjusted: the tree of an older payload."""
    out = bytearray(tree)
    node_name = path.rsplit("/", 1)[-1].encode() + b"\0"
    node = out.index(b"name".ljust(32, b"\0") + struct.pack("<I", len(node_name)) + node_name) - 8
    (nprops,) = struct.unpack_from("<I", out, node)
    spans = []
    for name in names:
        at = out.index(name.encode().ljust(32, b"\0"), node)
        (length,) = struct.unpack_from("<I", out, at + 32)
        spans.append((at, at + 36 + length + (-length & 3)))
    for begin, end in sorted(spans, reverse=True):
        del out[begin:end]
    struct.pack_into("<I", out, node, nprops - len(spans))
    return bytes(out)


# --- paniclog_adt_has: whether the tree of the payload can be told ---


def test_the_packer_s_tree_can_be_told(driver: Driver) -> None:
    assert driver.has(adt()) == (1, "")


@pytest.mark.parametrize(
    ("path", "name", "why"),
    [
        ("/chosen", "dtv-panic-log", "the payload carries no /chosen/dtv-panic-log"),
        ("/PRAM", "reg", "the payload carries no /PRAM/reg of 16 bytes"),
    ],
)
def test_an_older_payload_s_tree_cannot(driver: Driver, path: str, name: str, why: str) -> None:
    """The tree of a payload packed before the panic log: nothing is told, and the line
    of the serial port names what is missing."""
    assert driver.has(without(adt(), path, name)) == (0, why)


def test_a_name_the_loader_cannot_rename_in_place_is_refused(driver: Driver) -> None:
    """A node is found by the text of its name, whatever its length; the loader writes
    the new name over the old bytes, so the old ones must be exactly as long. Here the
    property holds the name and two more bytes after its NUL."""
    tree = bytearray(adt())
    name = value_span(tree, "/PRAM", "name")
    assert tree[name.start : name.stop] == b"PRAM\0"
    # The property's length, five bytes, becomes seven: the two are taken from its
    # padding (a value of five is padded to eight).
    struct.pack_into("<I", tree, name.start - 4, 7)
    tree[name.start + 5 : name.start + 7] = b"xx"
    got, why = driver.has(bytes(tree))
    assert got == 0
    assert "named" in why


# --- fdt_paniclog_ram: RAM, and nothing of the firmware's in it ---


@pytest.mark.parametrize("gb", [2, 4, 8, 16])
def test_the_two_mib_are_ram_on_every_board_of_2_gb_and_more(driver: Driver, gb: int) -> None:
    assert driver.ram(pi5_tree(gb)) == (1, "")


def test_no_ram_there_on_a_board_of_1_gb(driver: Driver) -> None:
    assert driver.ram(pi5_tree(1)) == (0, "part of it is no RAM")


def test_no_ram_there_on_qemu_s_virt_of_512_mib(driver: Driver) -> None:
    """The virt machine with too little RAM for the two MiB: 0x40000000 to 0x60000000."""
    assert driver.ram(firmware_tree(((0x40000000, 0x20000000),))) == (0, "part of it is no RAM")
    # With 1 GiB they are RAM: the machine's RAM ends at 0x80000000.
    assert driver.ram(firmware_tree(((0x40000000, 0x40000000),))) == (1, "")


def test_a_tree_with_16_banks_is_refused(driver: Driver) -> None:
    """The reader keeps sixteen banks: a full list may hold more, and a bank it did not
    read may be the one that has no RAM in it."""
    banks = tuple((n * 0x40000000, 0x20000000) for n in range(16))
    assert driver.ram(firmware_tree(banks)) == (0, "the tree does not say all of its /memory banks")


def test_ram_there_on_qemu_s_virt_of_2_gib(driver: Driver) -> None:
    assert driver.ram(firmware_tree(((0x40000000, 0x80000000),))) == (1, "")


def test_the_two_mib_may_straddle_two_banks(driver: Driver) -> None:
    """Two banks that meet inside the region: each byte is in one of them."""
    assert driver.ram(firmware_tree(((0x0, COPY), (COPY, 0x100000000 - COPY)))) == (1, "")


def test_a_bank_that_ends_a_byte_short_is_no_ram(driver: Driver) -> None:
    assert driver.ram(firmware_tree(((0x0, REGION - 1),))) == (0, "part of it is no RAM")
    assert driver.ram(firmware_tree(((BASE + 1, 0x1000),))) == (0, "part of it is no RAM")


@pytest.mark.parametrize("where", ["reserved", "reservations"])
@pytest.mark.parametrize(
    "region",
    [
        pytest.param((BASE, REGION), id="covering"),
        pytest.param((BASE, 0x37), id="first-byte"),
        pytest.param((COPY, 0x1000), id="second-mib"),
        pytest.param((BASE - 0x1000, 0x1001), id="ending-inside"),
        pytest.param((0x7FD00000, 0x400000), id="around"),
    ],
)
def test_what_the_firmware_reserved_refuses(driver: Driver, where: str, region: Region) -> None:
    """A /reserved-memory child or a memory reservation that shares a byte with the two
    MiB, whatever the child says of itself."""
    tree = firmware_tree(
        ((0x0, 0x3F400000), (0x40000000, 0xC0000000)),
        reserved=(region,) if where == "reserved" else (),
        reservations=(region,) if where == "reservations" else (),
    )
    assert driver.ram(tree) == (0, "the firmware reserved part of it")


def test_what_the_firmware_reserved_elsewhere_is_nothing(driver: Driver) -> None:
    tree = pi5_tree(
        4, reserved=((0x0, 0x80000), (0x3FD233A0, 0x37)), reservations=((0x1000000, 0x1000),)
    )
    assert driver.ram(tree) == (1, "")


@pytest.mark.parametrize("tree", [b"", b"\0" * 40, b"not a device tree at all" * 100])
def test_without_a_tree_nothing_is_ram(driver: Driver, tree: bytes) -> None:
    assert driver.ram(tree) == (0, "no tree")


def test_a_tree_that_says_no_bank_is_refused(driver: Driver) -> None:
    assert driver.ram(build(Node("", {}))) == (0, "the tree has no /memory bank")


# --- paniclog_prepare: what the start has in RAM ---


def test_the_board_keeps_the_two_mib_and_the_kernel_withholds_them(driver: Driver) -> None:
    """The bench as its log shows it: the hole between the banks is withheld, and the two
    MiB come after it. The window stays widened."""
    got = driver.plan(pi5_tree(4), Facts())
    assert (got.status, got.refusal, got.window) == (READY, "", WIDENED)
    assert got.ranges == [HOLE, (BASE, REGION)]
    assert got.pair == 1


def test_nothing_of_the_start_in_the_two_mib_is_the_common_case(driver: Driver) -> None:
    """A RAM root far below, a picture in the hole, a log of the bootloader above the
    first bank: none shares a byte with the two MiB."""
    facts = Facts()
    facts.root = (0x11600000 + PAYLOAD[1], 0x10000000)
    facts.fb = (0x3F400000, 7680 * 1080)
    got = driver.plan(pi5_tree(4, log=(0x3FF23000, 0x80000)), facts)
    assert (got.status, got.ranges) == (READY, [HOLE, (BASE, REGION)])


@pytest.mark.parametrize(
    "before",
    [
        pytest.param([], id="none"),
        pytest.param([HOLE], id="the-hole"),
        pytest.param([HOLE, (0x60000000, 0x4000), (0x7FD00000, PAGE_16K)], id="three-below"),
        pytest.param([(0x7FFFFFFF, 1)], id="the-byte-before"),
        pytest.param([HOLE, (BASE + REGION, 0x1000), (0x90000000, 0x1000)], id="two-above"),
        pytest.param([HOLE, (BASE + REGION - 1, 1)], id="the-byte-after"),
    ],
)
def test_the_pair_goes_among_the_others_sorted_by_start(
    driver: Driver, before: list[Region]
) -> None:
    """The ranges the kernel withholds are sorted by start (fdt_withheld), and the panic
    log's stands where its address puts it: after what starts below it, before what
    starts above, whoever of them ends nearest."""
    facts = Facts()
    facts.window = (WIDENED, before)
    got = driver.plan(pi5_tree(4), facts)
    assert got.status == READY
    assert got.ranges == sorted([*before, (BASE, REGION)])
    assert [start for start, _ in got.ranges] == sorted(start for start, _ in got.ranges)


def test_seven_pairs_taken_leave_one_for_the_panic_log(driver: Driver) -> None:
    """Seven ranges withheld: the eighth is the panic log's, among them by its start."""
    taken = [(0x40000000 + 0x10000000 * n, PAGE_16K) for n in range(7)]
    facts = Facts()
    facts.window = (WIDENED, taken)
    got = driver.plan(pi5_tree(4), facts)
    assert got.status == READY
    assert sorted(got.ranges) == sorted([*taken, (BASE, REGION)])
    assert got.ranges == sorted(got.ranges)


def test_eight_pairs_taken_refuse_it(driver: Driver) -> None:
    """The root image takes its pair first (boot.c); when the eight are taken the panic
    log goes without, and the ranges are as they were."""
    taken = [(0x40000000 + 0x0C000000 * n, PAGE_16K) for n in range(8)]
    facts = Facts()
    facts.window = (WIDENED, taken)
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.refusal) == (OFF, "no free pair in /chosen/reserved-ranges")
    assert (got.window, got.ranges) == (WIDENED, taken)


def test_the_pairs_beyond_a_refusal_are_as_they_were(driver: Driver) -> None:
    """A refusal writes nothing in the ranges: not the count, not a pair."""
    facts = Facts()
    facts.root = (BASE, REGION)
    facts.window = (WIDENED, [HOLE, (0x90000000, 0x4000)])
    got = driver.plan(pi5_tree(4), facts)
    assert got.status == OFF
    assert (got.window, got.ranges) == (WIDENED, [HOLE, (0x90000000, 0x4000)])


def test_a_window_that_ends_below_needs_no_pair(driver: Driver) -> None:
    """The window of the kernel ends below the two MiB (the first bank alone, as a
    Raspberry Pi 5 has when its upper bank was refused or not asked for): the kernel never
    hands those pages out, and no pair is needed. The window stays as it was."""
    facts = Facts()
    facts.window = (NONE, [])
    facts.ram_end = 0x3F400000
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.window, got.ranges) == (READY, NONE, [])


def test_one_bank_whose_window_was_not_widened_still_withholds_them(driver: Driver) -> None:
    """QEMU's virt machine with a payload packed with --upper-bank (seen under QEMU on
    2026-12-30): one bank, so there is no upper bank to widen to and the status is NONE,
    but the window covers the two MiB and the payload carries the property. The kernel
    withholds whatever pairs the handoff writes, whatever became of the window (as the
    root image's pair, bootloader/src/boot.c): so the pair is taken, and the two MiB are
    kept."""
    facts = Facts()
    facts.loader = (0x40080000, 0x40254000)
    facts.base = 0x43000000
    facts.image_end = 0x44A5C000
    facts.ram_end = 0xC0000000
    facts.payload = (0x48000000, 0x7AC0)
    facts.dtb = (0x47FF8000, 0x8000)
    facts.ramdisk = (0x48000000, 0x7AC0)
    facts.root = None
    facts.window = (NONE, [])
    got = driver.plan(firmware_tree(((0x40000000, 0x80000000),)), facts)
    assert (got.status, got.refusal, got.window) == (READY, "", NONE)
    assert got.ranges == [(BASE, REGION)]


@pytest.mark.parametrize("refused", [NEAR_IMAGE, TOO_MANY], ids=["near-image", "too-many"])
def test_a_refused_window_changes_nothing_for_the_two_mib(driver: Driver, refused: int) -> None:
    """The widening of the window was refused (a range too close to the image, or more
    than eight): the kernel keeps today's window. The two MiB are none of that: on the
    Pi 5 today's window ends at the top of the first bank, below them, and no pair is
    needed; on a machine of one bank today's window reaches them, and the pair is taken
    beside the refusal, as the root image's is. The kernel withholds whatever pairs the
    handoff writes (bootloader/src/boot.c), and nothing it was not told of is given
    out."""
    facts = Facts()
    facts.window = (refused, [])
    # The Pi 5: the window stays today's, the top of the first bank.
    facts.ram_end = 0x3F400000
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.refusal, got.window, got.ranges) == (READY, "", refused, [])
    # A machine of one bank: today's window is the whole of its RAM.
    facts.ram_end = 0xC0000000
    got = driver.plan(firmware_tree(((0x40000000, 0x80000000),)), facts)
    assert (got.status, got.window, got.ranges) == (READY, refused, [(BASE, REGION)])
    # With the window at 4 GiB, as a widened one of the Pi 5 would be, the pair is
    # taken the same whatever the status.
    facts.ram_end = RAM_END
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.window, got.ranges) == (READY, refused, [(BASE, REGION)])


def test_a_refused_window_whose_table_is_full_refuses_them(driver: Driver) -> None:
    """A range too close to the image is refused with that one range in the table, where
    the caller may find it: with the table full, the panic log goes without, and the
    range that was refused stays there."""
    facts = Facts()
    facts.window = (NEAR_IMAGE, [(BASE + REGION, 0x4000)] * FDT_MAX_WITHHELD)
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.refusal) == (OFF, "no free pair in /chosen/reserved-ranges")
    assert (got.window, got.ranges) == (NEAR_IMAGE, [(BASE + REGION, 0x4000)] * FDT_MAX_WITHHELD)


def test_a_window_that_ends_inside_withholds_what_it_covers(driver: Driver) -> None:
    """The window of the kernel ends in the second MiB: it withholds up to there, and the
    page the end lies in with it (patches/0039)."""
    facts = Facts()
    facts.ram_end = COPY + 0x1234
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.ranges) == (READY, [HOLE, (BASE, COPY + 0x1234 - BASE)])


def test_a_window_that_ends_at_the_first_byte_needs_no_pair(driver: Driver) -> None:
    facts = Facts()
    facts.ram_end = BASE
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.ranges) == (READY, [HOLE])


@pytest.mark.parametrize(
    ("what", "region", "why"),
    [
        pytest.param(
            "loader", (BASE - 0x1000, BASE + 0x1000), "the loader is in the RAM of it", id="loader"
        ),
        pytest.param(
            "image", (BASE + 0x1000, 0), "the kernel's image is in the RAM of it", id="image"
        ),
        pytest.param(
            "payload",
            (COPY - 0x1000, 0x2000),
            "something of this start is in the RAM of it",
            id="payload",
        ),
        pytest.param(
            "dtb",
            (BASE + REGION - 0x100, 0x200),
            "something of this start is in the RAM of it",
            id="dtb",
        ),
        pytest.param(
            "root",
            (0x7C000000, 0x5000000),
            "something of this start is in the RAM of it",
            id="root",
        ),
        pytest.param(
            "ramdisk",
            (0x7F000000, 0x2000000),
            "the ramdisk of the firmware is in the RAM of it",
            id="ramdisk",
        ),
    ],
)
def test_nothing_of_the_start_may_stand_in_the_two_mib(
    driver: Driver, what: str, region: Region, why: str
) -> None:
    facts = Facts()
    if what == "loader":
        facts.loader = region
    elif what == "image":
        facts.image_end = region[0]
    elif what == "payload":
        facts.payload = region
    elif what == "dtb":
        facts.dtb = region
    elif what == "ramdisk":
        facts.ramdisk = region
    else:
        facts.root = region
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.refusal) == (OFF, why)
    assert (got.window, got.ranges) == (WIDENED, [HOLE])


def test_the_ramdisk_of_the_bench_leaves_them_alone(driver: Driver) -> None:
    """The container the firmware loaded over the network, at 0x10000000: far below the two
    MiB, which are kept."""
    got = driver.plan(pi5_tree(4), Facts())
    assert got.status == READY and got.ranges == [HOLE, (BASE, REGION)]


def test_the_picture_of_the_firmware_refuses(driver: Driver) -> None:
    facts = Facts()
    facts.fb = (COPY - 0x1000, 0x2000)
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.refusal) == (OFF, "the framebuffer is in the RAM of it")
    assert got.ranges == [HOLE]


def test_the_log_of_the_firmware_s_bootloader_refuses(driver: Driver) -> None:
    got = driver.plan(pi5_tree(4, log=(COPY - 0x1000, 0x2000)), Facts())
    assert (got.status, got.refusal) == (
        OFF,
        "the log of the firmware's bootloader is in the RAM of it",
    )
    assert got.ranges == [HOLE]


def test_a_log_of_the_bootloader_elsewhere_is_nothing(driver: Driver) -> None:
    assert driver.plan(pi5_tree(4, log=(0x3FF23000, 0x80000)), Facts()).status == READY


def test_within_the_clearance_of_the_image_is_refused(driver: Driver) -> None:
    """XNU's first allocations come up from image_end in one piece: a range that starts
    less than the clearance above it would be among them."""
    facts = Facts()
    facts.image_end = BASE - CLEARANCE + PAGE_16K
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.refusal) == (
        OFF,
        "the RAM of it is within the clearance of the kernel's image",
    )
    assert got.ranges == [HOLE]


def test_at_the_clearance_the_pair_is_taken(driver: Driver) -> None:
    for image_end in (BASE - CLEARANCE, BASE - CLEARANCE - PAGE_16K):
        facts = Facts()
        facts.image_end = image_end
        assert driver.plan(pi5_tree(4), facts).status == READY


def test_no_ram_there_keeps_nothing(driver: Driver) -> None:
    """The board of 1 GB: one line, and the start goes on."""
    got = driver.plan(pi5_tree(1), Facts())
    assert (got.status, got.refusal) == (OFF, "part of it is no RAM")
    assert got.ranges == [HOLE]


# --- The lines the loader prints -------------------------------------------------------------


def test_the_line_of_a_start_without_a_panic(driver: Driver) -> None:
    """One line says that the RAM is kept and the kernel withholds it: the lines of
    fdt_withheld_report say nothing of a pair taken in a window that was not widened,
    and the kernel writes its log there from this start on."""
    got = driver.plan(pi5_tree(4), Facts())
    assert (
        got.lines
        == "paniclog: RAM kept 0x000000007fe00000+0x0000000000200000, withheld from the kernel\n"
    )
    # A machine of one bank, seen under QEMU on 2026-12-30: the same line.
    facts = Facts()
    facts.window = (NONE, [])
    facts.ram_end = 0xC0000000
    assert driver.plan(firmware_tree(((0x40000000, 0x80000000),)), facts).lines == got.lines


def test_the_line_of_ram_above_the_kernel_s_window(driver: Driver) -> None:
    """No pair was needed: the line says where the RAM stands."""
    facts = Facts()
    facts.window = (NONE, [])
    facts.ram_end = 0x3F400000
    got = driver.plan(pi5_tree(4), facts)
    assert (got.status, got.pair) == (READY, 0)
    assert (
        got.lines
        == "paniclog: RAM kept 0x000000007fe00000+0x0000000000200000, above the kernel's window\n"
    )


@pytest.mark.parametrize(
    ("gb", "why"),
    [
        pytest.param(1, "part of it is no RAM", id="no-ram"),
        pytest.param(4, "no free pair in /chosen/reserved-ranges", id="no-pair"),
    ],
)
def test_the_line_of_a_refusal(driver: Driver, gb: int, why: str) -> None:
    """A start that goes on without the panic log says why, once."""
    facts = Facts()
    if why == "no free pair in /chosen/reserved-ranges":
        facts.window = (WIDENED, [(0x50000000 + 0x1000000 * n, 0x4000) for n in range(8)])
    got = driver.plan(pi5_tree(gb), facts)
    assert (got.status, got.pair) == (OFF, 0)
    assert got.lines == f"paniclog: off: {why}\n"


def test_without_a_tree_the_start_goes_on(driver: Driver) -> None:
    got = driver.plan(b"", Facts())
    assert (got.status, got.refusal) == (OFF, "no tree")
    assert (got.ranges, got.pair) == ([HOLE], 0)
    assert got.lines == "paniclog: off: no tree\n"


# --- paniclog_keep: the copy ---


def two_mib(first: bytes = bytes(SIZE), copy: bytes = b"\xa5" * SIZE) -> bytes:
    """The two MiB as a start finds them: the kernel's, then the copy of the start
    before, which nothing has cleared."""
    return first.ljust(SIZE, b"\0")[:SIZE] + copy


def test_no_log_keeps_nothing(driver: Driver) -> None:
    """The kernel clears its MiB at its start: what is there begins with no magic."""
    # The magic is 0x46554e4b, "FUNK" to XNU: in memory, little-endian, the bytes K N U F.
    for first in (
        bytes(SIZE),
        b"FUNK",
        bytes([0x4B, 0x4E, 0x55, 0x4C]),
        bytes(SIZE - 4) + struct.pack("<I", MAGIC),
        b"\xa5" * SIZE,
    ):
        kept, left = driver.keep(two_mib(first))
        assert kept == 0
        assert left == two_mib(first)


def test_a_log_is_copied_and_its_magic_cleared(driver: Driver) -> None:
    log = (
        struct.pack("<IIIQ", MAGIC, 0x12345678, 8, 0) + b"panic(cpu 2 caller 0xfffffff00729a860)\n"
    )
    log = log.ljust(SIZE, b"\0")[:SIZE]
    kept, left = driver.keep(two_mib(log, b"\x5a" * SIZE))
    assert kept == 1
    assert left[:SIZE] == bytes(4) + log[4:]
    assert left[SIZE:] == log


def test_a_second_start_without_a_panic_keeps_nothing(driver: Driver) -> None:
    """The start after the one that copied: the kernel has cleared its MiB, and had it
    not, the magic is gone: nothing is copied twice, and the copy stays."""
    log = struct.pack("<I", MAGIC) + b"the panic of the start before".ljust(SIZE - 4, b"\0")
    _kept, left = driver.keep(two_mib(log))
    kept, again = driver.keep(two_mib(bytes(SIZE), left[SIZE:]))
    assert (kept, again) == (0, two_mib(bytes(SIZE), log))
    kept, again = driver.keep(left)
    assert (kept, again) == (0, left)


def test_a_log_of_the_full_size_is_copied_whole(driver: Driver) -> None:
    """A log written to the last byte of the MiB: every byte is in the copy, and no
    byte past the MiB is read."""
    log = struct.pack("<I", MAGIC) + bytes((n * 7 + 3) & 0xFF for n in range(SIZE - 4))
    kept, left = driver.keep(log + b"\0" * SIZE)
    assert kept == 1
    assert left == bytes(4) + log[4:] + log


# --- paniclog_enable and paniclog_name_copy: what the kernel and the driver are told ---


def value_span(tree: bytes, path: str, name: str) -> range:
    """The span of the value of the property in the tree."""
    node_name = path.rsplit("/", 1)[-1].encode() + b"\0"
    node = tree.index(b"name".ljust(32, b"\0") + struct.pack("<I", len(node_name)) + node_name) - 8
    at = tree.index(name.encode().ljust(32, b"\0"), node) + 36
    (length,) = struct.unpack_from("<I", tree, at - 4)
    return range(at, at + length)


def test_the_kernel_is_told_where_to_write(driver: Driver) -> None:
    """XNU reads /pram/reg (check_for_panic_log): the two MiB, and the node under the
    name it looks up."""
    enable, named, left = driver.record(adt())
    assert (enable, named) == (1, 1)
    assert read_prop(left, "/pram", "reg") == struct.pack("<QQ", BASE, SIZE)
    assert read_prop(left, "/chosen", "embedded-panic-log-size") == struct.pack("<I", SIZE)
    assert b"PRAM\0" not in left


def test_the_driver_is_told_where_the_copy_is(driver: Driver) -> None:
    _enable, _named, left = driver.record(adt())
    assert read_prop(left, "/chosen", "dtv-panic-log") == struct.pack("<QQ", COPY, SIZE)


def test_the_packed_tree_names_the_node_so_that_xnu_finds_nothing() -> None:
    """Under an older loader the tree is booted as it is packed: XNU's FindChild
    (pexpert/gen/device_tree.c) looks up "pram" by strcmp on the name property, finds
    nothing, and check_for_panic_log() returns before it maps a page."""
    tree = adt()
    assert read_prop(tree, "/PRAM", "reg") == bytes(16)
    assert read_prop(tree, "/pram", "name") is None
    assert read_prop(tree, "/chosen", "dtv-panic-log") == bytes(16)
    assert read_prop(tree, "/chosen", "embedded-panic-log-size") == struct.pack("<I", SIZE)


def test_nothing_moves_but_the_two_values_and_the_name(driver: Driver) -> None:
    """The loader writes in place: the sixteen bytes of each value and the four letters
    of the name, and no other byte of the tree."""
    tree = adt()
    _enable, _named, left = driver.record(tree)
    changed = {i for i in range(len(left)) if left[i] != tree[i]}
    name_at = tree.index(b"PRAM\0")
    # The values are written whole over the zero they were packed with: their non-zero
    # bytes are the ones that differ, four of the address and two of the size.
    copy_record = value_span(tree, "/chosen", "dtv-panic-log")
    pram_reg = value_span(tree, "/PRAM", "reg")
    written = struct.pack("<QQ", COPY, SIZE) + struct.pack("<QQ", BASE, SIZE)
    expected = {
        at for at, byte in zip([*copy_record, *pram_reg], written, strict=True) if byte != 0
    }
    assert changed == expected | set(range(name_at, name_at + 4))
    assert (left[name_at : name_at + 5], tree[name_at : name_at + 5]) == (b"pram\0", b"PRAM\0")


@pytest.mark.parametrize(
    ("path", "name"),
    [
        ("/chosen", "dtv-panic-log"),
        ("/PRAM", "reg"),
    ],
)
def test_a_missing_property_is_written_nowhere_and_the_rest_whole(
    driver: Driver, path: str, name: str
) -> None:
    """boot.c asks paniclog_adt_has first; were it not to, a property the tree lacks is
    written nowhere (not half of it), the rest is written whole, and the node is renamed
    only when its reg was: XNU would map a half-written address."""
    tree = without(adt(), path, name)
    enable, named, left = driver.record(tree)
    has_reg = read_prop(tree, "/PRAM", "reg") is not None
    assert enable == int(has_reg)
    assert named == int(read_prop(tree, "/chosen", "dtv-panic-log") is not None)
    assert (read_prop(left, "/pram", "reg") is not None) == has_reg
    # The property that is there is whole: the address and the size, both.
    if has_reg:
        assert read_prop(left, "/pram", "reg") == struct.pack("<QQ", BASE, SIZE)
    if named:
        assert read_prop(left, "/chosen", "dtv-panic-log") == struct.pack("<QQ", COPY, SIZE)
