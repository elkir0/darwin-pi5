"""Put Apple's own corecrypto code back into a rewritten dyld shared cache.

``tools.pacstrip.cache`` rewrites every instruction section of a cache so that it runs without
pointer authentication.  ``cc_fips_test`` (the ``fips`` boot task) hashes the code of the module it
tests and compares it with the value sealed in the library: a rewritten ``libcorecrypto`` has
another MAC and the task exits 230 (``docs/research/2026-12-10-m2r-review.md``, F3/F4: rewritten
``f3-control`` fails, pristine ``f3-trial`` passes).  So the six instruction sections of the three
corecrypto images (``libcorecrypto``, ``_noasm``, ``_trace``: ``__text`` and ``__auth_stubs``) keep
Apple's bytes, and the kernel's EL0 fallback (patches 0084 and following) runs the PAC
instructions they still hold.

    python -m tools.rootimage.corecrypto --pristine DIR --target DIR

``DIR`` holds ``dyld_shared_cache_*`` files; the target is the rewritten copy of the same cache
(a rewrite never changes a size or an offset).  Exit 0 and the digests on success; the image
fingerprint (``python -m tools.rootimage.fingerprint``) is what tells the result afterwards.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from tools.pacstrip.cache import CacheError, DyldCache, cache_files


def restore_corecrypto(pristine: Path, target: Path) -> list[tuple[str, int]]:
    """Copy the corecrypto instruction sections of ``pristine`` over those of ``target``.

    Returns ``(label, size)`` for each section restored.  Raises ``CacheError`` when the two
    directories do not describe the same cache layout.
    """
    main, subs = cache_files(pristine)
    files = {main.name: main, **{sub.name: sub for sub in subs}}
    cache = DyldCache(pristine)
    other = DyldCache(target)
    ours = {image.path: image for image in other.images()}
    restored: list[tuple[str, int]] = []
    for image in cache.images():
        if "corecrypto" not in image.path:
            continue
        twin = ours.get(image.path)
        if twin is None:
            raise CacheError(f"{target}: no image {image.path}")
        ranges = list(cache.code_ranges(image))
        twin_ranges = list(other.code_ranges(twin))
        if [(r.file, r.offset, r.size) for r in ranges] != [
            (r.file, r.offset, r.size) for r in twin_ranges
        ]:
            raise CacheError(f"{target}: {image.path} is laid out differently from {pristine}")
        for code in ranges:
            with files[code.file].open("rb") as source:
                source.seek(code.offset)
                data = source.read(code.size)
            with (target / code.file).open("r+b") as out:
                out.seek(code.offset)
                out.write(data)
            restored.append((code.label, code.size))
    return restored


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.corecrypto",
        description="Restore Apple's corecrypto code sections in a rewritten dyld shared cache.",
    )
    parser.add_argument("--pristine", type=Path, required=True, help="Apple's cache directory")
    parser.add_argument("--target", type=Path, required=True, help="the rewritten cache directory")
    args = parser.parse_args(argv)
    try:
        restored = restore_corecrypto(args.pristine, args.target)
    except (CacheError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    if not restored:
        print("error: no corecrypto image in the cache", file=sys.stderr)
        return 1
    for label, size in restored:
        print(f"restored {label} ({size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
