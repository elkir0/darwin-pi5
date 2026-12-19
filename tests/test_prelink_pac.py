"""Tests for :mod:`tools.prelink.pac` and the ``--rewrite-pac`` flag of the prelinker.

The fixtures are synthetic: :func:`prelink_fixtures.scene` builds the collection with real PAC
encodings in a module's ``__TEXT_EXEC,__text`` section (the module is arm64e).  The oracle for
what a word becomes is :func:`tools.pacstrip.rewrite.rewrite_word` itself: ``pacibsp``/``autibsp``
are HINT-space and execute as NOP on the A76, so they are left alone; ``retab`` and ``braa`` are
rewritten; an ``ldraa`` whose offset does not fit a ``ldur`` is a leftover.  No Apple binary enters
this test.
"""

from __future__ import annotations

import json
import struct
from pathlib import Path

import pytest
from prelink_fixtures import MODULE_LAYOUT, MODULE_SIZE, module_address, scene

from tools.pacstrip.rewrite import Category, classify_word, rewrite_word
from tools.prelink.__main__ import main
from tools.prelink.closure import resolve_closure
from tools.prelink.emit import emit
from tools.prelink.errors import EmissionError, PrelinkError
from tools.prelink.layout import choose_placement
from tools.prelink.macho import MachO
from tools.prelink.metadata import collection_info, prelink_entries
from tools.prelink.pac import PacResult, rewrite_closure_pac

PACIBSP = 0xD503237F  # hint 0x1b: NOP on the A76, left alone
RETAB = 0xD65F0FFF  # -> ret (0xD65F03C0)
AUTIBSP = 0xD50323DF  # hint 0x1f: NOP on the A76, left alone
BRAA_X16_X17 = 0xD71F0A11  # -> br x16 (0xD61F0200)
LDRAA_FAR = 0xF8300400  # ldraa x0, [x0, #-256]: no ldur equivalent, a leftover
WORDS = (PACIBSP, RETAB, AUTIBSP, BRAA_X16_X17, LDRAA_FAR)
TEXT_WORDS = {"com.example.alpha": WORDS, "com.example.beta": WORDS}


def _text_offset(module: str) -> int:
    """Collection file offset of the start of ``module``'s ``__text`` section."""
    return MODULE_LAYOUT[module]["__TEXT_EXEC"]


def _closure(collection_bytes: bytes, roots: tuple[str, ...] = ("com.example.beta",)):
    image = MachO(collection_bytes)
    return resolve_closure(prelink_entries(collection_info(image)), roots, image)


def _words_at(buffer: bytes | bytearray, module: str) -> list[int]:
    base = _text_offset(module)
    return list(struct.unpack_from(f"<{len(WORDS)}I", buffer, base))


def test_the_fixture_words_classify_as_the_rewriter_says() -> None:
    assert classify_word(PACIBSP) is Category.HINT_PAC
    assert classify_word(RETAB) is Category.RET
    assert classify_word(AUTIBSP) is Category.HINT_PAC
    assert classify_word(BRAA_X16_X17) is Category.BR
    assert classify_word(LDRAA_FAR) is Category.LDRAA_NO_EQUIV
    assert rewrite_word(RETAB)[0] == 0xD65F03C0
    assert rewrite_word(BRAA_X16_X17)[0] == 0xD61F0200


def test_rewrite_closure_pac_rewrites_the_placed_words_and_nothing_else() -> None:
    built = scene(text_words=TEXT_WORDS)
    closure = _closure(built.collection)

    patched, results = rewrite_closure_pac(built.collection, closure)

    original = built.collection
    assert isinstance(patched, bytearray)
    assert len(patched) == len(original)
    # Every placed word is what the rewriter's oracle says it becomes.
    for module in TEXT_WORDS:
        for index, word in enumerate(WORDS):
            offset = _text_offset(module) + 4 * index
            assert struct.unpack_from("<I", patched, offset)[0] == rewrite_word(word)[0]
    # Nothing else in the buffer changed, word for word outside the rewritten words.
    changed = {
        index
        for index in range(0, len(original), 4)
        if patched[index : index + 4] != original[index : index + 4]
    }
    expected = {
        _text_offset(module) + 4 * index
        for module in TEXT_WORDS
        for index, word in enumerate(WORDS)
        if rewrite_word(word)[0] != word
    }
    assert changed == expected
    # The collection's own first 64 KiB -- its header and load commands -- is intact.
    assert patched[:0x10000] == original[:0x10000]
    # One result per module of the closure, in order.
    assert [result.identifier for result in results] == list(closure.identifiers)
    for result in results:
        assert isinstance(result, PacResult)
        assert result.instructions == MODULE_SIZE["__TEXT_EXEC"] // 4
        assert result.words_changed == sum(1 for word in WORDS if rewrite_word(word)[0] != word)
        assert result.leftovers == 1  # the ldraa with no equivalent


def test_a_module_outside_the_closure_is_untouched_even_with_pac_words() -> None:
    built = scene(text_words=TEXT_WORDS)
    closure = _closure(built.collection, roots=("com.example.alpha",))
    assert closure.identifiers == ("com.example.alpha",)

    patched, results = rewrite_closure_pac(built.collection, closure)

    assert [result.identifier for result in results] == ["com.example.alpha"]
    assert _words_at(patched, "com.example.alpha") == [rewrite_word(word)[0] for word in WORDS]
    assert _words_at(patched, "com.example.beta") == list(WORDS)


def test_a_non_arm64e_module_is_refused() -> None:
    built = scene()  # the fixture modules are plain arm64, cpusubtype 0
    closure = _closure(built.collection)

    with pytest.raises(PrelinkError) as caught:
        rewrite_closure_pac(built.collection, closure)

    assert isinstance(caught.value, EmissionError)
    assert "com.example.alpha" in str(caught.value)
    assert "not arm64e" in str(caught.value)


def test_a_module_with_zero_instruction_sections_is_reported_not_refused() -> None:
    built = scene(text_words={"com.example.alpha": []})  # arm64e, no instruction-flagged section
    closure = _closure(built.collection, roots=("com.example.alpha",))

    patched, results = rewrite_closure_pac(built.collection, closure)

    assert len(results) == 1
    assert results[0] == PacResult(
        identifier="com.example.alpha", words_changed=0, instructions=0, leftovers=0
    )
    assert bytes(patched) == built.collection


def test_the_flag_end_to_end_rewrites_the_emitted_image_and_reports(tmp_path: Path, capsys) -> None:
    built = scene(text_words=TEXT_WORDS)
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    output = tmp_path / "out" / "kernel.prelinked"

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
            "--rewrite-pac",
        ]
    )

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    assert [entry["identifier"] for entry in report["pac"]] == [
        "com.example.alpha",
        "com.example.beta",
    ]
    for entry in report["pac"]:
        assert entry["words_changed"] == 2  # retab and braa; the hints and the ldraa stay
        assert entry["leftovers"] == 1
    # The emitted image carries the rewritten words in the placed segment.
    delta = int(report["placement"]["delta"], 16)
    image = MachO(output.read_bytes())
    for module in TEXT_WORDS:
        address = module_address(module, "__TEXT_EXEC", 0)
        for index, word in enumerate(WORDS):
            emitted = struct.unpack("<I", image.read(address + 4 * index + delta, 4))[0]
            assert emitted == rewrite_word(word)[0]
    printed = capsys.readouterr().out
    assert "PAC rewritten: 4 words in 2 modules" in printed


def test_the_flag_refuses_a_non_arm64e_module_end_to_end(tmp_path: Path, capsys) -> None:
    built = scene()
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
            "--rewrite-pac",
        ]
    )

    assert status == 1
    assert not output.exists()
    assert "not arm64e" in capsys.readouterr().err


def test_without_the_flag_the_output_is_byte_identical_and_has_no_pac_key(
    tmp_path: Path, capsys
) -> None:
    built = scene(text_words=TEXT_WORDS)
    kernel = MachO(built.kernel)
    collection = MachO(built.collection)
    closure = _closure(built.collection)
    placement = choose_placement(kernel, closure)
    reference = emit(kernel, collection, closure, placement)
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
        ]
    )

    assert status == 0
    assert output.read_bytes() == reference.image
    report = json.loads(output.with_suffix(".json").read_text())
    assert "pac" not in report
    assert "PAC rewritten" not in capsys.readouterr().out
    # The placed words keep their original encodings in the emitted image.
    delta = int(report["placement"]["delta"], 16)
    image = MachO(output.read_bytes())
    for module in TEXT_WORDS:
        address = module_address(module, "__TEXT_EXEC", 0)
        for index, word in enumerate(WORDS):
            emitted = struct.unpack("<I", image.read(address + 4 * index + delta, 4))[0]
            assert emitted == word
