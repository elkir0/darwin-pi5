"""Tests for ``tools.kexthdr``: vtables, the generated header, the root ABI check and ``check``.

Every collection, kernel and kext here is synthetic (:mod:`tests.kexthdr_fixtures`); the library
tests demangle through a fixed table, so only the command-line and compiler tests need ``c++filt``
or ``clang++`` and are skipped without them.
"""

from __future__ import annotations

import json
import shutil
import subprocess
from collections.abc import Iterable
from pathlib import Path

import pytest

from tests.kexthdr_fixtures import (
    DEMANGLED,
    DISPATCH,
    KEXT_BASE,
    LEGACY_SLOTS,
    MOV_W3_W8,
    PURE,
    PURE_LEFT,
    ROOT_SLOTS,
    SIZES,
    UNNAMED,
    KextSlot,
    kext_bundle,
    matching_kext_slots,
    metaclass_words,
    movk_w3,
    movz_w3,
    scene,
)
from tools.kexthdr.__main__ import main
from tools.kexthdr.errors import ChainError, DemangleError, KextError, MetaClassError, RootAbiError
from tools.kexthdr.generate import Generation, generate, name_from_kernel
from tools.kexthdr.kext import KextBundle, compare
from tools.kexthdr.symbols import (
    Demangler,
    find_demangler,
    member_name,
    parse_method,
    reserved_method,
    same_method,
)
from tools.kexthdr.vtable import Collection, kernel_vtable
from tools.prelink.macho import MachO

CHAIN = ["IOService", "Mfb", "Legacy"]
GENERIC = ", ".join(["uint64_t"] * 7)
HAVE_DEMANGLER = find_demangler() is not None
CLANG = (
    shutil.which("xcrun")
    and subprocess.run(["xcrun", "--find", "clang++"], capture_output=True, check=False).returncode
    == 0
)


class TableDemangler(Demangler):
    """The fixture's names demangled from a fixed table, without a subprocess."""

    def __init__(self) -> None:
        super().__init__(("table",))

    def demangle(self, names: Iterable[str]) -> dict[str, str]:
        return {name: DEMANGLED.get(name, name) for name in names}


def build(
    pure_names_from: str | None = "Para",
    pure_name_symbols: dict[int, str] | None = None,
    **overrides: object,
) -> tuple[Generation, Collection]:
    world = scene(**overrides)  # type: ignore[arg-type]
    collection = Collection(MachO(world.collection))
    result = generate(
        collection,
        MachO(world.kernel),
        CHAIN,
        TableDemangler(),
        pure_names_from=pure_names_from,
        pure_name_symbols=pure_name_symbols,
    )
    return result, collection


def in_order(text: str, pieces: list[str]) -> None:
    cursor = 0
    for piece in pieces:
        found = text.find(piece, cursor)
        assert found >= 0, f"{piece!r} missing after offset {cursor}"
        cursor = found + len(piece)


# --- vtables -------------------------------------------------------------------------------


def test_collection_vtables_follow_the_cpp_numbering() -> None:
    collection = Collection(MachO(scene().collection))
    legacy = collection.vtable("Legacy")
    assert len(legacy) == len(LEGACY_SLOTS)
    assert [slot.index for slot in legacy.slots] == list(range(len(LEGACY_SLOTS)))
    assert legacy.pure_slots() == list(PURE_LEFT)
    assert legacy.slots[3].symbol == "__ZN6Legacy5startEP9IOService"
    assert legacy.slots[10].label() == "<pure>"


def test_kernel_vtable_stops_at_the_next_symbol() -> None:
    table = kernel_vtable(MachO(scene().kernel), "IOService")
    assert [slot.symbol for slot in table.slots] == list(ROOT_SLOTS)


def test_registered_sizes_read_movz_and_movk() -> None:
    collection = Collection(MachO(scene().collection))
    for name, size in SIZES.items():
        assert collection.registered_size(name)[0] == size
    assert SIZES["Para"] > 0xFFFF  # movz + movk


def test_no_movz_w3_before_the_bl_is_refused() -> None:
    words = [0xD503237F, 0xA9BF7BFD, 0x94000010, movz_w3(0x1650), 0xD65F03C0]
    with pytest.raises(MetaClassError, match="no movz w3 precedes a bl"):
        build(metaclass={"Legacy": words})


def test_w3_overwritten_before_the_bl_is_refused() -> None:
    words = [movz_w3(0x1650), MOV_W3_W8, 0x94000010, 0xD65F03C0]
    with pytest.raises(MetaClassError, match="Legacy9MetaClassC2Ev"):
        build(metaclass={"Legacy": words})


def test_movk_without_movz_is_refused() -> None:
    with pytest.raises(MetaClassError):
        build(metaclass={"Legacy": [movk_w3(1), 0x94000010, 0xD65F03C0]})


# --- names ---------------------------------------------------------------------------------


def test_member_names_and_method_parts() -> None:
    member = member_name("__ZNK6Legacy11getWorkLoopEv")
    assert member is not None and member.owner == "Legacy" and member.part == "K11getWorkLoopEv"
    assert member_name("___cxa_pure_virtual") is None
    assert reserved_method("__ZN9IOService19_RESERVEDIOService0Ev") == (
        "IOService",
        "_RESERVEDIOService0",
    )
    assert reserved_method("__ZN9IOService8DispatchEv") is None
    # Itanium substitutions: the same method, different mangled parts, equal demangled parts.
    assert same_method("__ZN6Legacy5startEP9IOService", "__ZN9IOService5startEPS_", DEMANGLED)
    assert same_method("__ZN6LegacyD1Ev", "__ZN9IOServiceD1Ev", {})
    assert not same_method("__ZN6Legacy4killEP9IOService", "__ZN9IOService4stopEPS_", DEMANGLED)


def test_parse_method_splits_top_level_parameters() -> None:
    method = parse_method("C::f(void (*)(int, int), Map<int, char>, char const*) const", "C")
    assert method.name == "f" and method.const
    assert method.parameters == ("void (*)(int, int)", "Map<int, char>", "char const*")
    assert parse_method("C::g()", "C").parameters == ()


# --- generate --------------------------------------------------------------------------------


def test_generated_header_declares_every_slot_in_order() -> None:
    result, _ = build()
    header = result.header
    assert header.startswith("#pragma once\n")
    assert "DO NOT COMMIT" in header
    in_order(
        header,
        [
            "#include <IOKit/IOService.h>",
            "#include <libkern/c++/OSMetaClass.h>",
            "template <class T> T &&__kexthdr_declval() noexcept;",
            "static_assert(sizeof(IOService) == 0x88,",
            "class Mfb : public IOService {",
            "\tOSDeclareAbstractStructors(Mfb);\npublic:\n",
            "// slot 6: IOService::_RESERVEDIOService0() is bound to IOService::Dispatch()",
            f'virtual void _RESERVEDIOService0() APPLE_KEXT_OVERRIDE __asm__("{DISPATCH}");',
            "// slot 8: Mfb::swap_in(unsigned int)",
            f'virtual uint64_t __kexthdr_slot_8({GENERIC}) __asm__("__ZN3Mfb7swap_inEj");',
            "// slot 9: pure in Mfb; implemented by Legacy::pure_one()",
            f"virtual uint64_t __kexthdr_slot_9({GENERIC}) = 0;",
            "// slot 10: pure; Para::set_display(void*)",
            f"virtual uint64_t __kexthdr_pure_10_set_display({GENERIC}) = 0;",
            f'virtual uint64_t __kexthdr_slot_11({GENERIC}) __asm__("__ZN3Mfb9get_stateEv");',
            "private:\n\tuint8_t __kexthdr_ivars_Mfb[0x90 - 0x88];\n};",
            "static_assert(sizeof(Mfb) == 0x90,",
            "class Legacy : public Mfb {",
            "\tOSDeclareAbstractStructors(Legacy);\npublic:\n",
            "// slot 3: Legacy::start(IOService*)",
            "virtual decltype(static_cast<IOService *>(nullptr)->start("
            "__kexthdr_declval<IOService*>())) start(IOService*) APPLE_KEXT_OVERRIDE;",
            "// slot 5: Legacy::getWorkLoop() const",
            "virtual decltype(static_cast<const IOService *>(nullptr)->getWorkLoop()) "
            "getWorkLoop() const APPLE_KEXT_OVERRIDE;",
            f"virtual uint64_t __kexthdr_slot_8({GENERIC}) APPLE_KEXT_OVERRIDE "
            '__asm__("__ZN6Legacy7swap_inEj");',
            f"virtual uint64_t __kexthdr_slot_9({GENERIC}) APPLE_KEXT_OVERRIDE "
            '__asm__("__ZN6Legacy8pure_oneEv");',
            f'virtual uint64_t __kexthdr_slot_12({GENERIC}) __asm__("__ZN6Legacy9new_firstEv");',
            "// slot 13: pure; Para::present_frame(unsigned int, unsigned int)",
            f"virtual uint64_t __kexthdr_pure_13_present_frame({GENERIC}) = 0;",
            f'virtual uint64_t __kexthdr_slot_14({GENERIC}) __asm__("__ZN6Legacy10new_secondEi");',
            "private:\n\tuint8_t __kexthdr_ivars_Legacy[0x1650 - 0x90];\n};",
            "static_assert(sizeof(Legacy) == 0x1650,",
        ],
    )
    # Exactly the slots a subclass of Legacy must implement carry the pure prefix.
    assert header.count("__kexthdr_pure_") == len(PURE_LEFT)
    # Destructors, getMetaClass and inherited slots are not declared.
    for absent in ("~", "getMetaClass", "stop(", "setPowerState", "__kexthdr_slot_10"):
        assert absent not in header.split("template <class T>", 1)[1], absent


def test_generated_report() -> None:
    result, _ = build()
    report = result.report
    assert report["slot_numbering"].startswith("C++ ABI")
    assert report["root"]["slots"] == len(ROOT_SLOTS)
    assert report["root"]["size"] == "0x88"
    assert report["root"]["abi_check"]["result"] == "equal"
    assert report["root"]["abi_check"]["accepted_unnamed"] == []
    mfb, legacy = report["classes"]
    assert mfb["pure_slots"] == [9, 10] and mfb["first_new_slot"] == len(ROOT_SLOTS)
    assert mfb["rebound_padding_slots"] == [
        {
            "slot": 6,
            "class": "Mfb",
            "parent_symbol": "__ZN9IOService19_RESERVEDIOService0Ev",
            "symbol": DISPATCH,
        }
    ]
    assert legacy["slots"] == len(LEGACY_SLOTS) and legacy["pure_slots"] == list(PURE_LEFT)
    assert legacy["size"] == "0x1650" and legacy["first_own_slot"] == 8
    assert [entry["slot"] for entry in legacy["root_overrides"]] == [3, 5]
    assert report["pure_left"] == list(PURE_LEFT)
    assert report["pure_names_from"]["names"]["10"]["base"] == "set_display"


def test_pure_slots_without_names() -> None:
    result, _ = build(pure_names_from=None)
    assert f"virtual uint64_t __kexthdr_pure_10({GENERIC}) = 0;" in result.header
    assert f"virtual uint64_t __kexthdr_pure_13({GENERIC}) = 0;" in result.header


def test_pure_name_names_a_pure_slot_from_its_symbol() -> None:
    result, _ = build(
        pure_names_from=None,
        pure_name_symbols={10: "__ZN4Para11set_displayEPv", 13: "__ZN4Para13present_frameEjj"},
    )
    header = result.header
    assert f"virtual uint64_t __kexthdr_pure_10_set_display({GENERIC}) = 0;" in header
    assert f"virtual uint64_t __kexthdr_pure_13_present_frame({GENERIC}) = 0;" in header
    assert "__kexthdr_pure_10(" not in header and "__kexthdr_pure_13(" not in header
    report = result.report
    assert report["pure_names"]["10"] == {
        "symbol": "__ZN4Para11set_displayEPv",
        "base": "set_display",
        "demangled": "Para::set_display(void*)",
    }
    assert report["pure_names"]["13"]["base"] == "present_frame"
    assert "pure in Legacy: 2 slots: 10 (set_display) 13 (present_frame)" in "\n".join(
        result.summary
    )


def test_pure_name_wins_over_the_naming_class() -> None:
    result, _ = build(pure_name_symbols={13: "__ZN4Para13present_frameEjj"})
    assert f"virtual uint64_t __kexthdr_pure_13_present_frame({GENERIC}) = 0;" in result.header
    assert f"virtual uint64_t __kexthdr_pure_10_set_display({GENERIC}) = 0;" in result.header


def test_pure_name_refuses_a_slot_that_is_not_pure() -> None:
    with pytest.raises(ChainError, match="slot 11 is not pure in Legacy"):
        build(pure_names_from=None, pure_name_symbols={11: "__ZN4Para5extraEv"})


def test_pure_name_refuses_a_symbol_that_does_not_demangle() -> None:
    with pytest.raises(DemangleError, match="does not demangle"):
        build(pure_names_from=None, pure_name_symbols={10: "notAMangledName"})


def test_unnamed_complete_destructor_is_accepted_and_reported() -> None:
    unnamed = (UNNAMED + "IOServiceD1", *ROOT_SLOTS[1:])
    result, _ = build(root_slots=unnamed)
    accepted = result.report["root"]["abi_check"]["accepted_unnamed"]
    assert [(entry["slot"], entry["kernel_symbol"]) for entry in accepted] == [
        (0, "__ZN9IOServiceD1Ev")
    ]


def test_root_vtable_of_another_length_is_refused() -> None:
    with pytest.raises(RootAbiError, match="has 7 slots.*has 8"):
        build(kernel_root_slots=ROOT_SLOTS[:-1])


def test_root_vtable_naming_another_symbol_is_refused() -> None:
    kernel = list(ROOT_SLOTS)
    kernel[4] = "__ZN9IOService4killEPS_"
    with pytest.raises(RootAbiError, match="slot 4: our kernel __ZN9IOService4killEPS_"):
        build(kernel_root_slots=kernel)


def test_unnamed_root_slot_that_is_not_a_destructor_is_refused() -> None:
    root = list(ROOT_SLOTS)
    root[4] = UNNAMED + "stop"
    with pytest.raises(RootAbiError, match="slot 4: our kernel __ZN9IOService4stopEPS_, "):
        build(root_slots=root)


def test_child_override_of_another_method_is_refused() -> None:
    legacy = list(LEGACY_SLOTS)
    legacy[4] = "__ZN6Legacy4killEP9IOService"
    with pytest.raises(ChainError, match="slot 4 of Legacy: __ZN6Legacy4killEP9IOService does not"):
        build(legacy_slots=legacy)


def test_child_slot_naming_another_class_is_refused() -> None:
    legacy = list(LEGACY_SLOTS)
    legacy[8] = "__ZN4Para5extraEv"
    with pytest.raises(ChainError, match="slot 8 of Legacy names __ZN4Para5extraEv"):
        build(legacy_slots=legacy, pure_names_from=None)


def test_child_vtable_shorter_than_its_parent_is_refused() -> None:
    with pytest.raises(ChainError, match="fewer than its parent"):
        build(legacy_slots=LEGACY_SLOTS[:10], pure_names_from=None)


# --- a class of the kernel -----------------------------------------------------------------


def test_an_unnamed_slot_of_a_kernel_class_is_named_by_our_kernel() -> None:
    """A class of the kernel overrides methods its kernel entry does not export: the slot has
    a target and no name, as the root's destructor has.  Our kernel names it, and the header
    binds the slot to that function: the class's own override, not its parent's."""
    result, collection = build(kernel_class="Legacy", kernel_class_unnamed=[2, 3])
    legacy = collection.vtable("Legacy")
    assert legacy.slots[2].label().startswith("<unnamed")
    assert legacy.slots[3].label().startswith("<unnamed")
    assert result.report["classes"][-1]["kernel_named_slots"] == [
        {"slot": 2, "kernel_symbol": "__ZNK6Legacy12getMetaClassEv"},
        {"slot": 3, "kernel_symbol": "__ZN6Legacy5startEP9IOService"},
    ]
    # The root's own rule is not concerned: its slot is named in this scene.
    assert result.report["root"]["abi_check"]["accepted_unnamed"] == []
    # start() is a root override, declared with the root's signature; getMetaClass() is
    # declared by OSDeclareAbstractStructors, as for every class.
    assert "virtual decltype(static_cast<IOService *>(nullptr)->start(" in result.header
    assert any("named Legacy::start(IOService*) in our kernel" in line for line in result.summary)


def test_a_kernel_class_whose_tables_agree_names_nothing() -> None:
    result, _ = build(kernel_class="Legacy")
    assert result.report["classes"][-1]["kernel_named_slots"] == []
    plain, _ = build()
    assert plain.header == result.header  # read as the same class of a kext would be


def test_a_function_of_a_kernel_class_its_entry_does_not_export_is_named_too() -> None:
    """The class's own method, unexported by its entry (IONVRAMController's sync() could be):
    our kernel names it as well, and says so."""
    result, _ = build(kernel_class="Legacy", kernel_class_unnamed=[12])
    assert result.report["classes"][-1]["kernel_named_slots"] == [
        {"slot": 12, "kernel_symbol": "__ZN6Legacy9new_firstEv"}
    ]
    assert "// slot 12: Legacy::new_first()" in result.header


def test_a_kernel_class_our_kernel_names_differently_is_refused() -> None:
    ours = list(LEGACY_SLOTS)
    ours[4] = "__ZN6Legacy4stopEP9IOService"  # another method of the class at that slot
    with pytest.raises(
        ChainError, match=r"slot 4 of Legacy: our kernel .*4stop.*, the collection .*4stop"
    ):
        build(kernel_class="Legacy", kernel_class_slots=ours)


def test_a_kernel_class_of_another_length_in_our_kernel_is_refused() -> None:
    with pytest.raises(
        ChainError, match="Legacy's vtable in our kernel has 10 slots, the collection's 15"
    ):
        build(kernel_class="Legacy", kernel_class_slots=LEGACY_SLOTS[:10])


def test_a_slot_unnamed_in_both_is_refused() -> None:
    """The rule needs a name: a slot that neither the collection's entry nor our kernel names
    is refused, as it always was.  (Our kernel names every function of its classes, so the
    scene cannot show it: the tables are built by hand.)"""
    from tools.kexthdr.vtable import Slot, Vtable

    def table(names: tuple[str, ...]) -> Vtable:
        slots = tuple(
            Slot(index=index, target=0x1000 + 8 * index, names=(name,) if name else ())
            for index, name in enumerate(names)
        )
        return Vtable(class_name="Legacy", address=0x4000, slots=slots)

    in_the_collection = table(("__ZN6LegacyD1Ev", "__ZN6LegacyD0Ev", ""))
    in_our_kernel = table(("__ZN6LegacyD1Ev", "__ZN6LegacyD0Ev", ""))
    with pytest.raises(ChainError, match="slot 2 of Legacy .* has no symbol"):
        name_from_kernel(in_the_collection, in_our_kernel)


def test_name_from_kernel_takes_a_name_only_where_the_tables_agree() -> None:
    from tools.kexthdr.vtable import Slot, Vtable

    def table(names: tuple[str | None, ...]) -> Vtable:
        slots = tuple(
            Slot(index=index, target=0x1000 + 8 * index, names=(name,) if name else ())
            for index, name in enumerate(names)
        )
        return Vtable(class_name="Legacy", address=0x4000, slots=slots)

    merged, named = name_from_kernel(
        table(("__ZN6LegacyD1Ev", None, None, "__ZNK15OSMetaClassBase9isEqualToEPKS_")),
        table(
            (
                "__ZN6LegacyD1Ev",
                "__ZNK6Legacy12getMetaClassEv",
                "__ZN6Legacy5startEP9IOService",
                "__ZNK15OSMetaClassBase9isEqualToEPKS_",
            )
        ),
    )
    assert [slot.label() for slot in merged.slots] == [
        "__ZN6LegacyD1Ev",
        "__ZNK6Legacy12getMetaClassEv",
        "__ZN6Legacy5startEP9IOService",
        "__ZNK15OSMetaClassBase9isEqualToEPKS_",
    ]
    assert named == [
        {"slot": 1, "kernel_symbol": "__ZNK6Legacy12getMetaClassEv"},
        {"slot": 2, "kernel_symbol": "__ZN6Legacy5startEP9IOService"},
    ]
    # The collection's table is not changed: the names are in the merged one.
    assert merged.address == 0x4000 and merged.slots[1].target == 0x1008


# --- check ---------------------------------------------------------------------------------


def write(tmp_path: Path, name: str, data: bytes) -> Path:
    path = tmp_path / name
    path.write_bytes(data)
    return path


def run_check(tmp_path: Path, slots: list[KextSlot], *, base: int = 0) -> int:
    collection = write(tmp_path, "kc.bin", scene().collection)
    kext = write(tmp_path, "Dtv", kext_bundle("Dtv", slots, base=base))
    return main(
        [
            "check",
            "--collection",
            str(collection),
            "--class",
            "Legacy",
            "--kext",
            str(kext),
            "--kext-class",
            "Dtv",
        ]
    )


@pytest.mark.parametrize("base", [0, KEXT_BASE])
def test_check_accepts_a_matching_kext(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], base: int
) -> None:
    assert run_check(tmp_path, matching_kext_slots(), base=base) == 0
    out = capsys.readouterr().out
    assert "15 slots compared, 10 equal, 3 overridden, 2 pure implemented, 1 added" in out
    assert "mismatch:" not in out


def test_check_reads_external_and_local_relocations() -> None:
    bundle = KextBundle(MachO(kext_bundle("Dtv", matching_kext_slots(), base=KEXT_BASE)))
    table = bundle.vtable("Dtv")
    assert table.slots[0].names == ("__ZN3DtvD1Ev",) and table.slots[0].target is not None
    assert table.slots[3].names == ("__ZN6Legacy5startEP9IOService",)
    assert table.slots[10].names == ("__ZN3Dtv7pure_10Ev",)


def test_check_refuses_a_pure_slot_left_pure(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    slots = matching_kext_slots()
    slots[13] = KextSlot(PURE, True)
    assert run_check(tmp_path, slots) == 1
    out = capsys.readouterr().out
    assert "mismatch: slot 13: pure in Legacy and still pure in the kext; Dtv must" in out
    assert "(1 of them pure slots left pure)" in out


def test_check_refuses_a_slot_naming_the_wrong_symbol(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    slots = matching_kext_slots()
    slots[8] = KextSlot("__ZN3Mfb7swap_inEj", True)
    assert run_check(tmp_path, slots) == 1
    out = capsys.readouterr().out
    assert (
        "mismatch: slot 8: the kext names __ZN3Mfb7swap_inEj, Legacy's vtable names "
        "__ZN6Legacy7swap_inEj"
        in out.replace(" (Mfb::swap_in(unsigned int))", "").replace(
            " (Legacy::swap_in(unsigned int))", ""
        )
    )


def test_check_refuses_a_short_kext_vtable() -> None:
    collection = Collection(MachO(scene().collection))
    bundle = KextBundle(MachO(kext_bundle("Dtv", matching_kext_slots()[:12])))
    result = compare(collection.vtable("Legacy"), bundle.vtable("Dtv"), "Dtv")
    assert not result.ok
    assert any("slots 12 to 14 are missing" in line for line in result.mismatches)


def test_kext_relocation_of_another_kind_is_refused() -> None:
    with pytest.raises(KextError, match="only 64-bit ARM64_RELOC_UNSIGNED"):
        KextBundle(MachO(kext_bundle("Dtv", matching_kext_slots(), relocation_type=2)))


# --- command line ----------------------------------------------------------------------------


def test_help_lists_the_three_commands(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exit_info:
        main(["--help"])
    assert exit_info.value.code == 0
    out = capsys.readouterr().out
    assert "dump" in out and "generate" in out and "check" in out


def test_bad_chain_is_a_usage_error() -> None:
    with pytest.raises(SystemExit) as exit_info:
        main(
            [
                "generate",
                "--collection",
                "x",
                "--kernel",
                "y",
                "--chain",
                "IOService",
                "--output",
                "z",
            ]
        )
    assert exit_info.value.code == 2


def test_bad_pure_name_is_a_usage_error() -> None:
    with pytest.raises(SystemExit) as exit_info:
        main(
            [
                "generate",
                "--collection",
                "x",
                "--kernel",
                "y",
                "--chain",
                "IOService:Mfb:Legacy",
                "--pure-name",
                "10",
                "--output",
                "z",
            ]
        )
    assert exit_info.value.code == 2


def test_dump_prints_one_line_per_slot(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    collection = write(tmp_path, "kc.bin", scene().collection)
    assert main(["dump", "--collection", str(collection), "--class", "Legacy"]) == 0
    captured = capsys.readouterr()
    lines = captured.out.splitlines()
    assert len(lines) == len(LEGACY_SLOTS)
    assert lines[10].split() == ["10", "<pure>"]
    assert lines[3].split()[:2] == ["3", "__ZN6Legacy5startEP9IOService"]
    if HAVE_DEMANGLER:
        assert lines[3].endswith("Legacy::start(IOService*)")
    assert "15 slots (0..14), 2 pure: 10 13" in captured.err


def test_refusal_exits_one(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    collection = write(tmp_path, "kc.bin", scene().collection)
    assert main(["dump", "--collection", str(collection), "--class", "Nothing"]) == 1
    assert "__ZTV7Nothing" in capsys.readouterr().err


@pytest.mark.skipif(not HAVE_DEMANGLER, reason="no c++filt")
def test_generate_command_writes_header_and_report(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    world = scene()
    collection = write(tmp_path, "kc.bin", world.collection)
    kernel = write(tmp_path, "kernel", world.kernel)
    output = tmp_path / "gen" / "Legacy.h"
    report = tmp_path / "gen" / "Legacy.json"
    status = main(
        [
            "generate",
            "--collection",
            str(collection),
            "--kernel",
            str(kernel),
            "--chain",
            "IOService:Mfb:Legacy",
            "--pure-names-from",
            "Para",
            "--output",
            str(output),
            "--report",
            str(report),
        ]
    )
    assert status == 0
    header = output.read_text()
    assert header.count("__kexthdr_pure_") == 2
    assert "// Command: python -m tools.kexthdr generate --collection" in header
    data = json.loads(report.read_text())
    assert data["output"] == str(output) and data["pure_left"] == list(PURE_LEFT)
    assert "pure in Legacy: 2 slots: 10 (set_display) 13 (present_frame)" in capsys.readouterr().out


@pytest.mark.skipif(not HAVE_DEMANGLER, reason="no c++filt")
def test_generate_command_accepts_pure_name(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    world = scene()
    collection = write(tmp_path, "kc.bin", world.collection)
    kernel = write(tmp_path, "kernel", world.kernel)
    output = tmp_path / "gen" / "Legacy.h"
    status = main(
        [
            "generate",
            "--collection",
            str(collection),
            "--kernel",
            str(kernel),
            "--chain",
            "IOService:Mfb:Legacy",
            "--pure-name",
            "10=__ZN4Para11set_displayEPv",
            "--output",
            str(output),
        ]
    )
    assert status == 0
    header = output.read_text()
    assert f"virtual uint64_t __kexthdr_pure_10_set_display({GENERIC}) = 0;" in header
    assert f"virtual uint64_t __kexthdr_pure_13({GENERIC}) = 0;" in header
    assert "pure in Legacy: 2 slots: 10 (set_display) 13" in capsys.readouterr().out


# --- compiler --------------------------------------------------------------------------------

STAND_IN_SERVICE = """\
#pragma once
typedef __UINT64_TYPE__ uint64_t;
typedef __UINT8_TYPE__ uint8_t;
class OSMetaClass;
class IOWorkLoop;
class IOService {
public:
	virtual ~IOService();
	virtual const OSMetaClass *getMetaClass() const;
	virtual bool start(IOService *provider);
	virtual void stop(IOService *provider);
	virtual IOWorkLoop *getWorkLoop() const;
private:
	virtual void _RESERVEDIOService0();
public:
	virtual int setPowerState(unsigned long state, IOService *device);
protected:
	uint8_t ivars[0x80];
};
"""

STAND_IN_METACLASS = """\
#pragma once
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareAbstractStructors(className) \\
public: \\
	virtual const OSMetaClass *getMetaClass() const APPLE_KEXT_OVERRIDE; \\
protected: \\
	className(const OSMetaClass *); \\
	virtual ~className() APPLE_KEXT_OVERRIDE; \\
private: \\
	className(void); \\
protected:
"""

SUBCLASS = f"""\
#include "Legacy.h"
class Dtv : public Legacy {{
	OSDeclareAbstractStructors(Dtv);
public:
	uint64_t __kexthdr_pure_10_set_display({GENERIC}) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_pure_13_present_frame({GENERIC}) APPLE_KEXT_OVERRIDE;
	uint64_t __kexthdr_slot_12(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
		uint64_t f, uint64_t g) APPLE_KEXT_OVERRIDE
	{{
		return Legacy::__kexthdr_slot_12(a, b, c, d, e, f, g);
	}}
	virtual uint64_t extra();
}};
const OSMetaClass *Dtv::getMetaClass() const {{ return nullptr; }}
Dtv::~Dtv() {{}}
uint64_t Dtv::__kexthdr_pure_10_set_display(uint64_t a, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t) {{ return a; }}
uint64_t Dtv::__kexthdr_pure_13_present_frame(uint64_t a, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t) {{ return a; }}
uint64_t Dtv::extra() {{ return 0; }}
"""

KEXT_FLAGS = [
    "-target",
    "arm64-apple-macos13.0",
    "-std=gnu++17",
    "-fapple-kext",
    "-fno-rtti",
    "-fno-exceptions",
    "-Wall",
    "-Werror",
]


def compile_world(tmp_path: Path) -> Path:
    result, _ = build()
    include = tmp_path / "include"
    (include / "IOKit").mkdir(parents=True)
    (include / "libkern" / "c++").mkdir(parents=True)
    (include / "IOKit" / "IOService.h").write_text(STAND_IN_SERVICE)
    (include / "libkern" / "c++" / "OSMetaClass.h").write_text(STAND_IN_METACLASS)
    (tmp_path / "Legacy.h").write_text(result.header)
    source = tmp_path / "dtv.cpp"
    source.write_text(SUBCLASS)
    return source


@pytest.mark.skipif(not CLANG, reason="xcrun clang++ is not available")
def test_generated_header_compiles(tmp_path: Path) -> None:
    source = compile_world(tmp_path)
    command = ["xcrun", "clang++", *KEXT_FLAGS, "-I", str(tmp_path / "include"), "-fsyntax-only"]
    done = subprocess.run([*command, str(source)], capture_output=True, text=True, check=False)
    assert done.returncode == 0, done.stderr


@pytest.mark.skipif(not CLANG, reason="xcrun clang++ is not available")
def test_kext_built_from_the_header_passes_check(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    source = compile_world(tmp_path)
    obj = tmp_path / "dtv.o"
    kext = tmp_path / "Dtv"
    compiled = subprocess.run(
        [
            "xcrun",
            "clang++",
            *KEXT_FLAGS,
            "-I",
            str(tmp_path / "include"),
            "-c",
            str(source),
            "-o",
            str(obj),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    linked = subprocess.run(
        ["xcrun", "ld", "-kext", "-arch", "arm64", "-o", str(kext), str(obj)],
        capture_output=True,
        text=True,
        check=False,
    )
    if linked.returncode != 0:
        pytest.skip(f"ld -kext is not usable here: {linked.stderr.strip()[:200]}")
    collection = write(tmp_path, "kc.bin", scene().collection)
    status = main(
        [
            "check",
            "--collection",
            str(collection),
            "--class",
            "Legacy",
            "--kext",
            str(kext),
            "--kext-class",
            "Dtv",
        ]
    )
    out = capsys.readouterr().out
    assert status == 0, out
    assert "2 pure implemented, 1 added by the kext; 0 mismatches" in out


def test_fixture_sizes_match_the_constructors() -> None:
    assert metaclass_words(0x88)[3] == movz_w3(0x88)
    assert movk_w3(1) in metaclass_words(SIZES["Para"])
