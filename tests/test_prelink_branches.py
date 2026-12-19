"""Tests for the direct-branch relocation of :mod:`tools.prelink.emit`.

The fixtures are synthetic: :func:`prelink_fixtures.branch_scene` places real ``B``/``BL``/``ADRP``
encodings in a module's ``__TEXT_EXEC,__text`` (a ``bl`` to the collection kernel's
``_kernel_alpha``, a ``bl`` to another module of the closure, a ``b`` to a kernel address no
symbol starts at, a ``bl`` into a module outside the closure, an ``adrp`` out of and into the
closure) and one ``bl``-looking word in a non-instruction ``__data`` section.  The decoder used to
check the emitted words is written here on purpose, independent of the tool's own.
"""

from __future__ import annotations

import importlib
import json
import struct
from dataclasses import replace
from pathlib import Path

import pytest
from prelink_fixtures import (
    KERNEL_CODE,
    MODULE_LAYOUT,
    NATIVE_BASE,
    NATIVE_SYMBOLS,
    branch_scene,
    branch_words,
    module_address,
    nat_kernel,
    scene,
)

from tools.prelink.__main__ import build_parser, main
from tools.prelink.closure import resolve_closure
from tools.prelink.emit import emit
from tools.prelink.errors import EmissionError, PlacementError, SymbolError
from tools.prelink.layout import choose_placement
from tools.prelink.macho import MachO
from tools.prelink.metadata import collection_info, prelink_entries

ALPHA_TEXT = "com.example.alpha"
NATIVE_ALPHA = NATIVE_BASE + 0x8000 + 0x10


def _branch_target(word: int, pc: int) -> int:
    """An independent B/BL decoder: the signed imm26 scaled by 4 from ``pc``."""
    assert (word & 0x7C000000) == 0x14000000, f"{word:#010x} is not a B/BL"
    imm = word & 0x3FFFFFF
    if imm & (1 << 25):
        imm -= 1 << 26
    return pc + imm * 4


def _prepare(built, root: str = "com.example.beta"):
    kernel = MachO(built.kernel)
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), (root,), collection_image
    )
    placement = choose_placement(kernel, closure)
    return built, kernel, collection_image, closure, placement


def _offsets(built) -> dict[str, int]:
    """Byte offsets of the branch words in alpha's __text, as the fixture laid them out."""
    return built.addresses["branch_offsets"]


def _collection_word(built, module: str, segment: str, offset: int) -> int:
    """The word at ``offset`` of a module segment, read straight from the collection file."""
    start = MODULE_LAYOUT[module][segment] + offset
    return struct.unpack_from("<I", built.collection, start)[0]


def _emitted_word(image: MachO, address: int) -> int:
    return struct.unpack("<I", image.read(address, 4))[0]


def test_a_bl_to_the_kernel_is_relocated_to_the_native_symbol() -> None:
    built = branch_scene(non_symbol=False)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["kernel_bl"])
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["kernel_bl"])
    assert _branch_target(original, site) == KERNEL_CODE + 0x08  # the collection's _kernel_alpha
    new_pc = site + placement.delta
    word = _emitted_word(image, new_pc)
    assert word & 0xFC000000 == original & 0xFC000000 == 0x94000000  # still a BL
    assert _branch_target(word, new_pc) == NATIVE_ALPHA
    branches = emission.report["branches"]
    assert branches["relocated"] == 1
    assert branches["distinct_targets"] == 1
    assert branches["unresolved"] == []
    assert branches["other_kext"] == 1


def test_a_bl_between_two_modules_of_the_closure_is_unchanged() -> None:
    built = branch_scene(non_symbol=False)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["closure_bl"])
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["closure_bl"])
    word = _emitted_word(image, site + placement.delta)
    assert word == original  # the rigid move keeps it correct, so the tool leaves it alone
    assert _branch_target(word, site + placement.delta) == (
        module_address("com.example.beta", "__TEXT_EXEC", 0x18) + placement.delta
    )
    assert emission.report["branches"]["relocated"] == 1  # only the kernel bl


def test_a_b_to_a_non_symbol_kernel_address_is_refused_then_listed() -> None:
    built = branch_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match="do not resolve"):
        emit(kernel, collection_image, closure, placement)

    emission = emit(kernel, collection_image, closure, placement, allow_missing=True)
    image = MachO(emission.image)
    branches = emission.report["branches"]
    assert branches["relocated"] == 1
    assert len(branches["unresolved"]) == 1
    record = branches["unresolved"][0]
    assert record["kind"] == "branch"
    assert record["module"] == ALPHA_TEXT
    assert record["target"] == f"{KERNEL_CODE:#x}"
    assert record["reason"] == "no kernel symbol starts at the target"
    assert record["names"] == []
    site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["non_symbol_b"])
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["non_symbol_b"])
    assert _branch_target(original, site) == KERNEL_CODE
    assert _emitted_word(image, site + placement.delta) == original  # left unchanged


def test_a_bl_into_a_module_outside_the_closure_is_left_and_warned() -> None:
    built = branch_scene(non_symbol=False)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    assert "com.example.gamma" not in emission.report["closure"]["components"]
    site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["other_kext_bl"])
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["other_kext_bl"])
    assert _branch_target(original, site) == module_address(
        "com.example.gamma", "__TEXT_EXEC", 0x20
    )
    assert _emitted_word(image, site + placement.delta) == original  # left unchanged
    branches = emission.report["branches"]
    assert branches["other_kext"] == 1
    assert branches["relocated"] == 1
    assert any(
        "outside the closure and the kernel" in warning for warning in emission.report["warnings"]
    )


def test_a_bl_looking_word_in_a_data_section_is_untouched() -> None:
    built = branch_scene(non_symbol=False)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    site = module_address(ALPHA_TEXT, "__DATA", 0)
    original = _collection_word(built, ALPHA_TEXT, "__DATA", 0)
    assert original & 0x7C000000 == 0x14000000  # it looks exactly like a bl to the kernel
    assert _emitted_word(image, site + placement.delta) == original
    # Only the kernel bl was relocated; the data word is neither relocated nor reported.
    assert emission.report["branches"]["relocated"] == 1
    assert emission.report["branches"]["unresolved"] == []


def test_a_branch_whose_new_target_is_out_of_b_bl_range_is_refused() -> None:
    far = NATIVE_BASE + 0x8000 + 0x10 + 0x10000000  # 256 MiB away from the kernel's text
    symbols = tuple(
        (name, far if name == "_kernel_alpha" else value, section, external)
        for name, value, section, external in NATIVE_SYMBOLS
    )
    built = replace(branch_scene(non_symbol=False), kernel=nat_kernel(symbols=symbols))
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises((PlacementError, EmissionError), match="does not fit the signed 26-bit"):
        emit(kernel, collection_image, closure, placement)


def test_the_report_keys_and_the_command_line_summary(tmp_path: Path, capsys) -> None:
    built = branch_scene()
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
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
            "--allow-missing",
        ]
    )

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    assert set(report["branches"]) == {
        "relocated",
        "distinct_targets",
        "unresolved",
        "other_kext",
        "data_words",
        "adrp_outside",
    }
    branches = report["branches"]
    assert branches["relocated"] == 1
    assert branches["distinct_targets"] == 1
    assert branches["other_kext"] == 1
    assert branches["data_words"] == []
    assert len(branches["unresolved"]) == 1
    # The adrp to the kernel's page is outside the closure; the one to the module's own page is not.
    assert branches["adrp_outside"]["count"] == 1
    adrp_site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["adrp_outside"])
    assert branches["adrp_outside"]["sites"] == [f"{adrp_site:#x}"]
    printed = capsys.readouterr().out
    assert "branches relocated: 1" in printed


def test_a_closure_without_kernel_branches_emits_byte_identical_output(monkeypatch) -> None:
    emit_module = importlib.import_module("tools.prelink.emit")

    built = scene()  # no instruction-flagged sections, like every existing fixture
    _built, kernel, collection_image, closure, placement = _prepare(built)

    real = emit(kernel, collection_image, closure, placement)
    assert real.report["branches"]["relocated"] == 0
    assert real.report["branches"]["adrp_outside"]["count"] == 0

    monkeypatch.setattr(
        emit_module, "_rewrite_branches", lambda *args, **kwargs: emit_module._BranchBook()
    )
    baseline = emit(kernel, collection_image, closure, placement)
    assert baseline.image == real.image  # the branch step changed not one byte


def test_in_closure_branches_leave_the_emitted_code_byte_for_byte() -> None:
    text_words, data_words, _offsets_built = branch_words(
        kernel_branch=False, non_symbol=False, other_kext=False, adrp_outside=False
    )
    built = scene(
        modules=("com.example.alpha", "com.example.beta", "com.example.gamma"),
        text_words=text_words,
        data_words=data_words,
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    assert emission.report["branches"]["relocated"] == 0
    assert emission.report["branches"]["adrp_outside"]["count"] == 0
    for component in closure.components:
        segment = component.image.segment("__TEXT_EXEC")
        source = built.collection[segment.file_offset : segment.file_offset + segment.file_size]
        assert image.read(placement.translate(segment.address), segment.file_size) == source


def _mid_symbol_scene():
    """A scene whose only branch word is a ``bl`` into the middle of a kernel symbol."""
    return branch_scene(
        kernel_branch=False,
        closure_branch=False,
        non_symbol=False,
        other_kext=False,
        adrp_outside=False,
        adrp_inside=False,
        mid_symbol=True,
    )


def _mid_symbol_site(built) -> int:
    """The collection address of the ``mid_symbol`` word of alpha's ``__text``."""
    return module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["mid_symbol"])


def _branch_book(built, *, data_words=()):
    """Run the branch scan alone, the way ``emit`` runs it, and return its book."""
    emit_module = importlib.import_module("tools.prelink.emit")
    _built, kernel, collection_image, closure, placement = _prepare(built)
    blobs = emit_module._copy_segments(collection_image, placement)
    owners = emit_module._Owners(closure)
    kernel_image = emit_module._collection_kernel_image(collection_image)
    kernel_spans = emit_module._SpanIndex(
        (segment.address, segment.end) for segment in kernel_image.segments if segment.mapped
    )
    return emit_module._rewrite_branches(
        closure,
        placement,
        owners,
        kernel_spans,
        emit_module.SymbolTable(kernel_image),
        emit_module.SymbolTable(kernel),
        blobs,
        data_words=data_words,
    )


def test_a_branch_into_the_middle_of_a_kernel_symbol_is_refused() -> None:
    built = _mid_symbol_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = _mid_symbol_site(built)
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["mid_symbol"])
    assert _branch_target(original, site) == KERNEL_CODE + 0x10  # inside _kernel_alpha

    with pytest.raises(SymbolError, match="will not guess a name"):
        emit(kernel, collection_image, closure, placement)


def test_a_listed_data_word_is_copied_unchanged_and_reported() -> None:
    built = _mid_symbol_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = _mid_symbol_site(built)
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["mid_symbol"])
    assert original & 0x7C000000 == 0x14000000  # it carries the B/BL bits

    emission = emit(kernel, collection_image, closure, placement, data_words=(site,))
    image = MachO(emission.image)

    assert _emitted_word(image, site + placement.delta) == original  # byte for byte unchanged
    branches = emission.report["branches"]
    assert branches["relocated"] == 0
    assert branches["unresolved"] == []
    assert branches["other_kext"] == 0
    assert branches["data_words"] == [
        {"site": f"{site:#x}", "module": ALPHA_TEXT, "word": f"0x{original:08x}"}
    ]


def test_a_data_word_whose_target_is_in_the_closure_is_not_counted_as_inside() -> None:
    built = branch_scene(
        kernel_branch=False,
        non_symbol=False,
        other_kext=False,
        adrp_outside=False,
        adrp_inside=False,
        closure_branch=True,
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["closure_bl"])
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["closure_bl"])
    assert _branch_target(original, site) == module_address(
        "com.example.beta", "__TEXT_EXEC", 0x18
    )  # a target inside the closure

    emission = emit(kernel, collection_image, closure, placement, data_words=(site,))
    image = MachO(emission.image)

    assert _emitted_word(image, site + placement.delta) == original
    branches = emission.report["branches"]
    assert branches["relocated"] == 0
    assert branches["data_words"] == [
        {"site": f"{site:#x}", "module": ALPHA_TEXT, "word": f"0x{original:08x}"}
    ]
    # emit read the image back and the in-closure count still matched; the scan alone counts
    # the listed word in no bucket at all:
    book = _branch_book(built, data_words=(site,))
    assert book.inside == 0
    assert book.relocated == []
    assert book.unresolved == []
    assert book.other_kext == 0
    assert len(book.data_words) == 1


def test_an_unaligned_data_word_is_refused() -> None:
    built = _mid_symbol_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = _mid_symbol_site(built)

    with pytest.raises(EmissionError, match=f"data word {site + 2:#x} is not 4-byte aligned"):
        emit(kernel, collection_image, closure, placement, data_words=(site + 2,))


def test_a_data_word_outside_the_closure_code_sections_is_refused() -> None:
    built = branch_scene(non_symbol=False)
    _built, kernel, collection_image, closure, placement = _prepare(built)
    # The bl-looking word of alpha's __DATA,__data: a real data word, but a section the branch
    # scan never reads, so listing it is a mistake.
    site = module_address(ALPHA_TEXT, "__DATA", 0)

    with pytest.raises(
        EmissionError, match=f"data word {site:#x} is not a word of an instruction section"
    ):
        emit(kernel, collection_image, closure, placement, data_words=(site,))


def test_a_data_word_that_is_not_a_branch_word_is_refused() -> None:
    built = branch_scene(
        kernel_branch=False,
        closure_branch=False,
        non_symbol=False,
        other_kext=False,
        adrp_outside=True,
        adrp_inside=False,
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)
    # The only instruction word left is the adrp, which does not carry the B/BL bits.
    site = module_address(ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["adrp_outside"])

    with pytest.raises(EmissionError, match="does not carry the B/BL bits"):
        emit(kernel, collection_image, closure, placement, data_words=(site,))


def test_a_data_word_listed_twice_is_refused() -> None:
    built = _mid_symbol_scene()
    _built, kernel, collection_image, closure, placement = _prepare(built)
    site = _mid_symbol_site(built)

    with pytest.raises(EmissionError, match=f"data word {site:#x} is listed 2 times"):
        emit(kernel, collection_image, closure, placement, data_words=(site, site))


def test_the_command_line_accepts_a_repeated_data_word() -> None:
    parser = build_parser()
    args = parser.parse_args(
        [
            "--kernel",
            "kernel.padded",
            "--collection",
            "kc.bin",
            "--root",
            "com.example.beta",
            "--output",
            "out/kernel.prelinked",
            "--data-word",
            "0xfffffe0007f99558",
            "--data-word",
            "4294967296",
        ]
    )
    assert args.data_word == [0xFFFFFE0007F99558, 0x100000000]  # hex and decimal both parse


def test_the_command_line_data_word_reaches_the_report(tmp_path: Path) -> None:
    built = _mid_symbol_scene()
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    output = tmp_path / "kernel.prelinked"
    site = _mid_symbol_site(built)
    original = _collection_word(built, ALPHA_TEXT, "__TEXT_EXEC", _offsets(built)["mid_symbol"])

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
            "--data-word",
            f"{site:#x}",
        ]
    )

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    assert report["branches"]["data_words"] == [
        {"site": f"{site:#x}", "module": ALPHA_TEXT, "word": f"0x{original:08x}"}
    ]
