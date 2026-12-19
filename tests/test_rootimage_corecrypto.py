"""``tools.rootimage.corecrypto``: the six sections go back, the rest of the cache stays."""

from __future__ import annotations

from pathlib import Path

import pytest

from tests.test_pacstrip_cache import write_cache
from tools.pacstrip.cache import CacheError
from tools.rootimage.corecrypto import main, restore_corecrypto
from tools.rootimage.fingerprint import core_crypto_sections

CORE = "/usr/lib/system/libcorecrypto.dylib"
OTHER = "/usr/lib/system/libsystem_m.dylib"


def test_restored_sections_match_the_pristine_cache_and_nothing_else_moves(tmp_path: Path) -> None:
    pristine = write_cache(
        tmp_path / "pristine", [(CORE, [0xD65F0FFF, 0x1F2003D5], None), (OTHER, [0xD65F0FFF], None)]
    )
    target = write_cache(
        tmp_path / "target", [(CORE, [0xD65F03C0, 0x1F2003D5], None), (OTHER, [0xD65F03C0], None)]
    )
    before = {path.name: path.read_bytes() for path in target.iterdir()}
    restored = restore_corecrypto(pristine, target)
    assert [size for _label, size in restored] == [8]
    assert core_crypto_sections(target)[0].data == core_crypto_sections(pristine)[0].data
    after = {path.name: path.read_bytes() for path in target.iterdir()}
    assert all(len(after[name]) == len(before[name]) for name in before)
    # the other image keeps its rewritten word: exactly the corecrypto bytes differ
    differing = [
        index
        for name in before
        for index, (a, b) in enumerate(zip(before[name], after[name], strict=True))
        if a != b
    ]
    assert 0 < len(differing) <= 4


def test_a_cache_laid_out_differently_is_refused(tmp_path: Path) -> None:
    pristine = write_cache(tmp_path / "pristine", [(CORE, [0xD65F0FFF], None)])
    target = write_cache(tmp_path / "target", [(CORE, [0xD65F03C0, 0xD65F03C0], None)])
    with pytest.raises(CacheError, match="laid out differently"):
        restore_corecrypto(pristine, target)


def test_cli_exit_status(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    pristine = write_cache(tmp_path / "pristine", [(CORE, [0xD65F0FFF], None)])
    target = write_cache(tmp_path / "target", [(CORE, [0xD65F03C0], None)])
    assert main(["--pristine", str(pristine), "--target", str(target)]) == 0
    assert "restored" in capsys.readouterr().out
    empty = write_cache(tmp_path / "empty", [(OTHER, [0xD65F03C0], None)])
    assert main(["--pristine", str(empty), "--target", str(empty)]) == 1
