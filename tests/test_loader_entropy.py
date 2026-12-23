"""The loader's seed from the board's generator (bootloader/src/entropy.c), on the host.

A strict model of the RNG200 stands for the hardware: it gives nothing before the two
resets and the enable, and notes a read of an empty FIFO.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
UNTOUCHED = "5a" * 272
MASK = (1 << 64) - 1


@pytest.fixture(scope="module")
def host(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = shutil.which("cc") or shutil.which("clang")
    if cc is None:
        pytest.skip("no C compiler")
    out = tmp_path_factory.mktemp("entropy") / "host"
    flags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-fsanitize=address,undefined"]
    sources = [ROOT / "bootloader/src/entropy.c", ROOT / "tests/loader_entropy_host.c"]
    include = f"-I{ROOT / 'bootloader/include'}"
    subprocess.run([cc, *flags, include, *map(str, sources), "-o", str(out)], check=True)
    return out


def run(host: Path, *args: str) -> tuple[str, int, int, str]:
    done = subprocess.run([str(host), *args], check=True, capture_output=True, text=True)
    name, given, now, misuse, ctrl, seed = done.stdout.strip().rsplit(" ", 5)
    assert misuse == "0"
    assert int(ctrl, 16) & ~0x1FFF == 0xA000  # the other bits of the control stay
    return name, int(given), int(now), seed


def words(count: int) -> list[int]:
    state = 42
    out = []
    for _ in range(count):
        state = (state * 6364136223846793005 + 1442695040888963407) & MASK
        out.append(state >> 32)
    return out


def test_the_seed_is_mixed_with_all_but_the_first_block(host: Path) -> None:
    name, given, _, seed = run(host, "good")
    assert (name, given) == ("rng200", 68)
    drawn = b"".join(word.to_bytes(4, "little") for word in words(68)[4:])
    assert bytes.fromhex(seed) == bytes(b ^ 0x5A for b in drawn) + b"\x5a" * 16


@pytest.mark.parametrize("scenario", ["fails-first", "fails-last", "zero", "ones", "repeats"])
def test_a_generator_that_is_not_well_changes_nothing(host: Path, scenario: str) -> None:
    name, _, _, seed = run(host, scenario)
    assert name == "counter only, rng200 failed"
    assert seed == UNTOUCHED


@pytest.mark.parametrize("scenario", ["never", "stops"])
def test_a_generator_that_is_late_ends_after_a_second(host: Path, scenario: str) -> None:
    name, _, now, seed = run(host, scenario)
    assert name == "counter only, rng200 is late"
    assert 1_000_000 <= now < 1_001_000
    assert seed == UNTOUCHED


@pytest.mark.parametrize("size", ["odd", "big", "zero"])
def test_a_size_it_was_not_made_for(host: Path, size: str) -> None:
    done = subprocess.run([str(host), "good", size], check=True, capture_output=True, text=True)
    assert done.stdout.startswith("counter only 0 ")
    assert done.stdout.strip().endswith(" " + UNTOUCHED)
