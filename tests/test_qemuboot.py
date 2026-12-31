"""Tests of tools.qemuboot: no QEMU started, no Apple byte read."""

import hashlib
import shutil
import subprocess
from collections.abc import Callable
from datetime import UTC, datetime
from pathlib import Path
from types import SimpleNamespace

import pytest

from tools.adt.adt import boot_uuid_bytes
from tools.qemuboot.__main__ import build_parser, main
from tools.qemuboot.layout import (
    CARD,
    CARD_MULTIUSER_LINE,
    CARD_SHELL_LINE,
    DISK,
    DISK_MULTIUSER_LINE,
    DISK_SHELL_LINE,
    FB_WITHHOLD,
    MOCK,
    MOCK_LINE,
    RAM_BASE,
    RAMDISK_BASE,
    ROOT,
    UsageError,
    add_framebuffer,
    add_reserved_memory,
    framebuffer_address,
    framebuffer_node,
    framebuffer_size,
    mem_size_arg,
    parse_type_items,
    patch_dts,
    payload_argv,
    qemu_argv,
    ram_file_size,
    ramdisk_file_offset,
    with_cpus_arg,
    write_ram_file,
)
from tools.qemuboot.meta import build_meta, meta_bytes, sha256_file
from tools.qemuboot.runner import cpus_suffix, drive, machine_dtb, make_dtb, make_fb_dtb

BOOT_UUID = "9F1C2B7A-3D4E-4F50-8A6B-1C2D3E4F5A6B"

DTS = """/dts-v1/;

/ {
	compatible = "qemu,virt";
	reserved-memory {
		#address-cells = <0x02>;
		#size-cells = <0x02>;
		ranges;
	};
	memory@40000000 {
		reg = <0x00 0x40000000 0x00 0x40000000>;
	};
};
"""

DTS_NO_RESERVED = """/dts-v1/;

/ {
	compatible = "qemu,virt";
	memory@40000000 {
		reg = <0x00 0x40000000 0x00 0x40000000>;
	};
};
"""


# --- the dts patch ---------------------------------------------------------


def test_patch_dts_inserts_the_node_once_inside_reserved_memory() -> None:
    patched = patch_dts(DTS, size=0x1000)
    assert patched.count("ramdisk@90000000") == 1
    assert "reg = <0x00 0x90000000 0x00 0x1000>;" in patched
    lines = patched.splitlines()
    reserved = next(i for i, line in enumerate(lines) if line.strip() == "reserved-memory {")
    ranges = next(i for i, line in enumerate(lines) if line.strip() == "ranges;")
    node = next(i for i, line in enumerate(lines) if "ramdisk@" in line)
    assert reserved < ranges < node


def test_patch_dts_writes_a_card_sized_node_dtc_reads(tmp_path: Path) -> None:
    # The card's RAM disk is 6 GiB: the size takes two cells, and the node closes with "};".
    patched = patch_dts(DTS, size=0x180100000)
    assert "reg = <0x00 0x90000000 0x01 0x80100000>;" in patched
    lines = patched.splitlines()
    node = next(i for i, line in enumerate(lines) if "ramdisk@" in line)
    assert lines[node + 2].strip() == "};"
    assert "}};" not in patched
    if shutil.which("dtc") is not None:
        src = tmp_path / "t.dts"
        src.write_text(patch_dts(add_reserved_memory(DTS_NO_RESERVED), size=0x180100000))
        out = subprocess.run(
            ["dtc", "-I", "dts", "-O", "dtb", "-o", str(tmp_path / "t.dtb"), str(src)],
            capture_output=True,
            text=True,
        )
        assert out.returncode == 0, out.stderr
        assert "truncated" not in out.stderr


def test_patch_dts_refuses_a_second_node() -> None:
    patched = patch_dts(DTS, size=0x1000)
    with pytest.raises(ValueError, match="ramdisk"):
        patch_dts(patched, size=0x2000)
    assert patched.count("ramdisk@") == 1


def test_patch_dts_requires_reserved_memory() -> None:
    text = DTS.replace("reserved-memory {", "something-else {")
    with pytest.raises(ValueError, match="reserved-memory"):
        patch_dts(text, size=0x1000)


# --- the RAM-file layout ---------------------------------------------------


def test_ram_file_layout(tmp_path: Path) -> None:
    image = tmp_path / "disk.img"
    blob = bytes(range(256)) * (3 * 1024 * 1024 // 256)
    image.write_bytes(blob)
    ram = tmp_path / "boot.ram.img"
    size = write_ram_file(ram, image, mem_gib=2)
    assert size == len(blob)
    assert ramdisk_file_offset() == RAMDISK_BASE - RAM_BASE
    assert ram.stat().st_size == ram_file_size(2) == 2 * 1024**3
    offset = ramdisk_file_offset()
    with ram.open("rb") as handle:
        handle.seek(offset)
        assert handle.read(len(blob)) == blob
        handle.seek(offset + len(blob))
        assert handle.read(4096) == b"\0" * 4096
        handle.seek(0)
        assert handle.read(4096) == b"\0" * 4096


def test_ram_file_rejects_an_image_that_does_not_fit(tmp_path: Path) -> None:
    image = tmp_path / "big.img"
    image.write_bytes(b"\0" * (3 * 1024 * 1024))
    with pytest.raises(ValueError, match="does not fit"):
        write_ram_file(tmp_path / "r.ram.img", image, mem_gib=1)


# --- the payload argv ------------------------------------------------------


def test_payload_argv_card(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    out = tmp_path / "payload-t.bin"
    argv = payload_argv(
        kernel=kernel,
        out=out,
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
        upper_bank=True,
        ramdisk_base=RAMDISK_BASE,
        ramdisk_size=0x500,
    )
    assert argv[1:4] == ["-m", "tools.payload", "pack"]
    assert argv[argv.index("--kernel") + 1] == str(kernel)
    assert argv[argv.index("--phys-base") + 1] == "0x41000000"
    assert argv[argv.index("--mem-size") + 1] == hex(10 * 1024**3 - (0x41000000 - 0x40000000))
    assert argv[argv.index("--board") + 1] == "virt"
    assert "--upper-bank" in argv
    assert argv[argv.index("--ramdisk-base") + 1] == "0x90000000"
    assert argv[argv.index("--ramdisk-size") + 1] == "0x500"
    assert argv[argv.index("--cmdline") + 1] == CARD_SHELL_LINE
    assert argv[argv.index("--out") + 1] == str(out)
    assert "--ramdisk" not in argv


def test_payload_argv_root(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    argv = payload_argv(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=ROOT.line,
        phys_base=0x43000000,
        mem=6,
        upper_bank=True,
        ramdisk_base=RAMDISK_BASE,
        ramdisk_size=0x300,
    )
    assert argv[argv.index("--phys-base") + 1] == "0x43000000"
    assert argv[argv.index("--mem-size") + 1] == hex(6 * 1024**3 - (0x43000000 - 0x40000000))
    assert "--upper-bank" in argv
    assert argv[argv.index("--ramdisk-size") + 1] == "0x300"


def test_payload_argv_mock_carries_the_ramdisk_in_the_payload(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    ramdisk = tmp_path / "mock.img"
    ramdisk.write_bytes(b"m")
    argv = payload_argv(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=MOCK.line,
        phys_base=0x43000000,
        mem=6,
        ramdisk_image=ramdisk,
    )
    assert argv[argv.index("--ramdisk") + 1] == str(ramdisk)
    assert argv[argv.index("--mem-size") + 1] == hex(6 * 1024**3 - (0x43000000 - 0x40000000))
    assert "--upper-bank" not in argv
    assert "--ramdisk-base" not in argv
    assert "--ramdisk-size" not in argv


# --- the QEMU argv ---------------------------------------------------------


def test_qemu_argv(tmp_path: Path) -> None:
    ram = tmp_path / "t.ram.img"
    argv = qemu_argv(
        loader=tmp_path / "loader8.img",
        payload=tmp_path / "payload-t.bin",
        dtb=tmp_path / "ramdisk.dtb",
        sock=tmp_path / "t.sock",
        mem=10,
        smp=4,
        ram=ram,
    )
    assert argv[0] == "qemu-system-aarch64"
    assert argv[argv.index("-M") + 1] == "virt,gic-version=2"
    assert argv[argv.index("-cpu") + 1] == "cortex-a76"
    assert argv[argv.index("-smp") + 1] == "4"
    assert argv[argv.index("-m") + 1] == "10G"
    assert argv[argv.index("-object") + 1] == (
        f"memory-backend-file,id=mem,size=10G,mem-path={ram},share=on"
    )
    assert "memory-backend=mem" in argv
    assert argv[argv.index("-kernel") + 1] == str(tmp_path / "loader8.img")
    assert argv[argv.index("-initrd") + 1] == str(tmp_path / "payload-t.bin")
    assert argv[argv.index("-dtb") + 1] == str(tmp_path / "ramdisk.dtb")
    chardev = argv[argv.index("-chardev") + 1]
    assert chardev == f"socket,id=uart,path={tmp_path / 't.sock'},server=on,wait=on"
    assert argv[argv.index("-serial") + 1] == "chardev:uart"
    assert argv[argv.index("-nic") + 1] == "none"
    for banned in ("user", "tap", "netdev"):
        assert not any(banned in arg for arg in argv)


def test_qemu_argv_without_ram_file_has_no_memory_backend(tmp_path: Path) -> None:
    argv = qemu_argv(
        loader=tmp_path / "l",
        payload=tmp_path / "p",
        dtb=tmp_path / "d",
        sock=tmp_path / "s",
        mem=6,
        smp=4,
    )
    assert "-object" not in argv
    assert argv[argv.index("-m") + 1] == "6G"
    assert argv[argv.index("-nic") + 1] == "none"


# --- the default command lines ---------------------------------------------


def test_default_command_lines() -> None:
    assert CARD_SHELL_LINE.endswith(" -s")
    assert "rd=disk0s2" in CARD_SHELL_LINE
    assert "dtvdisk=ramdisk" in CARD_SHELL_LINE
    assert " -s" not in CARD_MULTIUSER_LINE
    assert "launchd_log_serial=1" in CARD_MULTIUSER_LINE
    assert CARD_SHELL_LINE[: -len(" -s")] + " launchd_log_serial=1" == CARD_MULTIUSER_LINE
    assert "rd=md0" in ROOT.line
    assert "rd=md0" in MOCK.line
    assert CARD.mem == 10 and CARD.phys_base == 0x41000000
    assert ROOT.mem == 6 and MOCK.mem == 6


# --- the provenance header --------------------------------------------------


def test_meta_header(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"kernel-bytes")
    image = tmp_path / "card.img"
    image.write_bytes(b"img")
    qemu = ["qemu-system-aarch64", "-M", "virt,gic-version=2"]
    lines = build_meta(
        mode="card",
        kernel=kernel,
        image=image,
        loader=tmp_path / "loader8.img",
        phys_base=0x41000000,
        mem=10,
        smp=4,
        cmdline=CARD_SHELL_LINE,
        qemu_argv=qemu,
        tags=["endpointsecurity=neutralised", "mission=m5"],
        now=datetime(2026, 12, 11, 12, 0, 0, tzinfo=UTC),
    )
    assert all(line.startswith("# ") for line in lines)
    keys = [line[2:].split(":", 1)[0] for line in lines]
    assert keys[0].startswith("qemuboot ")
    assert keys[1:] == [
        "mode",
        "kernel",
        "image",
        "loader",
        "phys-base",
        "mem",
        "smp",
        "cmdline",
        "qemu",
        "tag",
        "tag",
    ]
    assert lines[0] == "# qemuboot 2026-12-11T12:00:00Z"
    kernel_line = next(line for line in lines if line.startswith("# kernel:"))
    assert f"size={len(b'kernel-bytes')}" in kernel_line
    assert hashlib.sha256(b"kernel-bytes").hexdigest() in kernel_line
    image_line = next(line for line in lines if line.startswith("# image:"))
    assert f"size={len(b'img')}" in image_line
    assert hashlib.sha256(b"img").hexdigest() in image_line
    assert "# loader: " in "\n".join(lines)
    assert "# phys-base: 0x41000000" in lines
    assert "# mem: 10 GiB" in lines
    assert "# smp: 4" in lines
    assert f"# cmdline: {CARD_SHELL_LINE}" in lines
    assert "# qemu: qemu-system-aarch64 -M virt,gic-version=2" in lines
    assert "# tag: endpointsecurity=neutralised" in lines
    assert "# tag: mission=m5" in lines
    assert meta_bytes(lines).startswith(b"# qemuboot")
    assert meta_bytes(lines).endswith(b"\n")


def test_meta_skips_the_hash_of_a_big_image_only_on_request(tmp_path: Path) -> None:
    kernel = tmp_path / "k"
    kernel.write_bytes(b"k")
    big = tmp_path / "big.img"
    with big.open("wb") as handle:
        handle.truncate(1024**3 + 1)
    small = tmp_path / "small.img"
    small.write_bytes(b"s")
    common = dict(
        mode="card",
        kernel=kernel,
        loader=tmp_path / "l",
        phys_base=0x41000000,
        mem=10,
        smp=4,
        cmdline="x",
        qemu_argv=["qemu"],
        tags=[],
        now=datetime(2026, 12, 11, tzinfo=UTC),
    )
    skipped = build_meta(image=big, hash_image=False, **common)
    assert "sha256=skipped (image over 1 GiB, --no-hash-image)" in next(
        line for line in skipped if line.startswith("# image:")
    )
    hashed = build_meta(image=big, hash_image=True, **common)
    assert "sha256=" in next(line for line in hashed if line.startswith("# image:"))
    small_skipped = build_meta(image=small, hash_image=False, **common)
    assert hashlib.sha256(b"s").hexdigest() in next(
        line for line in small_skipped if line.startswith("# image:")
    )


def test_sha256_file_reads_in_chunks(tmp_path: Path) -> None:
    blob = b"x" * (8 * 1024 * 1024) + b"yz"
    path = tmp_path / "big"
    path.write_bytes(blob)
    assert sha256_file(path) == hashlib.sha256(blob).hexdigest()


# --- the --type parser -------------------------------------------------------


def test_parse_type_items_sorts_by_time() -> None:
    items = parse_type_items(["45:ls\\nuname", "30:echo hi\\nuname"])
    assert items == [(30.0, "echo hi\\nuname"), (45.0, "ls\\nuname")]


def test_parse_type_items_bad_item_is_a_usage_error() -> None:
    with pytest.raises(UsageError):
        parse_type_items(["nocolon"])
    with pytest.raises(UsageError):
        parse_type_items(["soon:ls"])
    with pytest.raises(UsageError):
        parse_type_items(["-3:ls"])


def test_main_returns_2_on_a_bad_type_without_starting_anything(tmp_path: Path) -> None:
    rc = main(
        [
            "mock",
            "t",
            "--kernel",
            str(tmp_path / "k"),
            "--ramdisk",
            str(tmp_path / "r"),
            "--type",
            "bogus",
            "--work",
            str(tmp_path / "work"),
        ]
    )
    assert rc == 2


# --- the driver loop against a fake boot ------------------------------------


class FakeClock:
    def __init__(self) -> None:
        self.t = 0.0

    def __call__(self) -> float:
        return self.t

    def advance(self, seconds: float) -> None:
        self.t += seconds


class FakeBoot:
    """Replays scripted bytes as the clock passes their time."""

    def __init__(self, clock: FakeClock, script: list[tuple[float, bytes]]) -> None:
        self.clock = clock
        self.script = list(script)
        self.sent: list[str] = []
        self.stopped = False
        self.out = bytearray()

    def text(self) -> str:
        now = self.clock()
        while self.script and self.script[0][0] <= now:
            self.out += self.script.pop(0)[1]
        return self.out.decode("latin-1")

    def send(self, text: str) -> None:
        self.sent.append(text)

    def exited(self) -> bool:
        return False

    def stop(self) -> None:
        self.stopped = True


def test_drive_types_at_the_right_time_and_stops_on_until() -> None:
    clock = FakeClock()
    boot = FakeBoot(clock, [(31.0, b"Darwin Kernel Version\nsh-3.2# ")])
    result = drive(
        boot,
        seconds=60,
        typed=[(30.0, "echo hi\\nuname")],
        until="sh-3.2#",
        clock=clock,
        sleep=clock.advance,
    )
    assert boot.sent == ["echo hi\nuname\n"]
    assert result.hit is True
    assert boot.stopped is True
    assert "sh-3.2#" in result.markers
    assert any("typing at 30s" in event for event in result.events)
    assert any("seen at 31s" in event for event in result.events)


def test_drive_reports_until_not_seen() -> None:
    clock = FakeClock()
    boot = FakeBoot(clock, [(1.0, b"booting\n")])
    result = drive(boot, seconds=5, typed=[], until="sh-3.2#", clock=clock, sleep=clock.advance)
    assert result.hit is False
    assert boot.stopped is True
    assert result.markers == []


def test_drive_stops_when_the_guest_exits_and_summarises_markers() -> None:
    class ExitingBoot(FakeBoot):
        def exited(self) -> bool:
            return self.clock() >= 2.0

    clock = FakeClock()
    boot = ExitingBoot(clock, [(1.0, b"panic(cpu 0 caller)\n")])
    result = drive(boot, seconds=60, typed=[], clock=clock, sleep=clock.advance)
    assert result.elapsed < 60
    assert "panic(" in result.markers
    assert any("exited" in event for event in result.events)


# --- the framebuffer node ---------------------------------------------------


def test_framebuffer_node_text() -> None:
    node = framebuffer_node(0x2BF000000, 1920, 1080)
    lines = node.splitlines()
    assert lines[0] == "\tframebuffer@2bf000000 {"
    assert '\t\tcompatible = "simple-framebuffer";' in lines
    # 1920*1080*4 = 8294400 bytes, rounded up to 2 MiB units: 4 * 2 MiB = 0x800000
    # the address is two cells: high word 2, low word 0xbf000000 (a first version wrote
    # 0x00 0x2bf000000, which dtc cut to 0xbf000000: the loader refused it as memory the kernel
    # would allocate)
    assert "\t\treg = <0x2 0xbf000000 0x00 0x800000>;" in lines
    assert "\t\twidth = <1920>;" in lines
    assert "\t\theight = <1080>;" in lines
    assert "\t\tstride = <7680>;" in lines
    assert '\t\tformat = "a8r8g8b8";' in lines
    assert lines[-1] == "\t};"


def test_framebuffer_size_rounds_up_to_2_mib() -> None:
    assert framebuffer_size(1920, 1080) == 0x800000
    assert framebuffer_size(1024, 512) == 0x200000
    assert framebuffer_size(4, 1) == 0x200000
    assert framebuffer_size(640, 480) == 0x200000


def test_framebuffer_address_is_16_mib_below_the_top_of_the_ram() -> None:
    assert framebuffer_address(10) == RAM_BASE + 10 * 1024**3 - FB_WITHHOLD == 0x2BF000000
    assert framebuffer_address(6) % 4 == 0
    with pytest.raises(ValueError, match="multiple of 4"):
        framebuffer_node(0x43F000002, 640, 480)


def test_add_framebuffer_inserts_before_the_last_top_level_brace() -> None:
    patched = add_framebuffer(DTS_NO_RESERVED, 0x2BF000000, 640, 480)
    lines = patched.splitlines()
    node = next(i for i, line in enumerate(lines) if "framebuffer@" in line)
    closing = max(i for i, line in enumerate(lines) if line == "};")
    assert node < closing
    assert lines[node] == "\tframebuffer@2bf000000 {"
    assert lines[closing] == "};"
    assert patched.count("framebuffer@") == 1
    assert patched.endswith("};\n")


def test_add_framebuffer_refuses_a_second_node() -> None:
    patched = add_framebuffer(DTS_NO_RESERVED, 0x2BF000000, 640, 480)
    with pytest.raises(ValueError, match="simple-framebuffer"):
        add_framebuffer(patched, 0x2BF000000, 640, 480)
    assert patched.count("framebuffer@") == 1


# --- the payload argv with --fb ----------------------------------------------


def test_mem_size_arg_reaches_the_end_of_the_guest_ram() -> None:
    # The guest's RAM starts at RAM_BASE: the window from the phys base ends where it ends.
    for mem, phys_base in ((4, 0x41000000), (5, 0x41000000), (6, 0x43000000), (10, 0x41000000)):
        assert phys_base + int(mem_size_arg(mem, phys_base), 0) == 0x40000000 + mem * 1024**3


def test_mem_size_arg_with_fb_is_16_mib_lower() -> None:
    plain = mem_size_arg(10, 0x41000000)
    with_fb = mem_size_arg(10, 0x41000000, fb=True)
    assert plain == hex(10 * 1024**3 - (0x41000000 - 0x40000000))
    assert int(with_fb, 0) == int(plain, 0) - 0x1000000


def test_payload_argv_with_fb_changes_only_mem_size(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
    )
    plain = payload_argv(**common)
    with_fb = payload_argv(**common, fb=True)
    i = plain.index("--mem-size")
    assert int(with_fb[i + 1], 0) == int(plain[i + 1], 0) - 0x1000000
    assert with_fb[:i] + with_fb[i + 2 :] == plain[:i] + plain[i + 2 :]


def test_payload_argv_machine_identifier_adds_only_its_flag(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
    )
    plain = payload_argv(**common)
    with_id = payload_argv(**common, machine_identifier=True)
    assert "--machine-identifier" not in plain
    assert [a for a in with_id if a != "--machine-identifier"] == plain
    assert with_id.index("--machine-identifier") < with_id.index("--cmdline")


def test_parser_machine_identifier_defaults_off() -> None:
    parser = build_parser()
    base = ["card", "n", "--kernel", "k", "--card", "c"]
    assert parser.parse_args(base).machine_identifier is False
    assert parser.parse_args(base + ["--machine-identifier"]).machine_identifier is True


def test_payload_argv_sleep_disabled_adds_only_its_flag(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
    )
    plain = payload_argv(**common)
    with_sleep = payload_argv(**common, sleep_disabled=True)
    assert "--sleep-disabled" not in plain
    assert [a for a in with_sleep if a != "--sleep-disabled"] == plain
    assert with_sleep.index("--sleep-disabled") < with_sleep.index("--cmdline")


def test_parser_sleep_disabled_defaults_off() -> None:
    parser = build_parser()
    for base in (
        ["card", "n", "--kernel", "k", "--card", "c"],
        ["root", "n", "--kernel", "k", "--root", "r"],
        ["mock", "n", "--kernel", "k", "--ramdisk", "r"],
    ):
        assert parser.parse_args(base).sleep_disabled is False
        assert parser.parse_args(base + ["--sleep-disabled"]).sleep_disabled is True


def test_run_boot_passes_sleep_disabled_to_the_payload_argv(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The CLI flag reaches the argv builder of run_boot."""
    import tools.qemuboot.__main__ as qemuboot_main

    seen: dict[str, object] = {}

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen.update(kwargs)
        return ["pack"]

    class FakeBoot:
        log = "t.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            pass

        def start(self) -> None:
            pass

    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(qemuboot_main, "run_capture", lambda argv, *, cwd: None)
    monkeypatch.setattr(
        qemuboot_main, "machine_dtb", lambda work, mem, cpus=1: tmp_path / "machine.dtb"
    )
    monkeypatch.setattr(qemuboot_main, "qemu_argv", lambda **kwargs: ["qemu"])
    monkeypatch.setattr(qemuboot_main, "build_meta", lambda **kwargs: ["meta"])
    monkeypatch.setattr(qemuboot_main, "meta_bytes", lambda meta: b"")
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )

    args = build_parser().parse_args(
        [
            "mock",
            "t",
            "--kernel",
            str(tmp_path / "k"),
            "--ramdisk",
            str(tmp_path / "r"),
            "--work",
            str(tmp_path / "work"),
            "--sleep-disabled",
        ]
    )
    assert qemuboot_main.run_boot(args, MOCK, tmp_path / "r") == 0
    assert seen["sleep_disabled"] is True
    assert seen["machine_identifier"] is False


@pytest.mark.parametrize("wanted", [True, False])
def test_run_boot_joins_the_nvram_and_asks_for_the_panic_log(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, wanted: bool
) -> None:
    """--nvram goes behind the payload, as the firmware joins the files of ramfsfile;
    --panic-log asks the ADT for the pairs that the loader withholds it with."""
    import tools.qemuboot.__main__ as qemuboot_main

    seen: dict[str, object] = {}

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen.update(kwargs)
        return ["pack"]

    class FakeBoot:
        log = "t.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            pass

        def start(self) -> None:
            pass

    work = tmp_path / "work"
    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(
        qemuboot_main,
        "run_capture",
        lambda argv, *, cwd: (work / "payload-t.bin").write_bytes(b"payload"),
    )
    monkeypatch.setattr(
        qemuboot_main, "machine_dtb", lambda work, mem, cpus=1: tmp_path / "machine.dtb"
    )
    monkeypatch.setattr(qemuboot_main, "qemu_argv", lambda **kwargs: ["qemu"])
    monkeypatch.setattr(qemuboot_main, "build_meta", lambda **kwargs: ["meta"])
    monkeypatch.setattr(qemuboot_main, "meta_bytes", lambda meta: b"")
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )
    nvram = tmp_path / "nvram.bin"
    nvram.write_bytes(b"banks")
    line = ["mock", "t", "--kernel", "k", "--ramdisk", "r", "--work", str(work)]
    line += ["--nvram", str(nvram), "--panic-log"] if wanted else []
    assert qemuboot_main.run_boot(build_parser().parse_args(line), MOCK, tmp_path / "r") == 0
    assert seen["upper_bank"] is wanted
    assert (work / "payload-t.bin").read_bytes() == (b"payloadbanks" if wanted else b"payload")


def test_payload_argv_max_vnodes_adds_only_its_option(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
    )
    plain = payload_argv(**common)
    with_vnodes = payload_argv(**common, max_vnodes=132096)
    assert "--max-vnodes" not in plain
    i = with_vnodes.index("--max-vnodes")
    assert with_vnodes[i : i + 2] == ["--max-vnodes", "132096"]
    assert with_vnodes[:i] + with_vnodes[i + 2 :] == plain
    assert i < with_vnodes.index("--cmdline")


def test_parser_max_vnodes_defaults_to_none() -> None:
    parser = build_parser()
    for base in (
        ["card", "n", "--kernel", "k", "--card", "c"],
        ["root", "n", "--kernel", "k", "--root", "r"],
        ["mock", "n", "--kernel", "k", "--ramdisk", "r"],
    ):
        assert parser.parse_args(base).max_vnodes is None
        assert parser.parse_args(base + ["--max-vnodes", "132096"]).max_vnodes == 132096


@pytest.mark.parametrize("value", ["0", "-5", "abc", "1.5", "4294967296"])
def test_parser_refuses_a_bad_max_vnodes(value: str) -> None:
    parser = build_parser()
    base = ["mock", "n", "--kernel", "k", "--ramdisk", "r"]
    with pytest.raises(SystemExit):
        parser.parse_args(base + ["--max-vnodes", value])


def test_payload_argv_utc_time_adds_only_its_option(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
    )
    plain = payload_argv(**common)
    with_none = payload_argv(**common, utc_time=None)
    with_now = payload_argv(**common, utc_time="now")
    with_seconds = payload_argv(**common, utc_time="1765600000")
    assert "--utc-time" not in plain
    assert with_none == plain
    i = with_now.index("--utc-time")
    assert with_now[i : i + 2] == ["--utc-time", "now"]
    assert with_now[:i] + with_now[i + 2 :] == plain
    assert i < with_now.index("--cmdline")
    j = with_seconds.index("--utc-time")
    assert with_seconds[j : j + 2] == ["--utc-time", "1765600000"]
    assert with_seconds[:j] + with_seconds[j + 2 :] == plain


def test_parser_host_time_defaults_off() -> None:
    parser = build_parser()
    for base in (
        ["card", "n", "--kernel", "k", "--card", "c"],
        ["root", "n", "--kernel", "k", "--root", "r"],
        ["mock", "n", "--kernel", "k", "--ramdisk", "r"],
    ):
        assert parser.parse_args(base).host_time is False
        assert parser.parse_args(base + ["--host-time"]).host_time is True


def _run_boot_payload_kwargs(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, extra: list[str]
) -> dict[str, object]:
    """The keyword arguments run_boot gives the argv builder of the payload, for a mock
    boot with the options ``extra``; nothing is started."""
    import tools.qemuboot.__main__ as qemuboot_main

    seen: dict[str, object] = {}

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen.update(kwargs)
        return ["pack"]

    class FakeBoot:
        log = "t.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            pass

        def start(self) -> None:
            pass

    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(qemuboot_main, "run_capture", lambda argv, *, cwd: None)
    monkeypatch.setattr(
        qemuboot_main, "machine_dtb", lambda work, mem, cpus=1: tmp_path / "machine.dtb"
    )
    monkeypatch.setattr(qemuboot_main, "qemu_argv", lambda **kwargs: ["qemu"])
    monkeypatch.setattr(qemuboot_main, "build_meta", lambda **kwargs: ["meta"])
    monkeypatch.setattr(qemuboot_main, "meta_bytes", lambda meta: b"")
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )

    args = build_parser().parse_args(
        [
            "mock",
            "t",
            "--kernel",
            str(tmp_path / "k"),
            "--ramdisk",
            str(tmp_path / "r"),
            "--work",
            str(tmp_path / "work"),
            *extra,
        ]
    )
    assert qemuboot_main.run_boot(args, MOCK, tmp_path / "r") == 0
    return seen


def test_run_boot_passes_host_time_to_the_payload_argv(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """--host-time reaches the argv builder of run_boot as utc_time="now"."""
    seen = _run_boot_payload_kwargs(tmp_path, monkeypatch, ["--host-time"])
    assert seen["utc_time"] == "now"
    assert seen["sleep_disabled"] is False
    assert seen["machine_identifier"] is False


def test_run_boot_without_host_time_asks_no_utc_time(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen = _run_boot_payload_kwargs(tmp_path, monkeypatch, [])
    assert seen["utc_time"] is None
    assert seen["max_vnodes"] is None


def test_run_boot_passes_max_vnodes_to_the_payload_argv(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """--max-vnodes N reaches the argv builder of run_boot as max_vnodes=N."""
    seen = _run_boot_payload_kwargs(tmp_path, monkeypatch, ["--max-vnodes", "132096"])
    assert seen["max_vnodes"] == 132096
    assert seen["sleep_disabled"] is False


def test_payload_argv_boot_uuid_adds_only_its_option(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=CARD_SHELL_LINE,
        phys_base=0x41000000,
        mem=10,
    )
    plain = payload_argv(**common)
    with_none = payload_argv(**common, boot_uuid=None)
    with_uuid = payload_argv(**common, boot_uuid=BOOT_UUID)
    assert "--boot-uuid" not in plain
    assert with_none == plain
    i = with_uuid.index("--boot-uuid")
    assert with_uuid[i : i + 2] == ["--boot-uuid", BOOT_UUID]
    assert with_uuid[:i] + with_uuid[i + 2 :] == plain
    assert i < with_uuid.index("--cmdline")


def test_parser_boot_uuid_defaults_off() -> None:
    parser = build_parser()
    for base in (
        ["card", "n", "--kernel", "k", "--card", "c"],
        ["root", "n", "--kernel", "k", "--root", "r"],
        ["mock", "n", "--kernel", "k", "--ramdisk", "r"],
    ):
        assert parser.parse_args(base).boot_uuid is None
        # alone, the flag asks for a UUID made when the arguments are read, a new one each time
        made = [parser.parse_args(base + ["--boot-uuid"]).boot_uuid for _ in range(2)]
        assert all(boot_uuid_bytes(value) == value.encode() + b"\0" for value in made)
        assert made[0] != made[1]
        assert parser.parse_args(base + ["--boot-uuid", BOOT_UUID]).boot_uuid == BOOT_UUID


def test_parser_boot_uuid_refuses_what_uuid_parse_would_not_read(
    capsys: pytest.CaptureFixture[str],
) -> None:
    parser = build_parser()
    with pytest.raises(SystemExit):
        parser.parse_args(
            ["card", "n", "--kernel", "k", "--card", "c", "--boot-uuid", "9F1C2B7A3D4E4F50"]
        )
    assert "is not a UUID" in capsys.readouterr().err


def test_run_boot_passes_boot_uuid_to_the_payload_argv(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """--boot-uuid reaches the argv builder of run_boot: a UUID made for the boot when the
    flag is alone, the value given otherwise."""
    assert _run_boot_payload_kwargs(tmp_path, monkeypatch, [])["boot_uuid"] is None
    made = _run_boot_payload_kwargs(tmp_path, monkeypatch, ["--boot-uuid"])["boot_uuid"]
    assert made is not None and boot_uuid_bytes(made) == made.encode() + b"\0"
    given = _run_boot_payload_kwargs(tmp_path, monkeypatch, ["--boot-uuid", BOOT_UUID])
    assert given["boot_uuid"] == BOOT_UUID


# --- the dtb builder with --fb ----------------------------------------------


def _fake_runner(calls: list[list[str]]) -> Callable[..., None]:
    def runner(argv: list[str], *, cwd: Path | None = None) -> None:
        calls.append(argv)

    return runner


def test_make_dtb_writes_the_framebuffer_node_only_with_fb(tmp_path: Path) -> None:
    work = tmp_path / "work"
    work.mkdir()
    (work / "machine-2g.dts").write_text(DTS)
    calls: list[list[str]] = []
    addr = framebuffer_address(2)
    dtb = make_dtb(work, 0x1000, mem=2, fb=(addr, 1920, 1080), runner=_fake_runner(calls))
    patched = work / f"ramdisk-90000000-1000-fb{addr:x}.dts"
    text = patched.read_text()
    assert f"framebuffer@{addr:x}" in text
    assert "simple-framebuffer" in text
    assert "ramdisk@90000000" in text
    assert len(calls) == 1 and calls[0][:3] == ["dtc", "-I", "dts"]
    assert str(dtb) == str(work / f"ramdisk-90000000-1000-fb{addr:x}.dtb")
    # without fb the patched dts is exactly the one a boot without --fb builds
    dtb2 = make_dtb(work, 0x1000, mem=2, runner=_fake_runner(calls))
    text2 = (work / "ramdisk-90000000-1000.dts").read_text()
    assert "framebuffer@" not in text2
    assert text2 == patch_dts(DTS, size=0x1000)
    assert str(dtb2) == str(work / "ramdisk-90000000-1000.dtb")


def test_make_dtb_withholds_the_ramdisk_even_without_reserved_memory(tmp_path: Path) -> None:
    # QEMU 11.1's tree has no reserved-memory node: the node is made, and the ramdisk is in it,
    # or the loader does not withhold it and the kernel writes over the root.
    work = tmp_path / "work"
    work.mkdir()
    (work / "machine-2g.dts").write_text(DTS_NO_RESERVED)
    calls: list[list[str]] = []
    addr = framebuffer_address(2)
    make_dtb(work, 0x1000, mem=2, fb=(addr, 640, 480), runner=_fake_runner(calls))
    text = (work / f"ramdisk-90000000-1000-fb{addr:x}.dts").read_text()
    assert "framebuffer@" in text
    assert "reserved-memory {" in text
    assert "ramdisk@90000000" in text
    make_dtb(work, 0x1000, mem=2, runner=_fake_runner(calls))
    text2 = (work / "ramdisk-90000000-1000.dts").read_text()
    assert "framebuffer@" not in text2
    assert text2 == patch_dts(add_reserved_memory(DTS_NO_RESERVED), size=0x1000)
    lines = text2.splitlines()
    reserved = next(i for i, line in enumerate(lines) if line.strip() == "reserved-memory {")
    node = next(i for i, line in enumerate(lines) if line.strip().startswith("ramdisk@"))
    assert reserved < node
    assert "reg = <0x00 0x90000000 0x00 0x1000>;" in text2


def test_add_reserved_memory_keeps_a_tree_that_has_one() -> None:
    assert add_reserved_memory(DTS) == DTS
    made = add_reserved_memory(DTS_NO_RESERVED)
    assert made.count("reserved-memory {") == 1
    assert "#address-cells = <0x02>;" in made and "ranges;" in made
    assert made.rstrip().endswith("};")
    with pytest.raises(ValueError, match="closing brace"):
        add_reserved_memory("/ {\n")


# --- --dtb-cpus: a device tree with N cores (Q181) ---------------------------


def test_machine_dtb_one_core_dump_command_and_names_are_unchanged(tmp_path: Path) -> None:
    work = tmp_path / "work"
    work.mkdir()
    calls: list[list[str]] = []
    dtb = machine_dtb(work, 2, runner=_fake_runner(calls))
    assert str(dtb) == str(work / "machine-2g.dtb")
    assert calls[0] == [
        "qemu-system-aarch64",
        "-M",
        f"virt,gic-version=2,dumpdtb={work / 'machine-2g.dtb'}",
        "-m",
        "2G",
        "-display",
        "none",
    ]
    assert calls[1] == [
        "dtc",
        "-I",
        "dtb",
        "-O",
        "dts",
        "-o",
        str(work / "machine-2g.dts"),
        str(work / "machine-2g.dtb"),
    ]


def test_machine_dtb_four_cores_dumps_with_smp_and_a_suffix(tmp_path: Path) -> None:
    work = tmp_path / "work"
    work.mkdir()
    calls: list[list[str]] = []
    dtb = machine_dtb(work, 2, cpus=4, runner=_fake_runner(calls))
    assert str(dtb) == str(work / "machine-2g-c4.dtb")
    assert calls[0] == [
        "qemu-system-aarch64",
        "-M",
        f"virt,gic-version=2,dumpdtb={work / 'machine-2g-c4.dtb'}",
        "-m",
        "2G",
        "-cpu",
        "cortex-a76",
        "-smp",
        "4",
        "-display",
        "none",
    ]
    assert calls[1][-2:] == [str(work / "machine-2g-c4.dts"), str(work / "machine-2g-c4.dtb")]
    # the one-core names are not used, nor created
    assert not (work / "machine-2g.dtb").exists()
    assert not (work / "machine-2g.dts").exists()


def test_make_dtb_and_make_fb_dtb_carry_the_cpus_suffix(tmp_path: Path) -> None:
    work = tmp_path / "work"
    work.mkdir()
    (work / "machine-2g-c4.dts").write_text(DTS)
    calls: list[list[str]] = []
    dtb = make_dtb(work, 0x1000, mem=2, cpus=4, runner=_fake_runner(calls))
    assert str(dtb) == str(work / "ramdisk-90000000-1000-c4.dtb")
    assert (work / "ramdisk-90000000-1000-c4.dts").exists()
    # the machine dts for 4 cores exists: no dump runs
    assert len(calls) == 1 and calls[0][:3] == ["dtc", "-I", "dts"]
    addr = framebuffer_address(2)
    dtb_fb = make_fb_dtb(work, mem=2, fb=(addr, 640, 480), cpus=4, runner=_fake_runner(calls))
    assert str(dtb_fb) == str(work / f"machine-2g-c4-fb{addr:x}.dtb")
    # N=1 keeps the historical names
    (work / "machine-2g.dts").write_text(DTS)
    dtb1 = make_dtb(work, 0x1000, mem=2, runner=_fake_runner(calls))
    assert str(dtb1) == str(work / "ramdisk-90000000-1000.dtb")
    dtb_fb1 = make_fb_dtb(work, mem=2, fb=(addr, 640, 480), runner=_fake_runner(calls))
    assert str(dtb_fb1) == str(work / f"machine-2g-fb{addr:x}.dtb")


def test_cpus_suffix_is_empty_for_one_core_only() -> None:
    assert cpus_suffix(1) == ""
    assert cpus_suffix(4) == "-c4"


def test_with_cpus_arg_replaces_the_first_token_or_appends_it() -> None:
    assert with_cpus_arg("debug=0xc cpus=1 -s", 4) == "debug=0xc cpus=4 -s"
    assert with_cpus_arg("cpus=2 debug=0xc", 4) == "cpus=4 debug=0xc"
    assert with_cpus_arg("debug=0xc -s", 4) == "debug=0xc -s cpus=4"
    # only the first cpus= token; maxcpus= is not cpus=
    assert with_cpus_arg("cpus=1 maxcpus=8 cpus=3", 4) == "cpus=4 maxcpus=8 cpus=3"
    assert with_cpus_arg("maxcpus=8", 4) == "maxcpus=8 cpus=4"


def test_parser_dtb_cpus_defaults_to_one_on_every_boot_mode() -> None:
    parser = build_parser()
    for base in (
        ["card", "n", "--kernel", "k", "--card", "c"],
        ["root", "n", "--kernel", "k", "--root", "r"],
        ["mock", "n", "--kernel", "k", "--ramdisk", "r"],
        ["disk", "n", "--kernel", "k", "--disk", "d"],
    ):
        assert parser.parse_args(base).dtb_cpus == 1


def test_parser_dtb_cpus_help_and_rejects_zero(capsys: pytest.CaptureFixture[str]) -> None:
    parser = build_parser()
    with pytest.raises(SystemExit) as exc:
        parser.parse_args(["disk", "--help"])
    assert exc.value.code == 0
    assert "--dtb-cpus" in capsys.readouterr().out
    with pytest.raises(SystemExit) as exc:
        parser.parse_args(["disk", "n", "--kernel", "k", "--disk", "d", "--dtb-cpus", "0"])
    assert exc.value.code == 2


def test_run_boot_rejects_smp_below_dtb_cpus() -> None:
    import tools.qemuboot.__main__ as qemuboot_main

    args = build_parser().parse_args(
        ["disk", "n", "--kernel", "k", "--disk", "d", "--dtb-cpus", "4", "--smp", "2"]
    )
    with pytest.raises(UsageError, match=r"--smp 2 is below --dtb-cpus 4"):
        qemuboot_main.run_boot(args, DISK, Path("d"))


def test_run_boot_dtb_cpus_reaches_the_dtb_builder_and_the_cmdline(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import tools.qemuboot.__main__ as qemuboot_main

    seen: dict[str, object] = {}
    dtb_cpus: list[int] = []

    def fake_machine_dtb(work: Path, mem: int, cpus: int = 1) -> Path:
        dtb_cpus.append(cpus)
        return tmp_path / "machine.dtb"

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen.update(kwargs)
        return ["pack"]

    class FakeBoot:
        log = "t.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            pass

        def start(self) -> None:
            pass

    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(qemuboot_main, "run_capture", lambda argv, *, cwd: None)
    monkeypatch.setattr(qemuboot_main, "machine_dtb", fake_machine_dtb)
    monkeypatch.setattr(qemuboot_main, "qemu_argv", lambda **kwargs: ["qemu"])
    monkeypatch.setattr(qemuboot_main, "build_meta", lambda **kwargs: ["meta"])
    monkeypatch.setattr(qemuboot_main, "meta_bytes", lambda meta: b"")
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )

    def boot(extra: list[str]) -> None:
        args = build_parser().parse_args(
            [
                "mock",
                "t",
                "--kernel",
                str(tmp_path / "k"),
                "--ramdisk",
                str(tmp_path / "r"),
                "--work",
                str(tmp_path / "work"),
                *extra,
            ]
        )
        assert qemuboot_main.run_boot(args, MOCK, tmp_path / "r") == 0

    boot(["--dtb-cpus", "4"])
    assert dtb_cpus == [4]
    # MOCK_LINE carries cpus=1: the token is set to 4
    assert seen["cmdline"] == with_cpus_arg(MOCK_LINE, 4)
    assert "cpus=4" in str(seen["cmdline"]) and "cpus=1" not in str(seen["cmdline"])
    boot([])
    assert dtb_cpus == [4, 1]
    # default: the command line is the mode's, untouched
    assert seen["cmdline"] == MOCK_LINE


# --- the provenance header with --fb ------------------------------------------


def test_meta_header_records_the_framebuffer(tmp_path: Path) -> None:
    kernel = tmp_path / "k"
    kernel.write_bytes(b"k")
    common = dict(
        mode="card",
        kernel=kernel,
        image=None,
        loader=tmp_path / "l",
        phys_base=0x41000000,
        mem=10,
        smp=4,
        cmdline="x",
        qemu_argv=["qemu"],
        tags=[],
        now=datetime(2026, 12, 11, 12, 0, 0, tzinfo=UTC),
    )
    lines = build_meta(**common, fb="1920x1080 at 0x2bf000000")
    assert "# fb: 1920x1080 at 0x2bf000000" in lines
    assert lines.index("# fb: 1920x1080 at 0x2bf000000") == lines.index("# mem: 10 GiB") + 1
    plain = build_meta(**common)
    assert not any(line.startswith("# fb:") for line in plain)


# --- the --fb option ----------------------------------------------------------


def test_fb_option_parses_on_card_and_root_only() -> None:
    parser = build_parser()
    args = parser.parse_args(["card", "t", "--kernel", "k", "--card", "c", "--fb", "1920x1080"])
    assert args.fb == (1920, 1080)
    args = parser.parse_args(["root", "t", "--kernel", "k", "--root", "r", "--fb", "640x480"])
    assert args.fb == (640, 480)
    mock = parser.parse_args(["mock", "t", "--kernel", "k", "--ramdisk", "r"])
    assert not hasattr(mock, "fb")


def test_fb_option_rejects_garbage_with_exit_2() -> None:
    parser = build_parser()
    for bad in ("19x", "1920", "axb", "0x1080", "-5x10", "4000x4000"):
        with pytest.raises(SystemExit) as exc:
            parser.parse_args(["card", "t", "--kernel", "k", "--card", "c", "--fb", bad])
        assert exc.value.code == 2


# --- the APFS route & virtio-mmio disk options --------------------------------


def test_qemu_argv_with_and_without_disk(tmp_path: Path) -> None:
    common = dict(
        loader=tmp_path / "l",
        payload=tmp_path / "p",
        dtb=tmp_path / "d",
        sock=tmp_path / "s",
        mem=4,
        smp=4,
    )
    plain = qemu_argv(**common)
    explicit_none = qemu_argv(**common, disk=None)
    assert explicit_none == plain
    assert "-drive" not in plain
    assert "-device" not in plain
    assert "-global" not in plain
    assert "-object" not in plain

    disk = tmp_path / "apfs.img"
    with_disk = qemu_argv(**common, disk=disk)
    assert with_disk[: len(plain)] == plain
    assert with_disk[len(plain) :] == [
        "-global",
        "virtio-mmio.force-legacy=false",
        "-drive",
        f"file={disk},if=none,id=d0,format=raw,cache=writeback",
        "-device",
        "virtio-blk-device,drive=d0",
    ]
    assert "-object" not in with_disk


def test_qemu_argv_with_usb_disk(tmp_path: Path) -> None:
    common = dict(
        loader=tmp_path / "l",
        payload=tmp_path / "p",
        dtb=tmp_path / "d",
        sock=tmp_path / "s",
        mem=4,
        smp=4,
    )
    usb = tmp_path / "ssd.img"
    with_usb = qemu_argv(**common, usb_disk=usb)
    # The machine names highmem=on, where the ECAM of /arm-io/pcie is the high one.
    assert with_usb[with_usb.index("-M") + 1] == "virt,gic-version=2,highmem=on"
    assert with_usb[-6:] == [
        "-device",
        "qemu-xhci,id=xhci",
        "-drive",
        f"file={usb},if=none,id=usbdisk,format=raw,cache=writeback",
        "-device",
        "usb-storage,bus=xhci.0,port=1,drive=usbdisk",
    ]
    # The storage names its port, so the keyboard and the tablet of --input have theirs.
    # No RAM disk, no virtio-mmio device, and still no network device.
    assert "-object" not in with_usb
    assert "-global" not in with_usb
    assert with_usb[with_usb.index("-nic") + 1] == "none"

    # Both disks are allowed: the virtio-mmio one first, then the xHCI pair.
    apfs = tmp_path / "apfs.img"
    both = qemu_argv(**common, disk=apfs, usb_disk=usb)
    assert both[both.index("-M") + 1] == "virt,gic-version=2,highmem=on"
    assert (
        both[-12:]
        == [
            "-global",
            "virtio-mmio.force-legacy=false",
            "-drive",
            f"file={apfs},if=none,id=d0,format=raw,cache=writeback",
            "-device",
            "virtio-blk-device,drive=d0",
        ]
        + with_usb[-6:]
    )


def test_qemu_argv_with_input_devices(tmp_path: Path) -> None:
    common = dict(
        loader=tmp_path / "l",
        payload=tmp_path / "p",
        dtb=tmp_path / "d",
        sock=tmp_path / "s",
        mem=4,
        smp=4,
    )
    plain = qemu_argv(**common)
    assert qemu_argv(**common, input_devices=False) == plain
    assert "qemu-xhci,id=xhci" not in plain

    with_input = qemu_argv(**common, input_devices=True)
    # The keyboard and the tablet are PCIe devices of the xHCI controller, so the
    # machine names highmem=on exactly as --usb-disk does.
    assert with_input[with_input.index("-M") + 1] == "virt,gic-version=2,highmem=on"
    assert with_input[-6:] == [
        "-device",
        "qemu-xhci,id=xhci",
        "-device",
        "usb-kbd,bus=xhci.0,port=2",
        "-device",
        "usb-tablet,bus=xhci.0,port=3",
    ]
    assert with_input[: len(plain)] == [
        arg if arg != "virt,gic-version=2" else "virt,gic-version=2,highmem=on" for arg in plain
    ]
    assert with_input[with_input.index("-nic") + 1] == "none"


def test_qemu_argv_with_nvme_disk(tmp_path: Path) -> None:
    common = {
        "loader": tmp_path / "loader8.img",
        "payload": tmp_path / "payload.bin",
        "dtb": tmp_path / "virt.dtb",
        "sock": tmp_path / "uart.sock",
        "mem": 4,
        "smp": 1,
    }
    nvme = tmp_path / "nvme.img"
    plain = qemu_argv(**common)
    argv = qemu_argv(**common, nvme_disk=nvme)
    assert not any(word.startswith("nvme,") for word in plain)
    assert plain[plain.index("-M") + 1] == "virt,gic-version=2"
    assert argv[argv.index("-M") + 1] == "virt,gic-version=2,highmem=on"
    assert f"file={nvme},if=none,id=nvmedisk,format=raw,cache=writeback" in argv
    assert "nvme,drive=nvmedisk,serial=dtv" in argv
    assert not any("xhci" in word for word in argv)


def test_qemu_argv_with_input_and_usb_disk_has_one_controller(tmp_path: Path) -> None:
    usb = tmp_path / "ssd.img"
    argv = qemu_argv(
        loader=tmp_path / "l",
        payload=tmp_path / "p",
        dtb=tmp_path / "d",
        sock=tmp_path / "s",
        mem=4,
        smp=4,
        usb_disk=usb,
        input_devices=True,
    )
    assert argv.count("qemu-xhci,id=xhci") == 1
    assert argv[argv.index("-M") + 1] == "virt,gic-version=2,highmem=on"
    # One controller, three devices, on ports 1, 2 and 3 in that order.
    assert argv[-10:] == [
        "-device",
        "qemu-xhci,id=xhci",
        "-drive",
        f"file={usb},if=none,id=usbdisk,format=raw,cache=writeback",
        "-device",
        "usb-storage,bus=xhci.0,port=1,drive=usbdisk",
        "-device",
        "usb-kbd,bus=xhci.0,port=2",
        "-device",
        "usb-tablet,bus=xhci.0,port=3",
    ]
    ports = [arg.split("port=")[1].split(",")[0] for arg in argv if "port=" in arg]
    assert ports == ["1", "2", "3"]


def test_qemu_argv_with_a_qmp_socket(tmp_path: Path) -> None:
    common = dict(
        loader=tmp_path / "l",
        payload=tmp_path / "p",
        dtb=tmp_path / "d",
        sock=tmp_path / "s",
        mem=4,
        smp=4,
    )
    socket_path = tmp_path / "t.qmp.sock"
    argv = qemu_argv(**common, qmp=socket_path)
    assert argv[argv.index("-qmp") + 1] == f"unix:{socket_path},server=on,wait=off"
    # The human monitor stays off: QMP is not it.
    assert argv[argv.index("-monitor") + 1] == "none"
    # A boot without --qmp names no monitor at all, and its argv is the plain one.
    assert qemu_argv(**common, qmp=None) == qemu_argv(**common)
    assert "-qmp" not in qemu_argv(**common)


def test_payload_argv_apfs_options_absent_vs_present(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    out = tmp_path / "p.bin"
    common = dict(
        kernel=kernel,
        out=out,
        cmdline=DISK_SHELL_LINE,
        phys_base=0x41000000,
        mem=4,
    )
    plain = payload_argv(**common)
    explicit_off = payload_argv(
        **common,
        trust_cache=None,
        root_volume_uuid=None,
        preboot_volume_uuid=None,
        apfs_route=False,
        lp_sip0=None,
        lp_sip1=None,
        virtio_mmio=False,
    )
    assert explicit_off == plain

    tc = tmp_path / "merged.tc"
    root_u = "84581E99-85BE-4957-AC53-2947E887B3E4"
    vg_u = "8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6"
    preboot_u = "0BAB6062-B9B4-4F63-BA6D-B774C1509568"
    with_apfs = payload_argv(
        **common,
        boot_uuid=vg_u,
        trust_cache=tc,
        root_volume_uuid=root_u,
        preboot_volume_uuid=preboot_u,
        apfs_route=True,
        virtio_mmio=True,
    )
    assert with_apfs[with_apfs.index("--boot-uuid") + 1] == vg_u
    assert with_apfs[with_apfs.index("--trust-cache") + 1] == str(tc)
    assert with_apfs[with_apfs.index("--root-volume-uuid") + 1] == root_u
    assert with_apfs[with_apfs.index("--preboot-volume-uuid") + 1] == preboot_u
    assert "--apfs-route" in with_apfs
    assert with_apfs[with_apfs.index("--lp-sip0") + 1] == "2"
    assert with_apfs[with_apfs.index("--lp-sip1") + 1] == "1"
    assert "--virtio-mmio" in with_apfs
    assert with_apfs.index("--virtio-mmio") < with_apfs.index("--cmdline")
    # SIP on, as on a Mac: 0 is a value, not the absence of one.
    sip_on = payload_argv(**common, apfs_route=True, lp_sip0=0)
    assert sip_on[sip_on.index("--lp-sip0") + 1] == "0"
    assert sip_on[sip_on.index("--lp-sip1") + 1] == "1"
    # Blobs of the payload, in their order; none by default.
    assert "--blob" not in with_apfs
    blobs = payload_argv(**common, blobs=["update=u.tgz", "x=y"])
    assert [blobs[i + 1] for i, a in enumerate(blobs) if a == "--blob"] == ["update=u.tgz", "x=y"]


def test_payload_argv_pcie_ecam_only_when_asked(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k")
    common = dict(
        kernel=kernel,
        out=tmp_path / "p.bin",
        cmdline=DISK_SHELL_LINE,
        phys_base=0x41000000,
        mem=4,
    )
    plain = payload_argv(**common)
    assert "--pcie-ecam" not in plain
    assert payload_argv(**common, pcie_ecam=False) == plain

    with_usb = payload_argv(**common, virtio_mmio=True, pcie_ecam=True)
    assert "--virtio-mmio" in with_usb
    assert "--pcie-ecam" in with_usb
    assert with_usb.index("--pcie-ecam") < with_usb.index("--cmdline")


def test_disk_mode_run_boot_passes_apfs_options_and_creates_no_ram_file(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import tools.qemuboot.__main__ as qemuboot_main

    seen_payload: dict[str, object] = {}
    seen_qemu: dict[str, object] = {}

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen_payload.update(kwargs)
        return payload_argv(**kwargs)  # type: ignore[arg-type]

    def fake_qemu_argv(**kwargs: object) -> list[str]:
        seen_qemu.update(kwargs)
        return qemu_argv(**kwargs)  # type: ignore[arg-type]

    class FakeBoot:
        log = "apfs.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            self.argv = args[2]

        def start(self) -> None:
            pass

    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(qemuboot_main, "qemu_argv", fake_qemu_argv)
    monkeypatch.setattr(qemuboot_main, "run_capture", lambda argv, *, cwd: None)
    monkeypatch.setattr(
        qemuboot_main, "machine_dtb", lambda work, mem, cpus=1: tmp_path / "machine.dtb"
    )
    monkeypatch.setattr(qemuboot_main, "build_meta", lambda **kwargs: ["meta"])
    monkeypatch.setattr(qemuboot_main, "meta_bytes", lambda meta: b"")
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )

    work = tmp_path / "work"
    disk = tmp_path / "system.img"
    disk.write_bytes(b"img")
    tc = tmp_path / "merged.tc"
    tc.write_bytes(b"tc")
    root_u = "84581E99-85BE-4957-AC53-2947E887B3E4"
    vg_u = "8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6"
    preboot_u = "0BAB6062-B9B4-4F63-BA6D-B774C1509568"

    rc = main(
        [
            "disk",
            "apfs",
            "--disk",
            str(disk),
            "--kernel",
            str(tmp_path / "k"),
            "--work",
            str(work),
            "--trust-cache",
            str(tc),
            "--root-volume-uuid",
            root_u,
            "--volume-group-uuid",
            vg_u,
            "--preboot-volume-uuid",
            preboot_u,
            "--apfs-route",
            "--lp-sip0",
            "0",
            "--blob",
            "update=u.tgz",
            "--multiuser",
        ]
    )
    assert rc == 0
    # No RAM file is created and no memory-backend-file is passed to QEMU.
    assert not (work / "apfs.ram.img").exists()
    assert seen_qemu["ram"] is None
    assert seen_qemu["disk"] == disk
    # Every APFS option reached payload_argv.
    assert seen_payload["upper_bank"] is False
    assert seen_payload["ramdisk_base"] is None
    assert seen_payload["ramdisk_size"] is None
    assert seen_payload["boot_uuid"] == vg_u
    assert seen_payload["trust_cache"] == tc
    assert seen_payload["root_volume_uuid"] == root_u
    assert seen_payload["preboot_volume_uuid"] == preboot_u
    assert seen_payload["apfs_route"] is True
    assert seen_payload["lp_sip0"] == 0
    assert seen_payload["blobs"] == ["update=u.tgz"]
    assert seen_payload["virtio_mmio"] is True
    assert seen_payload["cmdline"] == DISK_MULTIUSER_LINE


def test_usb_disk_option_on_every_mode() -> None:
    parser = build_parser()
    for mode, extra in (
        ("card", ["--card", "c"]),
        ("root", ["--root", "r"]),
        ("mock", ["--ramdisk", "r"]),
        ("disk", ["--disk", "d"]),
    ):
        args = parser.parse_args([mode, "t", "--kernel", "k", *extra, "--usb-disk", "ssd.img"])
        assert args.usb_disk == Path("ssd.img")
        plain = parser.parse_args([mode, "t", "--kernel", "k", *extra])
        assert plain.usb_disk is None


def test_disk_mode_run_boot_attaches_the_usb_disk(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import tools.qemuboot.__main__ as qemuboot_main

    seen_payload: dict[str, object] = {}
    seen_qemu: dict[str, object] = {}

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen_payload.update(kwargs)
        return payload_argv(**kwargs)  # type: ignore[arg-type]

    def fake_qemu_argv(**kwargs: object) -> list[str]:
        seen_qemu.update(kwargs)
        return qemu_argv(**kwargs)  # type: ignore[arg-type]

    class FakeBoot:
        log = "usb.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            self.argv = args[2]

        def start(self) -> None:
            pass

    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(qemuboot_main, "qemu_argv", fake_qemu_argv)
    monkeypatch.setattr(qemuboot_main, "run_capture", lambda argv, *, cwd: None)
    monkeypatch.setattr(
        qemuboot_main, "machine_dtb", lambda work, mem, cpus=1: tmp_path / "machine.dtb"
    )
    monkeypatch.setattr(qemuboot_main, "build_meta", lambda **kwargs: ["meta"])
    monkeypatch.setattr(qemuboot_main, "meta_bytes", lambda meta: b"")
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )

    work = tmp_path / "work"
    disk = tmp_path / "system.img"
    disk.write_bytes(b"img")
    usb = tmp_path / "ssd.img"
    usb.write_bytes(b"ssd")

    rc = main(
        [
            "disk",
            "ssd",
            "--disk",
            str(disk),
            "--usb-disk",
            str(usb),
            "--kernel",
            str(tmp_path / "k"),
            "--work",
            str(work),
        ]
    )
    assert rc == 0
    # QEMU gets both disks; the payload's ADT gets the PCIe host of the xHCI controller.
    assert seen_qemu["disk"] == disk
    assert seen_qemu["usb_disk"] == usb
    assert seen_payload["virtio_mmio"] is True
    assert seen_payload["pcie_ecam"] is True


def test_qemuboot_rejects_conflicting_boot_and_volume_group_uuid(tmp_path: Path) -> None:
    rc = main(
        [
            "disk",
            "t",
            "--disk",
            str(tmp_path / "d.img"),
            "--kernel",
            str(tmp_path / "k"),
            "--work",
            str(tmp_path / "work"),
            "--boot-uuid",
            "11111111-1111-1111-1111-111111111111",
            "--volume-group-uuid",
            "22222222-2222-2222-2222-222222222222",
        ]
    )
    assert rc == 2


def test_disk_mode_defaults() -> None:
    assert DISK.ram_file is False
    assert DISK.embed_ramdisk is False
    assert DISK_SHELL_LINE.endswith(" -s")
    assert "dtvdisk=" not in DISK_SHELL_LINE
    assert "launchd_log_serial=1" in DISK_MULTIUSER_LINE


def test_qemuboot_payload_argv_roundtrips_through_payload_pack(tmp_path: Path) -> None:
    """Every option payload_argv emits for the APFS route is accepted by tools.payload pack."""
    from tests.test_payload import make_macho
    from tools.adt.adt import (
        asmb_sip,
        boot_uuid,
        has_boot_manifest_hash,
        has_virtio_mmio,
        owner_preboot_uuid,
        read_prop,
        root_matching,
        trust_cache_range,
    )
    from tools.payload.payload import main as payload_main
    from tools.payload.payload import parse_payload
    from tools.trustcache import TrustCacheEntry, TrustCacheModule, serialize_static_container

    image, _, _ = make_macho()
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(image)
    tc_path = tmp_path / "merged.tc"
    tc_blob = serialize_static_container(
        (
            TrustCacheModule(
                version=2,
                uuid=bytes(range(16)),
                entries=(TrustCacheEntry(cdhash=bytes([0xAB]) * 20, hash_type=2),),
            ),
        )
    )
    tc_path.write_bytes(tc_blob)
    out = tmp_path / "payload-apfs.bin"
    root_u = "84581E99-85BE-4957-AC53-2947E887B3E4"
    vg_u = "8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6"
    preboot_u = "0BAB6062-B9B4-4F63-BA6D-B774C1509568"

    argv = payload_argv(
        kernel=kernel,
        out=out,
        cmdline=DISK_MULTIUSER_LINE,
        phys_base=0x43000000,
        mem=4,
        boot_uuid=vg_u,
        trust_cache=tc_path,
        root_volume_uuid=root_u,
        preboot_volume_uuid=preboot_u,
        apfs_route=True,
        virtio_mmio=True,
    )
    # Invoke tools.payload pack directly with the exact argv qemuboot built.
    assert payload_main(argv[3:]) == 0
    _, _, adt, _ = parse_payload(out.read_bytes())
    assert read_prop(adt, "/chosen", "crypto-hash-method") == b"sha2-384\0"
    assert has_boot_manifest_hash(adt)
    assert boot_uuid(adt) == vg_u
    assert owner_preboot_uuid(adt) == preboot_u
    assert root_matching(adt) is not None and root_u in root_matching(adt)  # type: ignore[operator]
    assert asmb_sip(adt) == (2, 1)
    assert trust_cache_range(adt) == (0x43000000, len(tc_blob))
    assert has_virtio_mmio(adt)


def test_disk_mode_needs_disk_or_usb_disk(capsys: pytest.CaptureFixture[str]) -> None:
    """Disk mode refuses a boot with neither disk, and parses --usb-disk alone."""
    from tools.qemuboot.__main__ import build_parser, main

    assert main(["disk", "x", "--kernel", "k"]) == 2
    assert "--disk or --usb-disk" in capsys.readouterr().err
    args = build_parser().parse_args(["disk", "x", "--kernel", "k", "--usb-disk", "u.img"])
    assert args.disk is None and str(args.usb_disk) == "u.img"


# --- --input and --qmp ------------------------------------------------------


def test_input_and_qmp_options_on_every_mode() -> None:
    """--input and --qmp parse wherever --usb-disk does; --qmp alone means the default."""
    parser = build_parser()
    for mode, extra in (
        ("card", ["--card", "c"]),
        ("root", ["--root", "r"]),
        ("mock", ["--ramdisk", "r"]),
        ("disk", ["--disk", "d"]),
    ):
        plain = parser.parse_args([mode, "t", "--kernel", "k", *extra])
        assert plain.input is False
        assert plain.qmp is None
        assert parser.parse_args([mode, "t", "--kernel", "k", *extra, "--input"]).input is True
        # --qmp with no path is the empty string: <work>/<NAME>.qmp.sock.
        assert parser.parse_args([mode, "t", "--kernel", "k", *extra, "--qmp"]).qmp == ""
        chosen = parser.parse_args([mode, "t", "--kernel", "k", *extra, "--qmp", "/tmp/x.qmp.sock"])
        assert chosen.qmp == "/tmp/x.qmp.sock"


def _capture_boot(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> tuple[dict[str, object], dict[str, object]]:
    """Fake QEMU and payload of one boot: the keyword arguments each was built with.

    The provenance header is the real one, so a test reads the lines actually written.
    """
    import tools.qemuboot.__main__ as qemuboot_main

    seen_payload: dict[str, object] = {}
    seen_qemu: dict[str, object] = {}

    def fake_payload_argv(**kwargs: object) -> list[str]:
        seen_payload.update(kwargs)
        return payload_argv(**kwargs)  # type: ignore[arg-type]

    def fake_qemu_argv(**kwargs: object) -> list[str]:
        seen_qemu.update(kwargs)
        return qemu_argv(**kwargs)  # type: ignore[arg-type]

    class FakeBoot:
        log = "in.log"

        def __init__(self, *args: object, **kwargs: object) -> None:
            self.argv = args[2]

        def start(self) -> None:
            pass

    monkeypatch.setattr(qemuboot_main, "payload_argv", fake_payload_argv)
    monkeypatch.setattr(qemuboot_main, "qemu_argv", fake_qemu_argv)
    monkeypatch.setattr(qemuboot_main, "run_capture", lambda argv, *, cwd: None)
    monkeypatch.setattr(
        qemuboot_main, "machine_dtb", lambda work, mem, cpus=1: tmp_path / "machine.dtb"
    )
    monkeypatch.setattr(qemuboot_main, "Boot", FakeBoot)
    monkeypatch.setattr(
        qemuboot_main,
        "drive",
        lambda boot, **kwargs: SimpleNamespace(
            events=[], markers=[], nbytes=0, elapsed=0.0, hit=True
        ),
    )
    return seen_qemu, seen_payload


def _disk_files(tmp_path: Path) -> tuple[Path, Path]:
    """A disk image and a kernel, the two files a disk boot's header stats."""
    disk = tmp_path / "system.img"
    disk.write_bytes(b"img")
    kernel = tmp_path / "kernel"
    kernel.write_bytes(b"k")
    return disk, kernel


def test_disk_mode_with_input_opens_and_records_the_qmp_socket(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen_qemu, seen_payload = _capture_boot(tmp_path, monkeypatch)
    work = tmp_path / "work"
    work.mkdir()
    # A socket path a previous boot of the same name left behind: it must not block the bind.
    stale = work / "in.qmp.sock"
    stale.write_text("stale")
    disk, kernel = _disk_files(tmp_path)

    rc = main(
        [
            "disk",
            "in",
            "--disk",
            str(disk),
            "--kernel",
            str(kernel),
            "--work",
            str(work),
            "--input",
        ]
    )
    assert rc == 0
    assert seen_qemu["input_devices"] is True
    assert seen_qemu["qmp"] == work / "in.qmp.sock"
    # The xHCI controller is a PCIe device of the published host.
    assert seen_payload["pcie_ecam"] is True
    assert not stale.exists()
    lines = (work / "in.meta.txt").read_text().splitlines()
    index = lines.index(f"# qmp: {work / 'in.qmp.sock'}")
    # Recorded with the other paths, right before the command line of QEMU.
    assert lines[index + 1].startswith("# qemu: ")


def test_disk_mode_without_input_opens_no_monitor(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen_qemu, seen_payload = _capture_boot(tmp_path, monkeypatch)
    work = tmp_path / "work"
    disk, kernel = _disk_files(tmp_path)
    rc = main(["disk", "in", "--disk", str(disk), "--kernel", str(kernel), "--work", str(work)])
    assert rc == 0
    assert seen_qemu["input_devices"] is False
    assert seen_qemu["qmp"] is None
    assert seen_payload["pcie_ecam"] is False
    assert "# qmp: " not in (work / "in.meta.txt").read_text()


def test_disk_mode_qmp_option_chooses_the_socket(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen_qemu, seen_payload = _capture_boot(tmp_path, monkeypatch)
    work = tmp_path / "work"
    chosen = tmp_path / "chosen.qmp.sock"
    disk, kernel = _disk_files(tmp_path)
    rc = main(
        [
            "disk",
            "in",
            "--disk",
            str(disk),
            "--kernel",
            str(kernel),
            "--work",
            str(work),
            "--qmp",
            str(chosen),
        ]
    )
    assert rc == 0
    # A monitor without input devices: no keyboard, no tablet, no xHCI controller.
    assert seen_qemu["qmp"] == chosen
    assert seen_qemu["input_devices"] is False
    assert seen_payload["pcie_ecam"] is False
    assert f"# qmp: {chosen}" in (work / "in.meta.txt").read_text().splitlines()
