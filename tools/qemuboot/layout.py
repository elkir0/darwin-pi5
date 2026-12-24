"""Pure layout of a QEMU ``virt`` boot: addresses, command lines, argv builders.

Everything here is a function of its arguments. Nothing in this module touches a
home directory, the network or a running QEMU: the repository root comes from
``__file__``, and the defaults that a caller may want elsewhere are read from
the ``QEMUBOOT_LOADER`` / ``QEMUBOOT_WORK`` environment variables (see
``__main__``), never from ``Path.home()``.
"""

from __future__ import annotations

import re
import sys
from collections.abc import Iterable, Sequence
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LOADER = REPO_ROOT / "bootloader" / "build" / "qemu-virt-dtb" / "loader8.img"
DEFAULT_WORK = REPO_ROOT / "build" / "qemuboot"

# Guest RAM of the QEMU ``virt`` machine starts at RAM_BASE, so guest address A
# sits at file offset A - RAM_BASE of the RAM file. The RAM disk the kernel reads
# (``dtvdisk=ramdisk``, or the root image placed there) sits at RAMDISK_BASE.
RAM_BASE = 0x40000000
RAMDISK_BASE = 0x90000000
COPY_CHUNK = 64 * 1024 * 1024

CARD_PHYS_BASE = 0x41000000
ROOT_PHYS_BASE = 0x43000000
MOCK_PHYS_BASE = 0x43000000

# A ``--fb`` boot withholds the top 16 MiB of guest RAM for the framebuffer and
# the payload's --mem-size stops below it, so the frame lies above the RAM
# window the kernel is given. The reg size of the node is H*W*4 rounded up to
# 2 MiB.
FB_WITHHOLD = 16 * 1024 * 1024
TWO_MIB = 2 * 1024 * 1024

# The whole card image as a RAM disk, single-user shell on the serial line:
# the kernel reads it through dtvdisk=ramdisk and mounts rd=disk0s2, the same
# root argument the Pi 5 gets.
CARD_SHELL_LINE = (
    "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress dtvdisk=ramdisk rd=disk0s2 "
    "dtv_cow=1 dtv_root_rw=1 allow_static_exec -s"
)
# The same boot, multi-user: no " -s", and launchd logs on the serial line.
CARD_MULTIUSER_LINE = (
    "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress dtvdisk=ramdisk rd=disk0s2 "
    "dtv_cow=1 dtv_root_rw=1 allow_static_exec launchd_log_serial=1"
)
# A root image is placed at RAMDISK_BASE in the RAM file and named as the RAM
# disk of the payload, so the root device is md0.
ROOT_LINE = "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress rd=md0 allow_static_exec"
# A mock RAM disk travels inside the payload itself (--ramdisk); still rd=md0.
MOCK_LINE = "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress rd=md0 allow_static_exec"
# A virtio-mmio disk (--disk): no RAM disk; root comes from /chosen/root-matching or --line.
DISK_SHELL_LINE = "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress -s"
DISK_MULTIUSER_LINE = "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress launchd_log_serial=1"


@dataclass(frozen=True)
class Mode:
    """One boot mode: where the disk image lives and which line boots it."""

    name: str
    phys_base: int
    mem: int
    seconds: int
    line: str
    # The disk image is copied into the RAM file at the ramdisk offset and named
    # in the payload with --ramdisk-base/--ramdisk-size.
    ram_file: bool
    # The disk image is carried inside the payload itself (--ramdisk).
    embed_ramdisk: bool


CARD = Mode("card", CARD_PHYS_BASE, 10, 150, CARD_SHELL_LINE, True, False)
ROOT = Mode("root", ROOT_PHYS_BASE, 6, 90, ROOT_LINE, True, False)
MOCK = Mode("mock", MOCK_PHYS_BASE, 6, 90, MOCK_LINE, False, True)
DISK = Mode("disk", CARD_PHYS_BASE, 4, 150, DISK_SHELL_LINE, False, False)


class UsageError(ValueError):
    """A command line the tool refuses; the CLI turns it into exit status 2."""


def with_cpus_arg(line: str, cpus: int) -> str:
    """The command line with its ``cpus=`` boot argument set to ``cpus``.

    On BCM2712 the kernel takes the boot CPU alone unless ``cpus=N`` says
    otherwise (``ml_parse_cpu_topology``, osfmk/arm64/machine_routines.c), so a
    boot whose device tree describes several cores must name them too. A line
    whose first ``cpus=`` token is replaced; a line without one gets it appended.
    """
    if re.search(r"(?<!\S)cpus=\S+", line):
        return re.sub(r"(?<!\S)cpus=\S+", f"cpus={cpus}", line, count=1)
    return f"{line} cpus={cpus}"


def parse_type_items(items: Iterable[str]) -> list[tuple[float, str]]:
    """Parse ``SECONDS:COMMAND`` items into a time-sorted list of pairs.

    A literal ``\\n`` inside COMMAND stays escaped here; the driver loop turns it
    into a newline when it types.
    """
    parsed: list[tuple[float, str]] = []
    for item in items:
        head, sep, command = item.partition(":")
        if not sep:
            raise UsageError(f"bad --type {item!r}: expected SECONDS:COMMAND")
        try:
            when = float(head)
        except ValueError:
            raise UsageError(f"bad --type {item!r}: {head!r} is not a number") from None
        if when < 0:
            raise UsageError(f"bad --type {item!r}: negative time")
        parsed.append((when, command))
    parsed.sort(key=lambda pair: pair[0])
    return parsed


def ramdisk_file_offset(base: int = RAMDISK_BASE) -> int:
    """File offset of guest address ``base`` inside the RAM file."""
    return base - RAM_BASE


def ram_file_size(mem_gib: int) -> int:
    """Size in bytes of the sparse RAM file of a ``mem_gib`` GiB guest."""
    return mem_gib * 1024**3


def write_ram_file(ram: Path, image: Path, mem_gib: int, chunk: int = COPY_CHUNK) -> int:
    """Write the sparse RAM file of ``mem_gib`` GiB with ``image`` at its offset.

    Returns the image size in bytes. Raises ValueError when the image does not
    fit between the ramdisk offset and the end of the RAM file.
    """
    size = image.stat().st_size
    offset = ramdisk_file_offset()
    if offset + size > ram_file_size(mem_gib):
        raise ValueError(
            f"{image} ({size} bytes) does not fit at offset {offset:#x} of a {mem_gib} GiB RAM file"
        )
    with ram.open("wb") as out:
        out.truncate(ram_file_size(mem_gib))
        with image.open("rb") as src:
            out.seek(offset)
            while block := src.read(chunk):
                out.write(block)
    return size


def patch_dts(text: str, *, base: int = RAMDISK_BASE, size: int) -> str:
    """Insert the ``ramdisk@BASE`` node inside ``reserved-memory`` of a dts text.

    The node goes right after ``ranges;``, with ``reg = <BASE_HI BASE_LO SIZE_HI SIZE_LO>``.
    Raises ValueError when the tree already carries a ramdisk node (a second
    insertion is refused, never duplicated), when there is no
    ``reserved-memory`` node, or when it has no ``ranges;``.
    """
    if size <= 0:
        raise ValueError(f"ramdisk size must be positive, got {size:#x}")
    if any(line.strip().startswith("ramdisk@") for line in text.splitlines()):
        raise ValueError("the device tree already carries a ramdisk node")
    out: list[str] = []
    inside = False
    saw_reserved = False
    inserted = False
    for line in text.splitlines():
        out.append(line)
        stripped = line.strip()
        if stripped == "reserved-memory {":
            inside = True
            saw_reserved = True
        elif inside and stripped == "ranges;":
            # Two cells each: a RAM disk of the card is 6 GiB, more than one cell holds.
            cells = (
                f"0x{base >> 32:02x} 0x{base & 0xFFFFFFFF:x} "
                f"0x{size >> 32:02x} 0x{size & 0xFFFFFFFF:x}"
            )
            out += [f"\t\tramdisk@{base:x} {{", f"\t\t\treg = <{cells}>;", "\t\t};"]
            inserted = True
            inside = False
    if not saw_reserved:
        raise ValueError("no reserved-memory node in the device tree")
    if not inserted:
        raise ValueError("reserved-memory has no ranges; to anchor the ramdisk node to")
    return "\n".join(out) + "\n"


def add_reserved_memory(text: str) -> str:
    """Give a dts text an empty ``reserved-memory`` node when it has none.

    QEMU's own tree has none on some versions (11.1.0 among them). The loader withholds the
    regions of the ``/reserved-memory`` children from the kernel (``fdt_ram_limit``, and the
    ``/chosen/reserved-ranges`` of patch 0039 with the upper bank): without the node, the RAM
    disk is not withheld and the kernel takes its pages as free memory. The node goes right
    before the final top-level ``};``, with two cells and ``ranges;``, so :func:`patch_dts`
    can put the ramdisk in it. A text that has the node is returned unchanged.
    """
    if any(line.strip() == "reserved-memory {" for line in text.splitlines()):
        return text
    lines = text.splitlines()
    last = next((i for i in range(len(lines) - 1, -1, -1) if lines[i] == "};"), None)
    if last is None:
        raise ValueError("no top-level closing brace in the device tree")
    node = [
        "\treserved-memory {",
        "\t\t#address-cells = <0x02>;",
        "\t\t#size-cells = <0x02>;",
        "\t\tranges;",
        "\t};",
    ]
    return "\n".join(lines[:last] + node + lines[last:]) + "\n"


def framebuffer_size(width: int, height: int) -> int:
    """The reg size of a WxH a8r8g8b8 frame: H*W*4 rounded up to 2 MiB."""
    raw = height * width * 4
    return ((raw + TWO_MIB - 1) // TWO_MIB) * TWO_MIB


def framebuffer_address(mem_gib: int) -> int:
    """Guest address of the framebuffer: 16 MiB below the top of guest RAM."""
    return RAM_BASE + mem_gib * 1024**3 - FB_WITHHOLD


def framebuffer_node(address: int, width: int, height: int) -> str:
    """The dts text of the ``framebuffer@ADDR`` node of a ``simple-framebuffer``."""
    if address % 4:
        raise ValueError(f"framebuffer address {address:#x} is not a multiple of 4")
    size = framebuffer_size(width, height)
    return "\n".join(
        [
            f"\tframebuffer@{address:x} {{",
            '\t\tcompatible = "simple-framebuffer";',
            f"\t\treg = <0x{address >> 32:x} 0x{address & 0xFFFFFFFF:x} 0x00 0x{size:x}>;",
            f"\t\twidth = <{width}>;",
            f"\t\theight = <{height}>;",
            f"\t\tstride = <{width * 4}>;",
            '\t\tformat = "a8r8g8b8";',
            "\t};",
        ]
    )


def add_framebuffer(text: str, address: int, width: int, height: int) -> str:
    """Insert the framebuffer node as the last child of the root of a dts text.

    The text is the one QEMU's ``dumpdtb`` + ``dtc`` give: top-level ``/ {`` ...
    ``};``, so the node goes right before the final top-level ``};``. Raises
    ValueError when the tree already carries a ``simple-framebuffer`` node (a
    second insertion is refused, never duplicated) or has no top-level brace.
    """
    if "simple-framebuffer" in text:
        raise ValueError("the device tree already carries a simple-framebuffer node")
    lines = text.splitlines()
    last = next((i for i in range(len(lines) - 1, -1, -1) if lines[i] == "};"), None)
    if last is None:
        raise ValueError("no top-level closing brace in the device tree")
    node = framebuffer_node(address, width, height).splitlines()
    return "\n".join(lines[:last] + node + lines[last:]) + "\n"


def mem_size_arg(mem_gib: int, phys_base: int, *, fb: bool = False) -> str:
    """``--mem-size`` value: the guest RAM above the kernel's phys base.

    The guest's RAM is ``[RAM_BASE, RAM_BASE + mem_gib GiB)``, so the window
    runs from ``phys_base`` to the end of that RAM.  (It used to subtract the
    absolute ``phys_base``, which left the top GiB of the guest out of the
    window: harmless with 10 GiB, but with 4 GiB a card placed at
    RAMDISK_BASE ran past the window and the kernel faulted reading it.)
    With ``fb`` the 16 MiB framebuffer withhold at the top of the RAM is left
    out too, so the window the kernel is given stops below the frame.
    """
    size = mem_gib * 1024**3 - (phys_base - RAM_BASE)
    if fb:
        size -= FB_WITHHOLD
    return hex(size)


def payload_argv(
    *,
    kernel: Path,
    out: Path,
    cmdline: str,
    phys_base: int,
    mem: int,
    board: str = "virt",
    upper_bank: bool = False,
    ramdisk_image: Path | None = None,
    ramdisk_base: int | None = None,
    ramdisk_size: int | None = None,
    fb: bool = False,
    machine_identifier: bool = False,
    sleep_disabled: bool = False,
    max_vnodes: int | None = None,
    utc_time: str | None = None,
    boot_uuid: str | None = None,
    trust_cache: Path | None = None,
    root_volume_uuid: str | None = None,
    preboot_volume_uuid: str | None = None,
    apfs_route: bool = False,
    lp_sip0: int | None = None,
    lp_sip1: int | None = None,
    blobs: Sequence[str] = (),
    virtio_mmio: bool = False,
    pcie_ecam: bool = False,
    python: str = sys.executable,
) -> list[str]:
    """argv of ``python -m tools.payload pack`` for one boot (cwd: the repo root).

    ``fb=True`` withholds the top 16 MiB of the guest RAM for the framebuffer:
    ``--mem-size`` stops below it.

    ``machine_identifier=True`` asks the payload's ADT for ``/chosen/unique-chip-id``
    and ``/chosen/chip-id`` (``tools.payload pack --machine-identifier``), from which
    XNU derives ``IOPlatformUUID``; nothing else changes.

    ``sleep_disabled=True`` asks the payload's ADT for ``/defaults/sleep-disabled``
    (``tools.payload pack --sleep-disabled``): XNU refuses system sleep, which panics
    on boards without IOCPU; nothing else changes.

    ``max_vnodes``, when not ``None`` (a positive count), asks the payload's ADT for
    ``/defaults/kern.maxvnodes`` (``tools.payload pack --max-vnodes``): the cap on the
    number of vnodes XNU reads when it sizes the vnode pool; the xsmall build otherwise
    caps at CONFIG_VNODES=1024 and vnode jetsam kills daemons; nothing else changes.

    ``utc_time``, when not ``None`` (a decimal count of seconds or ``now``), asks the
    payload's ADT for ``/chosen/dtv-boot-utc`` (``tools.payload pack --utc-time``): the
    kernel's calendar, with no RTC on these boards, never starts before it; nothing
    else changes.

    ``boot_uuid``, when not ``None`` (a UUID), asks the payload's ADT for
    ``/chosen/boot-uuid`` (``tools.payload pack --boot-uuid``), which XNU serves as
    ``sysctl kern.bootuuid``; nothing else changes. The payload is packed here, not
    read from a card: what ``scripts/mkcard-macos.sh`` was asked for is not kept.
    """
    argv = [
        python,
        "-m",
        "tools.payload",
        "pack",
        "--kernel",
        str(kernel),
        "--phys-base",
        hex(phys_base),
        "--mem-size",
        mem_size_arg(mem, phys_base, fb=fb),
        "--board",
        board,
    ]
    if upper_bank:
        argv.append("--upper-bank")
    if ramdisk_image is not None:
        argv += ["--ramdisk", str(ramdisk_image)]
    if ramdisk_base is not None:
        argv += ["--ramdisk-base", hex(ramdisk_base)]
    if ramdisk_size is not None:
        argv += ["--ramdisk-size", hex(ramdisk_size)]
    if machine_identifier:
        argv.append("--machine-identifier")
    if sleep_disabled:
        argv.append("--sleep-disabled")
    if max_vnodes is not None:
        argv += ["--max-vnodes", str(max_vnodes)]
    if utc_time is not None:
        argv += ["--utc-time", utc_time]
    if boot_uuid is not None:
        argv += ["--boot-uuid", boot_uuid]
    if trust_cache is not None:
        argv += ["--trust-cache", str(trust_cache)]
    if root_volume_uuid is not None:
        argv += ["--root-volume-uuid", root_volume_uuid]
    if preboot_volume_uuid is not None:
        argv += ["--preboot-volume-uuid", preboot_volume_uuid]
    if apfs_route:
        argv.append("--apfs-route")
        sip0 = 2 if lp_sip0 is None else lp_sip0
        sip1 = 1 if lp_sip1 is None else lp_sip1
        argv += ["--lp-sip0", str(sip0), "--lp-sip1", str(sip1)]
    else:
        if lp_sip0 is not None:
            argv += ["--lp-sip0", str(lp_sip0)]
        if lp_sip1 is not None:
            argv += ["--lp-sip1", str(lp_sip1)]
    for blob in blobs:
        argv += ["--blob", blob]
    if virtio_mmio:
        argv.append("--virtio-mmio")
    if pcie_ecam:
        argv.append("--pcie-ecam")
    argv += ["--cmdline", cmdline, "--out", str(out)]
    return argv


def qemu_argv(
    *,
    loader: Path,
    payload: Path,
    dtb: Path,
    sock: Path,
    mem: int,
    smp: int,
    ram: Path | None = None,
    disk: Path | None = None,
    usb_disk: Path | None = None,
    nvme_disk: Path | None = None,
    input_devices: bool = False,
    qmp: Path | None = None,
    usb_bus: bool = False,
    usb_uas: bool = False,
    extra: Sequence[str] = (),
) -> list[str]:
    """argv of qemu-system-aarch64 for one boot.

    The guest RAM is a shared memory-backend file when ``ram`` is given. When
    ``disk`` is given, a modern (virtio 1.x) virtio-mmio block device backed by
    ``disk`` is attached. There is never a network device: ``-nic none`` is mandatory.

    When ``usb_disk`` is given, QEMU's xHCI controller (``qemu-xhci``) and a
    ``usb-storage`` device on it are attached, its image a writable raw drive as
    ``disk``'s is: the same pair DarwinTV's bench gave the guest
    (``third_party/refs/darwintv-usb/boot-tvos-qemu.sh``). The machine then names
    ``highmem=on``, QEMU's default: the 256 MiB ECAM window of ``/arm-io/pcie`` sits at
    0x40_1000_0000 with it and at 0x3f00_0000 without, and the ADT publishes the first.
    Both disks may be given.

    ``nvme_disk`` attaches QEMU's ``nvme`` controller on the same PCIe bus, its first namespace
    backed by that raw image, and names ``highmem=on`` for the same reason.

    ``input_devices`` (``--input``) attaches QEMU's ``usb-kbd`` and ``usb-tablet`` to
    the same xHCI controller and names ``highmem=on`` for the same reason: the
    controller is a PCIe device under that ECAM. The controller is created once,
    however many of its devices a boot asks for; each device names its ``port`` so
    the topology is stable -- the storage of ``usb_disk`` on 1, then the keyboard on
    2 and the tablet on 3.

    ``qmp`` is the unix socket of a QMP monitor, opened with
    ``-qmp unix:PATH,server=on,wait=off``: the door ``tools.qemuinput`` sends its
    pointer and key events through. ``-monitor none`` stays, QMP is not the monitor.

    ``usb_bus`` (``--usb-bus``) attaches the xHCI controller with nothing on it, for the devices
    ``extra`` (``--qemu-extra``) names on ``bus=xhci.0``: its words end the command line.
    ``usb_uas`` makes ``usb_disk`` a USB Attached SCSI device, ``usb-uas`` with one ``scsi-hd``.
    """
    machine = "virt,gic-version=2"
    if usb_disk is not None or nvme_disk is not None or input_devices or usb_bus:
        machine += ",highmem=on"
    argv = [
        "qemu-system-aarch64",
        "-M",
        machine,
        "-cpu",
        "cortex-a76",
        "-smp",
        str(smp),
        "-m",
        f"{mem}G",
    ]
    if ram is not None:
        argv += [
            "-object",
            f"memory-backend-file,id=mem,size={mem}G,mem-path={ram},share=on",
            "-machine",
            "memory-backend=mem",
        ]
    argv += [
        "-kernel",
        str(loader),
        "-initrd",
        str(payload),
        "-dtb",
        str(dtb),
        "-chardev",
        # wait=on: QEMU holds the guest until the runner has connected, so the loader's
        # first lines (its refusal of a payload, for one) reach the log (Q135).
        f"socket,id=uart,path={sock},server=on,wait=on",
        "-serial",
        "chardev:uart",
        "-display",
        "none",
        "-monitor",
        "none",
        "-nic",
        "none",
    ]
    if qmp is not None:
        argv += ["-qmp", f"unix:{qmp},server=on,wait=off"]
    if disk is not None:
        argv += [
            "-global",
            "virtio-mmio.force-legacy=false",
            "-drive",
            f"file={disk},if=none,id=d0,format=raw,cache=writeback",
            "-device",
            "virtio-blk-device,drive=d0",
        ]
    if usb_disk is not None or input_devices or usb_bus:
        argv += ["-device", "qemu-xhci,id=xhci"]
    if usb_disk is not None and usb_uas:
        argv += [
            "-drive",
            f"file={usb_disk},if=none,id=usbdisk,format=raw,cache=writeback",
            "-device",
            "usb-uas,id=uas,bus=xhci.0,port=1",
            "-device",
            "scsi-hd,bus=uas.0,drive=usbdisk",
        ]
    elif usb_disk is not None:
        argv += [
            "-drive",
            f"file={usb_disk},if=none,id=usbdisk,format=raw,cache=writeback",
            "-device",
            "usb-storage,bus=xhci.0,port=1,drive=usbdisk",
        ]
    if nvme_disk is not None:
        argv += [
            "-drive",
            f"file={nvme_disk},if=none,id=nvmedisk,format=raw,cache=writeback",
            "-device",
            "nvme,drive=nvmedisk,serial=dtv",
        ]
    if input_devices:
        argv += [
            "-device",
            "usb-kbd,bus=xhci.0,port=2",
            "-device",
            "usb-tablet,bus=xhci.0,port=3",
        ]
    argv += extra
    return argv
