"""Host verification of 8 GB and 16 GB Raspberry Pi 5 (> 4 GiB RAM) support.

Tests:
1. ``tests/ram8_dma_host.c`` linked against all unmodified DMA driver cores under
   ASan + UBSan: feeds > 4 GiB physical addresses (``0x1_2345_4000``,
   ``0x1_ffff_c000``, ``0x3_ffff_c000``) into V3D 7.1, PCIe 2 RC, PCIe 1 RC,
   xHCI, NVMe, Cadence GEM Ethernet, HVS6 (C0 and D0), HDMI Audio DMA40, HEVC
   IOMMU2, VideoCore Mailbox (< 1 GiB rejection), GPU quota / Metal memory
   scaling, and SysInfo board-revision decoding, verifying raw hardware fields
   with independent decoders.
2. ``bootloader/src/fdt.c`` compiled with ``tests/loader_fdt_host.c`` on 4 GB,
   8 GB, and 16 GB firmware trees (both 1-cell 2 GiB-chunked and 2-cell /memory
   layouts, plus QEMU single-bank 8 GB and overflow caps) using the packer's
   ``DEFAULT_MEM_SIZE`` (16 GiB).
3. ``tools.payload`` default ``mem-size`` and 4 GB backward-compatibility.
4. Kernel / shell invariants that rely on IOKit or XNU internals and cannot be
   compiled standalone on the host.
"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
from collections.abc import Sequence
from dataclasses import dataclass, field
from pathlib import Path

import pytest

from tools.adt.adt import PI5, build_adt
from tools.payload.payload import DEFAULT_MEM_SIZE, build_payload, parse_payload

ROOT = Path(__file__).resolve().parents[1]
XNU = ROOT / "third_party" / "xnu"
XNU_ARM = XNU / "iokit" / "Kernel" / "arm"
KEXT = ROOT / "kexts" / "DtvGraphics"
METAL_HDR = ROOT / "tools" / "gpu" / "metal"
LOADER_SRC = ROOT / "bootloader" / "src"
LOADER_INC = ROOT / "bootloader" / "include"

HOST_DMA_C = ROOT / "tests" / "ram8_dma_host.c"
LOADER_HOST_C = ROOT / "tests" / "loader_fdt_host.c"
KERNEL_RANGES_HOST_C = ROOT / "tests" / "kernel_ranges_host.c"

BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]

# Core C sources compiled standalone into objects and linked with tests/ram8_dma_host.c.
needs_xnu = pytest.mark.skipif(
    not (XNU_ARM / "dtv_v3d_hw.c").is_file(),
    reason="the patched kernel sources are absent: scripts/fetch-xnu.sh, scripts/apply-patches.sh",
)

XNU_CORES_MACOSX = [
    XNU_ARM / "dtv_v3d_hw.c",
    XNU_ARM / "dtv_xhci.c",
    XNU_ARM / "dtv_fw_mbox.c",
]
XNU_CORES_PLAIN = [
    XNU_ARM / "dtv_pcie_brcm.c",
    XNU_ARM / "dtv_pcie_ecam.c",
    XNU_ARM / "dtv_nvme_pci.c",
]
KEXT_CORES = [
    KEXT / "dtv_gem.c",
    KEXT / "dtv_hvs.c",
    KEXT / "dtv_hdmiaudio.c",
    KEXT / "dtv_hevc.c",
    KEXT / "dtv_hevc_session.c",
    KEXT / "dtv_hevc_check.c",
    KEXT / "dtv_hevc_layout.c",
    KEXT / "dtv_hevc_regs.c",
    KEXT / "dtv_nvme.c",
    KEXT / "dtv_sysinfo.c",
]

PI5_BASE = 0x03000000
PI5_IMAGE_END = 0x03A5C000
QEMU_BASE = 0x43000000
QEMU_IMAGE_END = 0x44000000

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9
HEADER_SIZE = 40

Region = tuple[int, int]


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def _cells(*values: int) -> bytes:
    return b"".join(struct.pack(">I", v & 0xFFFFFFFF) for v in values)


def _reg(*regions: Region, address_cells: int = 2, size_cells: int = 1) -> bytes:
    out = b""
    for start, size in regions:
        out += start.to_bytes(4 * address_cells, "big")
        out += size.to_bytes(4 * size_cells, "big")
    return out


@dataclass
class _Node:
    name: str
    props: dict[str, bytes] = field(default_factory=dict)
    children: list[_Node] = field(default_factory=list)

    def add(self, child: _Node) -> _Node:
        self.children.append(child)
        return child


def _build_fdt(root: _Node) -> bytes:
    strings_block = bytearray()
    offsets: dict[str, int] = {}
    structure = bytearray()

    def pad() -> None:
        structure.extend(b"\0" * (-len(structure) % 4))

    def str_off(name: str) -> int:
        if name not in offsets:
            offsets[name] = len(strings_block)
            strings_block.extend(name.encode() + b"\0")
        return offsets[name]

    def emit(node: _Node) -> None:
        structure.extend(struct.pack(">I", FDT_BEGIN_NODE))
        structure.extend(node.name.encode() + b"\0")
        pad()
        for prop_name, value in node.props.items():
            structure.extend(struct.pack(">III", FDT_PROP, len(value), str_off(prop_name)))
            structure.extend(value)
            pad()
        for child in node.children:
            emit(child)
        structure.extend(struct.pack(">I", FDT_END_NODE))

    emit(root)
    structure.extend(struct.pack(">I", FDT_END))

    memreserve = b"\0" * 16
    off_mem = HEADER_SIZE
    off_struct = off_mem + len(memreserve)
    off_strings = off_struct + len(structure)
    total = off_strings + len(strings_block)
    header = struct.pack(
        ">10I",
        FDT_MAGIC,
        total,
        off_struct,
        off_strings,
        off_mem,
        17,
        16,
        0,
        len(strings_block),
        len(structure),
    )
    return header + memreserve + bytes(structure) + bytes(strings_block)


def _memory_tree(
    banks: Sequence[Region],
    *,
    size_cells: int = 1,
    reserved: Sequence[Region] = ((0x0, 0x80000),),
) -> bytes:
    root = _Node("", {"#address-cells": _cells(2), "#size-cells": _cells(size_cells)})
    root.add(
        _Node(
            "memory@0",
            {
                "device_type": b"memory\0",
                "reg": _reg(*banks, address_cells=2, size_cells=size_cells),
            },
        )
    )
    if reserved:
        rmem = root.add(
            _Node(
                "reserved-memory",
                {"#address-cells": _cells(2), "#size-cells": _cells(size_cells)},
            )
        )
        for i, region in enumerate(reserved):
            rmem.add(
                _Node(
                    f"r{i}@{region[0]:x}",
                    {"reg": _reg(region, address_cells=2, size_cells=size_cells)},
                )
            )
    return _build_fdt(root)


def _make_macho() -> bytes:
    vmaddr = 0xFFFFFFF007004000
    segment = struct.pack(
        "<II16s4QIIII",
        0x19,
        72,
        b"__TEXT".ljust(16, b"\0"),
        vmaddr,
        0x1000,
        0,
        0x1000,
        7,
        5,
        0,
        0,
    )
    unix_thread = bytearray(288)
    struct.pack_into("<II", unix_thread, 0, 0x5, 288)
    struct.pack_into("<II", unix_thread, 8, 6, 68)
    struct.pack_into("<Q", unix_thread, 272, vmaddr + 0x100)
    commands = segment + bytes(unix_thread)
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 2, len(commands), 0, 0)
    image = bytearray(0x1000)
    image[:32] = header
    image[32 : 32 + len(commands)] = commands
    return bytes(image)


def _compile_obj(
    cc: str,
    src: Path,
    obj: Path,
    *,
    includes: Sequence[Path],
    defines: Sequence[str] = (),
) -> None:
    cmd = [cc, *BUILD_FLAGS]
    for inc in includes:
        cmd.append(f"-I{inc}")
    for d in defines:
        cmd.append(f"-D{d}")
    cmd.extend(["-c", str(src), "-o", str(obj)])
    res = subprocess.run(cmd, capture_output=True, check=False)
    assert res.returncode == 0, f"failed compiling {src}:\n{res.stderr.decode(errors='replace')}"
    assert b"warning:" not in res.stderr, res.stderr.decode(errors="replace")


@pytest.fixture(scope="module")
def loader_driver(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = compiler()
    d = tmp_path_factory.mktemp("ram8_loader")
    binary = d / "loader_fdt_host"
    res = subprocess.run(
        [
            cc,
            "-std=c11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{LOADER_INC}",
            str(LOADER_HOST_C),
            str(LOADER_SRC / "fdt.c"),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert res.returncode == 0, res.stderr.decode(errors="replace")
    return binary


def _run_withheld(
    driver: Path,
    tmp_path: Path,
    tree: bytes,
    *,
    base: int,
    window: int,
    image_end: int,
) -> tuple[int, int, list[Region]]:
    dtb = tmp_path / "tree.dtb"
    dtb.write_bytes(tree)
    res = subprocess.run(
        [str(driver), str(dtb), "withheld", hex(base), hex(window), hex(image_end)],
        capture_output=True,
        text=True,
        check=True,
        timeout=10,
    )
    lines = res.stdout.replace("\r\n", "\n").splitlines()
    m_end = re.match(r"^withheld end:\s+0x([0-9a-f]+)$", lines[0])
    m_st = re.match(r"^withheld status:\s+(\d+)$", lines[1])
    assert m_end is not None and m_st is not None, f"unexpected output:\n{res.stdout}"
    ram_end = int(m_end.group(1), 16)
    status = int(m_st.group(1))
    ranges: list[Region] = []
    for line in lines[2:]:
        rm = re.search(r"withheld\s+0x([0-9a-f]+)\+0x([0-9a-f]+)", line)
        if rm:
            ranges.append((int(rm.group(1), 16), int(rm.group(2), 16)))
    return ram_end, status, ranges


def _run_limit(driver: Path, tmp_path: Path, tree: bytes, *, base: int, window: int) -> int:
    dtb = tmp_path / "tree.dtb"
    dtb.write_bytes(tree)
    res = subprocess.run(
        [str(driver), str(dtb), "limit", hex(base), hex(window)],
        capture_output=True,
        text=True,
        check=True,
        timeout=10,
    )
    m = re.match(r"^ram limit:\s+0x([0-9a-f]+)$", res.stdout.strip())
    assert m is not None, f"unexpected limit output: {res.stdout!r}"
    return int(m.group(1), 16)


@needs_xnu
def test_dma_cores_above_4g(tmp_path: Path) -> None:
    """Every DMA core, quota scaler and sysinfo board-rev decoder handles > 4 GiB PAs."""
    cc = compiler()
    includes = [XNU_ARM, KEXT, METAL_HDR]
    objs: list[Path] = []

    for src in XNU_CORES_MACOSX:
        obj = tmp_path / f"{src.stem}.o"
        _compile_obj(cc, src, obj, includes=includes, defines=("DARWIN_TV_KEXT_ABI_MACOSX=1",))
        objs.append(obj)

    for src in XNU_CORES_PLAIN + KEXT_CORES:
        obj = tmp_path / f"{src.stem}.o"
        _compile_obj(cc, src, obj, includes=includes)
        objs.append(obj)

    host_obj = tmp_path / "ram8_dma_host.o"
    _compile_obj(
        cc,
        HOST_DMA_C,
        host_obj,
        includes=includes,
        defines=("DARWIN_TV_KEXT_ABI_MACOSX=1",),
    )
    objs.append(host_obj)

    binary = tmp_path / "ram8_dma_host"
    link = subprocess.run(
        [cc, *BUILD_FLAGS, *(str(o) for o in objs), "-o", str(binary)],
        capture_output=True,
        check=False,
    )
    assert link.returncode == 0, link.stderr.decode(errors="replace")

    run = subprocess.run(
        [str(binary)],
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    assert run.returncode == 0, f"stdout:\n{run.stdout}\nstderr:\n{run.stderr}"
    m = re.search(r"^(\d+) checks, (\d+) failed$", run.stdout, re.M)
    assert m is not None, f"missing summary line:\n{run.stdout}"
    total_checks, failed = int(m.group(1)), int(m.group(2))
    assert failed == 0, run.stdout
    assert total_checks >= 140, f"expected >= 140 checks, got {total_checks}"


@pytest.mark.parametrize(
    ("name", "size_cells", "banks", "expected_end", "expected_withheld"),
    [
        (
            "pi5_4gb_netboot",
            1,
            ((0x0, 0x3F400000), (0x40000000, 0xC0000000)),
            0x100000000,
            [(0x3F400000, 0xC00000)],
        ),
        (
            "pi5_4gb_card",
            1,
            ((0x0, 0x3F800000), (0x40000000, 0xC0000000)),
            0x100000000,
            [(0x3F800000, 0x800000)],
        ),
        (
            "pi5_8gb_1cell_2gib_chunks",
            1,
            (
                (0x0, 0x3F800000),
                (0x40000000, 0xC0000000),
                (0x100000000, 0x80000000),
                (0x180000000, 0x80000000),
            ),
            0x200000000,
            [(0x3F800000, 0x800000)],
        ),
        (
            "pi5_8gb_2cell_two_banks",
            2,
            ((0x0, 0x3F400000), (0x40000000, 0x1C0000000)),
            0x200000000,
            [(0x3F400000, 0xC00000)],
        ),
        (
            "pi5_16gb_1cell_2gib_chunks",
            1,
            (
                (0x0, 0x3F800000),
                (0x40000000, 0xC0000000),
                (0x100000000, 0x80000000),
                (0x180000000, 0x80000000),
                (0x200000000, 0x80000000),
                (0x280000000, 0x80000000),
                (0x300000000, 0x80000000),
                (0x380000000, 0x80000000),
            ),
            0x400000000,
            [(0x3F800000, 0x800000)],
        ),
        (
            "pi5_16gb_2cell_two_banks",
            2,
            ((0x0, 0x3F400000), (0x40000000, 0x3C0000000)),
            0x400000000,
            [(0x3F400000, 0xC00000)],
        ),
    ],
)
def test_loader_memory_choice_4_8_16gb(
    loader_driver: Path,
    tmp_path: Path,
    name: str,
    size_cells: int,
    banks: tuple[Region, ...],
    expected_end: int,
    expected_withheld: list[Region],
) -> None:
    """Loader selects full 4 / 8 / 16 GiB RAM with DEFAULT_MEM_SIZE and 1 withheld hole."""
    tree = _memory_tree(banks, size_cells=size_cells)
    ram_end, status, withheld = _run_withheld(
        loader_driver,
        tmp_path,
        tree,
        base=PI5_BASE,
        window=DEFAULT_MEM_SIZE,
        image_end=PI5_IMAGE_END,
    )
    # FDT_WITHHELD_WIDENED == 1: window widened above the low 1 GiB bank across the hole.
    assert status == 1, f"{name}: unexpected status {status}"
    assert ram_end == expected_end, f"{name}: got {ram_end:#x}, expected {expected_end:#x}"
    assert withheld == expected_withheld, f"{name}: got {withheld}"
    # Confirm 4 GB board gets identical memSize with old 0x0FE000000 and new 0x400000000 cap.
    if expected_end == 0x100000000:
        old_end, old_status, old_withheld = _run_withheld(
            loader_driver,
            tmp_path,
            tree,
            base=PI5_BASE,
            window=0x0FE000000,
            image_end=PI5_IMAGE_END,
        )
        assert (old_end, old_status, old_withheld) == (ram_end, status, withheld)


def test_loader_single_bank_8gb_and_overflow_cap(loader_driver: Path, tmp_path: Path) -> None:
    """Single-bank 8 GB (QEMU virt) and huge cap values never overflow uint64_t."""
    qemu_8g = _memory_tree(((0x40000000, 0x200000000),), size_cells=2, reserved=())
    limit = _run_limit(loader_driver, tmp_path, qemu_8g, base=QEMU_BASE, window=DEFAULT_MEM_SIZE)
    assert limit == 0x240000000
    assert limit - QEMU_BASE == 0x1FD000000

    ram_end, status, withheld = _run_withheld(
        loader_driver,
        tmp_path,
        qemu_8g,
        base=QEMU_BASE,
        window=DEFAULT_MEM_SIZE,
        image_end=QEMU_IMAGE_END,
    )
    assert status == 0
    assert ram_end == 0x240000000
    assert withheld == []

    # Overflow guard: base + window > UINT64_MAX saturates to UINT64_MAX and caps to tree top.
    huge_window = 0xFFFFFFFFFFFF0000
    assert _run_limit(loader_driver, tmp_path, qemu_8g, base=QEMU_BASE, window=huge_window) == (
        0x240000000
    )
    ram_end2, status2, _ = _run_withheld(
        loader_driver,
        tmp_path,
        qemu_8g,
        base=QEMU_BASE,
        window=huge_window,
        image_end=QEMU_IMAGE_END,
    )
    assert status2 == 0
    assert ram_end2 == 0x240000000

    # Explicit 4 GiB cap (--mem-size 0x0fd000000) still caps an 8 GB tree at 4 GiB.
    pi5_8g = _memory_tree(((0x0, 0x3F400000), (0x40000000, 0x1C0000000)), size_cells=2)
    capped_end, capped_status, _ = _run_withheld(
        loader_driver,
        tmp_path,
        pi5_8g,
        base=PI5_BASE,
        window=0x0FD000000,
        image_end=PI5_IMAGE_END,
    )
    assert capped_status == 1
    assert capped_end == 0x100000000


def _extract_pmap_reserved_inc(out_dir: Path) -> None:
    """Extract pmap_reserved_ranges_init / pmap_is_bad_ram from patches/0039-*.patch."""
    markers = ("pmap_reserved_ranges_init(void)", "pmap_is_bad_ram(ppnum_t ppn)")
    for patch in sorted((ROOT / "patches").glob("0039-*.patch")):
        kept: list[str] = []
        hunk: list[str] | None = None
        in_pmap = False

        for line in patch.read_bytes().decode("latin-1").splitlines(keepends=True):
            if line.startswith("diff --git "):
                if hunk is not None and any(m in "".join(hunk) for m in markers):
                    kept.extend(hunk)
                hunk, in_pmap = None, line.endswith(" b/osfmk/arm/pmap/pmap.c\n")
            elif in_pmap and line.startswith("@@"):
                if hunk is not None and any(m in "".join(hunk) for m in markers):
                    kept.extend(hunk)
                hunk = []
            elif hunk is not None and line[0] in " +":
                hunk.append(line[1:])
        if hunk is not None and any(m in "".join(hunk) for m in markers):
            kept.extend(hunk)
        text = "".join(kept)
        opened = text.rfind("/*")
        if opened > text.rfind("*/"):
            text = text[: text.rfind("\n", 0, opened) + 1]
        if text:
            (out_dir / "kernel_ranges.inc").write_text(text, encoding="latin-1")
            return
    pytest.fail("could not extract pmap_reserved_ranges_init from patches/0039-*.patch")


def test_kernel_reserved_ranges_8_and_16gb(tmp_path: Path) -> None:
    """XNU patch 0039 withholds pages accurately across 8 GiB and 16 GiB windows."""
    cc = compiler()
    _extract_pmap_reserved_inc(tmp_path)
    binary = tmp_path / "kernel_ranges_host"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-O2",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            f"-I{LOADER_INC}",
            f"-I{tmp_path}",
            str(KERNEL_RANGES_HOST_C),
            str(LOADER_SRC / "adt.c"),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")

    adt_path = tmp_path / "pi5.adt"
    adt_path.write_bytes(build_adt(PI5, reserved_ranges=True))

    # 8 GiB window: low-1 GiB firmware hole + range above 4 GiB.
    res8 = subprocess.run(
        [
            str(binary),
            str(adt_path),
            "0x03000000",
            "0x200000000",
            "0x3f400000",
            "0xc00000",
            "0x123454000",
            "0x40000",
        ],
        capture_output=True,
        check=True,
        timeout=30,
    )
    out8 = res8.stdout.split(b"\ntree:\n", 1)[0].decode()
    assert "adt:     wrote 2" in out8
    assert "kernel:  range 0x000000003f400000+0x0000000000c00000" in out8
    assert "kernel:  range 0x0000000123454000+0x0000000000040000" in out8
    assert "kernel:  2 ranges, 784 pages withheld" in out8
    assert "kernel:  0 pages differ" in out8

    # 16 GiB window: low-1 GiB firmware hole + range at top of 16 GiB (0x3_ffff_c000).
    res16 = subprocess.run(
        [
            str(binary),
            str(adt_path),
            "0x03000000",
            "0x400000000",
            "0x3f800000",
            "0x800000",
            "0x3ffffc000",
            "0x4000",
        ],
        capture_output=True,
        check=True,
        timeout=30,
    )
    out16 = res16.stdout.split(b"\ntree:\n", 1)[0].decode()
    assert "adt:     wrote 2" in out16
    assert "kernel:  range 0x000000003f800000+0x0000000000800000" in out16
    assert "kernel:  range 0x00000003ffffc000+0x0000000000004000" in out16
    assert "kernel:  2 ranges, 513 pages withheld" in out16
    assert "kernel:  0 pages differ" in out16


def test_payload_default_mem_size_scales_to_16gb() -> None:
    """Packer defaults to 16 GiB (capped by the firmware tree), not 4 GiB."""
    assert DEFAULT_MEM_SIZE == 0x400000000
    blob, header = build_payload(_make_macho(), upper_bank=True)
    parsed, _, _, _ = parse_payload(blob)
    assert header.mem_size == 0x400000000
    assert parsed.mem_size == 0x400000000


@needs_xnu
def test_shell_and_kernel_ram8_invariants() -> None:
    """Verify IOKit/XNU files that cannot compile standalone keep > 4 GiB fixes."""
    # Mailbox buffer must exceed page_size (16 KiB) so IOKernelAllocateWithPhysicalRestrict
    # does not downgrade to KMA_LOMEM (which is a no-op on arm64).
    platform = (XNU_ARM / "DtvPlatform.cpp").read_text()
    assert "page_size * 2u" in platform
    assert "DTV_MBOX_DMA_MASK" in platform

    # PCIe 2 root complex verifies inbound RAM window coverage at start.
    pcie = (XNU_ARM / "DtvPCIe.cpp").read_text()
    assert "dtv_pcie_brcm_ensure_inbound_ram(" in pcie

    # HVS and MobileFramebuffer lift physical mask to 40 bits (1 TiB).
    hvs_cpp = (KEXT / "DtvHvs.cpp").read_text()
    assert "kHvsAddrLimit = 0x10000000000ull" in hvs_cpp
    assert "kHvsAddrLimit - 1ull" in hvs_cpp

    mfb_cpp = (KEXT / "DtvMobileFramebuffer.cpp").read_text()
    assert "kHvsAddrLimit = 0x10000000000ull" in mfb_cpp
    assert "kHvsAddrLimit - 1ull" in mfb_cpp

    # HDMI Audio lifts physical mask above 4 GiB with 128 KiB alignment (no 4 GiB crossing).
    audio_cpp = (KEXT / "DtvHdmiAudio.cpp").read_text()
    assert "0xffffffffull" not in audio_cpp
    assert "0x1000000000ull" in audio_cpp

    # XNU compressor cap prevents 16 GB boards from exhausting 48 GiB embedded KVA.
    comp_c = (XNU / "osfmk" / "vm" / "vm_compressor.c").read_text()
    assert "DARWIN_TV_KEXT_ABI_MACOSX" in comp_c
    assert "6ULL << 30" in comp_c

    # XNU vnode fallback scales with RAM when /defaults/kern.maxvnodes is absent.
    startup_c = (XNU / "bsd" / "dev" / "unix_startup.c").read_text()
    assert "132096" in startup_c and "263168" in startup_c
