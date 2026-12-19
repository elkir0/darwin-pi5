"""Tests of tools.qemuboot.harvest and scripts/harvest-boot.sh: every fixture is built here."""

import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import uuid
from pathlib import Path

import pytest

from tools.qemuboot.__main__ import build_parser, main
from tools.qemuboot.harvest import (
    build_logarchive,
    card_size_from_meta,
    carve,
    read_mbr_partition,
)
from tools.qemuboot.layout import RAMDISK_BASE, ramdisk_file_offset, write_ram_file
from tools.qemuboot.meta import build_meta

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts" / "harvest-boot.sh"

MIB = 1 << 20
SECTOR = 512
BLOCK = 256 * 1024
ZERO_UUID = "00000000-0000-0000-0000-000000000000"
TRACEV3 = "0000000000000001.tracev3"

# The card of the RAM fixture: p1 FAT32 at LBA 2048 (1 MiB), p2 HFS+ at LBA 4096 (4 MiB).
P1 = (0x0C, 2048, 2048)
P2 = (0xAF, 4096, 8192)
CARD_SIZE = 8 * MIB


def mbr(entries: dict[int, tuple[int, int, int]], *, signature: bool = True) -> bytes:
    """A 512-byte master boot record; ``entries`` maps 1..4 to (type, first LBA, sectors)."""
    record = bytearray(SECTOR)
    for number, (kind, first_lba, sectors) in entries.items():
        at = 0x1BE + 16 * (number - 1)
        record[at + 4] = kind
        struct.pack_into("<II", record, at + 8, first_lba, sectors)
    if signature:
        record[0x1FE:0x200] = b"\x55\xaa"
    return bytes(record)


def sparse_file(path: Path, size: int) -> None:
    with path.open("wb") as handle:
        handle.truncate(size)


def write_at(path: Path, offset: int, data: bytes) -> None:
    with path.open("r+b") as handle:
        handle.seek(offset)
        handle.write(data)


def p2_content() -> bytes:
    """4 MiB in 256 KiB blocks: 0, 5 and 6 a pattern, 11 one non-zero byte, the rest zeros."""
    data = bytearray(4 * MIB)
    pattern = (bytes(range(1, 256)) * (BLOCK // 255 + 1))[:BLOCK]
    for index in (0, 5, 6):
        data[index * BLOCK : (index + 1) * BLOCK] = pattern
    data[12 * BLOCK - 1] = 1
    return bytes(data)


def make_card_ram(path: Path, base: int = RAMDISK_BASE) -> bytes:
    """A sparse RAM file with the fixture card at ``ramdisk_file_offset(base)``; returns p2."""
    offset = ramdisk_file_offset(base)
    sparse_file(path, offset + CARD_SIZE)
    write_at(path, offset, mbr({1: P1, 2: P2}))
    write_at(path, offset + P1[1] * SECTOR, b"\xff" * (P1[2] * SECTOR))
    content = p2_content()
    write_at(path, offset + P2[1] * SECTOR, content)
    return content


def write_meta(path: Path, *, mode: str = "card", image_line: str | None = None) -> Path:
    lines = [
        "# qemuboot 2026-12-14T09:00:00Z",
        f"# mode: {mode}",
        "# kernel: /k/kernel.macho size=123 sha256=" + "ab" * 32,
    ]
    if image_line is not None:
        lines.append(image_line)
    lines += ["# loader: /l/loader8.img", "# phys-base: 0x41000000", "# mem: 10 GiB"]
    path.write_text("\n".join(lines) + "\n")
    return path


@pytest.fixture
def card_ram(tmp_path: Path) -> tuple[Path, bytes]:
    ram = tmp_path / "boot.ram.img"
    return ram, make_card_ram(ram)


# --- the card size from the meta file ----------------------------------------


def test_card_size_from_meta_reads_the_image_line_not_the_kernel_line(tmp_path: Path) -> None:
    meta = write_meta(
        tmp_path / "boot.meta.txt",
        image_line="# image: /cards/my card.img size=6442450944 sha256=" + "cd" * 32,
    )
    assert card_size_from_meta(meta) == 6442450944


def test_card_size_from_meta_reads_a_skipped_hash(tmp_path: Path) -> None:
    meta = write_meta(
        tmp_path / "boot.meta.txt",
        image_line="# image: /cards/card.img size=7516192768 "
        "sha256=skipped (image over 1 GiB, --no-hash-image)",
    )
    assert card_size_from_meta(meta) == 7516192768


def test_card_size_from_meta_reads_what_build_meta_writes(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel.macho"
    kernel.write_bytes(b"k" * 10)
    card = tmp_path / "card.img"
    card.write_bytes(b"c" * 4096)
    lines = build_meta(
        mode="card",
        kernel=kernel,
        image=card,
        loader=tmp_path / "loader8.img",
        phys_base=0x41000000,
        mem=10,
        smp=4,
        cmdline="rd=disk0s2",
        qemu_argv=["qemu-system-aarch64"],
        tags=[],
    )
    meta = tmp_path / "boot.meta.txt"
    meta.write_text("\n".join(lines) + "\n")
    assert card_size_from_meta(meta) == 4096


def test_card_size_from_meta_refuses_a_meta_without_image_line(tmp_path: Path) -> None:
    meta = write_meta(tmp_path / "boot.meta.txt")
    with pytest.raises(ValueError, match=re.escape(str(meta))):
        card_size_from_meta(meta)


def test_card_size_from_meta_refuses_another_mode(tmp_path: Path) -> None:
    meta = write_meta(
        tmp_path / "boot.meta.txt",
        mode="root",
        image_line="# image: /r/root.img size=4096 sha256=" + "ef" * 32,
    )
    with pytest.raises(ValueError, match=re.escape(str(meta))):
        card_size_from_meta(meta)


# --- the MBR and the carve ---------------------------------------------------


def test_read_mbr_partition_gives_the_byte_ranges(card_ram: tuple[Path, bytes]) -> None:
    ram, _ = card_ram
    offset = ramdisk_file_offset()
    assert read_mbr_partition(ram, offset, 1) == (2048 * SECTOR, 2048 * SECTOR)
    assert read_mbr_partition(ram, offset, 2) == (4096 * SECTOR, 8192 * SECTOR)
    assert read_mbr_partition(ram, offset, 2, card_size=CARD_SIZE) == (2 * MIB, 4 * MIB)


def test_read_mbr_partition_refusals(card_ram: tuple[Path, bytes]) -> None:
    ram, _ = card_ram
    offset = ramdisk_file_offset()
    with pytest.raises(ValueError, match="55 AA"):
        read_mbr_partition(ram, offset + SECTOR, 2)
    with pytest.raises(ValueError, match="empty"):
        read_mbr_partition(ram, offset, 3)
    with pytest.raises(ValueError, match="runs past"):
        read_mbr_partition(ram, offset, 2, card_size=5 * MIB)
    for number in (0, 5):
        with pytest.raises(ValueError, match="1 to 4"):
            read_mbr_partition(ram, offset, number)
    with pytest.raises(ValueError, match="too short"):
        read_mbr_partition(ram, ram.stat().st_size - 100, 2)


def test_read_mbr_partition_refuses_an_entry_without_sectors(tmp_path: Path) -> None:
    ram = tmp_path / "ram"
    sparse_file(ram, MIB)
    write_at(ram, 0, mbr({1: (0x0C, 2048, 0), 2: (0xAF, 0, 16)}))
    with pytest.raises(ValueError, match="empty"):
        read_mbr_partition(ram, 0, 1)
    assert read_mbr_partition(ram, 0, 2) == (0, 16 * SECTOR)


def test_carve_copies_the_partition_and_skips_zero_chunks(
    card_ram: tuple[Path, bytes], tmp_path: Path
) -> None:
    ram, content = card_ram
    offset = ramdisk_file_offset()
    start, length = read_mbr_partition(ram, offset, 2, card_size=CARD_SIZE)
    out = tmp_path / "root.img"
    written = carve(ram, offset + start, length, out, chunk=BLOCK)
    # blocks 0, 5, 6 and 11 (one byte) are written; the twelve others are holes
    assert written == 4 * BLOCK
    assert out.stat().st_size == 4 * MIB
    assert out.read_bytes() == content


def test_carve_with_the_default_chunk(card_ram: tuple[Path, bytes], tmp_path: Path) -> None:
    ram, content = card_ram
    out = tmp_path / "root.img"
    written = carve(ram, ramdisk_file_offset() + 2 * MIB, 4 * MIB, out)
    # MiB 0, 1 and 2 hold non-zero bytes, MiB 3 is all zeros
    assert written == 3 * MIB
    assert out.stat().st_size == 4 * MIB
    assert out.read_bytes() == content


def test_carve_of_zeros_only_writes_nothing_but_has_the_size(tmp_path: Path) -> None:
    ram = tmp_path / "ram"
    sparse_file(ram, 3 * MIB)
    out = tmp_path / "zeros.img"
    assert carve(ram, MIB, 2 * MIB, out) == 0
    assert out.stat().st_size == 2 * MIB
    assert out.read_bytes() == bytes(2 * MIB)


def test_carve_refuses_an_existing_output(card_ram: tuple[Path, bytes], tmp_path: Path) -> None:
    ram, _ = card_ram
    out = tmp_path / "root.img"
    out.write_bytes(b"keep me")
    with pytest.raises(ValueError, match="exists"):
        carve(ram, ramdisk_file_offset() + 2 * MIB, 4 * MIB, out)
    assert out.read_bytes() == b"keep me"


def test_carve_refuses_a_range_past_the_ram_file(
    card_ram: tuple[Path, bytes], tmp_path: Path
) -> None:
    ram, _ = card_ram
    out = tmp_path / "root.img"
    with pytest.raises(ValueError, match="past the end"):
        carve(ram, ramdisk_file_offset() + 6 * MIB, 4 * MIB, out)
    assert not out.exists()
    with pytest.raises(ValueError, match="bad range"):
        carve(ram, -1, 4, out)


# --- the log archive ---------------------------------------------------------


def make_guest_tree(root: Path, *, uuidtext: bool = True) -> None:
    diagnostics = root / "private/var/db/diagnostics"
    (diagnostics / "Persist").mkdir(parents=True)
    (diagnostics / "Persist" / TRACEV3).write_bytes(b"persist")
    (diagnostics / "Special").mkdir()
    (diagnostics / "Special" / "x.tracev3").write_bytes(b"special")
    (diagnostics / "timesync").mkdir()
    (diagnostics / "timesync" / "0000000000000001.timesync").write_bytes(b"timesync")
    (diagnostics / "logd.0.log").write_text("logd\n")
    if uuidtext:
        store = root / "private/var/db/uuidtext"
        (store / "00").mkdir(parents=True)
        (store / "00" / "ABCDEF0123456789ABCDEF01234567").write_bytes(b"uuidtext")
        (store / "dsc").mkdir()
        (store / "dsc" / "0123456789ABCDEF0123456789ABCDEF").write_bytes(b"dsc")


def check_info_plist(path: Path) -> None:
    assert path.read_bytes().startswith(b"<?xml")
    info = plistlib.loads(path.read_bytes())
    metadata = [
        "HighVolumeMetadata",
        "LiveMetadata",
        "PersistMetadata",
        "SignpostMetadata",
        "SpecialMetadata",
    ]
    assert set(info) == {"OSArchiveVersion", "ArchiveIdentifier", "EndTimeRef", *metadata}
    assert type(info["OSArchiveVersion"]) is int and info["OSArchiveVersion"] == 4
    identifier = info["ArchiveIdentifier"]
    assert isinstance(identifier, str) and identifier == identifier.upper()
    assert uuid.UUID(identifier).version == 4
    assert info["EndTimeRef"] == {"ContinuousTime": 2**62, "UUID": ZERO_UUID, "WallTime": 2**62}
    assert type(info["EndTimeRef"]["ContinuousTime"]) is int
    assert type(info["EndTimeRef"]["WallTime"]) is int
    for key in metadata:
        assert info[key] == {
            "OldestTimeRef": {"ContinuousTime": 0, "UUID": ZERO_UUID, "WallTime": 0}
        }
        oldest = info[key]["OldestTimeRef"]
        assert type(oldest["ContinuousTime"]) is int and type(oldest["WallTime"]) is int
        assert isinstance(oldest["UUID"], str)


def test_build_logarchive_lays_out_the_store(tmp_path: Path) -> None:
    root = tmp_path / "files"
    make_guest_tree(root)
    out = tmp_path / "boot.logarchive"
    counts = build_logarchive(root, out)
    assert counts == {"tracev3": 2, "uuidtext": 2, "timesync": 1}
    assert (out / "Persist" / TRACEV3).read_bytes() == b"persist"
    assert (out / "Special" / "x.tracev3").read_bytes() == b"special"
    assert (out / "timesync" / "0000000000000001.timesync").read_bytes() == b"timesync"
    assert (out / "logd.0.log").read_text() == "logd\n"
    assert (out / "00" / "ABCDEF0123456789ABCDEF01234567").read_bytes() == b"uuidtext"
    assert (out / "dsc" / "0123456789ABCDEF0123456789ABCDEF").read_bytes() == b"dsc"
    assert sorted(p.name for p in out.iterdir()) == [
        "00",
        "Info.plist",
        "Persist",
        "Special",
        "dsc",
        "logd.0.log",
        "timesync",
    ]
    check_info_plist(out / "Info.plist")


def test_build_logarchive_gives_each_archive_its_own_identifier(tmp_path: Path) -> None:
    root = tmp_path / "files"
    make_guest_tree(root)
    build_logarchive(root, tmp_path / "a.logarchive")
    build_logarchive(root, tmp_path / "b.logarchive")
    first = plistlib.loads((tmp_path / "a.logarchive" / "Info.plist").read_bytes())
    second = plistlib.loads((tmp_path / "b.logarchive" / "Info.plist").read_bytes())
    assert first["ArchiveIdentifier"] != second["ArchiveIdentifier"]


def test_build_logarchive_refuses_a_tree_without_diagnostics(tmp_path: Path) -> None:
    root = tmp_path / "files"
    (root / "private/var/db/uuidtext/00").mkdir(parents=True)
    out = tmp_path / "boot.logarchive"
    with pytest.raises(ValueError, match="diagnostics"):
        build_logarchive(root, out)
    assert not out.exists()


def test_build_logarchive_without_uuidtext(tmp_path: Path) -> None:
    root = tmp_path / "files"
    make_guest_tree(root, uuidtext=False)
    out = tmp_path / "boot.logarchive"
    assert build_logarchive(root, out) == {"tracev3": 2, "uuidtext": 0, "timesync": 1}
    check_info_plist(out / "Info.plist")


def test_build_logarchive_refuses_an_existing_output(tmp_path: Path) -> None:
    root = tmp_path / "files"
    make_guest_tree(root)
    out = tmp_path / "boot.logarchive"
    out.mkdir()
    with pytest.raises(ValueError, match="exists"):
        build_logarchive(root, out)


# --- the two subcommands -----------------------------------------------------


def test_harvest_parser_defaults_and_hex_values() -> None:
    parser = build_parser()
    args = parser.parse_args(["harvest", "--ram", "r", "--card-size", "0x800000", "--out", "o"])
    assert args.card_size == 0x800000
    assert args.meta is None
    assert args.partition == 2
    assert args.ramdisk_base == RAMDISK_BASE
    args = parser.parse_args(
        ["harvest", "--ram", "r", "--meta", "m", "--out", "o", "--ramdisk-base", "0x80000000"]
    )
    assert args.meta == Path("m")
    assert args.ramdisk_base == 0x80000000


def test_harvest_parser_wants_one_of_meta_and_card_size() -> None:
    parser = build_parser()
    for argv in (
        ["harvest", "--ram", "r", "--out", "o"],
        ["harvest", "--ram", "r", "--out", "o", "--meta", "m", "--card-size", "1"],
    ):
        with pytest.raises(SystemExit) as exc:
            parser.parse_args(argv)
        assert exc.value.code == 2


def test_main_harvest_with_card_size(
    card_ram: tuple[Path, bytes], tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ram, content = card_ram
    out = tmp_path / "root.img"
    rc = main(["harvest", "--ram", str(ram), "--card-size", hex(CARD_SIZE), "--out", str(out)])
    assert rc == 0
    assert capsys.readouterr().out == (
        f"harvest: partition 2 at card+0x200000 length 0x400000 -> {out} "
        f"({3 * MIB} bytes written)\n"
    )
    assert out.read_bytes() == content


def test_main_harvest_with_meta_and_partition_1(
    card_ram: tuple[Path, bytes], tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ram, _ = card_ram
    meta = write_meta(
        tmp_path / "boot.meta.txt",
        image_line=f"# image: /c/card.img size={CARD_SIZE} sha256=" + "00" * 32,
    )
    out = tmp_path / "boot.img"
    rc = main(
        ["harvest", "--ram", str(ram), "--meta", str(meta), "--out", str(out), "--partition", "1"]
    )
    assert rc == 0
    assert "harvest: partition 1 at card+0x100000 length 0x100000" in capsys.readouterr().out
    assert out.read_bytes() == b"\xff" * MIB


def test_main_harvest_honours_ramdisk_base(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ram = tmp_path / "small.ram.img"
    base = 0x40001000
    content = make_card_ram(ram, base)
    out = tmp_path / "root.img"
    rc = main(
        [
            "harvest",
            "--ram",
            str(ram),
            "--card-size",
            str(CARD_SIZE),
            "--out",
            str(out),
            "--ramdisk-base",
            hex(base),
        ]
    )
    assert rc == 0, capsys.readouterr().err
    assert out.read_bytes() == content


def test_main_harvest_errors_exit_1(
    card_ram: tuple[Path, bytes], tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ram, _ = card_ram
    out = tmp_path / "root.img"
    out.write_bytes(b"x")
    rc = main(["harvest", "--ram", str(ram), "--card-size", hex(CARD_SIZE), "--out", str(out)])
    assert rc == 1
    assert capsys.readouterr().err.startswith("error: ")
    rc = main(
        ["harvest", "--ram", str(ram), "--card-size", hex(CARD_SIZE), "--out", str(tmp_path / "p3")]
        + ["--partition", "3"]
    )
    assert rc == 1
    assert "empty" in capsys.readouterr().err
    missing = tmp_path / "nope"
    rc = main(["harvest", "--ram", str(missing), "--card-size", "1", "--out", str(tmp_path / "o")])
    assert rc == 1
    assert capsys.readouterr().err.startswith("error: ")


def test_main_logarchive(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    root = tmp_path / "files"
    make_guest_tree(root)
    out = tmp_path / "boot.logarchive"
    assert main(["logarchive", "--root", str(root), "--out", str(out)]) == 0
    assert capsys.readouterr().out == f"logarchive: {out} (tracev3 2, uuidtext 2, timesync 1)\n"
    check_info_plist(out / "Info.plist")


def test_main_logarchive_error_exits_1(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    rc = main(["logarchive", "--root", str(tmp_path), "--out", str(tmp_path / "x.logarchive")])
    assert rc == 1
    assert "diagnostics" in capsys.readouterr().err


# --- scripts/harvest-boot.sh on a real HFS+ volume ----------------------------


def hdiutil(*argv: str) -> None:
    subprocess.run(["hdiutil", *argv], check=True, capture_output=True, timeout=120)


def detach(mountpoint: Path) -> None:
    done = subprocess.run(
        ["hdiutil", "detach", str(mountpoint)], capture_output=True, timeout=120, check=False
    )
    if done.returncode != 0:
        subprocess.run(
            ["hdiutil", "detach", "-force", str(mountpoint)],
            capture_output=True,
            timeout=120,
            check=False,
        )


def test_harvest_script_usage_errors(tmp_path: Path) -> None:
    help_run = subprocess.run([str(SCRIPT), "--help"], capture_output=True, text=True, check=False)
    assert help_run.returncode == 0
    assert "--keep-image" in help_run.stdout
    bad = subprocess.run([str(SCRIPT), "--bogus"], capture_output=True, text=True, check=False)
    assert bad.returncode == 2
    assert "unknown argument: --bogus" in bad.stderr
    out = tmp_path / "exists"
    out.mkdir()
    ram = tmp_path / "ram"
    ram.write_bytes(b"")
    taken = subprocess.run(
        [str(SCRIPT), "--ram", str(ram), "--meta", str(ram), "--out", str(out)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert taken.returncode == 1
    assert "exists already" in taken.stderr


@pytest.mark.skipif(
    sys.platform != "darwin" or shutil.which("hdiutil") is None,
    reason="needs macOS's hdiutil",
)
def test_harvest_script_end_to_end(tmp_path: Path) -> None:
    volume = tmp_path / "vol.dmg"
    volume_mnt = tmp_path / "vol-mnt"
    out = tmp_path / "harvest"
    attached = False
    try:
        hdiutil(
            "create",
            "-size",
            "40m",
            "-fs",
            "Journaled HFS+",
            "-layout",
            "NONE",
            "-volname",
            "T",
            str(volume),
        )
        volume_mnt.mkdir()
        hdiutil(
            "attach",
            "-nobrowse",
            "-noverify",
            "-noautoopen",
            "-mountpoint",
            str(volume_mnt),
            str(volume),
        )
        attached = True
        persist = volume_mnt / "private/var/db/diagnostics/Persist"
        persist.mkdir(parents=True)
        (persist / TRACEV3).write_bytes(b"not a tracev3\n" * 64)
        store = volume_mnt / "private/var/db/uuidtext/00"
        store.mkdir(parents=True)
        (store / "ABCD").write_bytes(b"uuidtext of the guest")
        detach(volume_mnt)
        attached = False

        hdiutil("convert", str(volume), "-format", "UDTO", "-o", str(tmp_path / "vol"))
        raw = tmp_path / "vol.cdr"
        raw_size = raw.stat().st_size
        assert raw_size % SECTOR == 0

        # The card: an MBR, p1 zeros, p2 the raw HFS+ volume at LBA 2048.
        card = tmp_path / "card.img"
        card_size = 2048 * SECTOR + raw_size
        sparse_file(card, card_size)
        write_at(card, 0, mbr({1: (0x0C, 64, 1984), 2: (0xAF, 2048, raw_size // SECTOR)}))
        with raw.open("rb") as src, card.open("r+b") as dst:
            dst.seek(2048 * SECTOR)
            shutil.copyfileobj(src, dst, MIB)

        ram = tmp_path / "boot.ram.img"
        write_ram_file(ram, card, 2)
        kernel = tmp_path / "kernel.macho"
        kernel.write_bytes(b"kernel")
        meta = tmp_path / "boot.meta.txt"
        lines = build_meta(
            mode="card",
            kernel=kernel,
            image=card,
            loader=tmp_path / "loader8.img",
            phys_base=0x41000000,
            mem=2,
            smp=4,
            cmdline="rd=disk0s2",
            qemu_argv=["qemu-system-aarch64"],
            tags=[],
        )
        meta.write_text("\n".join(lines) + "\n")

        env = dict(os.environ)
        env["PATH"] = f"{Path(sys.executable).parent}{os.pathsep}{env.get('PATH', '')}"
        env.pop("PYTHONPATH", None)
        result = subprocess.run(
            [str(SCRIPT), "--ram", str(ram), "--meta", str(meta), "--out", str(out)],
            capture_output=True,
            text=True,
            env=env,
            timeout=600,
            check=False,
        )
        report = result.stdout + result.stderr
        assert result.returncode == 0, report

        harvested = out / "files/private/var/db/diagnostics/Persist" / TRACEV3
        assert harvested.read_bytes() == b"not a tracev3\n" * 64
        check_info_plist(out / "boot.logarchive/Info.plist")
        assert (out / "boot.logarchive/00/ABCD").read_bytes() == b"uuidtext of the guest"
        assert (out / "boot.logarchive/Persist" / TRACEV3).is_file()
        assert (out / "log.txt").is_file()
        assert not (out / "root.img").exists()
        assert not (out / "root.shadow").exists()
        assert not os.path.ismount(out / "mnt")
        assert "harvest: partition 2 at card+0x100000" in result.stdout
        for missing in ("/private/var/log", "/Library/Logs", "/private/var/tmp"):
            assert f"harvest: missing {missing}" in result.stdout
        assert "logarchive: " in result.stdout
        assert "2 of 5 paths copied" in result.stdout.splitlines()[-1]
    finally:
        if attached:
            detach(volume_mnt)
        if (out / "mnt").is_dir() and os.path.ismount(out / "mnt"):
            detach(out / "mnt")
