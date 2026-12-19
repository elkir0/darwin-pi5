"""Provenance of one boot: which kernel, image, loader and command line its log holds.

The header lines are written to ``NAME.meta.txt`` and echoed as the first lines
of ``NAME.log`` (every line prefixed with ``# ``), before any guest byte.
"""

from __future__ import annotations

import hashlib
import shlex
from collections.abc import Sequence
from datetime import UTC, datetime
from pathlib import Path

# Images are hashed reading this many bytes at a time, so a multi-GiB card does
# not have to be held in memory.
HASH_CHUNK = 8 * 1024 * 1024
# An image larger than this is not hashed when --no-hash-image is given.
HASH_SKIP_BYTES = 1024**3


def sha256_file(path: Path, chunk: int = HASH_CHUNK) -> str:
    """SHA-256 of a file, read in ``chunk``-byte pieces."""
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while block := handle.read(chunk):
            digest.update(block)
    return digest.hexdigest()


def build_meta(
    *,
    mode: str,
    kernel: Path,
    image: Path | None,
    loader: Path,
    phys_base: int,
    mem: int,
    smp: int,
    cmdline: str,
    qemu_argv: Sequence[str],
    tags: Sequence[str],
    fb: str | None = None,
    hash_image: bool = True,
    now: datetime | None = None,
) -> list[str]:
    """The ``# ``-prefixed header lines of a boot, in a stable order.

    ``tags`` are the ``KEY=VALUE`` strings given with ``--tag``, in the order
    they were given. ``fb`` is the ``WxH at 0xADDR`` framebuffer line of a
    ``--fb`` boot, recorded after the ``mem`` line; ``None`` adds no line.
    ``hash_image=False`` skips the SHA-256 of an image over 1 GiB and says so
    on the image line.
    """
    when = (now or datetime.now(UTC)).strftime("%Y-%m-%dT%H:%M:%SZ")
    kernel_stat = kernel.stat()
    lines = [
        f"# qemuboot {when}",
        f"# mode: {mode}",
        f"# kernel: {kernel} size={kernel_stat.st_size} sha256={sha256_file(kernel)}",
    ]
    if image is not None:
        image_stat = image.stat()
        if hash_image or image_stat.st_size <= HASH_SKIP_BYTES:
            digest = f"sha256={sha256_file(image)}"
        else:
            digest = "sha256=skipped (image over 1 GiB, --no-hash-image)"
        lines.append(f"# image: {image} size={image_stat.st_size} {digest}")
    lines += [
        f"# loader: {loader}",
        f"# phys-base: {phys_base:#x}",
        f"# mem: {mem} GiB",
    ]
    if fb is not None:
        lines.append(f"# fb: {fb}")
    lines += [
        f"# smp: {smp}",
        f"# cmdline: {cmdline}",
        f"# qemu: {shlex.join(list(qemu_argv))}",
    ]
    lines += [f"# tag: {tag}" for tag in tags]
    return lines


def meta_bytes(lines: Sequence[str]) -> bytes:
    """The header as written at the top of the log file."""
    return ("\n".join(lines) + "\n").encode()
