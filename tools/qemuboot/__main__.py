"""``python -m tools.qemuboot``: boot a kernel under QEMU ``virt`` and log the UART.

    python -m tools.qemuboot card NAME --card IMG --kernel K [--multiuser] [options]
    python -m tools.qemuboot root NAME --root IMG --kernel K [options]
    python -m tools.qemuboot mock NAME --ramdisk IMG --kernel K [options]
    python -m tools.qemuboot harvest --ram RAM (--meta META | --card-size BYTES) --out IMG
    python -m tools.qemuboot logarchive --root DIR --out NAME.logarchive

Each boot writes ``NAME.log``, ``NAME.qemu.out``, ``NAME.meta.txt`` and
``payload-NAME.bin`` in ``--work`` (default ``<repo>/build/qemuboot``), plus
``NAME.ram.img`` for the modes that place a disk image in the guest RAM (deleted
at the end unless ``--keep-ram``). The ``# ``-prefixed provenance header comes
before any guest byte in the log. With ``--fb WIDTHxHEIGHT`` (card and root
modes) the top 16 MiB of the guest RAM become a ``simple-framebuffer``, the RAM
file is kept, and the driver prints the ``tools.qemufb read`` command that
turns it into a PNG. There is never a network device.

``harvest`` and ``logarchive`` boot nothing: they read a RAM file kept after a
card boot (``--keep-ram``) and a guest tree copied out of it (``tools.qemuboot.harvest``,
``scripts/harvest-boot.sh``); they exit 1 on an error.

Exit status: 0 normal, 1 when ``--until`` was not seen, 2 a usage error.

``--disk FILE`` gives the guest a virtio-mmio block device and publishes ``/arm-io/virtio-mmio``;
``--usb-disk FILE`` gives it a ``usb-storage`` disk on QEMU's xHCI controller and publishes
``/arm-io/pcie``, the PCIe host with a generic ECAM the kernel's driver finds. Both may be given,
and either one carries a root disk in the same way.

``--input`` attaches QEMU's ``usb-kbd`` and ``usb-tablet`` to that same xHCI controller (one
controller holds whichever of the storage, the keyboard and the tablet a boot asks for, on ports
1, 2 and 3) and switches the machine to ``highmem=on`` as ``--usb-disk`` does. It turns ``--qmp``
on; ``--qmp PATH`` chooses the socket. The QMP monitor (``unix:PATH,server=on,wait=off``, recorded
in ``NAME.meta.txt`` as ``# qmp:``) is what ``python -m tools.qemuinput --sock PATH`` drives to
click, move, type and press keys in the guest; for the default 1280x800 ``--fb`` frame:

    python -m tools.qemuinput --sock build/qemuboot/NAME.qmp.sock click 640 400
    python -m tools.qemuinput --sock build/qemuboot/NAME.qmp.sock key meta_l-spc
    python -m tools.qemuinput --sock build/qemuboot/NAME.qmp.sock type 'Hello'

The ``--loader`` and ``--work`` defaults can be overridden with the
``QEMUBOOT_LOADER`` and ``QEMUBOOT_WORK`` environment variables; no default
reads the home directory.
"""

from __future__ import annotations

import argparse
import os
import shlex
import sys
from dataclasses import replace
from pathlib import Path

from tools.payload.payload import NEW_BOOT_UUID, boot_uuid_arg, max_vnodes_arg, uuid_arg
from tools.qemuboot.harvest import run_harvest, run_logarchive
from tools.qemuboot.layout import (
    CARD,
    CARD_MULTIUSER_LINE,
    DISK,
    DISK_MULTIUSER_LINE,
    FB_WITHHOLD,
    MOCK,
    RAM_BASE,
    RAMDISK_BASE,
    REPO_ROOT,
    ROOT,
    Mode,
    UsageError,
    framebuffer_address,
    framebuffer_size,
    parse_type_items,
    payload_argv,
    qemu_argv,
    ram_file_size,
    with_cpus_arg,
    write_ram_file,
)
from tools.qemuboot.meta import build_meta, meta_bytes
from tools.qemuboot.runner import Boot, drive, machine_dtb, make_dtb, make_fb_dtb, run_capture


def _env_path(env: str, fallback: Path) -> Path:
    """A default path, overridable through a documented environment variable."""
    value = os.environ.get(env)
    return Path(value) if value else fallback


def _int0(text: str) -> int:
    return int(text, 0)


def _dtb_cpus(text: str) -> int:
    try:
        cpus = int(text, 0)
    except ValueError:
        raise UsageError(f"bad --dtb-cpus {text!r}: {text!r} is not a number") from None
    if cpus < 1:
        raise UsageError(f"bad --dtb-cpus {text!r}: at least 1 core")
    return cpus


def _fb(text: str) -> tuple[int, int]:
    """``--fb WIDTHxHEIGHT``: the geometry of the framebuffer at the top of guest RAM."""
    head, sep, tail = text.partition("x")
    if not sep:
        raise UsageError(f"bad --fb {text!r}: expected WIDTHxHEIGHT")
    try:
        width, height = int(head), int(tail)
    except ValueError:
        raise UsageError(f"bad --fb {text!r}: {head!r} or {tail!r} is not a number") from None
    if width <= 0 or height <= 0:
        raise UsageError(f"bad --fb {text!r}: width and height must be positive")
    if framebuffer_size(width, height) > FB_WITHHOLD:
        raise UsageError(
            f"bad --fb {text!r}: {width}x{height} needs {framebuffer_size(width, height):#x}"
            f" bytes, more than the {FB_WITHHOLD:#x} withheld at the top of the RAM"
        )
    return width, height


def _add_fb(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--fb",
        type=_fb,
        metavar="WIDTHxHEIGHT",
        help="place a WIDTHxHEIGHT a8r8g8b8 framebuffer in the top 16 MiB of guest RAM"
        " (implies --keep-ram); the driver prints the tools.qemufb command that reads it",
    )


def _add_common(parser: argparse.ArgumentParser, mode: Mode) -> None:
    parser.add_argument("name", help="boot name: NAME.log, NAME.meta.txt, ... in --work")
    parser.add_argument("--kernel", type=Path, required=True, help="kernel Mach-O to pack")
    parser.add_argument(
        "--seconds", type=int, default=mode.seconds, help="wall-clock budget of the boot"
    )
    parser.add_argument(
        "--type",
        action="append",
        default=[],
        metavar="SECONDS:COMMAND",
        help="type COMMAND at SECONDS (a literal \\n becomes a newline); repeatable",
    )
    parser.add_argument("--until", metavar="MARKER", help="stop when the log contains MARKER")
    lines = parser.add_mutually_exclusive_group()
    lines.add_argument("--line", help="full kernel command line (default: the mode's)")
    lines.add_argument(
        "--line-append", metavar="EXTRA", help="append EXTRA to the default command line"
    )
    parser.add_argument(
        "--tag",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="recorded in the provenance header (e.g. endpointsecurity=neutralised)",
    )
    parser.add_argument(
        "--nvram",
        type=Path,
        metavar="FILE",
        help="load FILE (nvram.bin of a disk's BOOT) behind the payload, as the Pi's firmware does",
    )
    parser.add_argument(
        "--panic-log",
        action="store_true",
        help="give the payload an ADT with /chosen/reserved-ranges (pack --upper-bank), as a"
        " disk's payload has it: the loader then keeps the panic log across a reset of the machine",
    )
    parser.add_argument("--keep-ram", action="store_true", help="keep NAME.ram.img after the boot")
    parser.add_argument("--mem", type=int, default=mode.mem, help="guest RAM in GiB")
    parser.add_argument("--smp", type=int, default=4, help="guest CPUs")
    parser.add_argument(
        "--dtb-cpus",
        type=_dtb_cpus,
        default=1,
        metavar="N",
        help="describe N cores in the dumped device tree: the dump runs with "
        "-cpu cortex-a76 -smp N and its files get a -cN suffix (default 1, the "
        "one-core tree and names of today); --smp must be at least N, and the "
        "kernel command line's cpus= is set to N (Q181)",
    )
    parser.add_argument(
        "--loader",
        type=Path,
        default=_env_path(
            "QEMUBOOT_LOADER", REPO_ROOT / "bootloader/build/qemu-virt-dtb/loader8.img"
        ),
        help="the loader image QEMU boots (default: <repo>/bootloader/build/qemu-virt-dtb/"
        "loader8.img, or $QEMUBOOT_LOADER)",
    )
    parser.add_argument(
        "--work",
        type=Path,
        default=_env_path("QEMUBOOT_WORK", REPO_ROOT / "build/qemuboot"),
        help="work and log directory (default: <repo>/build/qemuboot, or $QEMUBOOT_WORK)",
    )
    parser.add_argument(
        "--machine-identifier",
        action="store_true",
        help="give the payload's ADT /chosen/unique-chip-id and chip-id (tools.payload pack "
        "--machine-identifier), from which the kernel derives IOPlatformUUID",
    )
    parser.add_argument(
        "--sleep-disabled",
        action="store_true",
        help="ask the payload's ADT for /defaults/sleep-disabled (tools.payload pack "
        "--sleep-disabled): XNU refuses system sleep, which panics on boards without IOCPU",
    )
    parser.add_argument(
        "--max-vnodes",
        type=max_vnodes_arg,
        metavar="N",
        help="ask the payload's ADT for /defaults/kern.maxvnodes = N (tools.payload pack "
        "--max-vnodes N): the cap on the number of vnodes XNU reads when it sizes the vnode "
        "pool (bsd/dev/unix_startup.c); without it the xsmall build caps the pool at "
        "CONFIG_VNODES=1024 and vnode jetsam kills daemons in a loop",
    )
    parser.add_argument(
        "--host-time",
        action="store_true",
        help="ask the payload's ADT for /chosen/dtv-boot-utc = the host's time at packing "
        "(tools.payload pack --utc-time now): the kernel's calendar starts there, not at 1970",
    )
    parser.add_argument(
        "--boot-uuid",
        nargs="?",
        const=NEW_BOOT_UUID,
        metavar="UUID|new",
        type=boot_uuid_arg,
        help="ask the payload's ADT for /chosen/boot-uuid, served by XNU as sysctl "
        "kern.bootuuid (tools.payload pack --boot-uuid): alone, a UUID made for this boot",
    )
    parser.add_argument(
        "--no-hash-image",
        action="store_true",
        help="skip the SHA-256 of a disk image over 1 GiB in the provenance header",
    )
    parser.add_argument(
        "--trust-cache",
        type=Path,
        metavar="FILE",
        help="static trust cache container (tools.trustcache build), passed to tools.payload",
    )
    parser.add_argument(
        "--root-volume-uuid",
        type=uuid_arg,
        metavar="UUID",
        help="System volume UUID for /chosen/root-matching (IOMedia match)",
    )
    parser.add_argument(
        "--volume-group-uuid",
        type=uuid_arg,
        metavar="UUID",
        help="APFS volume group UUID written to /chosen/boot-uuid",
    )
    parser.add_argument(
        "--preboot-volume-uuid",
        type=uuid_arg,
        metavar="UUID",
        help="Preboot volume UUID written to /chosen/owner-preboot-uuid",
    )
    parser.add_argument(
        "--apfs-route",
        action="store_true",
        help="set sha2-384, 48-byte boot-manifest-hash, and /chosen/asmb (lp-sip0=2, lp-sip1=1)",
    )
    parser.add_argument(
        "--lp-sip0",
        type=lambda text: int(text, 0),
        metavar="N",
        help="the SIP configuration the kernel reads in /chosen/asmb (0: SIP on, as on a Mac;"
        " --apfs-route says 2 without it, protected files writable)",
    )
    parser.add_argument(
        "--blob",
        action="append",
        default=[],
        metavar="NAME=FILE",
        help="carry FILE in the payload under NAME, as tools.payload pack --blob does"
        " (update=OUT.tgz with dtvupdate=1: tools/guest-update); repeatable",
    )
    if mode is not DISK:
        parser.add_argument(
            "--disk",
            type=Path,
            metavar="FILE",
            help="attach FILE as a modern virtio-mmio block device and publish /arm-io/virtio-mmio",
        )
    parser.add_argument(
        "--usb-disk",
        type=Path,
        metavar="FILE",
        help="attach FILE as a usb-storage device on QEMU's xHCI controller and publish the"
        " /arm-io/pcie node (pci-host-ecam-generic) the kernel's driver finds; usable with"
        " --disk",
    )
    parser.add_argument(
        "--usb-uas",
        action="store_true",
        help="make --usb-disk a USB Attached SCSI device (usb-uas with a scsi-hd) in place of"
        " usb-storage: Apple's stack drives it (dtvusb=apple), ours does not",
    )
    parser.add_argument(
        "--usb-bus",
        action="store_true",
        help="attach the xHCI controller (id=xhci) and publish /arm-io/pcie with no device of our"
        " own on it: the devices are --qemu-extra's, on bus=xhci.0",
    )
    parser.add_argument(
        "--qemu-extra",
        default="",
        metavar="WORDS",
        help="more words for QEMU's command line, split as a shell does"
        " ('-device usb-hub,bus=xhci.0,port=1 -device usb-mouse,bus=xhci.0,port=1.1')",
    )
    parser.add_argument(
        "--nvme-disk",
        type=Path,
        metavar="FILE",
        help="attach FILE as the namespace of QEMU's nvme controller, on the same PCIe bus, and"
        " publish /arm-io/pcie as --usb-disk does; the guest WRITES to it (dtvnvme=1)",
    )
    parser.add_argument(
        "--input",
        action="store_true",
        help="attach QEMU's usb-kbd and usb-tablet to the xHCI controller (one controller with"
        " --usb-disk, the storage on port 1, the keyboard on 2, the tablet on 3) and publish"
        " /arm-io/pcie as --usb-disk does; implies --qmp, through which"
        " python -m tools.qemuinput clicks, moves, types and presses keys",
    )
    parser.add_argument(
        "--qmp",
        nargs="?",
        const="",
        default=None,
        metavar="PATH",
        help="open a QMP monitor on the unix socket PATH (-qmp unix:PATH,server=on,wait=off),"
        " whose path is recorded in NAME.meta.txt as '# qmp:'; --qmp alone uses"
        " <work>/<NAME>.qmp.sock, the socket --input opens. -monitor none stays",
    )


def _qmp_path(args: argparse.Namespace, work: Path) -> Path | None:
    """The QMP unix socket of a boot: ``--qmp PATH``, ``--qmp`` alone, or ``--input``.

    ``--qmp`` with no path (the empty string argparse stores) and ``--input`` both
    mean ``<work>/<NAME>.qmp.sock``; a boot that asks for neither has no QMP monitor.
    """
    default = work / f"{args.name}.qmp.sock"
    if args.qmp is None:
        return default if args.input else None
    return Path(args.qmp) if args.qmp else default


def _with_qmp(meta: list[str], qmp: Path | None) -> list[str]:
    """``meta`` with a ``# qmp: PATH`` line right before ``# qemu:``, like the other paths.

    The header is built by ``tools.qemuboot.meta``, which knows the boot's fixed
    paths but not this one; a boot without a QMP monitor adds no line.
    """
    if qmp is None:
        return meta
    index = next((i for i, line in enumerate(meta) if line.startswith("# qemu:")), len(meta))
    return [*meta[:index], f"# qmp: {qmp}", *meta[index:]]


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="tools.qemuboot",
        description="Boot a kernel under QEMU virt and log the UART; -nic none, always.",
    )
    sub = parser.add_subparsers(dest="mode", required=True)

    card = sub.add_parser("card", help="boot the whole card image as a RAM disk (rd=disk0s2)")
    _add_common(card, CARD)
    card.add_argument("--card", type=Path, required=True, help="the whole card image")
    card.add_argument("--phys-base", type=_int0, default=CARD.phys_base, help="kernel phys base")
    card.add_argument(
        "--multiuser",
        action="store_true",
        help="boot the multi-user line (launchd_log_serial=1) instead of the single-user shell",
    )
    _add_fb(card)

    root = sub.add_parser("root", help="boot a root image placed at the ramdisk address (rd=md0)")
    _add_common(root, ROOT)
    root.add_argument("--root", type=Path, required=True, help="the root disk image")
    _add_fb(root)

    mock = sub.add_parser("mock", help="boot with a mock RAM disk carried in the payload (rd=md0)")
    _add_common(mock, MOCK)
    mock.add_argument("--ramdisk", type=Path, required=True, help="the mock RAM disk image")

    disk = sub.add_parser(
        "disk",
        help="boot from a raw disk image over virtio-mmio (no RAM disk, no memory-backend-file)",
    )
    _add_common(disk, DISK)
    disk.add_argument(
        "--disk",
        type=Path,
        metavar="FILE",
        help="raw disk image attached as a modern virtio-mmio block device"
        " (required unless --usb-disk gives the disk)",
    )
    disk.add_argument("--phys-base", type=_int0, default=DISK.phys_base, help="kernel phys base")
    disk.add_argument(
        "--multiuser",
        action="store_true",
        help="boot the multi-user line (launchd_log_serial=1) instead of the single-user shell",
    )
    _add_fb(disk)

    harvest = sub.add_parser(
        "harvest",
        help="carve a partition of the card out of a RAM file kept after a card boot"
        " (boots nothing)",
    )
    harvest.add_argument(
        "--ram", type=Path, required=True, help="the RAM file of a card boot (NAME.ram.img)"
    )
    size = harvest.add_mutually_exclusive_group(required=True)
    size.add_argument(
        "--meta", type=Path, help="the boot's NAME.meta.txt (mode card), for the card's size"
    )
    size.add_argument(
        "--card-size", type=_int0, metavar="BYTES", help="the card image's size in bytes"
    )
    harvest.add_argument(
        "--out", type=Path, required=True, help="the partition image to write; must not exist"
    )
    harvest.add_argument(
        "--partition",
        type=int,
        default=2,
        metavar="N",
        help="primary partition of the card's MBR (default 2, the HFS+ root)",
    )
    harvest.add_argument(
        "--ramdisk-base",
        type=_int0,
        default=RAMDISK_BASE,
        metavar="ADDR",
        help=f"guest address of the card in the RAM file (default {RAMDISK_BASE:#x})",
    )

    logarchive = sub.add_parser(
        "logarchive",
        help="build a .logarchive of a harvested guest tree for /usr/bin/log show (boots nothing)",
    )
    logarchive.add_argument(
        "--root",
        type=Path,
        required=True,
        help="a guest tree holding private/var/db/diagnostics (and private/var/db/uuidtext)",
    )
    logarchive.add_argument(
        "--out", type=Path, required=True, help="the NAME.logarchive to write; must not exist"
    )

    return parser


def run_boot(args: argparse.Namespace, mode: Mode, image: Path | None) -> int:
    """One boot of ``mode``: ram file, dtb, payload, provenance, QEMU, driver loop."""
    if args.smp < args.dtb_cpus:
        raise UsageError(
            f"--smp {args.smp} is below --dtb-cpus {args.dtb_cpus}: the device tree "
            "cannot describe more cores than QEMU starts"
        )
    typed = parse_type_items(args.type)
    line = args.line
    if line is None:
        line = mode.line
        if args.line_append:
            line = f"{line} {args.line_append}"
    if args.dtb_cpus > 1:
        # The tree describes dtb_cpus cores, so the kernel must be told to start
        # them: on BCM2712 it stays on the boot CPU alone without cpus=N.
        line = with_cpus_arg(line, args.dtb_cpus)
    phys_base = getattr(args, "phys_base", mode.phys_base)
    fb = getattr(args, "fb", None)
    disk_path: Path | None = getattr(args, "disk", None)
    usb_disk: Path | None = args.usb_disk
    nvme_disk: Path | None = args.nvme_disk
    effective_boot_uuid: str | None = args.boot_uuid
    if args.volume_group_uuid is not None:
        if effective_boot_uuid is not None and effective_boot_uuid != args.volume_group_uuid:
            raise UsageError("--boot-uuid and --volume-group-uuid differ; pass only one")
        effective_boot_uuid = args.volume_group_uuid

    keep_ram = args.keep_ram or fb is not None
    fb_address = framebuffer_address(args.mem) if fb is not None else None
    work: Path = args.work
    work.mkdir(parents=True, exist_ok=True)
    qmp = _qmp_path(args, work)
    if qmp is not None and qmp.exists():
        # -qmp ... server=on,wait=off fails on a socket path that exists: the file a
        # previous boot of the same name left is removed, as Boot.start does its UART one.
        qmp.unlink()
    need_ram_file = mode.ram_file or fb is not None
    ram = work / f"{args.name}.ram.img" if need_ram_file else None
    size = 0
    try:
        if mode.ram_file:
            assert image is not None and ram is not None
            size = write_ram_file(ram, image, args.mem)
            dtb = make_dtb(
                work,
                size,
                mem=args.mem,
                fb=(fb_address, fb[0], fb[1]) if fb is not None else None,
                cpus=args.dtb_cpus,
            )
        elif fb is not None:
            assert ram is not None and fb_address is not None
            with ram.open("wb") as out_ram:
                out_ram.truncate(ram_file_size(args.mem))
            dtb = make_fb_dtb(work, mem=args.mem, fb=(fb_address, fb[0], fb[1]), cpus=args.dtb_cpus)
        else:
            dtb = machine_dtb(work, args.mem, cpus=args.dtb_cpus)
        payload = work / f"payload-{args.name}.bin"
        pack = payload_argv(
            kernel=args.kernel,
            out=payload,
            cmdline=line,
            phys_base=phys_base,
            mem=args.mem,
            upper_bank=mode.ram_file or args.panic_log,
            ramdisk_image=image if mode.embed_ramdisk else None,
            ramdisk_base=RAMDISK_BASE if mode.ram_file else None,
            ramdisk_size=size if mode.ram_file else None,
            fb=fb is not None,
            machine_identifier=args.machine_identifier,
            sleep_disabled=args.sleep_disabled,
            max_vnodes=args.max_vnodes,
            utc_time="now" if args.host_time else None,
            boot_uuid=effective_boot_uuid,
            trust_cache=args.trust_cache,
            root_volume_uuid=args.root_volume_uuid,
            preboot_volume_uuid=args.preboot_volume_uuid,
            apfs_route=args.apfs_route,
            lp_sip0=args.lp_sip0,
            blobs=args.blob,
            virtio_mmio=disk_path is not None,
            pcie_ecam=usb_disk is not None or nvme_disk is not None or args.input or args.usb_bus,
        )
        run_capture(pack, cwd=REPO_ROOT)
        if args.nvram is not None:  # as the firmware of the Pi joins the files of ramfsfile
            with payload.open("ab") as joined:
                joined.write(args.nvram.read_bytes())
        qemu = qemu_argv(
            loader=args.loader,
            payload=payload,
            dtb=dtb,
            sock=work / f"{args.name}.sock",
            mem=args.mem,
            smp=args.smp,
            ram=ram,
            disk=disk_path,
            usb_disk=usb_disk,
            nvme_disk=nvme_disk,
            input_devices=args.input,
            qmp=qmp,
            usb_bus=args.usb_bus,
            usb_uas=args.usb_uas,
            extra=shlex.split(args.qemu_extra),
        )
        meta = build_meta(
            mode=mode.name,
            kernel=args.kernel,
            image=image,
            loader=args.loader,
            phys_base=phys_base,
            mem=args.mem,
            smp=args.smp,
            cmdline=line,
            qemu_argv=qemu,
            tags=args.tag,
            fb=f"{fb[0]}x{fb[1]} at {fb_address:#x}" if fb is not None else None,
            hash_image=not args.no_hash_image,
        )
        meta = _with_qmp(meta, qmp)
        (work / f"{args.name}.meta.txt").write_text("\n".join(meta) + "\n")
        boot = Boot(args.name, work, qemu, header=meta_bytes(meta))
        boot.start()
        result = drive(boot, seconds=args.seconds, typed=typed, until=args.until)
    finally:
        if ram is not None and not keep_ram and ram.exists():
            ram.unlink()
    for event in result.events:
        print(f"== {event}", flush=True)
    print(
        f"== {args.name}: {result.nbytes} bytes, {result.elapsed:.0f}s, log {boot.log}",
        flush=True,
    )
    for marker in result.markers:
        print(f"== has {marker!r}", flush=True)
    if fb is not None and ram is not None and fb_address is not None:
        width, height = fb
        print(
            f"python -m tools.qemufb read {ram} {work / f'{args.name}.png'} "
            f"--base {RAM_BASE:#x} --address {fb_address:#x} "
            f"--width {width} --height {height} --stride {width * 4}",
            flush=True,
        )
    return 0 if args.until is None or result.hit else 1


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.mode == "harvest":
        return run_harvest(args)
    if args.mode == "logarchive":
        return run_logarchive(args)
    try:
        if args.mode == "card":
            mode = replace(CARD, line=CARD_MULTIUSER_LINE) if args.multiuser else CARD
            return run_boot(args, mode, args.card)
        if args.mode == "root":
            return run_boot(args, ROOT, args.root)
        if args.mode == "disk":
            mode = replace(DISK, line=DISK_MULTIUSER_LINE) if args.multiuser else DISK
            if args.disk is None and args.usb_disk is None:
                print("error: disk mode needs --disk or --usb-disk", file=sys.stderr)
                return 2
            return run_boot(args, mode, args.disk if args.disk is not None else args.usb_disk)
        return run_boot(args, MOCK, args.ramdisk)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
