"""Host fake-hardware tests and cross-build check for the Pi 5 GPU probe (Q56).

Compiles ``bootloader/test/gpuprobe.c`` with ``tests/gpuprobe_host.c`` under
ASan/UBSan in both build variants (read-only and ``-DPROBE_GPU_POWER``), runs
each binary, and checks exit status 0 and ``^\\d+ checks, 0 failed$`` with at
least 60 checks. When ``aarch64-linux-gnu-gcc`` is on PATH, also verifies both
cross-compiled Pi 5 test payloads via ``make testpayload``.
"""

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SOURCE = ROOT / "bootloader" / "test" / "gpuprobe.c"
HOST_SOURCE = ROOT / "tests" / "gpuprobe_host.c"
BOOTLOADER_INC = ROOT / "bootloader" / "include"
TEST_INC = ROOT / "bootloader" / "test"


def compiler() -> str:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    pytest.skip("no host C compiler: install clang")


def build_and_run_host(tmp_path: Path, name: str, extra_defines: list[str]) -> int:
    cc = compiler()
    binary = tmp_path / name
    cmd = [
        cc,
        "-std=c11",
        "-O1",
        "-g",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        "-DGPUPROBE_HOST",
        "-DBOARD_RASPBERRY_PI_5",
        *extra_defines,
        f"-I{BOOTLOADER_INC}",
        f"-I{TEST_INC}",
        str(PROBE_SOURCE),
        str(HOST_SOURCE),
        "-o",
        str(binary),
    ]
    built = subprocess.run(cmd, capture_output=True, text=True, check=False)
    assert built.returncode == 0, built.stderr
    assert "warning" not in built.stderr.lower(), built.stderr

    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    lines = ran.stdout.splitlines()
    assert lines, "host fake printed nothing"
    match = re.fullmatch(r"(\d+) checks, 0 failed", lines[-1])
    assert match is not None, "\n".join(lines[-20:])
    checks = int(match.group(1))
    assert checks >= 60, checks
    return checks


def test_gpuprobe_host_readonly(tmp_path: Path) -> None:
    """Read-only variant: scenarios 1-3, gate checks, and scenario 7 invariant."""
    build_and_run_host(tmp_path, "gpuprobe_host_ro", [])


def test_gpuprobe_host_power(tmp_path: Path) -> None:
    """Power variant: scenarios 4-6, timeout/undo checks, and scenario 7 invariant."""
    build_and_run_host(tmp_path, "gpuprobe_host_power", ["-DPROBE_GPU_POWER"])


@pytest.mark.parametrize("variant", ["gpu", "gpu-power"])
def test_mktestpayload_refuses_gpu_for_qemu(variant: str) -> None:
    """QEMU virt has no V3D: mktestpayload.sh must refuse both GPU variants."""
    env = os.environ.copy()
    env["BOARD"] = "qemu-virt-dtb"
    res = subprocess.run(
        [str(ROOT / "scripts" / "mktestpayload.sh"), variant],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode != 0
    assert "pi5" in res.stderr.lower() or "v3d" in res.stderr.lower(), res.stderr


def test_cross_build_pi5_gpu_variants() -> None:
    """Cross-build both Pi 5 GPU payload variants when aarch64-linux-gnu-gcc is on PATH."""
    if not shutil.which("aarch64-linux-gnu-gcc"):
        pytest.skip("aarch64-linux-gnu-gcc not on PATH")

    for variant, filename in (
        ("gpu", "test-payload-pi5-gpu.bin"),
        ("gpu-power", "test-payload-pi5-gpu-power.bin"),
    ):
        res = subprocess.run(
            ["make", "testpayload", "BOARD=pi5", f"VARIANT={variant}"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        assert res.returncode == 0, res.stdout + res.stderr
        payload = ROOT / "build" / filename
        assert payload.is_file() and payload.stat().st_size > 0
        # stub.S clears .bss at its link address with the MMU off: a .bss that is
        # not empty faults before the first line (logs/uart_20261208-020445.log).
        if shutil.which("aarch64-linux-gnu-objdump"):
            elf = ROOT / "build" / "testpayload" / f"pi5-{variant}" / "stub.elf"
            heads = subprocess.run(
                ["aarch64-linux-gnu-objdump", "-h", str(elf)],
                capture_output=True,
                text=True,
                check=True,
            ).stdout
            for line in heads.splitlines():
                fields = line.split()
                if len(fields) > 2 and fields[1] == ".bss":
                    assert int(fields[2], 16) == 0, f"{variant}: .bss is {fields[2]} bytes"
