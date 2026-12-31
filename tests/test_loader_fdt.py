"""The loader's device tree reader, compiled for the host.

``bootloader/src/fdt.c`` is built unchanged with ``tests/loader_fdt_host.c``,
which replaces its four UART functions by stdout. The flattened device trees
are written here, so the tests need no hardware, QEMU, ``dtc`` or bench.

The reference is the two bench captures, ``logs/uart_20261206-092252.log`` and
``logs/uart_20261206-044604.log`` (open question Q39). The report of the loader
shows three ``/reserved-memory`` children that its limit ignored: the report
read them with the cells their node inherits and the limit with a default of
its own. In those two boots the 55 bytes lay above the first bank, so the
kernel never received them; the tests also put them inside the bank, where the
defect would have mattered.

The report also prints what the kernel needs from the firmware: /psci, the cpu
nodes under /cpus, and the interrupt of the console. Those parsers are checked
on trees that have the nodes, as the firmware tree of the Pi 5 and the virt
machine of QEMU have them, and on trees that lack them or carry them broken.

Q37 widens the window for a kernel that withholds what the firmware kept
(``fdt_withheld``): the upper bank of the Pi 5, the ranges withheld inside
the window, the refusal of one too close to the image, and a model of all of
it that random trees are checked against.

The kernel's end of Q37 is run here too (``tests/kernel_ranges_host.c``): the
reader and the predicate of the patch that adds them to XNU (``patches/0039``),
copied from the patch as they stand, read the tree the packer builds
(``tools/adt/adt.py``) after the loader's walker (``bootloader/src/adt.c``) has
written in it the ranges the reader above named.

The framebuffer the bootloader sets is read here too (``fdt_fb_from_log``): no
node of the firmware's tree describes it, its line in the log of the bootloader
does (``/chosen/log``), as the UART shows it. The statement is read from lines
of the two captures, and where the framebuffer may be is checked against the
window the kernel is given and the ranges it withholds (``fdt_framebuffer``).
Where no firmware sets a framebuffer and no log states one (the virt machine
of QEMU, in the tests of the display), a node "simple-framebuffer" of the tree
may describe one, in RAM the loader withholds (``fdt_fb_from_tree``).

``DTV_LOADER_FDT_DRIVER`` names a prebuilt driver to test instead of the one
compiled here, for example one linked with another revision of ``fdt.c``.
"""

import itertools
import os
import random
import re
import shutil
import struct
import subprocess
from collections.abc import Callable, Iterator, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import NamedTuple

import pytest

from tools.adt.adt import PI5, build_adt, reserved_ranges

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "loader_fdt_host.c"
READER_SOURCE = ROOT / "bootloader" / "src" / "fdt.c"
INCLUDES = ROOT / "bootloader" / "include"
DRIVER_OVERRIDE = "DTV_LOADER_FDT_DRIVER"
KERNEL_DRIVER_SOURCE = ROOT / "tests" / "kernel_ranges_host.c"
WRITER_SOURCE = ROOT / "bootloader" / "src" / "adt.c"

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_NOP = 4
FDT_END = 9
HEADER_SIZE = 40
# What the driver prints for cells no node declares.
NO_CELLS = 99

Region = tuple[int, int]
MakeTree = Callable[[], "Node"]

# The Pi 5 as logs/uart_20261206-092252.log shows it: the kernel at 16 MiB, a
# payload window of 4064 MiB, and RAM in two banks with a hole between them.
BENCH_BASE = 0x3000000
BENCH_WINDOW = 0xFE000000
BENCH_BANKS: tuple[Region, ...] = ((0x0, 0x3F800000), (0x40000000, 0xC0000000))
BENCH_BANK_END = 0x3F800000
# The three /reserved-memory children of that log. The 55 bytes at 0x3fd233a0
# are above the end of the first bank, in the hole: the kernel never got them.
LOGGED_RESERVED_REGIONS: tuple[Region, ...] = (
    (0x0, 0x80000),
    (0x3FD233A0, 0x37),
    (0x0, 0x0),
)
# The same child where it would matter: inside the bank, above the kernel, its
# ADT and boot_args (the log ends them at 0x3a5c000).
IN_BANK_RESERVED = 0x3C000000
# The end of boot_args in logs/uart_20261206-092252.log: the first byte XNU
# allocates from (Q37).
BENCH_IMAGE_END = 0x3A5C000
# The /memory banks of the two boot modes of the bench (Q37).
NETWORK_BANKS: tuple[Region, ...] = ((0x0, 0x3F400000), (0x40000000, 0xC0000000))
CARD_BANKS: tuple[Region, ...] = BENCH_BANKS
IN_BANK_RESERVED_REGIONS: tuple[Region, ...] = (
    (0x0, 0x80000),
    (IN_BANK_RESERVED, 0x37),
    (0x0, 0x0),
)


def cells(*values: int) -> bytes:
    """A property of 32-bit big-endian cells."""
    return b"".join(struct.pack(">I", value & 0xFFFFFFFF) for value in values)


def strings(*values: str) -> bytes:
    """A property of NUL-separated strings, as "compatible" is."""
    return b"".join(value.encode() + b"\0" for value in values)


def reg(*regions: Region, address_cells: int = 2, size_cells: int = 1) -> bytes:
    """A reg property: each region as its address cells, then its size cells."""
    data = b""
    for start, size in regions:
        data += start.to_bytes(4 * address_cells, "big")
        data += size.to_bytes(4 * size_cells, "big")
    return data


@dataclass
class Node:
    name: str
    props: dict[str, bytes] = field(default_factory=dict)
    children: list["Node"] = field(default_factory=list)

    def add(self, child: "Node") -> "Node":
        self.children.append(child)
        return child

    def find(self, *path: str) -> "Node":
        """A descendant by the names on its path."""
        node = self
        for name in path:
            node = next(child for child in node.children if child.name == name)
        return node


def build(root: Node, reservations: Sequence[Region] = (), *, strings_first: bool = False) -> bytes:
    """A flattened device tree: header, memory reservation block, structure, strings.

    The strings block comes first with strings_first, so that a test can cut
    the blob inside the last property.
    """
    strings_block = bytearray()
    offsets: dict[str, int] = {}
    structure = bytearray()

    def pad() -> None:
        structure.extend(b"\0" * (-len(structure) % 4))

    def string_offset(name: str) -> int:
        if name not in offsets:
            offsets[name] = len(strings_block)
            strings_block.extend(name.encode() + b"\0")
        return offsets[name]

    def emit(node: Node) -> None:
        structure.extend(struct.pack(">I", FDT_BEGIN_NODE))
        structure.extend(node.name.encode() + b"\0")
        pad()
        for name, value in node.props.items():
            structure.extend(struct.pack(">III", FDT_PROP, len(value), string_offset(name)))
            structure.extend(value)
            pad()
        for child in node.children:
            emit(child)
        structure.extend(struct.pack(">I", FDT_END_NODE))

    emit(root)
    structure.extend(struct.pack(">I", FDT_END))

    reserved = b"".join(struct.pack(">QQ", address, size) for address, size in reservations)
    reserved += b"\0" * 16  # the terminator
    off_reserved = HEADER_SIZE
    if strings_first:
        off_strings = off_reserved + len(reserved)
        off_struct = off_strings + len(strings_block)
        blocks = strings_block + structure
    else:
        off_struct = off_reserved + len(reserved)
        off_strings = off_struct + len(structure)
        blocks = structure + strings_block
    header = struct.pack(
        ">10I",
        FDT_MAGIC,
        off_strings + len(strings_block),
        off_struct,
        off_strings,
        off_reserved,
        17,
        16,
        0,
        len(strings_block),
        len(structure),
    )
    return header + reserved + blocks


def bench_tree(
    *,
    root_cells: tuple[int, int] = (2, 1),
    memory_cells: tuple[int, int] | None = (None, 2),
    reserved_size_cells: int | None = None,
    banks: Sequence[Region] = BENCH_BANKS,
    reserved: Sequence[Region] = LOGGED_RESERVED_REGIONS,
) -> Node:
    """A tree with the shape the Pi 5 firmware builds at boot.

    The root says one size cell, the memory node two of its own, and the
    /reserved-memory node none, so its children's three-cell regions are read
    with the one of the root: a node without the property takes its parent's.
    ``memory_cells`` are the cells the memory node declares itself, if any.
    """
    address, size = root_cells
    root = Node(
        "",
        {
            "#address-cells": cells(address),
            "#size-cells": cells(size),
            "model": strings("Raspberry Pi 5 Model B Rev 1.1"),
        },
    )
    memory_address = address if memory_cells is None or memory_cells[0] is None else memory_cells[0]
    memory_size = size if memory_cells is None or memory_cells[1] is None else memory_cells[1]
    memory = root.add(
        Node(
            "memory@0",
            {
                "device_type": strings("memory"),
                "reg": reg(*banks, address_cells=memory_address, size_cells=memory_size),
            },
        )
    )
    if memory_cells is not None:
        for name, value in zip(("#address-cells", "#size-cells"), memory_cells, strict=True):
            if value is not None:
                memory.props[name] = cells(value)
    rmem = root.add(Node("reserved-memory", {"#address-cells": cells(2)}))
    reserved_size = size if reserved_size_cells is None else reserved_size_cells
    if reserved_size_cells is not None:
        rmem.props["#size-cells"] = cells(reserved_size_cells)
    for i, region in enumerate(reserved):
        rmem.add(Node(f"r{i}@{region[0]:x}", {"reg": reg(region, size_cells=reserved_size)}))
    return root


class Withheld(NamedTuple):
    """What fdt_withheld answers: the end of the window, the status
    (FDT_WITHHELD_*), the ranges, and the lines the loader prints."""

    end: int
    status: int
    ranges: list[Region]
    lines: list[str]


class Header(NamedTuple):
    magic: int
    total: int
    struct: int
    strings: int
    reserved: int
    version: int
    compatible: int
    cpu: int
    strings_size: int
    struct_size: int


def header_of(tree: bytes) -> Header:
    return Header(*struct.unpack_from(">10I", tree))


def patch(tree: bytes, offset: int, data: bytes) -> bytes:
    return tree[:offset] + data + tree[offset + len(data) :]


# --- The driver ---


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
            str(READER_SOURCE),
            "-o",
            str(binary),
        ],
        check=True,
    )


class Driver:
    """The compiled reader, run on one tree at a time."""

    def __init__(self, binary: Path, directory: Path) -> None:
        self.binary = binary
        self.tree = directory / "tree.dtb"

    def run(self, tree: bytes, *args: str) -> str:
        self.tree.write_bytes(tree)
        result = subprocess.run(
            [str(self.binary), str(self.tree), *args],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        assert result.returncode == 0, f"exit {result.returncode}: {result.stderr}"
        return result.stdout.replace("\r\n", "\n")

    def report(self, tree: bytes) -> str:
        return self.run(tree, "report")

    def limit(self, tree: bytes, base: int = BENCH_BASE, window: int = BENCH_WINDOW) -> int:
        line = self.run(tree, "limit", hex(base), hex(window))
        found = re.fullmatch(r"ram limit: (0x[0-9a-f]+)\n", line)
        assert found is not None, line
        return int(found[1], 16)

    def cells(self, tree: bytes, path: str, prop: str) -> int | None:
        """The effective cells of a node; None when no node declares them."""
        line = self.run(tree, "cells", path, prop)
        found = re.fullmatch(r"cells: (\d+)\n", line)
        assert found is not None, line
        value = int(found[1])
        return None if value == NO_CELLS else value

    def paniclog_ram(self, tree: bytes) -> tuple[int, str]:
        """Whether the two MiB the loader keeps for the panic log are RAM the
        firmware reserved nothing of (fdt_paniclog_ram), and why not."""
        text = self.run(tree, "paniclog-ram")
        found = re.fullmatch(r"paniclog ram: ([01])(?:: (.*))?\n", text)
        assert found is not None, text
        return int(found[1]), found[2] or ""

    def withheld(
        self,
        tree: bytes,
        base: int = BENCH_BASE,
        window: int = BENCH_WINDOW,
        image_end: int = BENCH_IMAGE_END,
        readable: bool = True,
    ) -> "Withheld":
        """The window and the ranges of fdt_withheld for (base, window, image-end)."""
        command = "withheld" if readable else "withheld-unreadable"
        text = self.run(tree, command, hex(base), hex(window), hex(image_end))
        end = re.search(r"^withheld end: (0x[0-9a-f]+)$", text, re.M)
        status = re.search(r"^withheld status: (\d+)$", text, re.M)
        assert end is not None and status is not None, text
        lines = [line for line in text.splitlines() if line.startswith("fdt:     withheld")]
        ranges = [
            (int(found[2], 16), int(found[3], 16))
            for found in map(REGION_LINE.fullmatch, lines)
            if found is not None and found[1] == "withheld"
        ]
        return Withheld(int(end[1], 16), int(status[1]), ranges, lines)


@pytest.fixture(scope="session")
def driver(tmp_path_factory: pytest.TempPathFactory) -> Iterator[Driver]:
    directory = tmp_path_factory.mktemp("loader-fdt")
    binary = os.environ.get(DRIVER_OVERRIDE)
    if binary is None:
        path = directory / "loader_fdt_host"
        compile_driver(path, directory)
        binary = str(path)
    yield Driver(Path(binary), directory)


READER_TEXTS = ("pmap_reserved_ranges_init(void)", "pmap_is_bad_ram(ppnum_t ppn)")


def kernel_text_of(patch: bytes) -> str:
    """The kernel's reader of /chosen/reserved-ranges and its predicate as one
    patch carries them: the lines its two hunks of osfmk/arm/pmap/pmap.c add or
    keep, in the order of the patch. Empty when the patch has neither."""
    kept: list[str] = []
    hunk: list[str] | None = None

    def keep() -> None:
        if hunk is not None and any(text in "".join(hunk) for text in READER_TEXTS):
            kept.extend(hunk)

    # latin-1: a patch of the series is not valid UTF-8.
    in_pmap = False
    for line in patch.decode("latin-1").splitlines(keepends=True):
        if line.startswith("diff --git "):
            keep()
            hunk, in_pmap = None, line.endswith(" b/osfmk/arm/pmap/pmap.c\n")
        elif in_pmap and line.startswith("@@"):
            keep()
            hunk = []
        elif hunk is not None and line[0] in " +":
            hunk.append(line[1:])
    keep()
    text = "".join(kept)
    # A hunk's trailing context may stop inside a comment of the file (the series rebased onto
    # xnu-12377 ends 0039's hunk on the first lines of one): drop that unterminated comment.
    opened = text.rfind("/*")
    if opened > text.rfind("*/"):
        text = text[: text.rfind("\n", 0, opened) + 1]
    return text


def kernel_ranges_text(directory: Path) -> bool:
    """Copies into ``directory`` the kernel's reader of /chosen/reserved-ranges
    and its predicate, as the patch that adds them to XNU carries them, for
    tests/kernel_ranges_host.c to build with. False when no patch carries them
    (the reader was renamed, or the series moved out of patches/)."""
    for patch in sorted((ROOT / "patches").glob("*.patch")):
        text = kernel_text_of(patch.read_bytes())
        if text:
            (directory / "kernel_ranges.inc").write_text(text, encoding="latin-1")
            return True
    return False


def compile_kernel_driver(binary: Path, directory: Path) -> None:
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
            f"-I{directory}",
            str(KERNEL_DRIVER_SOURCE),
            str(WRITER_SOURCE),
            "-o",
            str(binary),
        ],
        check=True,
    )


class Kernel(NamedTuple):
    """What tests/kernel_ranges_host.c made of a tree: the handoff's test
    (``has``) and the pairs it wrote, then what the kernel's reader kept, the
    pages its predicate withholds in the window, how many of them are not
    exactly the pages of the pairs written, and the tree as it was left."""

    has: int
    wrote: int
    ranges: list[Region]
    pages: int
    differ: int
    tree: bytes


class KernelDriver:
    """tests/kernel_ranges_host.c: the end of the handoff and the start of the
    kernel, on the tree the packer builds."""

    def __init__(self, binary: Path, directory: Path) -> None:
        self.binary = binary
        self.directory = directory

    def run(self, adt: bytes, base: int, end: int, *pairs: Region) -> Kernel:
        """The handoff's test is made on ``adt`` and the pairs are written in it
        as the handoff writes them; the kernel's reader then reads ``adt`` over
        the window base..end."""
        path = self.directory / "chosen.adt"
        path.write_bytes(adt)
        words = [hex(word) for pair in pairs for word in pair]
        ran = subprocess.run(
            [str(self.binary), str(path), hex(base), hex(end), *words],
            capture_output=True,
            check=True,
        )
        report, separator, tree = ran.stdout.partition(b"tree:\n")
        assert separator, ran.stdout
        text = report.decode()
        has = int(re.search(r"^adt:     has (\d)$", text, re.M)[1])
        wrote = int(re.search(r"^adt:     wrote (\d)$", text, re.M)[1])
        ranges = [
            (int(first, 16), int(size, 16))
            for first, size in re.findall(
                r"^kernel:  range (0x[0-9a-f]+)\+(0x[0-9a-f]+)$", text, re.M
            )
        ]
        count, pages = map(
            int, re.search(r"^kernel:  (\d+) ranges, (\d+) pages withheld$", text, re.M).groups()
        )
        differ = int(re.search(r"^kernel:  (\d+) pages differ$", text, re.M)[1])
        assert count == len(ranges), text
        return Kernel(has, wrote, ranges, pages, differ, tree)


@pytest.fixture(scope="session")
def kernel(tmp_path_factory: pytest.TempPathFactory) -> Iterator[KernelDriver]:
    directory = tmp_path_factory.mktemp("kernel-ranges")
    if not kernel_ranges_text(directory):
        pytest.skip("no patch of patches/ carries the kernel's reader of /chosen/reserved-ranges")
    path = directory / "kernel_ranges_host"
    compile_kernel_driver(path, directory)
    yield KernelDriver(path, directory)


REGION_LINE = re.compile(r"^(?:fdt: {5}(\w+) | {9})(0x[0-9a-f]+)\+(0x[0-9a-f]+)$")
CELLS_LINE = re.compile(r"^fdt:     cells (.*)$", re.M)


def regions_of(text: str) -> dict[str, list[Region]]:
    """The region lines of a report by label; a line without a label continues above."""
    regions: dict[str, list[Region]] = {"memory": [], "reserved": [], "memreserve": []}
    label = ""
    for line in text.splitlines():
        found = REGION_LINE.match(line)
        if found is None:
            continue
        if found[1] is not None:
            label = found[1]
        regions[label].append((int(found[2], 16), int(found[3], 16)))
    return regions


def cells_line(text: str) -> str:
    found = CELLS_LINE.search(text)
    assert found is not None, text
    return found[1]


def limit_of_regions(regions: dict[str, list[Region]], base: int, window: int) -> int:
    """What the lines of a report imply for the limit, as one reads them in a log."""
    limit = base + window
    ends = [start + size for start, size in regions["memory"] if start <= base < start + size]
    if ends:
        limit = min(limit, max(ends))
    for label in ("reserved", "memreserve"):
        for start, _size in regions[label]:
            if base < start < limit:
                limit = start
    return limit


# --- Q39: the cells are inherited, and the report and the limit agree ---


def test_q39_a_reservation_inside_the_bank_cuts_the_limit(driver: Driver) -> None:
    """The shape of the bench tree, /reserved-memory without #size-cells and
    three-cell regions, with the 55 bytes where they matter: inside the bank,
    above the kernel. The old limit read the children with two size cells, saw
    none of them, and ran to the top of the bank."""
    tree = build(bench_tree(reserved=IN_BANK_RESERVED_REGIONS))
    regions = regions_of(driver.report(tree))
    assert regions["reserved"] == list(IN_BANK_RESERVED_REGIONS)
    assert driver.limit(tree) == IN_BANK_RESERVED


@pytest.mark.parametrize(
    ("banks", "reserved", "ram_end"),
    [
        pytest.param(BENCH_BANKS, LOGGED_RESERVED_REGIONS, 0x3F800000, id="uart_20261206-092252"),
        pytest.param(
            ((0x0, 0x3F400000), (0x40000000, 0xC0000000)),
            ((0x0, 0x80000), (0x3FD23240, 0x37), (0x0, 0x0)),
            0x3F400000,
            id="uart_20261206-044604",
        ),
    ],
)
def test_the_bench_captures_are_read_as_they_were_printed(
    driver: Driver, banks: tuple[Region, ...], reserved: tuple[Region, ...], ram_end: int
) -> None:
    """Both captures, rebuilt as trees.

    Their 55-byte reservation lies above the end of the first bank, in the hole
    below 0x40000000: the kernel never received those bytes, and the limit is
    the top of the bank before the fix as after it.
    """
    tree = build(bench_tree(banks=banks, reserved=reserved))
    regions = regions_of(driver.report(tree))
    assert regions["memory"] == list(banks)
    assert regions["reserved"] == list(reserved)
    assert ram_end < reserved[1][0]
    assert driver.limit(tree) == ram_end


def test_memory_cells_come_from_the_root_when_the_node_declares_none(driver: Driver) -> None:
    """What QEMU hands over with a one-size-cell root: a three-cell bank, no cells."""
    tree = build(
        bench_tree(
            memory_cells=None,
            banks=((0x40000000, 0x80000000),),
            reserved=((0x50000000, 0x37),),
        )
    )
    base, window = 0x43000000, 0xFE000000
    assert regions_of(driver.report(tree))["memory"] == [(0x40000000, 0x80000000)]
    # Read with a default of two size cells, the bank was not found at all and
    # the limit was the whole window: past the end of the 2 GiB of the machine.
    assert driver.limit(tree, base, window) == 0x50000000


def test_report_prints_the_cells_in_use(driver: Driver) -> None:
    text = driver.report(build(bench_tree()))
    assert cells_line(text) == "root 2/1 memory 2/2 reserved 2/1"
    text = driver.report(build(bench_tree(reserved_size_cells=2)))
    assert cells_line(text) == "root 2/1 memory 2/2 reserved 2/2"
    # Two memory nodes, the second without cells of its own, then a tree with none.
    root = bench_tree(memory_cells=(1, 1))
    root.add(Node("memory@1", {"device_type": strings("memory"), "reg": reg((0x0, 0x1000))}))
    assert cells_line(driver.report(build(root))) == "root 2/1 memory 1/1,2/1 reserved 2/1"
    # Cells of their own on both nodes.
    own = bench_tree(memory_cells=(1, 1), reserved_size_cells=2)
    assert cells_line(driver.report(build(own))) == "root 2/1 memory 1/1 reserved 2/2"
    bare = "fdt:     cells root 2/1 memory absent reserved absent\n"
    assert bare in driver.report(build(Node("", {})))


def test_the_root_model_accessor(driver: Driver) -> None:
    """fdt_model: the root's "model", the pointer and the length (the NUL
    included) -- the same property fdt_report prints as "fdt:     model ".
    Absent without the property, without a root, and with no tree at all; the
    loader reads the revision of the board at the end of it
    (adt_product_revision, tests/test_loader_adt.py)."""
    tree = build(bench_tree())
    assert driver.run(tree, "model") == "model: Raspberry Pi 5 Model B Rev 1.1\nmodel len: 31\n"
    root = bench_tree()
    del root.props["model"]
    assert driver.run(build(root), "model") == "model: absent\n"
    assert driver.run(build(Node("", {})), "model") == "model: absent\n"
    assert driver.run(b"", "model") == "model: absent\n"


def test_a_node_that_declares_its_cells_is_read_with_them(driver: Driver) -> None:
    """Own cells win over the ancestors', on both nodes."""
    tree = build(
        bench_tree(
            root_cells=(2, 1),
            memory_cells=(1, 1),
            banks=((0x0, 0x3F800000), (0x40000000, 0xC0000000)),
            reserved_size_cells=2,
            reserved=IN_BANK_RESERVED_REGIONS,
        )
    )
    # The memory banks are two cells each and the reserved regions four,
    # whatever the root says.
    regions = regions_of(driver.report(tree))
    assert regions["memory"] == list(BENCH_BANKS)
    assert regions["reserved"] == list(IN_BANK_RESERVED_REGIONS)
    assert driver.limit(tree) == IN_BANK_RESERVED


def test_memory_size_cells_override_the_root(driver: Driver) -> None:
    """A /memory node that declares #size-cells = 2 under a root that says 1."""
    tree = build(bench_tree(reserved=()))
    assert regions_of(driver.report(tree))["memory"] == list(BENCH_BANKS)
    assert driver.limit(tree) == BENCH_BANK_END


def test_cells_are_inherited_from_the_nearest_ancestor(driver: Driver) -> None:
    root = Node("", {"#address-cells": cells(2), "#size-cells": cells(1)})
    branch = root.add(Node("a", {"#size-cells": cells(2)}))
    middle = branch.add(Node("b"))
    middle.add(Node("c"))
    root.add(Node("d"))
    tree = build(root)
    assert driver.cells(tree, "/a/b/c", "#size-cells") == 2  # the grandparent
    assert driver.cells(tree, "/a/b/c", "#address-cells") == 2  # the root
    assert driver.cells(tree, "/a/b/c", "#interrupt-cells") is None  # nobody
    assert driver.cells(tree, "/d", "#size-cells") == 1
    # A tree where even the root says nothing, or a node that is not there.
    bare = build(Node("", {}, [Node("x")]))
    assert driver.cells(bare, "/", "#address-cells") is None
    assert driver.cells(bare, "/x", "#size-cells") is None
    assert driver.cells(bare, "/no-such-node", "#size-cells") is None


def test_cells_stop_being_inherited_past_the_depth_the_reader_follows(driver: Driver) -> None:
    root = Node("", {"#size-cells": cells(2)})
    node = root
    for _ in range(40):
        node = node.add(Node("n"))
    tree = build(root)
    assert driver.cells(tree, "/n" * 21, "#size-cells") == 2
    assert driver.cells(tree, "/n" * 41, "#size-cells") is None


AGREEMENT_TREES = [
    pytest.param(lambda: bench_tree(), BENCH_BASE, BENCH_WINDOW, id="logged"),
    pytest.param(
        lambda: bench_tree(reserved=IN_BANK_RESERVED_REGIONS),
        BENCH_BASE,
        BENCH_WINDOW,
        id="reservation-in-the-bank",
    ),
    pytest.param(
        lambda: bench_tree(reserved_size_cells=2), BENCH_BASE, BENCH_WINDOW, id="own-cells"
    ),
    pytest.param(lambda: bench_tree(reserved=()), BENCH_BASE, BENCH_WINDOW, id="no-reservation"),
    pytest.param(
        lambda: bench_tree(root_cells=(2, 2), memory_cells=None),
        BENCH_BASE,
        BENCH_WINDOW,
        id="root-cells",
    ),
    pytest.param(
        lambda: bench_tree(memory_cells=None, banks=((0x40000000, 0x80000000),)),
        0x43000000,
        0xFE000000,
        id="qemu",
    ),
    pytest.param(
        lambda: bench_tree(banks=((0x0, 0x2000000),)),
        BENCH_BASE,
        0x1000000,
        id="bank-without-the-kernel",
    ),
]


@pytest.mark.parametrize(("make", "base", "window"), AGREEMENT_TREES)
@pytest.mark.parametrize(
    "reservations",
    [(), ((0x2000000, 0x100000),), ((IN_BANK_RESERVED, 0x1000),)],
    ids=["no-memreserve", "memreserve-below", "memreserve-above"],
)
def test_the_report_and_the_limit_agree(
    driver: Driver, make: MakeTree, base: int, window: int, reservations: Sequence[Region]
) -> None:
    """The limit is the one the printed lines imply, on every tree: what the
    bench log shows is what the kernel gets."""
    tree = build(make(), reservations)
    regions = regions_of(driver.report(tree))
    assert regions["memreserve"] == list(reservations)
    assert driver.limit(tree, base, window) == limit_of_regions(regions, base, window)


@pytest.mark.parametrize(
    ("region", "cuts"),
    [
        pytest.param((0x0, 0x80000), False, id="below-the-kernel"),
        pytest.param((0x2000000, 0x2000000), False, id="covering-the-kernel-base"),
        pytest.param((BENCH_BASE, 0x1000), False, id="at-the-kernel-base"),
        pytest.param((IN_BANK_RESERVED, 0x37), True, id="above-the-kernel"),
        pytest.param((BENCH_BANK_END, 0x1000), False, id="at-the-top-of-the-bank"),
        pytest.param((0x3FD233A0, 0x37), False, id="in-the-hole-as-on-the-bench"),
        pytest.param((0x40000000, 0x1000), False, id="in-the-other-bank"),
        pytest.param((0x80000000, 0x1000), False, id="above-the-bank-inside-the-window"),
    ],
)
def test_only_a_reservation_above_the_base_and_below_the_limit_cuts(
    driver: Driver, region: Region, cuts: bool
) -> None:
    """As a /reserved-memory child and as an entry of the reservation block."""
    expected = region[0] if cuts else BENCH_BANK_END
    assert driver.limit(build(bench_tree(reserved=(region,)))) == expected
    assert driver.limit(build(bench_tree(reserved=()), reservations=(region,))) == expected


def test_the_lowest_reservation_wins(driver: Driver) -> None:
    tree = build(
        bench_tree(
            reserved=((0x5000000, 0x1000), (IN_BANK_RESERVED, 0x37)),
        ),
        reservations=((0x6000000, 0x40),),
    )
    assert driver.limit(tree) == 0x5000000
    tree = build(bench_tree(reserved=()), reservations=((0x5000000, 0x1000), (0x4000000, 0x40)))
    assert driver.limit(tree) == 0x4000000


def test_the_window_caps_the_limit(driver: Driver) -> None:
    # A reservation above the window does not reach the limit; the window does.
    tree = build(bench_tree(reserved=((0x20000000, 0x1000),)))
    assert driver.limit(tree, BENCH_BASE, 0x10000000) == BENCH_BASE + 0x10000000
    # One inside the window does.
    tree = build(bench_tree(reserved=((0x10000000, 0x1000),)))
    assert driver.limit(tree, BENCH_BASE, 0x20000000) == 0x10000000


def test_without_a_bank_that_holds_the_kernel_the_window_is_all_there_is(driver: Driver) -> None:
    assert driver.limit(build(bench_tree(banks=((0x0, 0x2000000),))), BENCH_BASE, 0x1000000) == (
        BENCH_BASE + 0x1000000
    )


def initrd_chosen(address_cells: int, start_width: int | None, end_width: int | None) -> bytes:
    """/chosen of a root with #address-cells: the start and the end of a ramdisk, each
    start_width (end_width) cells wide; a property is absent when its width is None."""
    props: dict[str, bytes] = {}
    if start_width is not None:
        props["linux,initrd-start"] = (0x48000000).to_bytes(4 * start_width, "big")
    if end_width is not None:
        props["linux,initrd-end"] = (0x480018E6).to_bytes(4 * end_width, "big")
    root = Node("", {"#address-cells": cells(address_cells)})
    root.add(Node("chosen", props))
    return build(root)


def test_initrd_start_and_end(driver: Driver) -> None:
    """/chosen/linux,initrd-start..-end: one cell or two in each, whatever the root says."""
    found = "initrd: 0x0000000048000000+0x00000000000018e6\n"
    assert driver.run(initrd_chosen(2, 2, 2), "initrd") == found
    assert driver.run(initrd_chosen(1, 1, 1), "initrd") == found
    # The length of each property says how many cells: as Linux reads them.
    assert driver.run(initrd_chosen(2, 1, 1), "initrd") == found
    assert driver.run(initrd_chosen(2, 2, 1), "initrd") == found
    assert driver.run(initrd_chosen(1, 2, 2), "initrd") == found
    # No end, a width that is neither, or no tree.
    assert driver.run(initrd_chosen(2, 2, None), "initrd") == "initrd: none\n"
    assert driver.run(initrd_chosen(2, 3, 2), "initrd") == "initrd: none\n"
    assert driver.run(build(Node("", {})), "initrd") == "initrd: none\n"


def test_initrd_report(driver: Driver) -> None:
    """What the loader prints when the tree gives no ramdisk: the lengths it saw."""
    both = initrd_chosen(2, 1, 2)
    line = "fdt:     initrd start 4 bytes, end 8 bytes\n"
    assert driver.run(both, "initrd-props") == line
    assert driver.run(initrd_chosen(2, 1, None), "initrd-props") == (
        "fdt:     initrd start 4 bytes, end absent\n"
    )
    assert driver.run(initrd_chosen(2, None, 1), "initrd-props") == (
        "fdt:     initrd start absent, end 4 bytes\n"
    )
    assert driver.run(build(Node("", {})), "initrd-props") == (
        "fdt:     initrd start absent, end absent\n"
    )


def initrd_tree(start: int, end: int) -> bytes:
    root = Node("", {"#address-cells": cells(2), "#size-cells": cells(2)})
    root.add(
        Node(
            "chosen",
            {
                "linux,initrd-start": start.to_bytes(8, "big"),
                "linux,initrd-end": end.to_bytes(8, "big"),
            },
        )
    )
    return build(root)


def test_initrd_region_of_gigabytes_and_end_below_start(driver: Driver) -> None:
    """The region is as long as the firmware says: not bounded by the size of the tree."""
    bench = initrd_tree(0x40000000, 0x40000000 + 0x9CB370 + 0x9C400000)
    found = f"initrd: 0x{0x40000000:016x}+0x{0x9CB370 + 0x9C400000:016x}\n"
    assert driver.run(bench, "initrd") == found
    assert driver.run(initrd_tree(0x40000000, 0x40000000), "initrd") == "initrd: none\n"
    assert driver.run(initrd_tree(0x40001000, 0x40000000), "initrd") == "initrd: none\n"


def test_initrd_root_after_the_payload(driver: Driver) -> None:
    """What stands behind the payload in the region is the root, on a 16 KiB boundary."""
    payload = 0x9CB370  # the payload of the bench, not a multiple of 16 KiB
    root_size = 0x9C400000
    region = 0x9CC000 + root_size  # what the host writes: the payload, padding, the image
    bench = initrd_tree(0x40000000, 0x40000000 + region)
    line = f"root: 0x{0x40000000 + 0x9CC000:016x}+0x{root_size:016x}\n"
    assert driver.run(bench, "initrd-root", hex(payload)) == line
    # The payload alone: nothing stands behind it.
    alone = initrd_tree(0x8000000, 0x8000000 + payload)
    assert driver.run(alone, "initrd-root", hex(payload)) == "root: none\n"
    # Less behind it than the padding to the boundary (0xc90 here): none. A whole
    # page behind it leaves what the padding does not take.
    short = initrd_tree(0x8000000, 0x8000000 + payload + 0x100)
    assert driver.run(short, "initrd-root", hex(payload)) == "root: none\n"
    page = initrd_tree(0x8000000, 0x8000000 + payload + 0x4000)
    line = f"root: 0x{0x8000000 + 0x9CC000:016x}+0x{0x3370:016x}\n"
    assert driver.run(page, "initrd-root", hex(payload)) == line
    # A payload that does not fit, no payload, or no tree.
    assert (
        driver.run(initrd_tree(0x8000000, 0x8000000 + payload - 1), "initrd-root", hex(payload))
        == "root: none\n"
    )
    assert driver.run(bench, "initrd-root", hex(0)) == "root: none\n"
    assert driver.run(build(Node("", {})), "initrd-root", hex(payload)) == "root: none\n"


# --- What the kernel needs from the firmware: /psci, the cpus, the console ---


def firmware_tree(qemu: bool = False) -> Node:
    """The nodes the kernel needs, as the firmware tree of the Pi 5 has them
    (bcm2712-rpi-5-b.dtb decompiled), or as the virt machine of QEMU has them.
    """
    root = Node(
        "",
        {
            "#address-cells": cells(2),
            "#size-cells": cells(2),
            "interrupt-parent": cells(0x8005 if qemu else 0x1),
        },
    )
    root.add(
        Node(
            "psci",
            {
                "method": strings("hvc" if qemu else "smc"),
                "compatible": strings("arm,psci-1.0", "arm,psci-0.2")
                + (strings("arm,psci") if qemu else b""),
            },
        )
    )
    cpus = root.add(Node("cpus", {"#address-cells": cells(1), "#size-cells": cells(0)}))
    if qemu:
        core = Node("core0", {"cpu": cells(0x8004)})
        cpus.add(Node("cpu-map", {}, [Node("socket0", {}, [Node("cluster0", {}, [core])])]))
    for n in range(4):
        cpus.add(
            Node(
                f"cpu@{n}",
                {
                    "device_type": strings("cpu"),
                    "reg": cells(n if qemu else n << 8),
                    "enable-method": strings("psci"),
                },
            )
        )
    soc = root if qemu else root.add(Node("soc@107c000000"))
    soc.add(
        Node(
            "intc@8000000" if qemu else "interrupt-controller@7fff9000",
            {"phandle": cells(0x8005 if qemu else 0x1), "#interrupt-cells": cells(3)},
        )
    )
    uart = soc.add(
        Node(
            "pl011@9000000" if qemu else "serial@7d001000",
            {"interrupts": cells(0, 1 if qemu else 121, 4)},
        )
    )
    uart.props["compatible"] = (
        strings("arm,pl011", "arm,primecell")
        if qemu
        else strings("arm,pl011-axi", "arm,pl011", "arm,primecell")
    )
    return root


def fdt_lines(text: str, *prefixes: str) -> list[str]:
    """The "fdt:" lines of a report that start with one of the prefixes."""
    return [
        line
        for line in text.splitlines()
        if line.startswith("fdt:     ") and line[9:].startswith(prefixes)
    ]


def test_psci_cpus_and_console_of_the_pi_tree(driver: Driver) -> None:
    assert fdt_lines(driver.report(build(firmware_tree())), "psci", "cpu", "uart") == [
        "fdt:     psci method smc compatible arm,psci-1.0 arm,psci-0.2",
        "fdt:     cpu cpu@0 reg 0x0000000000000000 enable-method psci state absent",
        "fdt:     cpu cpu@1 reg 0x0000000000000100 enable-method psci state absent",
        "fdt:     cpu cpu@2 reg 0x0000000000000200 enable-method psci state absent",
        "fdt:     cpu cpu@3 reg 0x0000000000000300 enable-method psci state absent",
        "fdt:     uart serial@7d001000 interrupts 0 121 4 interrupt-cells 3",
        "fdt:     uart intid: 153",  # SPI 121: the GIC numbers its SPIs from 32
    ]


def test_psci_cpus_and_console_of_the_qemu_tree(driver: Driver) -> None:
    # /cpus/cpu-map is not a cpu node, and the console's "arm,pl011" is its
    # first string here, its second on the Pi 5.
    assert fdt_lines(driver.report(build(firmware_tree(qemu=True))), "psci", "cpu", "uart") == [
        "fdt:     psci method hvc compatible arm,psci-1.0 arm,psci-0.2 arm,psci",
        "fdt:     cpu cpu@0 reg 0x0000000000000000 enable-method psci state absent",
        "fdt:     cpu cpu@1 reg 0x0000000000000001 enable-method psci state absent",
        "fdt:     cpu cpu@2 reg 0x0000000000000002 enable-method psci state absent",
        "fdt:     cpu cpu@3 reg 0x0000000000000003 enable-method psci state absent",
        "fdt:     uart pl011@9000000 interrupts 0 1 4 interrupt-cells 3",
        "fdt:     uart intid: 33",
    ]


def test_a_tree_with_none_of_it(driver: Driver) -> None:
    assert fdt_lines(driver.report(build(Node("", {}))), "memory total", "psci", "cpu", "uart") == [
        "fdt:     memory total 0x0000000000000000",
        "fdt:     psci absent",
        "fdt:     cpus absent",
        "fdt:     uart absent",
        "fdt:     uart intid: absent",
    ]


def test_memory_total(driver: Driver) -> None:
    text = driver.report(build(bench_tree(reserved=())))
    assert fdt_lines(text, "memory total") == ["fdt:     memory total 0x00000000ff800000"]


@pytest.mark.parametrize(
    ("change", "line"),
    [
        pytest.param(
            "as-is", "fdt:     psci method smc compatible arm,psci-1.0 arm,psci-0.2", id="as-is"
        ),
        pytest.param("no-node", "fdt:     psci absent", id="no-node"),
        pytest.param(
            "no-method",
            "fdt:     psci method absent compatible arm,psci-1.0 arm,psci-0.2",
            id="no-method",
        ),
        pytest.param(
            "empty-method",
            "fdt:     psci method empty compatible arm,psci-1.0 arm,psci-0.2",
            id="empty-method",
        ),
        pytest.param(
            "no-compatible", "fdt:     psci method smc compatible absent", id="no-compatible"
        ),
    ],
)
def test_psci_line(driver: Driver, change: str, line: str) -> None:
    root = firmware_tree()
    psci = root.find("psci")
    if change == "no-node":
        root.children.remove(psci)
    elif change == "no-method":
        del psci.props["method"]
    elif change == "empty-method":
        psci.props["method"] = b""
    elif change == "no-compatible":
        del psci.props["compatible"]
    assert fdt_lines(driver.report(build(root)), "psci") == [line]


CPU1 = "fdt:     cpu cpu@1 reg 0x0000000000000100 enable-method psci state absent"


@pytest.mark.parametrize(
    ("change", "line"),
    [
        pytest.param("as-is", CPU1, id="as-is"),
        pytest.param(
            "no-reg", "fdt:     cpu cpu@1 reg absent enable-method psci state absent", id="no-reg"
        ),
        pytest.param(
            "no-enable-method",
            "fdt:     cpu cpu@1 reg 0x0000000000000100 enable-method absent state absent",
            id="no-enable-method",
        ),
        pytest.param(
            "disabled",
            "fdt:     cpu cpu@1 reg 0x0000000000000100 enable-method psci state disabled",
            id="disabled",
        ),
        pytest.param(
            "renamed",
            "fdt:     cpu uart9 reg 0x0000000000000100 enable-method psci state absent",
            id="renamed",
        ),
    ],
)
def test_cpu_lines(driver: Driver, change: str, line: str) -> None:
    root = firmware_tree()
    cpu = root.find("cpus", "cpu@1")
    if change == "no-reg":
        del cpu.props["reg"]
    elif change == "no-enable-method":
        del cpu.props["enable-method"]
    elif change == "disabled":
        cpu.props["status"] = strings("disabled")
    elif change == "renamed":
        cpu.name = "uart9"
    lines = fdt_lines(driver.report(build(root)), "cpu")
    assert [lines[1], len(lines)] == [line, 4]


def test_without_a_cpus_node_or_a_cpu_node(driver: Driver) -> None:
    root = firmware_tree()
    cpus = root.find("cpus")
    cpus.children.clear()
    assert fdt_lines(driver.report(build(root)), "cpus", "cpu") == ["fdt:     cpu absent"]
    root.children.remove(cpus)
    assert fdt_lines(driver.report(build(root)), "cpus", "cpu") == ["fdt:     cpus absent"]


UART = "fdt:     uart serial@7d001000 "
INTID = "fdt:     uart intid: "
DEFAULT = UART + "interrupts 0 121 4 interrupt-cells 3 (default)"
THREE = UART + "interrupts 0 121 4 interrupt-cells 3"
NONE = INTID + "absent"


@pytest.mark.parametrize(
    ("change", "expected"),
    [
        pytest.param("as-is", [THREE, INTID + "153"], id="as-is"),
        pytest.param("no-interrupt-parent", [DEFAULT, INTID + "153"], id="no-interrupt-parent"),
        pytest.param("unknown-phandle", [DEFAULT, INTID + "153"], id="unknown-phandle"),
        pytest.param("parent-without-cells", [DEFAULT, INTID + "153"], id="parent-without-cells"),
        pytest.param("cells-not-a-cell", [DEFAULT, INTID + "153"], id="cells-not-a-cell"),
        pytest.param("cells-absurd", [DEFAULT, INTID + "153"], id="cells-absurd"),
        pytest.param("parent-on-the-node", [THREE, INTID + "153"], id="parent-on-the-node"),
        pytest.param("parent-on-an-ancestor", [THREE, INTID + "153"], id="parent-on-an-ancestor"),
        pytest.param("ppi", [UART + "interrupts 1 121 4 interrupt-cells 3", NONE], id="ppi"),
        pytest.param(
            "two-cells", [UART + "interrupts 121 4 interrupt-cells 2", NONE], id="two-cells"
        ),
        pytest.param("short", [UART + "interrupts 121 4 interrupt-cells 3", NONE], id="short"),
        pytest.param(
            "no-interrupts",
            [UART + "interrupts absent interrupt-cells 3", NONE],
            id="no-interrupts",
        ),
        pytest.param("no-pl011", ["fdt:     uart absent", NONE], id="no-pl011"),
        pytest.param(
            "two-pl011",
            ["fdt:     uart aux-uart interrupts 0 200 4 interrupt-cells 3", INTID + "232"],
            id="first-of-two",
        ),
    ],
)
def test_console_interrupt(driver: Driver, change: str, expected: list[str]) -> None:
    root = firmware_tree()
    soc = root.find("soc@107c000000")
    controller = soc.find("interrupt-controller@7fff9000")
    uart = soc.find("serial@7d001000")
    if change == "no-interrupt-parent":
        del root.props["interrupt-parent"]
    elif change == "unknown-phandle":
        root.props["interrupt-parent"] = cells(0x777)
    elif change == "parent-without-cells":
        del controller.props["#interrupt-cells"]
    elif change == "cells-not-a-cell":
        controller.props["#interrupt-cells"] = cells(3, 3)
    elif change == "cells-absurd":
        controller.props["#interrupt-cells"] = cells(0)
    elif change in ("parent-on-the-node", "parent-on-an-ancestor"):
        del root.props["interrupt-parent"]
        (uart if change == "parent-on-the-node" else soc).props["interrupt-parent"] = cells(0x1)
    elif change == "ppi":
        uart.props["interrupts"] = cells(1, 121, 4)
    elif change in ("two-cells", "short"):
        uart.props["interrupts"] = cells(121, 4)
        if change == "two-cells":
            controller.props["#interrupt-cells"] = cells(2)
    elif change == "no-interrupts":
        del uart.props["interrupts"]
    elif change == "no-pl011":
        uart.props["compatible"] = strings("arm,pl011-axi", "arm,primecell")
    elif change == "two-pl011":
        root.children.insert(0, Node("aux-uart", {"compatible": strings("arm,pl011")}))
        root.find("aux-uart").props["interrupts"] = cells(0, 200, 4)
    assert fdt_lines(driver.report(build(root)), "uart") == expected


# --- A tree no firmware should build: nothing hangs, faults or reads past it ---


def nop_run(tree: bytes) -> bytes:
    """The end of the root node and all that follows turned into NOP tokens."""
    head = header_of(tree)
    start = head.struct + head.struct_size - 8
    run = head.total - start
    return tree[:start] + struct.pack(">I", FDT_NOP) * (run // 4) + tree[head.total - run % 4 :]


def open_node_at_the_end(tree: bytes) -> bytes:
    """The last token opens a node whose name has no NUL before the end of the blob."""
    head = header_of(tree)
    start = head.struct + head.struct_size - 4
    return tree[:start] + b"\0\0\0\x01" + b"A" * (head.total - start - 4)


def length_past_the_blob(tree: bytes) -> bytes:
    """The memory reg property claims a length no blob could hold."""
    # A property is its token, its length, its name, then its data.
    return patch(
        tree, tree.index(reg(*BENCH_BANKS, size_cells=2)) - 8, struct.pack(">I", 0xFFFFFFF0)
    )


def structure_near_the_end(tree: bytes) -> bytes:
    return patch(tree, 8, struct.pack(">I", len(tree) - 3))


def reservations_in_the_structure(tree: bytes) -> bytes:
    return patch(tree, 16, struct.pack(">I", header_of(tree).struct + 4))


def strings_at_the_end(tree: bytes) -> bytes:
    return patch(tree, 12, struct.pack(">I", len(tree)))


def nested_forty_one_deep(tree: bytes) -> bytes:
    root = Node("", {"#size-cells": cells(1), "model": strings("deep")})
    node = root
    for _ in range(40):
        node = node.add(Node("n", {"reg": cells(1, 2)}))
    return build(root)


def unterminated_compatible(tree: bytes) -> bytes:
    """The blob ends inside the "compatible" of the console, before its NUL."""
    root = firmware_tree()
    whole = build(root, strings_first=True)
    value = root.find("soc@107c000000", "serial@7d001000").props["compatible"]
    end = whole.index(value) + len(b"arm,pl011-axi\0arm,pl011")
    return patch(whole[:end], 4, struct.pack(">I", end))


def interrupt_properties_garbage(tree: bytes) -> bytes:
    """An interrupt-parent of three bytes, a #interrupt-cells past any bound,
    and an interrupts property that is not a whole cell."""
    root = firmware_tree()
    root.props["interrupt-parent"] = b"\x01\x02\x03"
    soc = root.find("soc@107c000000")
    soc.find("interrupt-controller@7fff9000").props["#interrupt-cells"] = cells(0xFFFFFFFF)
    soc.find("serial@7d001000").props["interrupts"] = b"\0\0\0"
    return build(root)


def empty(tree: bytes) -> bytes:
    return tree[:0]


def half_a_header(tree: bytes) -> bytes:
    return tree[:39]


CORRUPTIONS = [
    pytest.param(nop_run, id="nop-run"),
    pytest.param(open_node_at_the_end, id="open-node-at-the-end"),
    pytest.param(length_past_the_blob, id="length-past-the-blob"),
    pytest.param(structure_near_the_end, id="structure-near-the-end"),
    pytest.param(reservations_in_the_structure, id="reservations-in-the-structure"),
    pytest.param(strings_at_the_end, id="strings-at-the-end"),
    pytest.param(nested_forty_one_deep, id="nested-forty-one-deep"),
    pytest.param(unterminated_compatible, id="unterminated-compatible"),
    pytest.param(interrupt_properties_garbage, id="interrupt-properties-garbage"),
    pytest.param(empty, id="empty"),
    pytest.param(half_a_header, id="half-a-header"),
]


@pytest.mark.parametrize("corrupt", CORRUPTIONS)
def test_a_malformed_tree_terminates_and_stays_inside_the_blob(
    driver: Driver, corrupt: Callable[[bytes], bytes]
) -> None:
    """Every command answers and exits. Under the sanitizers a read past the tree
    or a fault fails the run; a hang hits the timeout of the driver."""
    tree = corrupt(build(with_framebuffer_node(bench_tree())))
    driver.report(tree)
    driver.limit(tree)
    driver.cells(tree, "/reserved-memory", "#size-cells")
    driver.run(tree, "initrd")
    driver.withheld(tree, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END)
    driver.withheld(tree, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END, readable=False)
    driver.run(
        tree, "fb-tree", "0x100000000", hex(BENCH_BASE), hex(BENCH_WINDOW), hex(BENCH_IMAGE_END)
    )


def test_a_tree_that_is_no_tree_gives_the_window(driver: Driver) -> None:
    for tree in (b"", b"\0" * 40, b"not a device tree at all" * 100, build(bench_tree())[:39]):
        assert driver.report(tree) == "no tree\n"
        assert driver.limit(tree) == BENCH_BASE + BENCH_WINDOW


# --- Q37: the upper bank, and the RAM the kernel withholds inside it ---
#
# XNU manages one range without a hole. For a payload whose ADT carries
# /chosen/reserved-ranges the window goes to the top of the highest /memory
# bank instead of ending with the bank of the kernel, and the ranges of the
# window that are no RAM or the firmware's are published for the kernel to
# withhold (bootloader/src/fdt.c, fdt_withheld). What the kernel withholds is
# never given to it in today's window, which ends at the first of those
# ranges: the tests read the two answers off the same report.

WITHHELD_NONE = 0
WITHHELD_WIDENED = 1
WITHHELD_NEAR_IMAGE = 2
WITHHELD_TOO_MANY = 3
PAGE_16K = 0x4000
# fdt.h: no withheld range may start within this distance above the image.
CLEARANCE = 0x4000000
# One bank from 0 to 4 GiB, with the base of the bench and the image in it.
ONE_BANK = ((0x0, 0x140000000),)
# Where the first /reserved-memory child of those tests lies.
FIRST_RESERVED = 0x70000000
# The window of the bench, capped by the payload: 0x3000000 + 0xFE000000.
BENCH_TOP = BENCH_BASE + BENCH_WINDOW


def withheld_line(region: Region) -> str:
    return f"fdt:     withheld 0x{region[0]:016x}+0x{region[1]:016x}"


def withheld_count(count: int, pages: int) -> str:
    plural = "ranges" if count != 1 else "range"
    return f"fdt:     withheld {count} {plural}, {pages} pages"


def withheld_refused(region: Region) -> str:
    return (
        f"fdt:     withheld refused 0x{region[0]:016x}+0x{region[1]:016x}: "
        f"within 0x{CLEARANCE:016x} of the image"
    )


def pages_of(ranges: Sequence[Region]) -> int:
    return sum(size // PAGE_16K for _, size in ranges)


def lines_of(ranges: Sequence[Region]) -> list[str]:
    return [withheld_line(region) for region in ranges] + [
        withheld_count(len(ranges), pages_of(ranges))
    ]


def bench_with(banks: Sequence[Region], reserved: Sequence[Region] = ()) -> bytes:
    return build(bench_tree(banks=tuple(banks), reserved=tuple(reserved)))


@pytest.mark.parametrize(
    ("banks", "reserved", "hole"),
    [
        pytest.param(
            NETWORK_BANKS,
            ((0x0, 0x80000), (0x3FD23240, 0x37), (0x0, 0x0)),
            (0x3F400000, 0xC00000),
            id="over-the-network",
        ),
        pytest.param(
            CARD_BANKS,
            ((0x0, 0x80000), (0x3FD233A0, 0x37), (0x0, 0x0)),
            (0x3F800000, 0x800000),
            id="from-the-card",
        ),
    ],
)
def test_the_upper_bank_of_the_pi_5(
    driver: Driver, banks: tuple[Region, ...], reserved: tuple[Region, ...], hole: Region
) -> None:
    """The bench as its two boot modes describe it: two banks and a gap above
    the payload, with the firmware's 55 bytes in the gap.

    Today the kernel gets the first bank alone. With the property the window
    goes to the top of the second, 0xfd000000 from the base, and the gap is
    the one range withheld: 12 MiB over the network, 8 MiB from the card. The
    55 bytes lie inside it and the reservation at 0 below the base.
    """
    tree = build(bench_tree(banks=banks, reserved=reserved))
    got = driver.withheld(tree)
    assert got.status == WITHHELD_WIDENED
    assert got.end == 0x100000000
    assert got.end - BENCH_BASE == 0xFD000000
    assert got.ranges == [hole]
    assert got.lines == lines_of([hole])
    assert pages_of([hole]) == (768, 512)[(banks is CARD_BANKS)]
    # What the kernel gets today, and still would without the property.
    assert driver.limit(tree) == banks[0][0] + banks[0][1]


def test_the_banks_may_come_in_any_order_and_the_gap_may_be_anywhere(driver: Driver) -> None:
    """The upper node first, then a gap above 4 GiB: the window is the top of
    the highest bank whatever the order, and the gap is where the banks are
    not. The bank of the kernel alone is today's window, without a line."""
    tree = bench_with((NETWORK_BANKS[1], NETWORK_BANKS[0]))
    got = driver.withheld(tree)
    assert (got.status, got.end, got.ranges) == (
        WITHHELD_WIDENED,
        0x100000000,
        [(0x3F400000, 0xC00000)],
    )
    tree = bench_with(((0x0, 0x100000000), (0x104000000, 0x40000000)))
    got = driver.withheld(tree, BENCH_BASE, 0x13D000000)
    assert (got.status, got.end, got.ranges) == (
        WITHHELD_WIDENED,
        0x140000000,
        [(0x100000000, 0x4000000)],
    )
    got = driver.withheld(bench_with(((0x0, 0x100000000),)), BENCH_BASE, 0x13D000000)
    assert (got.status, got.end, got.ranges, got.lines) == (
        WITHHELD_NONE,
        0x100000000,
        [],
        [],
    )


def test_reserved_regions_inside_the_window_are_withheld(driver: Driver) -> None:
    """A /reserved-memory child aligned (0x70000000+0x1234), one unaligned
    (0x70008001+0x37), one below the base, one of length 0, and a memreserve
    entry.

    Today the first child ends the window at 0x70000000. The window now runs
    on to the cap of the payload, and the three regions inside it are
    withheld, each rounded out to a whole 16 KiB page."""
    tree = build(
        bench_tree(
            banks=ONE_BANK,
            reserved=(
                (0x70000000, 0x1234),
                (0x70008001, 0x37),
                (0x1000000, 0x1000),
                (0x71000000, 0x0),
            ),
        ),
        reservations=((0x90001000, 0x1000),),
    )
    got = driver.withheld(tree)
    expected = [(0x70000000, 0x4000), (0x70008000, 0x4000), (0x90000000, 0x4000)]
    assert (got.status, got.end, got.ranges) == (WITHHELD_WIDENED, BENCH_TOP, expected)
    assert got.lines == lines_of(expected)
    assert got.lines[-1] == "fdt:     withheld 3 ranges, 3 pages"
    assert driver.limit(tree) == FIRST_RESERVED


def test_more_ranges_than_the_property_holds_are_refused(driver: Driver) -> None:
    """/chosen/reserved-ranges has eight pairs: a ninth range keeps today's
    window whole, rather than widen it past a hole the kernel is not told of."""
    places = [FIRST_RESERVED + 0x1000000 * n for n in range(9)]

    def tree(regions: Sequence[Region]) -> bytes:
        return bench_with(ONE_BANK, regions)

    nine = [(place, 0x37) for place in places]
    got = driver.withheld(tree(nine))
    assert (got.status, got.end, got.ranges, got.lines) == (
        WITHHELD_TOO_MANY,
        FIRST_RESERVED,
        [],
        ["fdt:     withheld refused: more than 8 ranges"],
    )
    assert driver.limit(tree(nine)) == FIRST_RESERVED
    # Eight are published.
    got = driver.withheld(tree(nine[:8]))
    assert (got.status, got.ranges, got.lines) == (
        WITHHELD_WIDENED,
        [(place, PAGE_16K) for place in places[:8]],
        lines_of([(place, PAGE_16K) for place in places[:8]]),
    )
    # Nine regions of which two share a page: eight ranges.
    shared = [(places[0], 0x1000), (places[0] + PAGE_16K, 0x1000)]
    got = driver.withheld(tree(shared + nine[2:]))
    assert (got.status, got.ranges) == (
        WITHHELD_WIDENED,
        [(places[0], 2 * PAGE_16K)] + [(place, PAGE_16K) for place in places[2:]],
    )


@pytest.mark.parametrize("where", ["reserved", "memreserve"])
def test_a_range_within_64_mib_above_the_image_is_refused(driver: Driver, where: str) -> None:
    """XNU's first allocations come up from the end of boot_args in one piece:
    a withheld range that starts less than the clearance of fdt.h above it
    would be among them. The window is then today's, and the line names the
    range. One that starts at the clearance, or a byte into its first page,
    is taken: a range starts where its page does."""
    edge = BENCH_IMAGE_END + CLEARANCE

    def tree(start: int) -> bytes:
        if where == "reserved":
            return bench_with(ONE_BANK, ((start, 0x37),))
        return build(bench_tree(banks=ONE_BANK, reserved=()), reservations=((start, 0x37),))

    got = driver.withheld(tree(edge - PAGE_16K))
    assert (got.status, got.ranges, got.lines) == (
        WITHHELD_NEAR_IMAGE,
        [],
        [withheld_refused((edge - PAGE_16K, PAGE_16K))],
    )
    assert got.end == driver.limit(tree(edge - PAGE_16K)) == edge - PAGE_16K
    for start in (edge, edge + 1):
        got = driver.withheld(tree(start))
        assert (got.status, got.end, got.ranges) == (
            WITHHELD_WIDENED,
            BENCH_TOP,
            [(edge, PAGE_16K)],
        )
    assert driver.withheld(tree(edge - 1)).status == WITHHELD_NEAR_IMAGE


def test_a_gap_between_banks_within_the_clearance_is_refused(driver: Driver) -> None:
    """The same for what is no RAM: the first bank ends 34 MiB above the
    image, the second begins one page later."""
    low = BENCH_IMAGE_END + CLEARANCE - PAGE_16K
    banks = ((0x0, low), (low + PAGE_16K, 0x140000000 - low - PAGE_16K))
    got = driver.withheld(bench_with(banks))
    assert (got.status, got.lines) == (WITHHELD_NEAR_IMAGE, [withheld_refused((low, PAGE_16K))])
    assert got.end == driver.limit(bench_with(banks)) == low
    # The first bank ending exactly at the clearance: the gap is withheld.
    low += PAGE_16K
    banks = ((0x0, low), (low + PAGE_16K, 0x140000000 - low - PAGE_16K))
    got = driver.withheld(bench_with(banks))
    assert (got.status, got.end, got.ranges) == (
        WITHHELD_WIDENED,
        BENCH_TOP,
        [(low, PAGE_16K)],
    )


def test_the_window_is_capped_by_the_payload(driver: Driver) -> None:
    """The payload's own window ends inside the upper bank: the kernel gets up
    to there, and what the banks leave between them is still withheld."""
    tree = bench_with(NETWORK_BANKS)
    got = driver.withheld(tree, BENCH_BASE, 0x7D000000)
    assert (got.status, got.end, got.ranges) == (
        WITHHELD_WIDENED,
        0x80000000,
        [(0x3F400000, 0xC00000)],
    )
    # Two banks that touch: the same window, and no range at all.
    tree = bench_with(((0x0, 0x3F400000), (0x3F400000, 0xC0C00000)))
    got = driver.withheld(tree, BENCH_BASE, 0x7D000000)
    assert (got.status, got.end, got.lines) == (
        WITHHELD_WIDENED,
        0x80000000,
        [withheld_count(0, 0)],
    )
    # A window that ends before the hole, or one byte short of the top of the
    # first bank: today's window already reaches its end.
    for window, end in ((0x3C400000, 0x3F400000), (0x3C3FFFFF, 0x3F3FFFFF)):
        got = driver.withheld(bench_with(NETWORK_BANKS), BENCH_BASE, window)
        assert (got.status, got.end, got.lines) == (WITHHELD_NONE, end, [])


def test_what_crosses_the_edges_of_the_window_is_cut_to_them(driver: Driver) -> None:
    """A region that covers the base is cut to it, and refused with the image;
    one that runs past the top of the window ends there; one that ends below
    the base, or starts above the window, is not a range."""
    tree = bench_with(ONE_BANK, ((0x0, 0x90000000), (0xC0000000, 0x1000)))
    got = driver.withheld(tree)
    assert (got.status, got.lines) == (
        WITHHELD_NEAR_IMAGE,
        [withheld_refused((BENCH_BASE, 0x90000000 - BENCH_BASE))],
    )
    # It covers the base, so it never cut today's window: alone, with one bank,
    # it widens nothing and the window stays what it is today.
    tree = bench_with(ONE_BANK, ((0x0, 0x90000000),))
    got = driver.withheld(tree)
    assert (got.status, got.end, got.lines) == (WITHHELD_NONE, BENCH_TOP, [])
    tree = build(
        bench_tree(banks=ONE_BANK, reserved=()),
        reservations=(
            (0xC0000000, 0x80000000),
            (0x2000000, 0x800000),
            (0x120000000, 0x1000),
        ),
    )
    got = driver.withheld(tree)
    assert (got.status, got.end, got.ranges) == (
        WITHHELD_WIDENED,
        BENCH_TOP,
        [(0xC0000000, BENCH_TOP - 0xC0000000)],
    )


def test_ranges_are_rounded_out_merged_and_sorted(driver: Driver) -> None:
    """The 55 bytes in the hole, a child that straddles the hole's lower edge,
    two neighbours that make one range, and an unaligned one above: one range
    per cluster, lowest first."""
    tree = build(
        bench_tree(
            banks=NETWORK_BANKS,
            reserved=((0x3F3FF123, 0x24680), (0x70080001, 0x37), (0x70000000, 0x4000)),
        ),
        reservations=((0x3FD23240, 0x37), (0x70004000, 0x40)),
    )
    got = driver.withheld(tree)
    expected = [(0x3F3FC000, 0xC04000), (0x70000000, 0x8000), (0x70080000, 0x4000)]
    assert (got.status, got.ranges, got.lines) == (
        WITHHELD_WIDENED,
        expected,
        lines_of(expected),
    )
    assert got.lines[-1] == "fdt:     withheld 3 ranges, 772 pages"


def test_a_list_that_is_cut_short_gets_todays_window(driver: Driver) -> None:
    """The reader keeps sixteen banks, sixteen reserved regions and sixteen
    reservations. A full list may hold more: a bank that was not read would be
    taken for a hole, a reservation that was not read handed to the kernel. So
    a full list keeps today's window, where fifteen entries are read in full."""
    step = 0x10000000
    banks = tuple((n * step, step - (0x400000 if n else 0)) for n in range(16))
    window = 0x13D000000
    got = driver.withheld(bench_with(banks), BENCH_BASE, window)
    assert (got.status, got.lines) == (WITHHELD_NONE, [])
    assert got.end == driver.limit(bench_with(banks), BENCH_BASE, window)
    # Eight pages apart above the clearance, two regions in each: sixteen
    # regions are too many to be sure of, fifteen make the same eight ranges.
    pages = [BENCH_IMAGE_END + CLEARANCE + 2 * PAGE_16K * n for n in range(8)]
    pairs = [(page + offset, 0x37) for page in pages for offset in (1, 0x2001)]
    regions = pairs[:15]
    assert driver.withheld(bench_with(ONE_BANK, pairs)).status == WITHHELD_NONE
    got = driver.withheld(bench_with(ONE_BANK, regions))
    assert (got.status, got.ranges) == (WITHHELD_WIDENED, [(page, PAGE_16K) for page in pages])
    tree = build(bench_tree(banks=ONE_BANK, reserved=()), reservations=tuple(pairs))
    assert driver.withheld(tree).status == WITHHELD_NONE
    tree = build(bench_tree(banks=ONE_BANK, reserved=()), reservations=tuple(regions))
    assert (driver.withheld(tree).status, driver.withheld(tree).ranges) == (
        WITHHELD_WIDENED,
        [(page, PAGE_16K) for page in pages],
    )
    # Fifteen banks are read in full: the holes between them are more than eight.
    got = driver.withheld(bench_with(banks[:15]), BENCH_BASE, window)
    assert (got.status, got.lines) == (
        WITHHELD_TOO_MANY,
        ["fdt:     withheld refused: more than 8 ranges"],
    )


# --- The RAM of the panic log: two MiB the kernel must never be given ---
#
# The loader keeps the kernel's panic log across a restart in two MiB at
# 0x7FE00000 (bootloader/include/paniclog.h), which must be RAM in the
# firmware's tree and reserved by nobody (fdt_paniclog_ram). What the start has
# in them, and the pair the kernel withholds, is tests/test_loader_paniclog.py.

PANICLOG = (0x7FE00000, 0x200000)


@pytest.mark.parametrize(
    ("banks", "ram"),
    [
        pytest.param(CARD_BANKS, True, id="the-bench-4-gb"),
        pytest.param(NETWORK_BANKS, True, id="over-the-network-4-gb"),
        pytest.param(((0x0, 0x3F800000), (0x40000000, 0x40000000)), True, id="2-gb"),
        pytest.param(((0x0, 0x3F800000), (0x40000000, 0x80000000)), True, id="6-gb"),
        pytest.param(((0x0, 0x3F800000), (0x40000000, 0x100000000)), True, id="8-gb"),
        pytest.param(((0x0, 0x3F800000),), False, id="1-gb"),
        pytest.param(((0x40000000, 0x3FE00000),), False, id="a-bank-a-page-too-short"),
        pytest.param(((0x40000000, 0x3FDF0000),), False, id="two-pages-too-short"),
    ],
)
def test_the_two_mib_of_the_panic_log_are_ram_by_the_banks(
    driver: Driver, banks: tuple[Region, ...], ram: bool
) -> None:
    """Inside the upper bank of every board of 2 GB and more; no RAM on one of 1 GB,
    where the tree has the first bank alone."""
    if ram:
        assert driver.paniclog_ram(bench_with(banks)) == (1, "")
    else:
        assert driver.paniclog_ram(bench_with(banks)) == (0, "part of it is no RAM")


def test_the_two_mib_may_be_split_between_two_banks(driver: Driver) -> None:
    """The banks meet inside them: each byte is in one of the two."""
    banks = ((0x0, 0x3F800000), (0x40000000, 0x3FF00000), (0x7FF00000, 0x1000000))
    assert driver.paniclog_ram(bench_with(banks)) == (1, "")


def test_a_hole_inside_the_two_mib_is_no_ram(driver: Driver) -> None:
    """A byte of the two MiB in no bank: the firmware keeps a page of its own there."""
    banks = ((0x0, 0x3F800000), (0x40000000, 0x3FF00000), (0x7FF40000, 0x1000000))
    assert driver.paniclog_ram(bench_with(banks)) == (0, "part of it is no RAM")


def test_the_reservations_of_the_bench_leave_them_alone(driver: Driver) -> None:
    """The two captures: atf@0 below the kernel, and the 55 bytes in the hole."""
    for banks, reserved in (
        (CARD_BANKS, LOGGED_RESERVED_REGIONS),
        (NETWORK_BANKS, ((0x0, 0x80000), (0x3FD23240, 0x37), (0x0, 0x0))),
    ):
        assert driver.paniclog_ram(build(bench_tree(banks=banks, reserved=reserved))) == (1, "")


@pytest.mark.parametrize("where", ["reserved", "memreserve"])
@pytest.mark.parametrize(
    "region",
    [
        pytest.param((0x7FE00000, 0x200000), id="covering"),
        pytest.param((0x7FE00000, 0x37), id="the-first-bytes"),
        pytest.param((0x7FFFFFFF, 1), id="the-last-byte"),
        pytest.param((0x7FDFFFFF, 2), id="one-byte-each-side"),
        pytest.param((0x7FD00000, 0x100000), id="ending-at-the-start"),
        pytest.param((0x80000000, 0x1000), id="starting-at-the-end"),
    ],
)
def test_a_reservation_sharing_a_byte_with_them_refuses(
    driver: Driver, where: str, region: Region
) -> None:
    """A /reserved-memory child or an entry of the reservation block that touches
    the two MiB, a byte at either edge as much as the middle. One that ends where
    they begin, or begins where they end, shares nothing."""
    shares = not (region[0] + region[1] <= PANICLOG[0] or region[0] >= 0x80000000)
    tree = build(
        bench_tree(banks=CARD_BANKS, reserved=(region,) if where == "reserved" else ()),
        reservations=(region,) if where == "memreserve" else (),
    )
    got = driver.paniclog_ram(tree)
    assert got == ((0, "the firmware reserved part of it") if shares else (1, ""))


def test_a_reusable_pool_over_them_refuses(driver: Driver) -> None:
    """A linux,cma pool says of itself that it is RAM the OS may use: the loader
    takes it at its word for the MMU, not for the panic log."""
    root = bench_tree(banks=CARD_BANKS, reserved=())
    rmem = root.find("reserved-memory")
    rmem.add(
        Node(
            "linux,cma",
            {
                "compatible": strings("shared-dma-pool"),
                "reusable": b"",
                "reg": reg(PANICLOG, size_cells=1),
            },
        )
    )
    assert driver.paniclog_ram(build(root)) == (0, "the firmware reserved part of it")


def test_a_reservation_elsewhere_is_nothing(driver: Driver) -> None:
    tree = build(
        bench_tree(banks=CARD_BANKS, reserved=((0x70000000, 0x1234),)),
        reservations=((0x1000000, 0x1000), (0x3FD233A0, 0x37)),
    )
    assert driver.paniclog_ram(tree) == (1, "")


def test_without_a_tree_no_ram_is_kept(driver: Driver) -> None:
    """No tree, or one that is no tree: the two MiB cannot be known for RAM."""
    for tree in (b"", b"\0" * 40, b"not a device tree at all" * 100, build(bench_tree())[:39]):
        assert driver.paniclog_ram(tree) == (0, "no tree")


def test_a_tree_that_says_nothing_of_its_banks_refuses(driver: Driver) -> None:
    """A tree with no /memory node; one whose list of banks is cut short at sixteen,
    for a bank that was not read may be the one that is no RAM."""
    assert driver.paniclog_ram(build(Node("", {}))) == (0, "the tree has no /memory bank")
    step = 0x10000000
    banks = tuple((n * step, step - (0x400000 if n else 0)) for n in range(16))
    assert driver.paniclog_ram(bench_with(banks)) == (
        0,
        "the tree does not say all of its /memory banks",
    )
    # Fifteen banks are read whole: each is a page short of its 256 MiB, so a hole
    # lies from 0x7fc00000 to the next bank at 4 GiB, and the two MiB are in it.
    assert driver.paniclog_ram(bench_with(banks[:15])) == (0, "part of it is no RAM")
    # Fifteen whole banks, the last ending at 4 GiB: the two MiB are RAM.
    whole = ((0x0, 0x400000), *((n * step, step) for n in range(1, 15)))
    assert driver.paniclog_ram(bench_with(whole)) == (1, "")


def test_without_a_tree_the_window_is_the_payload_s(driver: Driver) -> None:
    """No tree: no bank is known, so the payload's window is all there is."""
    for tree in (b"", b"\0" * 40, b"not a device tree at all" * 100, build(bench_tree())[:39]):
        got = driver.withheld(tree)
        assert (got.status, got.end, got.lines) == (WITHHELD_NONE, BENCH_TOP, [])


def test_a_tree_at_address_0(driver: Driver) -> None:
    """The loader may be handed a tree at address 0 (fdt.h): the blob's
    address reaches the reader as an integer, never as a C pointer.

    The host cannot map page zero (mmap answers ENOMEM), so no valid tree can
    be put there for a test. The driver hands the reader a tree whose blob is
    at 0 and has nothing to read there: the answer is today's window, as with
    no tree, and nothing is read at address 0, which the sanitizers report.
    """
    got = driver.withheld(b"", readable=False)
    assert (got.status, got.end, got.ranges, got.lines) == (WITHHELD_NONE, BENCH_TOP, [], [])


# --- The model: what the lines of a report imply, on any tree ---


def model_withheld(
    banks: Sequence[Region],
    reserved: Sequence[Region],
    memreserve: Sequence[Region],
    base: int,
    window: int,
    image_end: int,
) -> tuple[int, int, list[Region]]:
    """(end, status, ranges) as one reads them off a report: today's limit is
    the one of the bench logs; above it, the top of the highest bank capped by
    the window; inside it, what is between the banks and what is reserved,
    each rounded out to a page."""
    regions = {"memory": list(banks), "reserved": list(reserved), "memreserve": list(memreserve)}
    today = limit_of_regions(regions, base, window)
    ends = [start + size for start, size in banks if start + size > base]
    if not ends:
        return today, WITHHELD_NONE, []
    end = min(max(ends), base + window)
    if end <= today:
        return today, WITHHELD_NONE, []

    def clip(region: Region) -> Region | None:
        start, stop = max(region[0], base), min(region[0] + region[1], end)
        return (start, stop - start) if start < stop else None

    kept: list[Region] = []
    for interval in sorted(filter(None, map(clip, banks))):
        if kept and kept[-1][0] + kept[-1][1] >= interval[0]:
            kept[-1] = (
                kept[-1][0],
                max(kept[-1][0] + kept[-1][1], interval[0] + interval[1]) - kept[-1][0],
            )
        else:
            kept.append(interval)
    raw: list[Region] = []
    cursor = base
    for start, size in [*kept, (end, 0)]:
        if cursor < start:
            raw.append((cursor, start - cursor))
        cursor = max(cursor, start + size)
    raw += list(filter(None, map(clip, [*reserved, *memreserve])))
    out: list[Region] = []
    for start, stop in sorted((s & -PAGE_16K, (s + n + PAGE_16K - 1) & -PAGE_16K) for s, n in raw):
        if out and out[-1][0] + out[-1][1] >= start:
            out[-1] = (out[-1][0], max(out[-1][0] + out[-1][1], stop) - out[-1][0])
        else:
            out.append((start, stop - start))
    if len(out) > 8:
        return today, WITHHELD_TOO_MANY, []
    if any(start < image_end + CLEARANCE for start, _ in out):
        return today, WITHHELD_NEAR_IMAGE, [next(r for r in out if r[0] < image_end + CLEARANCE)]
    return end, WITHHELD_WIDENED, out


BENCH_RANDOM_SEED = 37


RandomTree = tuple[bytes, list[Region], list[Region], list[Region], int]


def random_bench_trees(rng: random.Random) -> Iterator[RandomTree]:
    """(tree, banks, reserved regions, reservations, window): banks, regions
    and reservations drawn at random around the edges that matter (the base,
    the image, the clearance, the top of the window, whole pages), on the shape
    of the bench tree."""
    marks = [
        0x0,
        0x1000000,
        BENCH_BASE,
        BENCH_IMAGE_END,
        BENCH_IMAGE_END + CLEARANCE,
        FIRST_RESERVED,
        0xC0000000,
        0x100000000,
        BENCH_TOP,
    ]

    def address() -> int:
        return max(0, rng.choice(marks) + PAGE_16K * rng.randint(-3, 400))

    def size() -> int:
        return rng.choice([0, rng.randint(1, 3 * PAGE_16K), PAGE_16K * rng.randint(1, 300)])

    while True:
        banks = [(address(), size()) for _ in range(rng.randint(1, 4))]
        reserved = [(address(), size()) for _ in range(rng.randint(0, 6))]
        memreserve = [(address(), size()) for _ in range(rng.randint(0, 4))]
        window = rng.choice([0x7D000000, BENCH_WINDOW, 0x13D000000])
        yield (
            build(
                bench_tree(banks=tuple(banks), reserved=tuple(reserved), memory_cells=(2, 2)),
                reservations=tuple(memreserve),
            ),
            banks,
            reserved,
            memreserve,
            window,
        )


def test_random_trees_match_the_model(driver: Driver) -> None:
    """The reader answers what the model does, line for line."""
    for tree, banks, reserved, memreserve, window in itertools.islice(
        random_bench_trees(random.Random(BENCH_RANDOM_SEED)), 300
    ):
        end, status, ranges = model_withheld(
            banks, reserved, memreserve, BENCH_BASE, window, BENCH_IMAGE_END
        )
        got = driver.withheld(tree, BENCH_BASE, window)
        assert (got.end, got.status) == (end, status), (banks, reserved, memreserve, window)
        if status == WITHHELD_WIDENED:
            assert got.ranges == ranges
            assert got.lines == lines_of(ranges)
        elif status == WITHHELD_NEAR_IMAGE:
            assert got.lines == [withheld_refused(ranges[0])]
        elif status == WITHHELD_TOO_MANY:
            assert got.lines == ["fdt:     withheld refused: more than 8 ranges"]
        else:
            assert got.lines == []
        # Never less than today's window, never past the payload's.
        assert driver.limit(tree, BENCH_BASE, window) <= end <= BENCH_BASE + window


# --- Q37: what the kernel reads of what the loader wrote ---
#
# The packer builds the tree of the payload with /chosen/reserved-ranges, empty
# (tools.payload pack --upper-bank). The loader's walker (bootloader/src/adt.c)
# does with it what the handoff does; the kernel's reader, as the patch that
# adds it carries it, reads it back. The kernel must withhold exactly the pages
# the loader named, and the packer must find them again (tools.payload info).

# The QEMU proof: the kernel at 0x43000000 on a virt machine of 4 GiB, the end
# of boot_args as its serial log prints it (topOfKernelData).
QEMU_BASE = 0x43000000
QEMU_WINDOW = 0xFE000000
QEMU_IMAGE_END = 0x44A5C000


def upper_adt(base: int, end: int) -> bytes:
    """The packer's tree for the window base..end, as --upper-bank packs it."""
    return build_adt(PI5, dram_base=base, dram_size=end - base, reserved_ranges=True)


def through_the_kernel(
    kernel: KernelDriver, got: Withheld, base: int, status: int, ranges: Sequence[Region]
) -> None:
    """The loader answered ``got`` for a tree. With the property in the tree,
    the kernel withholds exactly the ranges of a widened window, and nothing
    when the window stayed today's or was refused; the packer reads the tree
    back as the loader left it."""
    pairs = tuple(got.ranges) if status == WITHHELD_WIDENED else ()
    read = kernel.run(upper_adt(base, got.end), base, got.end, *pairs)
    assert read.has == 1
    assert reserved_ranges(read.tree) == list(pairs), (
        "the packer does not read what the loader wrote"
    )
    if status == WITHHELD_WIDENED:
        assert (read.wrote, read.ranges, read.pages, read.differ) == (
            len(pairs),
            ranges,
            pages_of(ranges),
            0,
        ), "the kernel does not withhold the pages the loader named"
    else:
        assert (read.wrote, read.ranges, read.pages, read.differ) == (0, [], 0, 0)


@pytest.mark.parametrize(
    ("banks", "reserved", "hole"),
    [
        pytest.param(
            NETWORK_BANKS,
            ((0x0, 0x80000), (0x3FD23240, 0x37), (0x0, 0x0)),
            (0x3F400000, 0xC00000),
            id="over-the-network",
        ),
        pytest.param(
            CARD_BANKS,
            ((0x0, 0x80000), (0x3FD233A0, 0x37), (0x0, 0x0)),
            (0x3F800000, 0x800000),
            id="from-the-card",
        ),
    ],
)
def test_on_the_bench_the_kernel_withholds_the_gap_the_loader_named(
    driver: Driver,
    kernel: KernelDriver,
    banks: tuple[Region, ...],
    reserved: tuple[Region, ...],
    hole: Region,
) -> None:
    """The Pi 5 as its two boot modes describe it. The gap between the banks is
    the one range withheld: 768 pages over the network, 512 from the card."""
    got = driver.withheld(build(bench_tree(banks=banks, reserved=reserved)))
    assert (got.status, got.end, got.ranges) == (WITHHELD_WIDENED, 0x100000000, [hole])
    through_the_kernel(kernel, got, BENCH_BASE, WITHHELD_WIDENED, [hole])


def test_without_the_opt_in_the_kernel_withholds_nothing(
    driver: Driver, kernel: KernelDriver
) -> None:
    """A payload packed without --upper-bank: the handoff does not widen the
    window, writes nothing, and the kernel withholds nothing, whatever the
    firmware's tree holds above the bank of the kernel."""
    tree = bench_with(NETWORK_BANKS, ((0x3FD23240, 0x37),))
    today = driver.limit(tree)
    assert today == NETWORK_BANKS[0][0] + NETWORK_BANKS[0][1] == 0x3F400000
    plain = build_adt(PI5, dram_base=BENCH_BASE, dram_size=today - BENCH_BASE)
    assert b"reserved-ranges" not in plain
    read = kernel.run(plain, BENCH_BASE, today, (0x3F400000, 0xC00000))
    assert (read.has, read.wrote, read.ranges, read.pages, read.differ) == (0, 0, [], 0, 0)
    assert read.tree == plain
    assert reserved_ranges(read.tree) is None


def test_under_qemu_the_kernel_withheld_what_the_loader_published(
    driver: Driver, kernel: KernelDriver
) -> None:
    """The regions of the QEMU proof (the serial log of 2026-12-06): one bank of
    4 GiB; a /reserved-memory child aligned, one unaligned, one below the base,
    one of length 0, a hole of 4 MiB with 55 bytes of the firmware inside it,
    and a memreserve entry. The loader published "4 ranges, 259 pages" and the
    kernel printed "reserved ranges: 4, 259 pages withheld"."""
    tree = build(
        bench_tree(
            banks=((0x40000000, 0x100000000),),
            reserved=(
                (0x70000000, 0x1234),
                (0x70008001, 0x37),
                (0x1000000, 0x1000),
                (0x7100000, 0x0),
                (0x80000000, 0x400000),
                (0x80012340, 0x37),
            ),
        ),
        reservations=((0x90001000, 0x1000),),
    )
    ranges = [
        (0x70000000, PAGE_16K),
        (0x70008000, PAGE_16K),
        (0x80000000, 0x400000),
        (0x90000000, PAGE_16K),
    ]
    got = driver.withheld(tree, QEMU_BASE, QEMU_WINDOW, image_end=QEMU_IMAGE_END)
    assert (got.status, got.end, got.ranges) == (WITHHELD_WIDENED, 0x140000000, ranges)
    assert (
        got.lines == lines_of(ranges) and got.lines[-1] == "fdt:     withheld 4 ranges, 259 pages"
    )
    through_the_kernel(kernel, got, QEMU_BASE, WITHHELD_WIDENED, ranges)
    # Today the window stops at the first of those children.
    assert driver.limit(tree, QEMU_BASE, QEMU_WINDOW) == 0x70000000


def test_a_gap_above_4_gib_is_withheld_by_its_pages(driver: Driver, kernel: KernelDriver) -> None:
    """RAM to 5 GiB in two banks: the gap at 4 GiB is named by addresses the
    kernel's reader handles whole, first page and last page included."""
    tree = bench_with(((0x0, 0x100000000), (0x104000000, 0x40000000)))
    got = driver.withheld(tree, BENCH_BASE, 0x13D000000)
    assert (got.status, got.end, got.ranges) == (
        WITHHELD_WIDENED,
        0x140000000,
        [(0x100000000, 0x4000000)],
    )
    through_the_kernel(kernel, got, BENCH_BASE, WITHHELD_WIDENED, [(0x100000000, 0x4000000)])


def test_on_random_trees_the_kernel_withholds_exactly_what_the_loader_named(
    driver: Driver, kernel: KernelDriver
) -> None:
    """The random trees of the model, one in ten through the kernel's end:
    widened, refused or left as today's, the kernel withholds the ranges the
    loader published and no other page."""
    trees = random_bench_trees(random.Random(BENCH_RANDOM_SEED))
    for index, (tree, banks, reserved, memreserve, window) in enumerate(
        itertools.islice(trees, 300)
    ):
        if index % 10:
            continue
        end, status, ranges = model_withheld(
            banks, reserved, memreserve, BENCH_BASE, window, BENCH_IMAGE_END
        )
        got = driver.withheld(tree, BENCH_BASE, window)
        assert (got.end, got.status) == (end, status)
        through_the_kernel(kernel, got, BENCH_BASE, status, ranges)


# --- The framebuffer the bootloader sets (boot_args.Video) ---


# /chosen/log of the firmware's tree at run time, as the test stub printed it
# on 2026-12-06 at 11:20 (logs/uart_20261206-111941.log): the address and the
# size of the log of the bootloader, 512 KiB in the hole above the first bank.
BENCH_LOG: Region = (0x3FF23000, 0x80000)
# The framebuffer of the bench: 32 bpp over the network (logs/
# uart_20261206-124956.log), 16 bpp from the card (-092252.log) and over the
# network (-140959.log).
NETWORK_STATEMENT = "disp 1 max-fb 1 1920x1080 stride 7680 base 0x3f400000"
CARD_STATEMENT = "disp 1 max-fb 1 1920x1080 stride 3840 base 0x3f800000"

# The log of the bootloader as the loader dumped it on the Pi 5 on 2026-12-06
# at 13:58 (logs/uart_20261206-135819.log): a file header that starts with
# "GOLV", then records of 12 bytes of header, the time in microseconds, the
# flags and 0x00010000, each little-endian, and the text; the next record's
# header comes right after the text, with nothing between.
LOG_HEAD = bytes.fromhex(
    "474f4c56 00000000 c8000000 0030f2ff 18ba7e01 00000000"
    " 00000000 03000000 02000000 3830f2ff 01000000 3870f2ff"
    " 00000000 00000000 41535254"
)
LOG_TAG = 0x00010000


def log_record(time_us: int, text: bytes, flags: int = 0x00450000) -> bytes:
    """One record of the bootloader's log: its header, then its text."""
    return struct.pack("<III", time_us, flags, LOG_TAG) + text


def bootloader_log(*records: bytes, stale: bytes = b"") -> bytes:
    """A log of the bootloader: its head, its records, then what an earlier
    boot may have left beyond them."""
    return LOG_HEAD + b"".join(records) + stale


# The records of the boot of 13:58 around the framebuffer, their times from
# the dump and from the UART: 16.19 s, then 24.10 s.
BOOTLOADER_LOG = bootloader_log(
    log_record(0x00F71100, b"FB framebuffer_swap 1"),
    log_record(0x00F71A00, b"Select resolution HDMI1/2 hotplug 1 max_mode 2"),
    log_record(0x00F71F7D, b"FB0 " + NETWORK_STATEMENT.encode()),
    log_record(
        0x016FB587, b"initramfs (payload.bin) loaded to 0x8000000 (size 0x19c3510)", 0x00480000
    ),
    log_record(0x016FB700, b"dtb_file 'bcm2712-rpi-5-b.dtb'", 0x00480000),
)
NETWORK_FB_LINE = "fb:      0x000000003f400000 1920x1080x32, stride 7680, from the bootloader's log"
CARD_FB_LINE = "fb:      0x000000003f800000 1920x1080x16, stride 3840, from the bootloader's log"
FB_OUTPUT = re.compile(r"fb result: (-?\d+)\n(fb:      [^\n]*)\n")


def assert_refused(line: str, reason: str, statement: str | None = None) -> None:
    """The "fb:" line of a refusal: its reason; with the statement of the log
    that was read, what the log holds and where (the range it names too, when
    it got to its address); the reason alone otherwise."""
    assert line.startswith("fb:      refused"), line
    assert f": {reason}" in line, line
    if statement is None:
        assert line.endswith(f": {reason}"), line
        return
    found = re.search(rf": {re.escape(reason)} at (0x[0-9a-f]+): (.*)$", line)
    assert found is not None, line
    assert found[2] == '"' + statement + '"', line


def escaped(raw: bytes) -> str:
    """What the loader prints for bytes of the log: a byte that is not text as
    an escape, the others as they are."""
    return "".join(chr(b) if 0x20 <= b < 0x7F else f"\\x{b:02x}" for b in raw)


def framebuffer_of_log(driver: Driver, log: bytes) -> tuple[int, str]:
    """What fdt_fb_from_log makes of a log: its result and the line the loader
    prints."""
    text = driver.run(log, "fb-log")
    found = FB_OUTPUT.fullmatch(text)
    assert found is not None, text
    return int(found[1]), found[2]


def tree_with_log(banks: Sequence[Region], log_size: int) -> bytes:
    """The bench tree, without reserved children, and a /chosen/log of
    log_size bytes where the capture of 11:20 has it."""
    root = bench_tree(banks=banks, reserved=())
    root.add(Node("chosen", {"log": cells(BENCH_LOG[0], log_size)}))
    return build(root)


def framebuffer_of_tree(
    driver: Driver, tree: bytes, log: bytes, ram_end: int, *widened: int
) -> tuple[int, str]:
    """What fdt_framebuffer hands over: its result and the line the loader
    prints. The log is the file the driver scans where the tree says the
    bootloader's is; the last three arguments widen the window, as the loader
    does for the upper bank."""
    path = driver.tree.with_name("bootloader.log")
    driver.tree.write_bytes(tree)
    path.write_bytes(log)
    result = subprocess.run(
        [
            str(driver.binary),
            str(driver.tree),
            "framebuffer",
            str(path),
            hex(ram_end),
            *map(hex, widened),
        ],
        capture_output=True,
        text=True,
        timeout=10,
        check=False,
    )
    assert result.returncode == 0, f"exit {result.returncode}: {result.stderr}"
    text = result.stdout.replace("\r\n", "\n")
    found = FB_OUTPUT.fullmatch(text)
    assert found is not None, text
    return int(found[1]), found[2]


def test_the_log_of_the_bootloader(driver: Driver) -> None:
    """/chosen/log: two 32-bit numbers, whatever the cells of the root, an
    address and a size inside the RAM of the tree, from the start of its first
    bank to the end of its highest."""

    def logged(prop: bytes | None, banks: Sequence[Region] = NETWORK_BANKS) -> bytes:
        root = bench_tree(banks=banks, root_cells=(1, 1))
        if prop is not None:
            root.add(Node("chosen", {"log": prop}))
        return build(root)

    found = f"log: 0x{BENCH_LOG[0]:016x}+0x{BENCH_LOG[1]:016x}\n"
    assert driver.run(logged(cells(*BENCH_LOG)), "log") == found
    top = 0x100000000  # the end of the upper bank
    assert driver.run(logged(cells(top - 0x10000, 0x10000)), "log") == (
        f"log: 0x{top - 0x10000:016x}+0x{0x10000:016x}\n"
    )
    assert driver.run(logged(None), "log") == "log: none: the tree has no /chosen/log\n"
    not_two = "log: none: /chosen/log is not two 32-bit numbers\n"
    assert driver.run(logged(cells(BENCH_LOG[0])), "log") == not_two
    assert driver.run(logged(cells(*BENCH_LOG, 0)), "log") == not_two
    bad_size = "log: none: /chosen/log is empty, longer than the reader scans, or wraps\n"
    assert driver.run(logged(cells(BENCH_LOG[0], 0)), "log") == bad_size
    assert driver.run(logged(cells(BENCH_LOG[0], 0x400001)), "log") == bad_size
    outside = "log: none: /chosen/log is not within the RAM of the tree\n"
    assert driver.run(logged(cells(top - 0x8000, 0x80000)), "log") == outside  # past the top
    # Above the only bank of a tree that has no upper one.
    assert driver.run(logged(cells(*BENCH_LOG), (NETWORK_BANKS[0],)), "log") == outside
    assert driver.run(logged(cells(*BENCH_LOG), ()), "log") == outside  # no bank at all


def test_the_framebuffer_of_the_bench_as_the_log_holds_it(driver: Driver) -> None:
    """The records of the boot of 13:58: the framebuffer of the network boot,
    32 bpp; blanks and tabs between the words come to the same."""
    assert framebuffer_of_log(driver, BOOTLOADER_LOG) == (1, NETWORK_FB_LINE)
    spaced = BOOTLOADER_LOG.replace(
        b"FB0 " + NETWORK_STATEMENT.encode(),
        b"FB0 \t disp  1   max-fb 1  1920x1080\tstride 7680 \t base 0x3f400000 ",
    )
    assert framebuffer_of_log(driver, spaced) == (1, NETWORK_FB_LINE)


@pytest.mark.parametrize(
    "time",
    [
        0x0122410A,
        0x01220A0A,
        0x0122410D,
        0x0122000D,
        0x01220A0D,
        0x01224100,
        0x01220A41,
        0x01220041,
    ],
    ids=hex,
)
def test_the_time_of_the_next_record_may_look_like_the_end_of_a_line(
    driver: Driver, time: int
) -> None:
    """The next record begins with the low byte of its time: 0x0A is a newline too
    (the black screen of 2026-12-22, one boot in 256), 0x0D a carriage return."""
    log = bootloader_log(
        log_record(0x0121FF00, b"FB0 " + NETWORK_STATEMENT.encode()),
        log_record(time, b"after it", 0x00480000),
    )
    assert framebuffer_of_log(driver, log) == (1, NETWORK_FB_LINE)


UNREADABLE = "a line FB0 the loader cannot read"
STATEMENTS = [
    pytest.param(CARD_STATEMENT, 1, "0x000000003f800000 1920x1080x16, stride 3840", id="card"),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 7680 base 0x3F400000",
        1,
        "0x000000003f400000 1920x1080x32, stride 7680",
        id="upper-case digits",
    ),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 7680 base 3f400000",
        1,
        "0x000000003f400000 1920x1080x32, stride 7680",
        id="no 0x",
    ),
    pytest.param(
        "disp 0 max-fb 1 1280x720 stride 2560 base 0x3f800000",
        1,
        "0x000000003f800000 1280x720x16, stride 2560",
        id="nothing plugged",
    ),
    pytest.param("disp 1 max-fb 1 1920x1080 stride 7680", -1, UNREADABLE, id="no address"),
    pytest.param(f"{NETWORK_STATEMENT} on HDMI1", -1, UNREADABLE, id="words after the address"),
    pytest.param(
        "disp 1 max-fb 1 1920x0 stride 7680 base 0x3f400000", -1, UNREADABLE, id="no height"
    ),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 0 base 0x3f400000", -1, UNREADABLE, id="no stride"
    ),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 7681 base 0x3f400000",
        -1,
        UNREADABLE,
        id="stride not a multiple of the width",
    ),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 7680 base 0x10000000000000000",
        -1,
        UNREADABLE,
        id="address too wide",
    ),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 99999999999 base 0x3f400000",
        -1,
        UNREADABLE,
        id="number too wide",
    ),
    pytest.param(
        "disp 1 max-fb 2 1920x1080 stride 7680 base 0x3f400000",
        1,
        "0x000000003f400000 1920x1080x32, stride 7680",
        id="two framebuffers allowed",
    ),
    pytest.param("", -1, UNREADABLE, id="nothing after FB0"),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 5760 base 0x3f400000",
        -1,
        "a depth the loader does not hand to the kernel",
        id="24 bpp",
    ),
    pytest.param(
        "disp 1 max-fb 1 1920x1080 stride 1920 base 0x3f400000",
        -1,
        "a depth the loader does not hand to the kernel",
        id="8 bpp",
    ),
]


@pytest.mark.parametrize(("statement", "result", "rest"), STATEMENTS)
def test_a_statement_of_the_log(driver: Driver, statement: str, result: int, rest: str) -> None:
    """What the loader makes of one record "FB0 ...", read to the next one."""
    log = bootloader_log(
        log_record(0x00F71F7D, b"FB0 " + statement.encode()),
        log_record(0x016FB587, b"after it", 0x00480000),
    )
    got, line = framebuffer_of_log(driver, log)
    assert got == result, line
    if result == 1:
        assert line == f"fb:      {rest}, from the bootloader's log"
    else:
        assert_refused(line, rest, "FB0 " + statement)


def test_the_first_statement_of_the_log_is_the_one_read(driver: Driver) -> None:
    """The records of the boot in progress come from the start of the log: the
    first record that states a framebuffer is the one read, and a first one the
    loader cannot read is not replaced by a second."""
    good = log_record(0x00F71F7D, f"FB0 {NETWORK_STATEMENT}".encode())
    other = log_record(0x00F71F7D, f"FB0 {CARD_STATEMENT}".encode())
    after = log_record(0x016FB587, b"after it", 0x00480000)
    assert framebuffer_of_log(driver, bootloader_log(other, after, stale=good)) == (1, CARD_FB_LINE)
    assert framebuffer_of_log(driver, bootloader_log(good, after, stale=other)) == (
        1,
        NETWORK_FB_LINE,
    )
    assert framebuffer_of_log(driver, bootloader_log(good, stale=other)) == (1, NETWORK_FB_LINE)
    unreadable = log_record(0x00F71F7D, f"FB0 {NETWORK_STATEMENT} on HDMI1".encode())
    got, line = framebuffer_of_log(driver, bootloader_log(unreadable, after, stale=good))
    assert got == -1
    assert_refused(line, UNREADABLE, "FB0 " + NETWORK_STATEMENT + " on HDMI1")
    assert framebuffer_of_log(driver, bootloader_log(after)) == (
        0,
        "fb:      none: the log of the bootloader states no framebuffer",
    )
    assert framebuffer_of_log(driver, b"") == (
        0,
        "fb:      none: the log of the bootloader states no framebuffer",
    )


def test_a_statement_needs_the_record_that_follows(driver: Driver) -> None:
    """The text of a record ends where the next record's header begins. With
    no record after the statement and the end of the log after it, one cut
    short, one whose flags are out of shape, or no byte 0 within the bytes a
    statement may take, nothing tells where the address ends: refused, and the
    refusal shows the bytes that followed."""
    stated = "FB0 " + NETWORK_STATEMENT
    statement = log_record(0x00F71F7D, stated.encode())
    later = log_record(0x016FB587, b"after it", 0x00480000)
    unreadable = "no record of the log follows the statement"
    # The four bytes of the time of the header that is not a record.
    time = escaped(later[:4])
    cases = [
        (bootloader_log(statement), stated),
        (bootloader_log(statement, later[:4]), stated + time),
        (
            bootloader_log(statement, log_record(0x016FB587, b"after it", 0x00450100)),
            stated + time,  # the byte 0 of its flags ends the line
        ),
        # Up to the 96 bytes the loader keeps of a statement.
        (bootloader_log(statement, b"x" * 200), stated + "x" * (96 - len(stated))),
    ]
    for log, shown in cases:
        got, line = framebuffer_of_log(driver, log)
        assert got == -1, line
        assert_refused(line, unreadable, shown)


def test_a_last_statement_ends_at_the_byte_0_after_it(driver: Driver) -> None:
    """When the statement is the last record the bootloader wrote (the board,
    2026-12-08, logs/uart_20261208-022611.log), no header follows it, but a
    byte 0 of the log ends its line: the statement is read to there, and its
    address must be a multiple of 4 KiB."""
    stated = "FB0 " + NETWORK_STATEMENT
    statement = log_record(0x00F71F7D, stated.encode())
    accepted = [
        bootloader_log(statement, bytes(64)),  # the log not written past it
        # A header of an earlier boot, whose time goes back and opens with 0.
        bootloader_log(statement, log_record(0x00F00000, b"after it", 0x00480000)),
    ]
    for log in accepted:
        assert framebuffer_of_log(driver, log) == (1, NETWORK_FB_LINE)
    # A digit run on from the bytes after the address: off the 4 KiB, refused.
    got, line = framebuffer_of_log(driver, bootloader_log(statement, b"8" + bytes(8)))
    assert got == -1, line
    assert_refused(line, "no record of the log follows the statement", stated + "8")
    # Words after the address before the byte 0: refused.
    got, line = framebuffer_of_log(driver, bootloader_log(statement, b" on HDMI1" + bytes(8)))
    assert got == -1, line
    assert_refused(line, "no record of the log follows the statement", stated + " on HDMI1")


def test_only_a_record_that_starts_with_it_states_a_framebuffer(driver: Driver) -> None:
    """ "FB0" inside the text of a record, the statement of another framebuffer,
    a text that starts "FB0" with no header before it: nothing."""
    statement = f"FB0 {NETWORK_STATEMENT}".encode()
    after = log_record(0x016FB587, b"after it", 0x00480000)
    none = (0, "fb:      none: the log of the bootloader states no framebuffer")
    for log in (
        bootloader_log(log_record(0x00F71F7D, b"xF" + statement), after),
        bootloader_log(log_record(0x00F71F7D, b"about " + statement), after),
        bootloader_log(log_record(0x00F71F7D, statement.replace(b"FB0 ", b"FB1 ")), after),
        bootloader_log(log_record(0x00F71F7D, b"FB framebuffer_swap 1"), after),
        statement + after,  # no file header, no header before it
    ):
        assert framebuffer_of_log(driver, log) == none


def test_the_framebuffer_of_the_network_boot(driver: Driver) -> None:
    """The bench over the network: the framebuffer is at the end of the first
    bank, the start of the hole, 8 MiB of the 12 the hole holds."""
    tree = tree_with_log(NETWORK_BANKS, len(BOOTLOADER_LOG))
    # The window of the upper bank: the hole is withheld, and the framebuffer
    # is inside it.
    got = driver.withheld(tree, BENCH_BASE, BENCH_WINDOW)
    assert (got.status, got.ranges) == (WITHHELD_WIDENED, [(0x3F400000, 0xC00000)])
    assert framebuffer_of_tree(
        driver, tree, BOOTLOADER_LOG, 0x100000000, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END
    ) == (1, NETWORK_FB_LINE)
    # Today's window: the framebuffer is above it.
    assert framebuffer_of_tree(driver, tree, BOOTLOADER_LOG, 0x3F400000) == (1, NETWORK_FB_LINE)


def test_the_framebuffer_of_the_card_boot(driver: Driver) -> None:
    """From the card, where the first bank ends at 0x3f800000 and the hole
    holds 8 MiB: 16 bpp, 4 MiB."""
    log = BOOTLOADER_LOG.replace(NETWORK_STATEMENT.encode(), CARD_STATEMENT.encode())
    tree = tree_with_log(CARD_BANKS, len(log))
    got = driver.withheld(tree, BENCH_BASE, BENCH_WINDOW)
    assert (got.status, got.ranges) == (WITHHELD_WIDENED, [(0x3F800000, 0x800000)])
    assert framebuffer_of_tree(
        driver, tree, log, 0x100000000, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END
    ) == (1, CARD_FB_LINE)
    assert framebuffer_of_tree(driver, tree, log, CARD_BANKS[0][1]) == (1, CARD_FB_LINE)


def test_a_framebuffer_the_kernel_would_allocate_is_refused(driver: Driver) -> None:
    """A framebuffer in RAM the kernel is given is refused: at 2 GiB of a
    single bank of 4 GiB, where nothing is withheld, and in the upper bank of
    the bench, where only the hole is. A window that stops below it takes it."""
    log = BOOTLOADER_LOG.replace(b"base 0x3f400000", b"base 0x80000000")
    taken = "fb:      0x0000000080000000 1920x1080x32, stride 7680, from the bootloader's log"
    stated = "FB0 " + NETWORK_STATEMENT.replace("0x3f400000", "0x80000000")

    one_bank = tree_with_log(((0x0, 0x100000000),), len(log))
    # One bank: today's window already reaches the top, and withholds nothing.
    assert driver.withheld(one_bank, BENCH_BASE, BENCH_WINDOW).status == WITHHELD_NONE
    got, line = framebuffer_of_tree(driver, one_bank, log, 0x100000000)
    assert got == -1
    assert_refused(line, "memory the kernel would allocate", stated)
    assert framebuffer_of_tree(driver, one_bank, log, 0x7D000000) == (1, taken)

    two_banks = tree_with_log(NETWORK_BANKS, len(log))
    got = driver.withheld(two_banks, BENCH_BASE, BENCH_WINDOW)
    assert (got.status, got.ranges) == (WITHHELD_WIDENED, [(0x3F400000, 0xC00000)])
    got, line = framebuffer_of_tree(
        driver, two_banks, log, 0x100000000, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END
    )
    assert got == -1
    assert_refused(line, "memory the kernel would allocate", stated)
    # Today's window stops at the end of the first bank: the framebuffer is above it.
    assert framebuffer_of_tree(driver, two_banks, log, 0x3F400000) == (1, taken)


def test_without_a_log_or_a_framebuffer_nothing_is_handed_over(driver: Driver) -> None:
    no_statement = BOOTLOADER_LOG.replace(
        log_record(0x00F71F7D, f"FB0 {NETWORK_STATEMENT}".encode()), b""
    )
    tree = tree_with_log(NETWORK_BANKS, len(no_statement))
    assert framebuffer_of_tree(driver, tree, no_statement, 0x100000000) == (
        0,
        "fb:      none: the log of the bootloader states no framebuffer",
    )
    assert framebuffer_of_tree(driver, bench_with(NETWORK_BANKS), BOOTLOADER_LOG, 0x100000000) == (
        0,
        "fb:      none: the tree has no node simple-framebuffer",
    )


# The framebuffer of the tests of the display under QEMU: no firmware sets one
# on the virt machine and its tree keeps no log, so the tree of the test
# declares it (notes-t3/s3/display/qemu-display.sh): RAM the loader withholds,
# as a child of /reserved-memory, and a node "simple-framebuffer" (Devicetree
# specification): 1920x1080, stride 7680, a8r8g8b8, the framebuffer the
# bootloader of the Pi 5 sets over the network.
QEMU_FRAMEBUFFER: Region = (0x80000000, 0x800000)
QEMU_FB_LINE = (
    "fb:      0x0000000080000000 1920x1080x32, stride 7680, from the tree's simple-framebuffer"
)
FB_NO_NODE = "fb:      none: the tree has no node simple-framebuffer"


def with_framebuffer_node(root: Node, **changes: bytes | None) -> Node:
    """The tree with a node that describes a framebuffer at 2 GiB: the
    properties of the binding, less those a change sets to None, plus those
    it replaces. The tree is returned."""
    props: dict[str, bytes] = {
        "compatible": strings("simple-framebuffer"),
        "reg": reg((0x80000000, 0x7E9000)),
        "width": cells(1920),
        "height": cells(1080),
        "stride": cells(7680),
        "format": strings("a8r8g8b8"),
    }
    for name, value in changes.items():
        if value is None:
            del props[name]
        else:
            props[name] = value
    root.add(Node("framebuffer@80000000", props))
    return root


def qemu_tree(**changes: bytes | None) -> bytes:
    """The tree of the QEMU proof with one bank of 4 GiB, the framebuffer among
    the reserved children, and its node."""
    root = bench_tree(banks=((0x40000000, 0x100000000),), reserved=(QEMU_FRAMEBUFFER,))
    with_framebuffer_node(root, **changes)
    return build(root)


def framebuffer_of_node(
    driver: Driver, tree: bytes, ram_end: int, *widened: int
) -> tuple[int, str]:
    """What the node of the tree hands over (fb-tree): its result and the line
    the loader prints; the last three arguments widen the window."""
    text = driver.run(tree, "fb-tree", hex(ram_end), *map(hex, widened))
    found = FB_OUTPUT.fullmatch(text)
    assert found is not None, text
    return int(found[1]), found[2]


QEMU_END = 0x140000000
QEMU_WIDENED = (QEMU_BASE, QEMU_WINDOW, QEMU_IMAGE_END)


def test_the_framebuffer_a_node_of_the_tree_describes(driver: Driver) -> None:
    """The tree hands over what its node states, once the loader withholds the
    RAM of it: the line says it comes from the tree. In a window the kernel is
    given whole it is refused like any framebuffer, and a window that stops
    below it takes it. x8r8g8b8 is a8r8g8b8 to the loader."""
    tree = qemu_tree()
    got = driver.withheld(tree, *QEMU_WIDENED)
    assert (got.status, got.ranges) == (WITHHELD_WIDENED, [QEMU_FRAMEBUFFER])
    assert framebuffer_of_node(driver, tree, QEMU_END, *QEMU_WIDENED) == (1, QEMU_FB_LINE)
    x8r8g8b8 = qemu_tree(format=strings("x8r8g8b8"))
    assert framebuffer_of_node(driver, x8r8g8b8, QEMU_END, *QEMU_WIDENED) == (1, QEMU_FB_LINE)

    # The node among others, and its compatible strings among others.
    root = bench_tree(banks=((0x40000000, 0x100000000),), reserved=(QEMU_FRAMEBUFFER,))
    with_framebuffer_node(root, compatible=strings("acme,panel", "simple-framebuffer"))
    root.add(Node("chosen", {"boot-args": strings("serial=3")}))
    assert framebuffer_of_node(driver, build(root), QEMU_END, *QEMU_WIDENED) == (1, QEMU_FB_LINE)

    # Two size cells from the root: the reg of the node is read with them.
    root = bench_tree(
        banks=((0x40000000, 0x100000000),), reserved=(QEMU_FRAMEBUFFER,), root_cells=(2, 2)
    )
    with_framebuffer_node(root, reg=reg((0x80000000, 0x7E9000), size_cells=2))
    assert framebuffer_of_node(driver, build(root), QEMU_END, *QEMU_WIDENED) == (1, QEMU_FB_LINE)

    # Today's window: one bank, nothing withheld, and the framebuffer is RAM the
    # kernel would allocate. A window that stops below it takes it.
    not_withheld = build(bench_tree(banks=((0x40000000, 0x100000000),), reserved=()))
    assert driver.withheld(not_withheld, QEMU_BASE, QEMU_WINDOW).status == WITHHELD_NONE
    got, line = framebuffer_of_node(driver, not_withheld, 0x100000000)
    assert (got, line) == (0, FB_NO_NODE)
    assert framebuffer_of_node(driver, not_withheld, QEMU_END) == (0, FB_NO_NODE)
    root = bench_tree(banks=((0x40000000, 0x100000000),), reserved=())
    not_withheld = build(with_framebuffer_node(root))
    got, line = framebuffer_of_node(driver, not_withheld, 0x100000000)
    assert got == -1
    assert_refused(line, "memory the kernel would allocate")
    assert framebuffer_of_node(driver, not_withheld, 0x80000000) == (1, QEMU_FB_LINE)


def test_without_a_node_the_tree_states_no_framebuffer(driver: Driver) -> None:
    for tree in (
        build(bench_tree(banks=((0x40000000, 0x100000000),), reserved=(QEMU_FRAMEBUFFER,))),
        build(bench_tree()),
        build(bench_tree(root_cells=(1, 1))),
    ):
        assert framebuffer_of_node(driver, tree, QEMU_END, *QEMU_WIDENED) == (0, FB_NO_NODE)
    # A node of another kind, with the properties of one: not one.
    root = bench_tree(banks=((0x40000000, 0x100000000),), reserved=(QEMU_FRAMEBUFFER,))
    with_framebuffer_node(root, compatible=strings("acme,panel"))
    assert framebuffer_of_node(driver, build(root), QEMU_END, *QEMU_WIDENED) == (0, FB_NO_NODE)


NODE_DEFECTS = [
    # (what the node lacks or says, why the loader refuses it)
    pytest.param({"reg": None}, "its reg cannot be read", id="no-reg"),
    pytest.param({"reg": cells(0x80000000)}, "its reg cannot be read", id="reg-of-one-cell"),
    pytest.param({"width": None}, "its width, height or stride cannot be read", id="no-width"),
    pytest.param({"height": None}, "its width, height or stride cannot be read", id="no-height"),
    pytest.param({"stride": None}, "its width, height or stride cannot be read", id="no-stride"),
    pytest.param(
        {"height": cells(1080, 0)},
        "its width, height or stride cannot be read",
        id="height-of-eight-bytes",
    ),
    pytest.param(
        {"format": None}, "a format the loader does not hand to the kernel", id="no-format"
    ),
    pytest.param(
        {"format": strings("r5g6b5")},
        "a format the loader does not hand to the kernel",
        id="sixteen-bits",
    ),
    pytest.param(
        {"format": strings("a8r8g8b8", "x8r8g8b8")},
        "a format the loader does not hand to the kernel",
        id="two-strings",
    ),
    pytest.param(
        {"format": b"a8r8g8b8x"},
        "a format the loader does not hand to the kernel",
        id="unterminated",
    ),
    pytest.param(
        {"stride": cells(7681)}, "a size the loader cannot read", id="stride-not-a-multiple"
    ),
    pytest.param({"height": cells(1081)}, "the pixels do not hold in its reg", id="past-its-reg"),
]


@pytest.mark.parametrize(("changes", "reason"), NODE_DEFECTS)
def test_a_node_the_loader_cannot_read(
    driver: Driver, changes: dict[str, bytes], reason: str
) -> None:
    """Each defect of the node is refused with its reason, and nothing is handed
    over; the RAM of it is withheld all the same, as the tree asks."""
    tree = qemu_tree(**changes)
    got = driver.withheld(tree, *QEMU_WIDENED)
    assert (got.status, got.ranges) == (WITHHELD_WIDENED, [QEMU_FRAMEBUFFER])
    got, line = framebuffer_of_node(driver, tree, QEMU_END, *QEMU_WIDENED)
    assert got == -1
    assert_refused(line, reason)


def test_the_log_of_the_bootloader_stands_over_the_node(driver: Driver) -> None:
    """With a log that states a framebuffer, the node counts for nothing, handed
    over or refused as the log's is; with a log that states none, the node is
    read; with neither, what the log says is printed."""

    def logged(root: Node, log: bytes) -> bytes:
        root.add(Node("chosen", {"log": cells(BENCH_LOG[0], len(log))}))
        return build(root)

    root = bench_tree(banks=NETWORK_BANKS, reserved=())
    with_framebuffer_node(root)
    tree = logged(root, BOOTLOADER_LOG)
    assert framebuffer_of_tree(
        driver, tree, BOOTLOADER_LOG, 0x100000000, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END
    ) == (1, NETWORK_FB_LINE)
    # The log's framebuffer where the kernel would allocate: refused as the log's.
    root = bench_tree(banks=((0x0, 0x100000000),), reserved=())
    with_framebuffer_node(root, reg=reg((0x3F400000, 0xC00000)))
    log = BOOTLOADER_LOG
    got, line = framebuffer_of_tree(driver, logged(root, log), log, 0x100000000)
    assert got == -1
    assert_refused(line, "memory the kernel would allocate", "FB0 " + NETWORK_STATEMENT)

    no_statement = BOOTLOADER_LOG.replace(
        log_record(0x00F71F7D, f"FB0 {NETWORK_STATEMENT}".encode()), b""
    )
    # A log that states none, and a node in the hole the loader withholds.
    root = bench_tree(banks=NETWORK_BANKS, reserved=())
    with_framebuffer_node(root, reg=reg((0x3F400000, 0x7E9000)))
    tree = logged(root, no_statement)
    assert framebuffer_of_tree(
        driver, tree, no_statement, 0x100000000, BENCH_BASE, BENCH_WINDOW, BENCH_IMAGE_END
    ) == (
        1,
        "fb:      0x000000003f400000 1920x1080x32, stride 7680, from the tree's simple-framebuffer",
    )
    # A log that states none, and a node the loader cannot read: refused.
    root = bench_tree(banks=NETWORK_BANKS, reserved=())
    with_framebuffer_node(root, format=strings("r5g6b5"))
    got, line = framebuffer_of_tree(driver, logged(root, no_statement), no_statement, 0x100000000)
    assert (got, line) == (-1, "fb:      refused: a format the loader does not hand to the kernel")
    # A log that states none, and no node.
    assert framebuffer_of_tree(
        driver, tree_with_log(NETWORK_BANKS, len(no_statement)), no_statement, 0x100000000
    ) == (0, "fb:      none: the log of the bootloader states no framebuffer")


PLACEMENTS = [
    # (base, height, stride, ram-end, withheld ranges, accepted, why not); the width is 1920
    pytest.param(
        0x3F400000, 1080, 7680, 0x100000000, [(0x3F400000, 0xC00000)], 1, "", id="in the hole"
    ),
    pytest.param(0x3F400000, 1080, 7680, 0x3F400000, [], 1, "", id="above the window"),
    pytest.param(
        0x3F400000, 1080, 7680, 0x100000000, [(0x3F400000, 0x7E9000)], 1, "", id="exactly the range"
    ),
    pytest.param(
        0x3F400000,
        2000,
        7680,
        0x100000000,
        [(0x3F400000, 0xC00000)],
        0,
        "memory the kernel would allocate",
        id="past the range",
    ),
    pytest.param(
        0x3F3FF000,
        1080,
        7680,
        0x100000000,
        [(0x3F400000, 0xC00000)],
        0,
        "memory the kernel would allocate",
        id="below the range",
    ),
    pytest.param(
        0x3F400002,
        1080,
        7680,
        0x100000000,
        [(0x3F400000, 0xC00000)],
        0,
        "its address is not a multiple of four",
        id="unaligned",
    ),
    pytest.param(
        0xFFFFFFFFFFFFFF00,
        1080,
        7680,
        0x100000000,
        [(0x3F400000, 0xC00000)],
        0,
        "its size does not fit in memory",
        id="wraps",
    ),
]


@pytest.mark.parametrize(
    ("base", "height", "stride", "ram_end", "ranges", "accepted", "why"), PLACEMENTS
)
def test_where_the_framebuffer_may_be(
    driver: Driver,
    base: int,
    height: int,
    stride: int,
    ram_end: int,
    ranges: Sequence[Region],
    accepted: int,
    why: str,
) -> None:
    """fdt_framebuffer_placed: whole outside the window, or inside a range the
    kernel withholds; never past the end of memory."""
    args = [hex(value) for pair in ranges for value in pair]
    text = driver.run(
        build(Node("", {})),
        "fb-placed",
        hex(base),
        "0x780",
        hex(height),
        hex(stride),
        hex(ram_end),
        *args,
    )
    found = FB_OUTPUT.fullmatch(text)
    assert found is not None, text
    assert int(found[1]) == accepted, text
    if accepted:
        assert found[2].startswith(f"fb:      0x{base:016x} 1920x{height}x"), text
    else:
        assert_refused(found[2], why)
