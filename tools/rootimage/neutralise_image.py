"""Neutralise the ``EndpointSecurity`` boot task in a copy of an existing root image (ADR 0015).

``tools.rootimage.build --neutralise-endpointsecurity`` does it while the image is being written
from a tree.  This is the same step for an image that was already written: the source is cloned
(``cp -c``, copy-on-write on APFS) to a new name -- the recipe never overwrites an image, and the
source stays what it was, which is the switch's other position -- the copy is attached and
mounted read-write, ``/sbin/launchd`` is edited and re-signed by
:func:`tools.rootimage.neutralise.apply_to_launchd`, the marker file of ``build`` is written, and
the copy is unmounted.

    python -m tools.rootimage.neutralise_image --image SRC.img --out OUT.img

macOS only, as a plain user.  The marker file and the edit are what ``tools.rootimage.fingerprint``
reads back.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

from tools.rootimage.build import (
    BuildError,
    _cloned_mount,
    _neutralise_on_mount,
    _run,
    attach,
)
from tools.rootimage.neutralise import apply_to_launchd


def neutralise_image(source: Path, out: Path) -> Path:
    """Write ``out``: a copy of ``source`` with the EndpointSecurity boot task neutralised."""
    with _cloned_mount(
        source, out, run=_run, attach=attach, quiet=subprocess.run, prefix="dtv-neutralise."
    ) as mount:
        count = _neutralise_on_mount(mount, apply_to_launchd)
        print(
            f"NEUTRALISED: EndpointSecurity boot task (ADR 0015): RequireSuccess=false "
            f"in {out} ({count} slice(s))"
        )
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.neutralise_image",
        description="Copy a root image with launchd's EndpointSecurity boot task neutralised "
        "(ADR 0015); the source is not touched.",
    )
    parser.add_argument("--image", type=Path, required=True, help="the root image to copy")
    parser.add_argument("--out", type=Path, required=True, help="the image to write (new name)")
    args = parser.parse_args(argv)
    try:
        neutralise_image(args.image, args.out)
    except (BuildError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
