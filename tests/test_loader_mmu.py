"""Host tests for the loader's EL1 MMU table builder (bootloader/src/mmu.c)
and compressed payload placement (bootloader/src/payload.c).

Compiles ``bootloader/src/mmu.c``, ``bootloader/src/fdt.c``,
``bootloader/src/lz4.c`` and ``bootloader/src/payload.c`` unchanged with
``tests/loader_mmu_host.c`` under ``-fsanitize=address,undefined`` and checks
the built identity-map tables for:
- Raspberry Pi 5 with 4 GB, 8 GB and 16 GB RAM (both LOAD_ADDR=0x200000 and
  the bench LOAD_ADDR=0x80000 sharing [0x0, 0x200000) with atf@0),
- QEMU virt (synthetic and live dumped DTB when qemu-system-aarch64 is present),
- boards without an FDT (qemu-raspi4b, qemu-virt fallback),
- firmware-reserved regions (in-bank /reserved-memory, /memreserve/, linux,cma
  reusable pools, and an FDT sitting inside /memreserve/),
- TCR_EL1 encoding across ID_AA64MMFR0_EL1.PARange values,
- unpack destination placement around obstacles (FDT, reserved ranges, kernel).
"""

from __future__ import annotations

import os
import shutil
import subprocess
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

import pytest

from tests.test_loader_fdt import Node, build, cells, reg, strings

ROOT = Path(__file__).resolve().parents[1]
DRIVER_SOURCE = ROOT / "tests" / "loader_mmu_host.c"
INCLUDES = ROOT / "bootloader" / "include"

PI5_UART = 0x10_7D00_1000
PI5_RNG200 = 0x10_7D20_8000
PI5_PRESCALER = 0x10_7C28_0000
PI5_SYSTIMER = 0x10_7C00_3000
PI5_LOG = (0x3FF23000, 0x80000)
PI5_FDT = 0x2EFEC200
QEMU_UART = 0x0900_0000
RASPI4B_UART = 0xFE20_1000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


@pytest.fixture(scope="module")
def mmu_host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = compiler()
    out = tmp_path_factory.mktemp("mmu_host") / "loader_mmu_host"
    sources = [
        DRIVER_SOURCE,
        ROOT / "bootloader" / "src" / "mmu.c",
        ROOT / "bootloader" / "src" / "fdt.c",
        ROOT / "bootloader" / "src" / "lz4.c",
        ROOT / "bootloader" / "src" / "payload.c",
    ]
    subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            f"-I{INCLUDES}",
            *map(str, sources),
            "-o",
            str(out),
        ],
        check=True,
    )
    return out


@dataclass(frozen=True)
class Mapping:
    start: int
    end: int
    level: int
    kind: str  # NORMAL_RWX, NORMAL_RW, DEVICE_XN


@dataclass(frozen=True)
class PageMap:
    tables_used: int
    mappings: tuple[Mapping, ...]

    def lookup(self, va: int) -> Mapping | None:
        # Binary search over sorted disjoint mappings.
        lo, hi = 0, len(self.mappings) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            m = self.mappings[mid]
            if va < m.start:
                hi = mid - 1
            elif va >= m.end:
                lo = mid + 1
            else:
                return m
        return None

    def range_kinds(self, start: int, size: int) -> set[str]:
        """Return the set of mapping kinds (or 'UNMAPPED') across [start, start+size)."""
        kinds: set[str] = set()
        pos = start & ~0xFFF
        end = (start + size + 0xFFF) & ~0xFFF
        while pos < end:
            m = self.lookup(pos)
            if m is None:
                kinds.add("UNMAPPED")
                # Advance to next mapping start or end.
                nxt = end
                for cand in self.mappings:
                    if cand.start > pos:
                        nxt = min(nxt, cand.start)
                        break
                pos = nxt
            else:
                kinds.add(m.kind)
                pos = min(end, m.end)
        return kinds


def run_build(
    host: Path,
    dtb: Path | None,
    *,
    board: str,
    load_addr: int,
    text_end: int,
    loader_end: int,
    dtb_addr: int = 0,
    initrd: tuple[int, int] = (0, 0),
) -> PageMap:
    proc = subprocess.run(
        [
            str(host),
            "build",
            str(dtb) if dtb is not None else "-",
            board,
            hex(load_addr),
            hex(text_end),
            hex(loader_end),
            hex(dtb_addr),
            hex(initrd[0]),
            hex(initrd[1]),
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    tables_used = 0
    mappings: list[Mapping] = []
    for line in proc.stdout.splitlines():
        assert not line.startswith("ERROR"), line
        if line.startswith("TABLES "):
            tables_used = int(line.split()[1])
        elif line.startswith("MAP "):
            _, s, e, lvl, kind = line.split()
            assert not kind.startswith("BAD_"), line
            mappings.append(Mapping(int(s, 16), int(e, 16), int(lvl[1:]), kind))
    # Verify sorted and non-overlapping.
    for a, b in zip(mappings, mappings[1:], strict=False):
        assert a.end <= b.start
    return PageMap(tables_used=tables_used, mappings=tuple(mappings))


def pi5_fdt(
    total_gb: int,
    *,
    extra_reserved: Sequence[tuple[int, int]] = (),
    memreserves: Sequence[tuple[int, int]] = (),
    with_cma: bool = True,
    with_log: bool = True,
) -> bytes:
    """Build a Raspberry Pi 5 runtime FDT with 4, 8, or 16 GB of RAM.

    Matches the shape the Pi 5 EEPROM firmware constructs at boot: Bank 0 ends
    at 0x3f400000 (12 MiB hole for framebuffer and /chosen/log), Bank 1 starts
    at 0x40000000 up to total_gb * 1 GiB, /reserved-memory carries atf@0
    (0x0+0x80000, no-map), nvram (0x3fd233a0+0x37) and optionally a reusable
    linux,cma pool.
    """
    assert total_gb in (4, 8, 16)
    banks = (
        (0x0, 0x3F40_0000),
        (0x4000_0000, total_gb * 0x4000_0000 - 0x4000_0000),
    )
    root = Node(
        "",
        {
            "#address-cells": cells(2),
            "#size-cells": cells(1),
            "model": strings("Raspberry Pi 5 Model B Rev 1.1"),
        },
    )
    root.add(
        Node(
            "memory@0",
            {
                "device_type": strings("memory"),
                "#address-cells": cells(2),
                "#size-cells": cells(2),
                "reg": reg(*banks, address_cells=2, size_cells=2),
            },
        )
    )
    rmem = root.add(Node("reserved-memory", {"#address-cells": cells(2), "#size-cells": cells(2)}))
    rmem.add(
        Node(
            "atf@0",
            {
                "reg": reg((0x0, 0x80000), address_cells=2, size_cells=2),
                "no-map": b"",
            },
        )
    )
    rmem.add(
        Node(
            "nvram@3fd233a0",
            {"reg": reg((0x3FD233A0, 0x37), address_cells=2, size_cells=2)},
        )
    )
    rmem.add(Node("nvram@0", {"reg": reg((0x0, 0x0), address_cells=2, size_cells=2)}))
    if with_cma:
        rmem.add(
            Node(
                "linux,cma",
                {
                    "compatible": strings("shared-dma-pool"),
                    "reusable": b"",
                    "reg": reg((0x1000_0000, 0x0400_0000), address_cells=2, size_cells=2),
                },
            )
        )
    for i, region in enumerate(extra_reserved):
        rmem.add(
            Node(
                f"res{i}@{region[0]:x}",
                {"reg": reg(region, address_cells=2, size_cells=2), "no-map": b""},
            )
        )
    chosen = root.add(Node("chosen"))
    if with_log:
        chosen.props["log"] = cells(PI5_LOG[0], PI5_LOG[1])
    return build(root, reservations=memreserves)


def qemu_virt_fdt(mem_gb: int = 2) -> bytes:
    root = Node(
        "",
        {
            "#address-cells": cells(2),
            "#size-cells": cells(2),
            "model": strings("linux,dummy-virt"),
        },
    )
    root.add(
        Node(
            "memory@40000000",
            {
                "device_type": strings("memory"),
                "reg": reg((0x4000_0000, mem_gb * 0x4000_0000), address_cells=2, size_cells=2),
            },
        )
    )
    root.add(Node("chosen"))
    return build(root)


@pytest.mark.parametrize("total_gb", [4, 8, 16])
@pytest.mark.parametrize("load_addr", [0x0020_0000, 0x0008_0000])
def test_pi5_memory_maps(mmu_host: Path, tmp_path: Path, total_gb: int, load_addr: int) -> None:
    """Pi 5 with 4 GB, 8 GB and 16 GB RAM, at both LOAD_ADDR=0x200000 and 0x80000."""
    dtb_bytes = pi5_fdt(total_gb)
    dtb = tmp_path / f"pi5-{total_gb}g.dtb"
    dtb.write_bytes(dtb_bytes)

    text_end = load_addr + 0x10000
    loader_end = load_addr + 0x54000
    pm = run_build(
        mmu_host,
        dtb,
        board="pi5",
        load_addr=load_addr,
        text_end=text_end,
        loader_end=loader_end,
        dtb_addr=PI5_FDT,
        initrd=(0x0800_0000, 0x0500_0000),
    )

    # Loader code is Normal executable; loader data/bss/stack is Normal XN.
    assert pm.range_kinds(load_addr, text_end - load_addr) == {"NORMAL_RWX"}
    assert pm.range_kinds(text_end, loader_end - text_end) == {"NORMAL_RW"}

    # ATF [0x0, 0x80000) is NEVER Normal cacheable (unmapped).
    assert pm.range_kinds(0x0, 0x80000) == {"UNMAPPED"}
    if load_addr == 0x0020_0000:
        # Whole 2 MiB block [0x0, 0x200000) is unmapped when loader is at 2 MiB.
        assert pm.range_kinds(0x0, 0x20_0000) == {"UNMAPPED"}

    # Kernel destination, payload/initrd, unpack area, CMA and FDT are Normal XN.
    assert pm.range_kinds(0x0300_0000, 0x0500_0000) == {"NORMAL_RW"}
    assert pm.range_kinds(0x0800_0000, 0x0500_0000) == {"NORMAL_RW"}
    assert pm.range_kinds(0x1000_0000, 0x0400_0000) == {"NORMAL_RW"}  # reusable linux,cma
    assert pm.range_kinds(PI5_FDT, len(dtb_bytes)) == {"NORMAL_RW"}

    # Upper RAM bank up to 4 / 8 / 16 GB is Normal XN using 1 GiB L1 blocks.
    upper_end = total_gb * 0x4000_0000
    assert pm.range_kinds(0x4000_0000, upper_end - 0x4000_0000) == {"NORMAL_RW"}
    top_mapping = pm.lookup(upper_end - 0x1000)
    assert top_mapping is not None and top_mapping.level == 1
    assert pm.lookup(upper_end) is None

    # Bank hole: framebuffer and nvram are unmapped; /chosen/log is Device XN (readable).
    assert pm.range_kinds(0x3F40_0000, 0x0080_0000) == {"UNMAPPED"}  # framebuffer
    assert pm.range_kinds(0x3FD2_3000, 0x1000) == {"UNMAPPED"}  # nvram reservation
    assert pm.range_kinds(PI5_LOG[0], PI5_LOG[1]) == {"DEVICE_XN"}

    # UART, RNG200, prescaler and systimer are Device XN; neighboring pages stay unmapped.
    for dev in (PI5_UART, PI5_RNG200, PI5_PRESCALER, PI5_SYSTIMER):
        assert pm.range_kinds(dev, 0x1000) == {"DEVICE_XN"}
    assert pm.lookup(PI5_UART - 0x1000) is None
    assert pm.lookup(0x10_0000_0000) is None


def test_qemu_virt_memory_map(mmu_host: Path, tmp_path: Path) -> None:
    """QEMU virt (2 GiB): UART is Device XN, RAM is Normal, nothing else mapped."""
    dtb_bytes = qemu_virt_fdt(2)
    dtb = tmp_path / "qemu-virt.dtb"
    dtb.write_bytes(dtb_bytes)

    load_addr = 0x4008_0000
    text_end = load_addr + 0x10000
    loader_end = load_addr + 0x54000
    pm = run_build(
        mmu_host,
        dtb,
        board="qemu-virt-dtb",
        load_addr=load_addr,
        text_end=text_end,
        loader_end=loader_end,
        dtb_addr=0x4400_0000,
        initrd=(0x4800_0000, 0x0400_0000),
    )

    assert pm.range_kinds(QEMU_UART, 0x1000) == {"DEVICE_XN"}
    assert pm.lookup(0x0) is None
    assert pm.lookup(QEMU_UART + 0x1000) is None
    assert pm.range_kinds(load_addr, text_end - load_addr) == {"NORMAL_RWX"}
    assert pm.range_kinds(text_end, loader_end - text_end) == {"NORMAL_RW"}
    assert pm.range_kinds(0x4300_0000, 0x0500_0000) == {"NORMAL_RW"}
    assert pm.range_kinds(0x4400_0000, len(dtb_bytes)) == {"NORMAL_RW"}
    assert pm.range_kinds(0x4800_0000, 0x0400_0000) == {"NORMAL_RW"}
    assert pm.range_kinds(0x8000_0000, 0x4000_0000) == {"NORMAL_RW"}
    gi2 = pm.lookup(0x8000_0000)
    assert gi2 is not None and gi2.level == 1
    assert pm.lookup(0xC000_0000) is None


def test_qemu_dumped_dtb_when_available(mmu_host: Path, tmp_path: Path) -> None:
    """Verify the real DTB dumped by qemu-system-aarch64 -M virt,gic-version=2."""
    qemu = shutil.which("qemu-system-aarch64")
    if qemu is None:
        pytest.skip("qemu-system-aarch64 not installed")
    dtb = tmp_path / "machine.dtb"
    subprocess.run(
        [
            qemu,
            "-M",
            f"virt,gic-version=2,dumpdtb={dtb}",
            "-cpu",
            "cortex-a76",
            "-smp",
            "4",
            "-m",
            "2G",
            "-display",
            "none",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
    )
    pm = run_build(
        mmu_host,
        dtb,
        board="qemu-virt-dtb",
        load_addr=0x4008_0000,
        text_end=0x4009_0000,
        loader_end=0x400D_4000,
        dtb_addr=0x4400_0000,
        initrd=(0x4800_0000, 0x0400_0000),
    )
    assert pm.range_kinds(QEMU_UART, 0x1000) == {"DEVICE_XN"}
    assert pm.range_kinds(0x4008_0000, 0x10000) == {"NORMAL_RWX"}
    assert pm.range_kinds(0x4300_0000, 0x1000_0000) == {"NORMAL_RW"}
    assert pm.lookup(0xC000_0000) is None


def test_reserved_in_bank_and_fdt_in_memreserve(mmu_host: Path, tmp_path: Path) -> None:
    """An in-bank firmware reservation is never Normal cacheable; an FDT placed
    inside /memreserve/ stays readable as Device XN (never Normal cacheable)."""
    fdt_addr = 0x2F00_0000
    dtb_bytes = pi5_fdt(
        4,
        extra_reserved=((0x3C00_0000, 0x37),),
        memreserves=((fdt_addr, 0x10000), (0x3800_0000, 0x4000)),
    )
    dtb = tmp_path / "reserved.dtb"
    dtb.write_bytes(dtb_bytes)

    pm = run_build(
        mmu_host,
        dtb,
        board="pi5",
        load_addr=0x0020_0000,
        text_end=0x0021_0000,
        loader_end=0x0025_4000,
        dtb_addr=fdt_addr,
        initrd=(0x0800_0000, 0x0200_0000),
    )
    # Entire 2 MiB blocks for non-shared reservations are unmapped.
    assert pm.range_kinds(0x3C00_0000, 0x20_0000) == {"UNMAPPED"}
    assert pm.range_kinds(0x3800_0000, 0x20_0000) == {"UNMAPPED"}
    # FDT inside /memreserve/: readable as Device XN, NOT Normal cacheable.
    assert pm.range_kinds(fdt_addr, len(dtb_bytes)) == {"DEVICE_XN"}
    # Remaining pages of the /memreserve/ block outside FDT stay unmapped.
    fdt_pages_end = (fdt_addr + len(dtb_bytes) + 0xFFF) & ~0xFFF
    if fdt_pages_end < fdt_addr + 0x10000:
        assert pm.range_kinds(fdt_pages_end, fdt_addr + 0x10000 - fdt_pages_end) == {"UNMAPPED"}


def test_fallback_without_fdt(mmu_host: Path) -> None:
    """Boards without an FDT (qemu-raspi4b, qemu-virt) map only their RAM window and UART."""
    pm4 = run_build(
        mmu_host,
        None,
        board="qemu-raspi4b",
        load_addr=0x0008_0000,
        text_end=0x0009_0000,
        loader_end=0x000D_4000,
    )
    assert pm4.range_kinds(0x0, 0x80000) == {"UNMAPPED"}
    assert pm4.range_kinds(0x0008_0000, 0x10000) == {"NORMAL_RWX"}
    assert pm4.range_kinds(0x0300_0000, 0x0900_0000) == {"NORMAL_RW"}
    assert pm4.range_kinds(RASPI4B_UART, 0x1000) == {"DEVICE_XN"}
    assert pm4.lookup(0x1000_0000) is None

    pmv = run_build(
        mmu_host,
        None,
        board="qemu-virt",
        load_addr=0x4000_0000,
        text_end=0x4001_0000,
        loader_end=0x4005_4000,
    )
    assert pmv.range_kinds(0x4000_0000, 0x10000) == {"NORMAL_RWX"}
    assert pmv.range_kinds(0x4800_0000, 0x0400_0000) == {"NORMAL_RW"}
    assert pmv.range_kinds(QEMU_UART, 0x1000) == {"DEVICE_XN"}
    assert pmv.lookup(0x0) is None


@pytest.mark.parametrize(
    ("parange", "expected_ips"),
    [(0, 0), (1, 1), (2, 2), (3, 3), (4, 4), (5, 5), (6, 5)],
)
def test_tcr_el1_encoding(mmu_host: Path, parange: int, expected_ips: int) -> None:
    """TCR_EL1 uses T0SZ=24 (40-bit VA), 4 KiB granule, WB WA IS walks, EPD1=1,
    and IPS taken from ID_AA64MMFR0_EL1.PARange (capped at 48-bit without LPA2)."""
    proc = subprocess.run(
        [str(mmu_host), "tcr", hex(parange)],
        check=True,
        capture_output=True,
        text=True,
    )
    tcr = int(proc.stdout.strip(), 16)
    assert (tcr & 0x3F) == 24  # T0SZ = 24
    assert ((tcr >> 7) & 1) == 0  # EPD0 = 0
    assert ((tcr >> 8) & 3) == 1  # IRGN0 = WB WA
    assert ((tcr >> 10) & 3) == 1  # ORGN0 = WB WA
    assert ((tcr >> 12) & 3) == 3  # SH0 = Inner Shareable
    assert ((tcr >> 14) & 3) == 0  # TG0 = 4 KiB
    assert ((tcr >> 23) & 1) == 1  # EPD1 = 1 (TTBR0 only)
    assert ((tcr >> 32) & 7) == expected_ips


def test_unpack_addr_avoids_obstacles_and_refuses_when_full(mmu_host: Path, tmp_path: Path) -> None:
    """payload_choose_unpack_addr picks the first 2 MiB boundary after the container
    inside the same bank, skips FDT/reserved/kernel obstacles, and returns 0 when
    nothing fits."""
    dtb_bytes = pi5_fdt(4, extra_reserved=((0x0A00_0000, 0x1000),))
    dtb = tmp_path / "pi5.dtb"
    dtb.write_bytes(dtb_bytes)

    def choose(
        container_addr: int,
        container_size: int,
        raw_size: int,
        dtb_addr: int = PI5_FDT,
        kernel_phys: int = 0x0300_0000,
        kernel_top: int = 0x0700_0000,
    ) -> int:
        proc = subprocess.run(
            [
                str(mmu_host),
                "unpack-addr",
                str(dtb),
                hex(dtb_addr),
                "0x0",
                "0x0",
                hex(container_addr),
                hex(container_size),
                hex(raw_size),
                "0x00200000",
                "0x00254000",
                hex(kernel_phys),
                hex(kernel_top),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        return int(proc.stdout.strip(), 16)

    # Container ends at 0x09a0_0001 -> aligned to 0x09c0_0000, but 0x0a00_0000 is
    # reserved (2 MiB block [0x0a00_0000, 0x0a20_0000)), so 0x0500_0000 raw jumps
    # to 0x0a20_0000! Wait: CMA is at [0x1000_0000, 0x1400_0000), and 0x0a20_0000
    # + 0x0500_0000 = 0x0f20_0000 <= 0x1000_0000 -> fits cleanly at 0x0a20_0000!
    assert choose(0x0800_0000, 0x01A0_0001, 0x0500_0000) == 0x0A20_0000

    # If raw_size collides with FDT right after container, skips past FDT.
    assert choose(0x0800_0000, 0x0010_0000, 0x0100_0000, dtb_addr=0x0840_0000) == 0x0860_0000

    # If container is near end of Bank 0 and raw payload does not fit, returns 0.
    assert choose(0x3E00_0000, 0x0040_0000, 0x0200_0000) == 0


def test_unpack_addr_never_lands_on_the_panic_log(mmu_host: Path, tmp_path: Path) -> None:
    """The two MiB the loader keeps for the panic log (bootloader/include/paniclog.h) are
    an obstacle for the unpacked payload, whether or not the start keeps one: a log the
    kernel left there must reach the loader's copy whole, and the copy is made after the
    unpack."""
    dtb = tmp_path / "pi5-4gb.dtb"
    dtb.write_bytes(pi5_fdt(4))

    def choose(container: int, size: int, raw: int) -> int:
        proc = subprocess.run(
            [
                str(mmu_host),
                "unpack-addr",
                str(dtb),
                hex(PI5_FDT),
                "0x0",
                "0x0",
                hex(container),
                hex(size),
                hex(raw),
                "0x00200000",
                "0x00254000",
                hex(0x0300_0000),
                hex(0x0700_0000),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        return int(proc.stdout.strip(), 16)

    # The two MiB the loader keeps (bootloader/include/paniclog.h), in the upper bank.
    kept = 0x7FE0_0000
    behind = kept + 0x20_0000
    # A container of 0x1A0_0000 bytes at 0x7E00_0000 ends on a 2 MiB boundary: the
    # candidate for the unpacked payload is 0x7FA0_0000, 4 MiB below the two MiB.
    at = 0x7FA0_0000
    container = (0x7E00_0000, 0x01A0_0000)
    assert at + 0x40_0000 == kept

    # A payload of 4 MiB that ends on their first byte touches none of them: it is
    # unpacked there.
    assert choose(*container, 0x0040_0000) == at
    # One byte more: it goes behind them, to the next 2 MiB boundary.
    assert choose(*container, 0x0040_0001) == behind
    # A candidate begins on their first byte (a candidate is on a 2 MiB boundary, as
    # the two MiB are, so it can begin nowhere else inside them): behind them, however
    # small the payload. One that runs over them from below too.
    assert choose(0x7E40_0000, 0x01A0_0000, 0x0000_0001) == behind
    assert choose(0x7C00_0000, 0x01A0_0000, 0x0420_0000) == behind
    # One that would end on their last byte.
    assert choose(0x7C00_0000, 0x01A0_0000, 0x043F_FFFF) == behind
    # Behind them it does not fit in the bank any more: 0, and main.c stops the start
    # with "no room to unpack compressed payload".
    assert choose(0x7C00_0000, 0x01A0_0000, 0x8240_0000) == 0
