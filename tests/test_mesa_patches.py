"""``tools/gpu/mesa-patches``: the series applies in order to the Mesa we pin.

``scripts/build-mesa.sh`` resets ``third_party/mesa`` to its ``HEAD`` and ``git apply``s every
patch in name order.  Here the same order is applied to a scratch index read from that ``HEAD``
(``git apply --cached`` with ``GIT_INDEX_FILE``), which touches neither the checkout nor its
index (the patched blobs land in its object store as loose objects, nothing refers to them).
Skipped when ``third_party/mesa`` has not been fetched (``scripts/fetch-mesa.sh``).

Patch 0011 (texture and sampler indices kept apart, after ProjectMalum's 0003) is also read for
the three things the V3D desktop depends on.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
PATCH_DIR = ROOT / "tools" / "gpu" / "mesa-patches"
MESA = ROOT / "third_party" / "mesa"

mesa_fetched = pytest.mark.skipif(
    not (MESA / ".git").is_dir(), reason="third_party/mesa absent; run scripts/fetch-mesa.sh"
)


def patches() -> list[Path]:
    return sorted(PATCH_DIR.glob("*.patch"))


def test_the_series_is_numbered_without_gaps() -> None:
    numbers = [int(p.name.split("-", 1)[0]) for p in patches()]
    assert numbers == list(range(1, len(numbers) + 1))


def test_every_patch_says_it_was_written_with_an_llm() -> None:
    # third_party/mesa/AGENTS.md: AI-written Mesa changes carry this trailer.
    for patch in patches():
        assert "\nGenerated-by: LLM\n" in patch.read_text(), patch.name


@mesa_fetched
def test_the_series_applies_in_order_to_the_pinned_mesa(tmp_path: Path) -> None:
    env = {**os.environ, "GIT_INDEX_FILE": str(tmp_path / "index")}

    def git(*args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["git", "-C", str(MESA), *args], env=env, capture_output=True, text=True, check=False
        )

    read = git("read-tree", "HEAD")
    assert read.returncode == 0, read.stderr
    for patch in patches():
        done = git("apply", "--cached", "--whitespace=nowarn", str(patch))
        assert done.returncode == 0, f"{patch.name}: {done.stderr}"


def test_0011_keeps_the_texture_and_the_sampler_apart() -> None:
    text = next(PATCH_DIR.glob("0011-*.patch")).read_text()
    # credited to its authors
    assert "ProjectMalum" in text
    assert "Copyright (c) 2026 cam396" in text
    # the return packing chosen by texture index ...
    assert "+                return tex->texture_index;" in text
    # ... for every key Gallium's v3d compiles, the precompile ones too
    assert "+        key->texture_indexed_sampler_formats = true;" in text
    assert text.count("+                        .base.texture_indexed_sampler_formats = true,") == 3
    # and write_tmu_p1 takes the view at the texture index and only the flags of the word
    assert "+        struct pipe_sampler_view *psview = texstate->textures[texture_idx];" in text
    assert "+        uint32_t p1_packed = v3d_tmu_p1_flags(data);" in text
