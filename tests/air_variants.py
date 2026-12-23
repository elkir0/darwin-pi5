"""What the tests of the config variants share: the drawing program and the reading of its log.

tests/air_config_host.c draws a fragment function once for each configuration of a list. The
function is read where it is, inside its .metallib: no shader that is not ours is copied.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import re
import struct
import subprocess
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path

import air_kernels as ak

HARNESS_SRC = ak.ROOT / "tests" / "air_config_host.c"
PICTURE_BYTES = 8 * 8 * 8  # an 8x8 RGBA16Float target

FAT_MAGIC = b"\xca\xfe\xba\xbe"
FAT_METAL = 0x01000017  # the CPU type of a fat .metallib's Mac slice

# The line of RWA_VARIANT_LOG=1 (config_log_variant and config_log_flush, air_metal.c).
VARIANT = re.compile(
    r"config variant (?P<number>\d+): [\d.]+ ms, (?P<before>\d+) NIR instructions before, "
    r"(?P<after>\d+) after; config (?P<config>[0-9a-f]+); (?P<how>[^:\n]*?(?:\([^)]*\))?): "
    r"(?:evaluate|clone and fold) (?P<make>[\d.]+) ms, optimise (?P<optimise>[\d.]+) ms, "
    r"backend (?P<backend>[\d.]+) ms \((?P<draw>[\d.]+) in its first draw\)"
)
SAID_SLOW = re.compile(r"a config variant is made from the whole shader, the slow way: (.*)")
CHECK = re.compile(r"config variant check: (same|DIFFERENT), \d+ instructions the slow way")


@dataclass(frozen=True)
class Function:
    """A function's module, where it lies in a file."""

    library: Path
    offset: int
    size: int
    name: str


def functions(library: Path) -> Iterator[Function]:
    """The functions of a .metallib, fat or not (air_kernels.cut_bitcode has the layout)."""
    data = library.read_bytes()
    base = 0
    if data[:4] == FAT_MAGIC:
        (count,) = struct.unpack_from(">I", data, 4)
        slices = [struct.unpack_from(">5I", data, 8 + 20 * i) for i in range(count)]
        base = next((s[2] for s in slices if s[0] == FAT_METAL), 0)
    (list_at,) = struct.unpack_from("<Q", data, base + 0x18)
    (section_at,) = struct.unpack_from("<Q", data, base + 0x48)
    (count,) = struct.unpack_from("<I", data, base + list_at)
    entry = base + list_at + 4
    for _ in range(count):
        (size,) = struct.unpack_from("<I", data, entry)
        tags: dict[bytes, bytes] = {}
        at = entry + 4
        while at < entry + size and data[at : at + 4] != b"ENDT":
            (length,) = struct.unpack_from("<H", data, at + 4)
            tags[data[at : at + 4]] = data[at + 6 : at + 6 + length]
            at += 6 + length
        name = tags[b"NAME"].rstrip(b"\0").decode()
        (offset,) = struct.unpack_from("<Q", tags[b"OFFT"], 16)
        (module_size,) = struct.unpack_from("<Q", tags[b"MDSZ"])
        yield Function(library, base + section_at + offset, module_size, name)
        entry += size


def find_function(library: Path, name: str) -> Function | None:
    """`name` in a .metallib."""
    return next((f for f in functions(library) if f.name == name), None)


@dataclass(frozen=True)
class Drawn:
    pictures: list[bytes]
    log: str

    @property
    def variants(self) -> list[re.Match[str]]:
        return list(VARIANT.finditer(self.log))


def draw(
    harness: Path,
    function: Function,
    configs: list[bytes],
    out: Path,
    constants: str = "",
    **switches: str,
) -> Drawn:
    """Draw `function` with each configuration on softpipe; the pictures and Mesa's log."""
    listed = out / "configs"
    listed.write_text("".join(c.hex() + "\n" for c in configs))
    pictures = out / "pictures"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RWA_", "MESA_", "NIR_"))}
    done = subprocess.run(
        [
            str(harness),
            str(function.library),
            str(function.offset),
            str(function.size),
            function.name,
            constants,
            str(listed),
            "1",
            str(pictures),
        ],
        env={**env, "RWA_SOFTWARE": "1", **ak.ALWAYS_ENV, **switches},
        capture_output=True,
        text=True,
        errors="replace",
        check=False,
        timeout=120,
    )
    assert done.returncode == 0, done.stderr[-2000:]
    data = pictures.read_bytes()
    assert len(data) == len(configs) * PICTURE_BYTES
    return Drawn(
        [data[i : i + PICTURE_BYTES] for i in range(0, len(data), PICTURE_BYTES)], done.stderr
    )
