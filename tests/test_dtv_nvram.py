"""The NVRAM core of the kext, compiled and tested on the host.

``kexts/DtvGraphics/dtv_nvram.c`` and ``dtv_nvram.h`` are the core of ``DtvNvram``: Apple's CHRP
banks, the FAT32 volume of the start partition and when a bank is written.  The bank layout and
the checksums follow xnu's ``iokit/Kernel/IONVRAMCHRPHandler.cpp`` (read in the code); finding
a file of a fixed size in a FAT32 volume is after Pectin's ``drivers/storage/fat32_file.hpp``,
commit ``9648529``, MIT.  The core reaches the disk only through ``struct dtv_nvram_ops``; this
test builds it unchanged with ``tests/dtv_nvram_host.c`` under AddressSanitizer and
UndefinedBehaviorSanitizer, over a fake disk that is strict on purpose.

The fake fails the test if a read or a write leaves the partition, if a write lands outside the
clusters of ``nvram.bin`` (a table, a folder, the boot sector or the room between two clusters of
a fragmented file), or if a write crosses a cluster.  A power cut is a child process that is
ended inside a write: what it left on the disk is what the next start, in another process, finds.

The scenarios cover the banks as the loader reads them (two valid ones, a torn newest one at
each of the 32 sector boundaries, both torn, a blank second bank, the wrap of the generation),
the volume (1, 8 and 64 sectors a cluster, a fragmented file, a file that is short, long,
absent or broken in its chain, a volume that is not FAT32, each read failing in turn), the
variables that are never stored, and the write path: a new disk from one start to the next, the
file of another disk, no file, a disk that does not answer then comes back, saves in a burst
written once a second, a failed write or flush, the file replaced while macOS runs, and the
power going at every sector boundary of a write.

The image the fake builds is read back with the installer's own reader (``tools/installer/
fat32.py``), and the core finds the file in the image the installer's own writer builds: the
fake and the real code agree on what a BOOT partition is.

The core must also compile alone, strictly, as C11, with no floating point, and reach the disk
through the ops only.
"""

from __future__ import annotations

import io
import os
import plistlib
import re
import shutil
import subprocess
from pathlib import Path

import pytest

from tools.adt.nvram import empty_bank, nvram_file
from tools.installer import fat32

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"
CORE_C = KEXT / "dtv_nvram.c"
CORE_H = KEXT / "dtv_nvram.h"
SHELL_CPP = KEXT / "DtvNvram.cpp"
HOST_SOURCE = ROOT / "tests" / "dtv_nvram_host.c"

BUILD_FLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Wno-unused-function",  # the scenarios are called one by one, and a probe includes the file
    "-Wno-unused-const-variable",
    "-Werror",
    "-g",
    "-O1",
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=all",
]

EXPECTED_SCENARIOS = [
    "test_the_image_the_builder_lays_out",
    "test_what_is_not_the_file_is_refused",
    "test_two_valid_banks_the_newest_wins",
    "test_a_torn_newest_bank_the_whole_one_is_taken",
    "test_both_torn_or_blank_gives_no_bank",
    "test_a_new_file_and_the_wrap_of_the_generation",
    "test_the_boot_line_is_never_kept",
    "test_reads_and_writes_stay_inside_the_bank",
    "test_a_new_disk_from_one_start_to_the_next",
    "test_the_file_of_another_disk_or_none",
    "test_changes_in_a_burst_are_written_once",
    "test_a_failed_write_or_flush_stops_the_writing",
    "test_the_file_replaced_while_macos_runs",
    "test_macos_saves_while_the_disk_writes",
    "test_the_power_goes_inside_a_write",
]

MIN_CHECKS = 19000


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def build(binary: Path) -> None:
    """The host program with the core, under the sanitizers."""
    built = subprocess.run(
        [
            compiler(),
            *BUILD_FLAGS,
            f"-I{KEXT}",
            str(HOST_SOURCE),
            "-o",
            str(binary),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")


@pytest.fixture(scope="module")
def host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    binary = tmp_path_factory.mktemp("dtv-nvram") / "dtv_nvram_host"
    build(binary)
    return binary


def run(binary: Path, *args: str) -> tuple[str, str, int]:
    done = subprocess.run([str(binary), *args], capture_output=True, check=False, timeout=120)
    return (
        done.stdout.decode(errors="replace"),
        done.stderr.decode(errors="replace"),
        done.returncode,
    )


def run_bytes(binary: Path, partition: bytes) -> tuple[str, str, int]:
    """The ``find`` command over a partition given on stdin."""
    done = subprocess.run(
        [str(binary), "find", "-"], input=partition, capture_output=True, check=False, timeout=120
    )
    return (
        done.stdout.decode(errors="replace"),
        done.stderr.decode(errors="replace"),
        done.returncode,
    )


def test_nvram_core_compiles_standalone(tmp_path: Path) -> None:
    """The core compiles clean on its own, strictly, and so does a file that only includes it."""
    cc = compiler()
    obj = tmp_path / "dtv_nvram.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            "-c",
            str(CORE_C),
            "-o",
            str(obj),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    assert b"warning" not in built.stderr, built.stderr.decode(errors="replace")
    tu = tmp_path / "include_only.c"
    tu.write_text('#include "dtv_nvram.h"\nint dtv_nvram_include_check(void) { return 0; }\n')
    inc = tmp_path / "include_only.o"
    built = subprocess.run(
        [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            f"-I{KEXT}",
            "-c",
            str(tu),
            "-o",
            str(inc),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")
    cpp = tmp_path / "include_only.cpp"
    cpp.write_text(
        '#include "dtv_nvram.h"\nextern "C" int dtv_nvram_include_check(void) { return 0; }\n'
    )
    built = subprocess.run(
        [
            cc,
            "-x",
            "c++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{KEXT}",
            "-c",
            str(cpp),
            "-o",
            str(inc),
        ],
        capture_output=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr.decode(errors="replace")


def test_nvram_core_has_no_floating_point_or_wide_math() -> None:
    """No float, double, long double or __int128 in the core: the kext is built without them."""
    text = CORE_C.read_text() + CORE_H.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for word in ("float", "double", "__int128", "long long"):
        assert not re.search(rf"\b{word}\b", code), word


def test_nvram_core_reaches_the_disk_through_the_ops_only() -> None:
    """No register, asm, log or wait of its own: the core reaches the disk through the ops only."""
    text = CORE_C.read_text()
    code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    code = re.sub(r"//.*", "", code)
    for forbidden in (
        "volatile",
        "__asm",
        "IOLog",
        "printf",
        "msleep",
        "delay(",
        "IOSleep",
        "malloc",
        "IOMalloc",
        "kalloc",
        "memcpy(",
        "memmove(",
        "memset(",
        "strlen(",
    ):
        # the four mem* calls are of <string.h>, on memory the caller owns; they are the only ones
        if forbidden in ("memcpy(", "memmove(", "memset("):
            continue
        assert forbidden not in code, forbidden
    assert "ops->read" in code and "ops->write" in code


def test_nvram_host(host: Path) -> None:
    """The whole suite over the fake disk, under ASan and UBSan."""
    stdout, stderr, code = run(host)
    assert code == 0, stdout + stderr
    assert "FAIL" not in stdout, stdout
    assert "runtime error" not in stderr, stderr
    lines = stdout.splitlines()
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, lines[-10:]
    assert int(match.group(1)) >= MIN_CHECKS, match.group(1)
    # every line the core said begins with its prefix, and none carries a value
    said = [line for line in lines if line.startswith("log: ")]
    assert said, "the core said nothing"
    for line in said:
        assert line.startswith("log: dtv nvram: "), line
        assert (
            "=" not in line.removeprefix("log: dtv nvram: ").split(" (")[0]
            or "could not be read" in line
        ), line


def test_nvram_host_runs_every_scenario() -> None:
    """Every scenario is in the harness's main(): one cannot be dropped without this failing."""
    text = HOST_SOURCE.read_text()
    main = text[text.rindex("int main(int argc, char **argv)") :]
    for name in EXPECTED_SCENARIOS:
        assert re.search(rf"^\t\t{name}\(\);$", main, flags=re.M), name
        assert text.count(f"static void {name}(void)") == 1, name


def test_the_fake_volume_is_one_the_installer_reads(tmp_path: Path, host: Path) -> None:
    """The volume the fake builds is a FAT32 the installer's reader accepts, file in it."""
    image = tmp_path / "boot.img"
    stdout, stderr, code = run(host, "image", str(image))
    assert code == 0, stdout + stderr
    with image.open("rb") as handle:
        shape = fat32.read_shape(handle, 0)
        files = fat32.read_files(handle, 0)
    assert shape["label"] == "BOOT" and shape["per_cluster"] == 1
    assert set(files) == {"NVRAM.BIN", "KERNEL.IMG"}
    assert len(files["NVRAM.BIN"]) == 32768


def test_the_core_finds_the_file_the_installer_writes(tmp_path: Path, host: Path) -> None:
    """The installer's own writer makes the BOOT of a new disk: the core finds nvram.bin in it."""
    content = nvram_file()
    size = 256 * 1024 * 1024
    disk = io.BytesIO(bytes(size))  # the whole partition, as a disk has it
    fat32.write(
        disk,
        0,
        size,
        {
            "config.txt": b"kernel=kernel8.img\n",
            "nvram.bin": content,
            "payload-strict.bin": b"p" * 100_000,
        },
        volume_id=7,
    )
    assert len(disk.getvalue()) == size
    stdout, stderr, code = run_bytes(host, disk.getvalue())
    assert code == 0, stdout + stderr
    assert stdout.splitlines()[0] == "found", stdout
    assert "FAIL" not in stdout
    # ... and in a partition of another disk, which holds another nvram.bin: the file is
    # found there too, and it is the driver that tells it is not this start's.
    other = io.BytesIO(bytes(size))
    fat32.write(
        other,
        0,
        size,
        {"nvram.bin": empty_bank(generation=2) + empty_bank(generation=3)},
        volume_id=9,
    )
    stdout, stderr, code = run_bytes(host, other.getvalue())
    assert code == 0 and stdout.splitlines()[0] == "found", stdout + stderr
    # A partition without the file.
    none = io.BytesIO(bytes(size))
    fat32.write(none, 0, size, {"config.txt": b"x"}, volume_id=9)
    stdout, stderr, code = run_bytes(host, none.getvalue())
    assert code == 0 and stdout.splitlines()[0] == "absent", stdout + stderr


def test_nvram_wired_in_kext() -> None:
    """DtvNvram is wired in Info.plist, build-kext.sh and README, over the core."""
    plist = plistlib.loads((KEXT / "Info.plist").read_bytes())
    personalities = plist["IOKitPersonalities"]
    assert "DtvNvram" in personalities
    p = personalities["DtvNvram"]
    assert p["IOClass"] == "DtvNvram"
    assert p["IOProviderClass"] == "IOResources"
    assert p["IOResourceMatch"] == "IOKit"
    assert p["IOMatchCategory"] == "DtvNvram"

    build = (ROOT / "scripts" / "build-kext.sh").read_text()
    assert "DtvNvram:IONVRAMController" in build
    assert "IONVRAMController.h" in build  # its parent, generated from the collection

    shell = SHELL_CPP.read_text()
    assert "dtv_nvram_start(" in shell
    assert "dtv_nvram_sync(" in shell
    assert "dtvnvram" in shell
    # never through /dev: a device that a driver holds open stops the shutdown of macOS for ever
    code = re.sub(r"/\*.*?\*/", "", shell, flags=re.S)
    for never in ("vnode_open(", "vn_rdwr(", "VNOP_"):
        assert never not in code
    assert code.count("->open(this") == code.count("->close(this)") == 2  # for a transfer only
    # the root's volume is on a disk that APFS makes: the partitions are on the real one, below the
    # storage driver
    assert "IOBSDNameMatching(" in shell and '"IOBlockStorageDriver"' in shell
    assert "dtv_nvram_snapshot(" in shell  # copied under the lock, then written without it
    assert "systemWillShutdown" in shell
    for never in ("dtv_nvram_read(", "dtv_nvram_write("):
        assert never in shell  # the controller's slots
    assert "IOLockSleep" in shell or "assert_wait" in shell

    readme = (ROOT / "kexts" / "README.md").read_text()
    assert "DtvNvram" in readme
    assert "dtvnvram" in readme
    assert "nvram.bin" in readme
