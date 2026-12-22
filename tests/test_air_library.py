"""Where the Metal plug-in finds libdtv-air.dylib: tools/gpu/metal/air_library.h, on the host.

WindowServer's Sandbox profile lets it map code from /Library/GPUBundles and not from
/usr/local/lib (ADR 0023), so the library goes inside the plug-in's bundle; the older place is
the answer when the bundle has none.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

HEADERS = Path(__file__).resolve().parents[1] / "tools" / "gpu" / "metal"
OLD = "/usr/local/lib/libdtv-air.dylib"
HARNESS = """
#define _GNU_SOURCE
#include "air_library.h"
int main(int argc, char **argv) {
	char path[256] = "";
	const char *plugin = argc > 1 && strcmp(argv[1], "-") != 0 ? argv[1] : NULL;
	if (argc > 1)
		puts(dtv_air_library_beside(plugin, path, sizeof(path)));
	else
		puts(dtv_air_library(path, sizeof(path)));
	return 0;
}
"""


@pytest.fixture
def bundle(tmp_path: Path) -> Path:
    compiler = shutil.which("clang") or shutil.which("cc")
    if compiler is None:
        pytest.skip("no C compiler")
    macos = tmp_path / "Dtv Metal.bundle" / "Contents" / "MacOS"
    macos.mkdir(parents=True)
    source = tmp_path / "harness.c"
    source.write_text(HARNESS, encoding="utf-8")
    subprocess.run(
        [compiler, "-Wall", "-Wextra", "-Werror", "-I", str(HEADERS), str(source)]
        + ["-o", str(macos / "DtvMetal"), "-ldl"],
        check=True,
    )
    return macos.parent


def answer(bundle: Path, *arguments: str) -> str:
    run = subprocess.run(
        [str(bundle / "MacOS" / "DtvMetal"), *arguments], capture_output=True, text=True, check=True
    )
    return run.stdout.strip()


def test_the_library_of_the_bundle_comes_first(bundle: Path) -> None:
    assert answer(bundle) == OLD
    library = bundle / "Frameworks" / "libdtv-air.dylib"
    library.parent.mkdir()
    library.write_bytes(b"")
    # The program's own address says where it is, as the plug-in's does.
    assert Path(answer(bundle)).resolve() == library.resolve()
    assert answer(bundle, str(bundle / "MacOS" / "DtvMetal")) == str(library)


def test_any_other_place_answers_the_old_path(bundle: Path) -> None:
    (bundle / "Frameworks").mkdir()
    (bundle / "Frameworks" / "libdtv-air.dylib").write_bytes(b"")
    assert answer(bundle, "-") == OLD
    assert answer(bundle, "/usr/local/lib/DtvMetal") == OLD
    # A path that does not fit is not cut: the old place.
    assert answer(bundle, "/" + "a" * 300 + "/Contents/MacOS/DtvMetal") == OLD
