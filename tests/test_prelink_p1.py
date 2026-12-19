"""Tests for the three abilities ADR 0023's phase P1 adds to :mod:`tools.prelink.emit`.

* the FIPS re-seal (``--fips-reseal``): HMAC-SHA256, keyed with one zero byte, over the final
  emitted bytes of corecrypto's ``__TEXT_EXEC,__text``, written over its ``__TEXT,__fips_hmacs``;
* ``--rebind MODULE:OLD=NEW``: the one pointer site of ``MODULE`` that names the kernel symbol
  ``OLD`` bound to the kernel symbol ``NEW``;
* ``--allow-interior-pointers``: a pointer fixup whose target lies strictly inside a kernel
  symbol bound to the symbol's address plus the delta (branches keep requiring an exact symbol).

The fixtures are synthetic: :func:`prelink_fixtures.scene` builds a ``com.apple.kec.corecrypto``
module whose ``__TEXT`` carries an extra ``__fips_hmacs`` section, and the HMAC checks here
recompute it with the :mod:`hmac` module on their own, over the emitted image.
"""

from __future__ import annotations

import hashlib
import hmac
import json
import struct
from pathlib import Path

import pytest
from prelink_fixtures import (
    CORECRYPTO_IDENTIFIER,
    KERNEL_CODE,
    KERNEL_SYMBOLS,
    MODULE_LAYOUT,
    MODULE_SIZE,
    NATIVE_BASE,
    NOP,
    Site,
    branch_scene,
    encode_bl,
    module_address,
    scene,
)

from tools.prelink.__main__ import build_parser, main
from tools.prelink.closure import resolve_closure
from tools.prelink.emit import emit
from tools.prelink.errors import EmissionError, SymbolError
from tools.prelink.layout import choose_placement
from tools.prelink.macho import MachO
from tools.prelink.metadata import collection_info, prelink_entries

CORECRYPTO = CORECRYPTO_IDENTIFIER
# Where the fixture's __fips_hmacs section sits inside corecrypto's __TEXT, past its load
# commands (32 + 5*72 + 6*80 = 0x3c8 bytes of them with the extra section).
FIPS_OFFSET = 0x400
FIPS_SIZE = 0x20
SENTINEL = bytes(range(0xA0, 0xC0))  # the seal the "collection builder" left in __fips_hmacs
NATIVE_ALPHA = NATIVE_BASE + 0x8000 + 0x10
NATIVE_GAMMA = NATIVE_BASE + 0xC000


def _prepare(built, root: str = "com.example.beta"):
    kernel = MachO(built.kernel)
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), (root,), collection_image
    )
    placement = choose_placement(kernel, closure)
    return built, kernel, collection_image, closure, placement


def _fips_scene(*, fips_section: bool = True):
    """A scene whose closure is corecrypto alone, with a kernel-bound bl in its __text.

    The bl is relocated by the branch scan, so the emitted ``__text`` differs from the
    collection's: a seal computed over the original bytes would not match.  The __fips_hmacs
    section is declared through ``extra_sections`` and pre-filled with :data:`SENTINEL`.
    """
    base = module_address(CORECRYPTO, "__TEXT_EXEC", 0)
    words = [encode_bl(base, KERNEL_CODE + 0x08), NOP, NOP, NOP]
    extra = (
        {CORECRYPTO: {"__TEXT": [("__fips_hmacs", FIPS_OFFSET, FIPS_SIZE)]}}
        if fips_section
        else None
    )
    built = scene(
        modules=(CORECRYPTO,),
        sites=(Site(CORECRYPTO, "__DATA_CONST", 0x08, KERNEL_CODE + 0x08),),
        text_words={CORECRYPTO: words},
        extra_sections=extra,
    )
    data = bytearray(built.collection)
    if fips_section:
        start = MODULE_LAYOUT[CORECRYPTO]["__TEXT"] + FIPS_OFFSET
        data[start : start + FIPS_SIZE] = SENTINEL
    return built.with_collection(bytes(data))


# -- the FIPS re-seal ------------------------------------------------------------------------------


def test_fips_reseal_writes_the_hmac_of_the_emitted_text_over_the_old_seal() -> None:
    built = _fips_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built, root=CORECRYPTO)

    emission = emit(kernel, collection_image, closure, placement, fips_reseal=True)
    image = MachO(emission.image)

    record = emission.report["fips_reseal"]
    assert record["module"] == CORECRYPTO
    assert record["hashed_section"] == "__TEXT_EXEC,__text"
    assert record["hmac_section"] == "__TEXT,__fips_hmacs"
    text_address = module_address(CORECRYPTO, "__TEXT_EXEC", 0) + placement.delta
    assert record["hashed_address"] == f"{text_address:#x}"
    assert record["hashed_size"] == MODULE_SIZE["__TEXT_EXEC"]
    assert int(record["hmac_address"], 16) == (
        module_address(CORECRYPTO, "__TEXT", FIPS_OFFSET) + placement.delta
    )
    # The independent check: recompute the HMAC over the emitted section, with hmac on its own.
    emitted = image.read(text_address, record["hashed_size"])
    mac = hmac.new(b"\x00", emitted, hashlib.sha256).digest()
    assert image.read(int(record["hmac_address"], 16), FIPS_SIZE) == mac
    assert record["new"] == mac.hex()
    assert record["old"] == SENTINEL.hex()
    # The hashed range is the emitted one, not the collection's: the relocated bl changed it.
    start = MODULE_LAYOUT[CORECRYPTO]["__TEXT_EXEC"]
    original = built.collection[start : start + MODULE_SIZE["__TEXT_EXEC"]]
    assert image.read(text_address, record["hashed_size"]) != original
    assert mac != hmac.new(b"\x00", original, hashlib.sha256).digest()


def test_without_fips_reseal_the_seal_is_untouched_and_unreported() -> None:
    built = _fips_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built, root=CORECRYPTO)

    emission = emit(kernel, collection_image, closure, placement)

    assert "fips_reseal" not in emission.report
    image = MachO(emission.image)
    hmac_address = module_address(CORECRYPTO, "__TEXT", FIPS_OFFSET) + placement.delta
    assert image.read(hmac_address, FIPS_SIZE) == SENTINEL


def test_fips_reseal_without_the_fips_hmacs_section_is_an_error_naming_it() -> None:
    built = _fips_scene(fips_section=False)
    _built, kernel, collection_image, closure, placement = _prepare(built, root=CORECRYPTO)

    with pytest.raises(EmissionError, match=r"0 __TEXT,__fips_hmacs sections"):
        emit(kernel, collection_image, closure, placement, fips_reseal=True)


def test_fips_reseal_without_corecrypto_in_the_closure_records_none() -> None:
    built = scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement, fips_reseal=True)

    assert emission.report["fips_reseal"] is None


# -- the per-kext slot rebind ----------------------------------------------------------------------


def test_a_rebind_moves_the_one_matching_site_to_the_new_symbol() -> None:
    built = scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = module_address("com.example.beta", "__DATA_CONST", 0x08)

    emission = emit(
        kernel,
        collection_image,
        closure,
        placement,
        rebinds=(("com.example.beta", "_kernel_alpha", "_kernel_gamma"),),
    )
    image = MachO(emission.image)

    assert emission.report["rebinds"] == [
        {
            "module": "com.example.beta",
            "site": f"{site:#x}",
            "old": "_kernel_alpha",
            "new": "_kernel_gamma",
            "target": f"{NATIVE_GAMMA:#x}",
        }
    ]
    assert struct.unpack("<Q", image.read(site + placement.delta, 8))[0] == NATIVE_GAMMA
    # The other beta site, which names _kernel_beta, keeps its own binding.
    other = module_address("com.example.beta", "__DATA", 0x100)
    assert (
        struct.unpack("<Q", image.read(other + placement.delta, 8))[0]
        == NATIVE_BASE + 0x8000 + 0x40
    )


def test_a_rebind_with_no_matching_site_is_refused_naming_the_count() -> None:
    built = scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match=r"0 binding site\(s\) of com\.example\.alpha"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            rebinds=(("com.example.alpha", "_kernel_alpha", "_kernel_gamma"),),
        )


def test_a_rebind_with_two_matching_sites_is_refused_naming_the_count() -> None:
    built = scene(
        sites=(
            Site("com.example.beta", "__DATA_CONST", 0x08, KERNEL_CODE + 0x08),
            Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x08),
        )
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match=r"2 binding site\(s\) of com\.example\.beta"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            rebinds=(("com.example.beta", "_kernel_alpha", "_kernel_gamma"),),
        )


def test_a_rebind_to_a_name_the_kernel_does_not_export_is_refused() -> None:
    built = scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match="does not export _no_such_symbol"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            rebinds=(("com.example.beta", "_kernel_alpha", "_no_such_symbol"),),
        )


# -- interior pointer targets ----------------------------------------------------------------------


def test_an_interior_pointer_is_refused_without_the_option() -> None:
    built = scene(sites=(Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x20),))
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match="inside the kernel symbol _kernel_alpha"):
        emit(kernel, collection_image, closure, placement)


def test_an_interior_pointer_binds_to_symbol_plus_delta_with_the_option() -> None:
    built = scene(sites=(Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x20),))
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = module_address("com.example.beta", "__DATA", 0x100)

    emission = emit(kernel, collection_image, closure, placement, allow_interior_pointers=True)
    image = MachO(emission.image)

    assert emission.report["interior_pointers"] == [
        {
            "module": "com.example.beta",
            "site": f"{site:#x}",
            "symbol": "_kernel_alpha",
            "delta": 0x18,
        }
    ]
    assert emission.report["unresolved"] == {"count": 0, "names": [], "sites": []}
    assert struct.unpack("<Q", image.read(site + placement.delta, 8))[0] == NATIVE_ALPHA + 0x18


def test_an_interior_pointer_to_a_symbol_the_kernel_does_not_export_is_unresolved() -> None:
    missing = KERNEL_SYMBOLS + (("_kernel_missing", KERNEL_CODE + 0x80, 2),)
    built = scene(
        kernel_symbols=missing,
        sites=(Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x90),),
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = module_address("com.example.beta", "__DATA", 0x100)

    with pytest.raises(SymbolError, match="do not resolve"):
        emit(kernel, collection_image, closure, placement, allow_interior_pointers=True)

    emission = emit(
        kernel,
        collection_image,
        closure,
        placement,
        allow_interior_pointers=True,
        allow_missing=True,
    )
    assert emission.report["interior_pointers"] == []
    assert emission.report["unresolved"]["names"] == ["_kernel_missing"]
    # The site keeps the address it named in the collection.
    assert (
        struct.unpack("<Q", MachO(emission.image).read(site + placement.delta, 8))[0]
        == KERNEL_CODE + 0x90
    )


def test_a_branch_into_the_middle_of_a_kernel_symbol_stays_refused_with_the_option() -> None:
    built = branch_scene(mid_symbol=True)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match="inside the kernel symbol _kernel_alpha"):
        emit(kernel, collection_image, closure, placement, allow_interior_pointers=True)


# -- the command line ------------------------------------------------------------------------------


def _write_inputs(tmp_path: Path, built) -> tuple[Path, Path]:
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    return kernel_path, collection_path


def test_the_command_line_takes_the_rebind_and_interior_options(tmp_path: Path) -> None:
    built = scene(
        sites=(
            Site("com.example.beta", "__DATA_CONST", 0x08, KERNEL_CODE + 0x08),
            Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x20),
        )
    )
    kernel_path, collection_path = _write_inputs(tmp_path, built)
    output = tmp_path / "kernel.prelinked"

    status = main(
        [
            "--kernel",
            str(kernel_path),
            "--collection",
            str(collection_path),
            "--root",
            "com.example.beta",
            "--output",
            str(output),
            "--rebind",
            "com.example.beta:_kernel_alpha=_kernel_gamma",
            "--allow-interior-pointers",
        ]
    )

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    assert report["rebinds"] == [
        {
            "module": "com.example.beta",
            "site": f"{module_address('com.example.beta', '__DATA_CONST', 0x08):#x}",
            "old": "_kernel_alpha",
            "new": "_kernel_gamma",
            "target": f"{NATIVE_GAMMA:#x}",
        }
    ]
    assert report["interior_pointers"][0]["symbol"] == "_kernel_alpha"
    assert report["interior_pointers"][0]["delta"] == 0x18


def test_the_command_line_fips_reseal_reaches_the_report(tmp_path: Path) -> None:
    built = _fips_scene()
    kernel_path, collection_path = _write_inputs(tmp_path, built)
    output = tmp_path / "kernel.prelinked"

    status = main(
        [
            "--kernel",
            str(kernel_path),
            "--collection",
            str(collection_path),
            "--root",
            CORECRYPTO,
            "--output",
            str(output),
            "--fips-reseal",
        ]
    )

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    record = report["fips_reseal"]
    image = MachO(output.read_bytes())
    hashed = image.read(int(record["hashed_address"], 16), record["hashed_size"])
    mac = hmac.new(b"\x00", hashed, hashlib.sha256).digest()
    assert image.read(int(record["hmac_address"], 16), FIPS_SIZE) == mac
    assert record["new"] == mac.hex()
    assert record["old"] == SENTINEL.hex()


def test_the_command_line_rebind_parses_module_old_new() -> None:
    parser = build_parser()
    args = parser.parse_args(
        [
            "--kernel",
            "k",
            "--collection",
            "c",
            "--root",
            "r",
            "--output",
            "o",
            "--rebind",
            "com.apple.security.sandbox:_sysctlbyname=_k27_sandbox_sysctlbyname",
            "--rebind",
            "com.apple.driver.AppleMobileFileIntegrity:_PAGE_SHIFT_CONST=_k27_amfi_page_shift",
        ]
    )
    assert args.rebind == [
        ("com.apple.security.sandbox", "_sysctlbyname", "_k27_sandbox_sysctlbyname"),
        ("com.apple.driver.AppleMobileFileIntegrity", "_PAGE_SHIFT_CONST", "_k27_amfi_page_shift"),
    ]
    assert args.allow_interior_pointers is False
    assert args.fips_reseal is False


def test_a_malformed_rebind_argument_is_a_command_line_error(capsys) -> None:
    with pytest.raises(SystemExit) as exited:
        build_parser().parse_args(
            [
                "--kernel",
                "k",
                "--collection",
                "c",
                "--root",
                "r",
                "--output",
                "o",
                "--rebind",
                "com.example.beta:_kernel_alpha",
            ]
        )

    assert exited.value.code == 2
    assert "MODULE:OLD=NEW" in capsys.readouterr().err
