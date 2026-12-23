"""The Mesa of ``build/`` with one patch of ``tools/gpu/mesa-patches`` more.

The Mesa trees belong to the main checkout and are read only, and they are built again some time
after a patch is written. So that its test does not wait for that, the files a patch changes are
copied out of the tree's sources, patched there and compiled with the tree's own commands. Then
they are linked before the archive that holds the old ones, over a library that
``tests/air_kernels.py: patched_library`` made (``with_mesa_patch``), or taken into a C program that
calls their static functions (``program_over``). Where the tree has the patch already, its own
sources are used.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import hashlib
import json
import re
import shlex
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

import pytest

from tests import air_kernels as ak

PATCH_DIR = ak.ROOT / "tools" / "gpu" / "mesa-patches"
LIBRARY = "src/gallium/libdtv-air.dylib"


def _run(command: list[str], cwd: Path) -> str:
    done = subprocess.run(command, cwd=cwd, capture_output=True, text=True, check=False)
    assert done.returncode == 0, (done.stdout + done.stderr)[-4000:]
    return done.stdout


@dataclass(frozen=True)
class Patched:
    """The files a patch changes, by their names in Mesa, and how a Mesa tree compiles them."""

    patch: Path
    tree: Path
    originals: dict[str, Path]
    commands: dict[str, list[str]]

    def sources(self, out: Path) -> bool:
        """The files with the patch in, under `out`; False when the tree's have it already."""
        for file, original in self.originals.items():
            (out / file).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(original, out / file)
        patch = ["patch", "-p1", "--batch", "-i", str(self.patch)]

        def applies(*how: str) -> bool:
            command = [*patch, "--dry-run", *how]
            return (
                subprocess.run(command, cwd=out, capture_output=True, check=False).returncode == 0
            )

        if not applies("--forward"):
            assert applies("--reverse", "--force"), f"{self.patch.name} does not apply"
            return False
        _run(patch, out)
        return True

    def compile(self, file: str, source: Path, out: Path, *options: str) -> str:
        """`source`, compiled as the tree compiles `file`; what it includes beside itself is still
        beside the original."""
        beside = ["-I", str(self.originals[file].parent)]
        command = [*self.commands[file], *beside, *options, "-Werror", "-o", str(out), str(source)]
        _run(command, self.tree)
        return str(out)

    def link(self) -> list[str]:
        """The words of the tree's own command that links libdtv-air.dylib."""
        lines = _run(
            [str(shutil.which("ninja")), "-C", str(self.tree), "-t", "commands", LIBRARY], self.tree
        ).splitlines()
        return shlex.split(next(line for line in lines if f" -o {LIBRARY} " in line))


def patched(name: str, tree_name: str) -> Patched:
    """The patch numbered `name`, over the tree of ak.mesa_host_tree(tree_name)."""
    tree = ak.mesa_host_tree(tree_name)
    if tree is None or shutil.which("ninja") is None:
        pytest.skip(ak.PATCHED_HINT)
    patch = next(PATCH_DIR.glob(f"{name}-*.patch"))
    entries = json.loads((tree / "compile_commands.json").read_text())
    originals, commands = {}, {}
    for file in re.findall(r"^\+\+\+ b/(\S+)$", patch.read_text(), re.M):
        entry = next(e for e in entries if e["file"].endswith(f"/{file}"))
        words = shlex.split(entry["command"])
        for option in ("-MF", "-MQ", "-o"):
            if option in words:
                del words[words.index(option) : words.index(option) + 2]
        commands[file] = [w for w in words if w not in ("-MD", entry["file"])]
        originals[file] = (tree / entry["file"]).resolve()
    return Patched(patch, tree, originals, commands)


def with_mesa_patch(library: Path, name: str, tree_name: str = "mesa-host") -> Path:
    """`library`, of ak.patched_library, with the patch in; itself when the tree's Mesa has it."""
    mesa = patched(name, tree_name)
    read = (library, mesa.patch, *mesa.originals.values())
    key = hashlib.sha256(b"".join(path.read_bytes() for path in read)).hexdigest()[:16]
    out = library.parent / f"mesa-{name}-{key}"
    made = out / library.name
    if made.is_file():
        return made
    shutil.rmtree(out, ignore_errors=True)
    if not mesa.sources(out):
        return library
    objects = [
        mesa.compile(file, out / file, out / f"{Path(file).stem}.o") for file in mesa.originals
    ]
    ours = str(library.parent / "air_metal.c.o")
    words = [
        str(made)
        if word == LIBRARY
        else ours
        if word.endswith("air_air_metal.c.o")
        else str(library.parent / "libair.a")
        if word.endswith("/libair.a")
        else word
        for word in mesa.link()
    ]
    assert ours in words and Path(ours).is_file(), words
    # before the archives: a member whose symbols are all here already is not taken
    at = next(i for i, word in enumerate(words) if word.endswith(".a"))
    _run([*words[:at], *objects, *words[at:]], mesa.tree)
    subprocess.run(["codesign", "-f", "-s", "-", str(made)], capture_output=True, check=False)
    return made


def program_over(out: Path, source: Path, name: str, file: str, tree_name: str) -> Path:
    """The C program `source`, which includes PATCHED_FILE: `file` with the patch in."""
    mesa = patched(name, tree_name)
    mesa.sources(out)
    made = out / source.stem
    main = mesa.compile(file, source, out / "main.o", f'-DPATCHED_FILE="{out / file}"')
    words = [w for w in mesa.link() if w != "-shared" and not w.startswith("-Wl,-exported_symbol")]
    words[words.index(LIBRARY)] = str(made)
    words = [main if w.endswith("air_air_metal.c.o") else w for w in words]
    _run([*words, "-Wl,-dead_strip"], mesa.tree)
    return made
