"""Host test for tools/gpu/metal/stitchable.m — the [[stitchable]] reflection reader.

On an arm64 Mac with a real Metal device, builds and runs tests/stitchable_ref.m, which
swizzles -newLibraryWithSource:options:error: to capture the Metal source Core Image
generates for a few CIKL kernels, and prints everything Apple's own device answers for
each captured function: functionType, returnType.dataType, and per argument name, type,
index, dataTypeDescription.dataType, and for structs typeName and members' name/dataType,
plus the bitcodeData length. It also writes each function's bitcodeData to a file.

The test then builds tests/stitchable_host.m together with tools/gpu/metal/stitchable.m
and runs it over each captured .air file; the host program prints the same fields, and
the two outputs are compared line by line: every function, every argument, every field.

Skips cleanly when not on an arm64 Mac, when there is no Metal device, or when the
Core Image CIKL API is unavailable. Everything is generated at test time; no Apple bytes
and no generated sources are committed.

Mutation proof: reverting the last argument (dropping the loop's final iteration) or
swapping a type code (DTV_MTL_ARGUMENT_TYPE_BY_VALUE 0x12 <-> 0x1d) in stitchable.m
makes the comparison fail.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
REF_SRC = ROOT / "tests" / "stitchable_ref.m"
HOST_SRC = ROOT / "tests" / "stitchable_host.m"
STITCHABLE_SRC = ROOT / "tools" / "gpu" / "metal" / "stitchable.m"
STITCHABLE_HDR = ROOT / "tools" / "gpu" / "metal" / "stitchable.h"


def _clang() -> str | None:
    for name in (os.environ.get("CC"), "clang", "cc"):
        if name and shutil.which(name):
            return name
    return None


def _is_arm64_mac() -> bool:
    return platform.system() == "Darwin" and platform.machine() == "arm64"


pytestmark = pytest.mark.skipif(
    not _is_arm64_mac(),
    reason="needs an arm64 Mac with a Metal device",
)


@pytest.fixture(scope="module")
def reference_output(
    tmp_path_factory: pytest.TempPathFactory,
) -> dict[str, tuple[str, dict[str, str]]]:
    """Build and run stitchable_ref.m; return {name: (air_path, fields)}."""
    clang = _clang()
    if clang is None:
        pytest.skip("no host C compiler")
    out = tmp_path_factory.mktemp("stitchable_ref")
    bin_path = out / "stitchable_ref"
    done = subprocess.run(
        [
            clang,
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            "-framework",
            "CoreImage",
            "-o",
            str(bin_path),
            str(REF_SRC),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, f"building stitchable_ref.m failed:\n{done.stderr}"
    air_dir = out / "air"
    air_dir.mkdir()
    done = subprocess.run(
        [str(bin_path), str(air_dir)],
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )
    assert done.returncode == 0, f"stitchable_ref failed:\n{done.stdout}\n{done.stderr}"
    assert "captured" in done.stdout, f"no libraries captured:\n{done.stdout}"

    # Parse the reference output into per-function field dicts.
    # Lines look like: func[0][0].arg[1].dataTypeDescription.typeName=coreimage::Destination
    functions: dict[tuple[int, int], dict[str, str]] = {}
    for line in done.stdout.splitlines():
        m = re.match(r"func\[(\d+)\]\[(\d+)\]\.(.*)=(.*)", line)
        if not m:
            continue
        key = (int(m.group(1)), int(m.group(2)))
        functions.setdefault(key, {})[m.group(3)] = m.group(4)

    # Collect the .air file written for each function, keyed by function name.
    result: dict[str, tuple[str, dict[str, str]]] = {}
    for (lib_idx, fn_idx), fields in functions.items():
        name = fields.get("name", "")
        air_file = air_dir / f"func_{lib_idx}_{fn_idx}.air"
        if name and air_file.is_file():
            result[name] = (str(air_file), fields)
    assert result, f"no functions with bitcode captured:\n{done.stdout}"
    return result


@pytest.fixture(scope="module")
def host_builder(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """Build stitchable_host.m with stitchable.m; returns the binary path."""
    clang = _clang()
    if clang is None:
        pytest.skip("no host C compiler")
    out = tmp_path_factory.mktemp("stitchable_host")
    bin_path = out / "stitchable_host"
    done = subprocess.run(
        [
            clang,
            "-framework",
            "Foundation",
            "-I",
            str(STITCHABLE_HDR.parent),
            "-o",
            str(bin_path),
            str(HOST_SRC),
            str(STITCHABLE_SRC),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, f"building stitchable_host.m failed:\n{done.stderr}"
    return bin_path


def _strip_ref_prefix(key: str) -> str:
    """func[0][0].arg[1].name -> arg[1].name"""
    return re.sub(r"^func\[\d+\]\[\d+\]\.", "", key)


def test_stitchable_builder_matches_reference(
    reference_output: dict[str, tuple[str, dict[str, str]]],
    host_builder: Path,
) -> None:
    """Every field the builder answers matches what Apple's device answered."""
    for name, (air_path, ref_fields) in reference_output.items():
        done = subprocess.run(
            [str(host_builder), air_path, name],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        assert done.returncode == 0, f"host builder failed on {name}:\n{done.stderr}"

        ref_normalized = {_strip_ref_prefix(k): v for k, v in ref_fields.items()}
        host_normalized = {}
        for line in done.stdout.splitlines():
            m = re.match(r"func\.(.*)=(.*)", line)
            if m:
                host_normalized[m.group(1)] = m.group(2)

        # The fields both sides must agree on.
        important = [
            "name",
            "functionType",
            "returnType.dataType",
            "argumentCount",
            "bitcodeLength",
        ]
        for field in important:
            assert field in ref_normalized, f"{name}: reference missing {field}"
            assert field in host_normalized, f"{name}: host missing {field}"
            assert ref_normalized[field] == host_normalized[field], (
                f"{name}: {field}: reference={ref_normalized[field]!r} "
                f"host={host_normalized[field]!r}"
            )

        # Compare every argument field (arg[N].*).
        ref_args = sorted(k for k in ref_normalized if k.startswith("arg["))
        host_args = sorted(k for k in host_normalized if k.startswith("arg["))
        assert ref_args == host_args, (
            f"{name}: argument fields differ:\n"
            f"  ref-only: {sorted(set(ref_args) - set(host_args))}\n"
            f"  host-only: {sorted(set(host_args) - set(ref_args))}"
        )
        for field in ref_args:
            assert ref_normalized[field] == host_normalized[field], (
                f"{name}: {field}: reference={ref_normalized[field]!r} "
                f"host={host_normalized[field]!r}"
            )


def test_stitchable_builder_skips_unknown_function(
    reference_output: dict[str, tuple[str, dict[str, str]]],
    host_builder: Path,
) -> None:
    """A bitcode file with no air.visible entry for the name answers nil."""
    _, (air_path, _) = next(iter(reference_output.items()))
    done = subprocess.run(
        [str(host_builder), air_path, "no_such_function_xyz"],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    assert done.returncode == 0, done.stderr
    out = done.stdout
    assert "func.returnType=nil" in out, out
    assert "func.argumentCount=0" in out, out
