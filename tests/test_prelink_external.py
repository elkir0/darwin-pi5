"""Tests for one external kext of ours placed by :mod:`tools.prelink` (ADR 0020, point 4).

The kext is a synthetic ``MH_KEXT_BUNDLE`` built by :func:`prelink_fixtures.external_kext` at the
addresses the plan gives it, as ``ld -kext -segaddr`` would link it; the collection is the usual
fixture with free address space after its ``__PRELINK_TEXT`` family (``gap``), so every family has
room for the kext.  No byte of Apple's enters these tests.
"""

from __future__ import annotations

import hashlib
import json
import struct
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any

import pytest
from prelink_fixtures import (
    KEXT_KERNEL_IMPORT,
    KEXT_MODULE_IMPORT,
    NATIVE_BASE,
    NATIVE_SYMBOLS,
    PAGE,
    KextReloc,
    Scene,
    branch_scene,
    default_entries,
    external_kext,
    external_plist,
    scene,
)

from tools.prelink.__main__ import main
from tools.prelink.closure import Closure, resolve_closure
from tools.prelink.emit import Emission, emit
from tools.prelink.errors import (
    ClosureError,
    EmissionError,
    MachOError,
    PlacementError,
    SymbolError,
    UnsupportedFormat,
)
from tools.prelink.external import (
    END_ROOM_THRESHOLD,
    EXTERNAL_TARGETS,
    PLACE_END,
    PLACE_HOLE,
    ExternalInfo,
    ExternalKext,
    ExternalPlan,
    PlannedSegment,
    external_libraries,
    external_roots,
    grow_placement,
    plan_document,
    plan_external,
    read_external_info,
)
from tools.prelink.layout import (
    ALIGNMENT,
    LINKEDIT,
    PRELINK_INFO,
    PRELINK_TEXT,
    PlacedSegment,
    Placement,
    choose_placement,
)
from tools.prelink.macho import MachO, Segment, align_up
from tools.prelink.metadata import (
    collection_info,
    prelink_entries,
    read_prelink_info,
    unpack_kaslr_offsets,
)

GAP = 4 * PAGE
EXPORTS = {"com.example.beta": [(KEXT_MODULE_IMPORT, "__DATA_CONST", 0x40)]}
NATIVE = {name: value for name, value, _section, _external in NATIVE_SYMBOLS}
ROOTS = ("com.example.alpha",)
IDENTIFIER = "com.darwintv.example"
# sha256 of the image and of the sorted JSON report the default fixture gave before external kexts
# existed (computed with the code of commit efa6abb): without --external-* nothing may change.  The
# report hashes are the ones since branches.data_words was added (always an empty list without
# --data-word); the image hashes are still the original ones.
BASELINE = {
    "default": (
        "d73048c27fdcf07fdc63bd35a02b112ca71cefd386524560f25fa1914569da26",
        "ac5e8e2d925bd28ecc9b14b399eed12e7223e7f0e3323a1e6aa79a322d13da68",
    ),
    "branch": (
        "10c2f5760e067d262a9152d30a996e0aa85950652a2bd665ad076426bfd5d788",
        "c59f213167d0220fe14ba005e983c3b09d85087479aae72adf54a45ef6f626e9",
    ),
}


@dataclass(frozen=True)
class Setup:
    built: Scene
    kernel: MachO
    collection: MachO
    info: ExternalInfo
    closure: Closure
    placement: Placement
    plan: ExternalPlan

    @property
    def addresses(self) -> dict[str, int]:
        return {planned.segment: planned.address for planned in self.plan.segments}

    def kext(self, **kwargs: Any) -> tuple[bytes, dict[str, Any]]:
        return external_kext(self.addresses, **kwargs)

    def emit(self, kext: bytes, **kwargs: Any) -> Emission:
        return emit(
            self.kernel,
            self.collection,
            self.closure,
            self.placement,
            external=ExternalKext(kext, self.info),
            **kwargs,
        )


def _setup(
    built: Scene | None = None,
    *,
    plist: bytes | None = None,
    roots: tuple[str, ...] = ROOTS,
    anchor: int | None = None,
) -> Setup:
    built = built or scene(gap=GAP, module_symbols=EXPORTS)
    kernel = MachO(built.kernel)
    collection_image = MachO(built.collection)
    info = read_external_info(plist or external_plist())
    entries = prelink_entries(collection_info(collection_image))
    closure = resolve_closure(entries, external_roots(info, entries, roots), collection_image)
    placement = choose_placement(kernel, closure, anchor=anchor)
    return Setup(
        built=built,
        kernel=kernel,
        collection=collection_image,
        info=info,
        closure=closure,
        placement=placement,
        plan=plan_external(kernel, closure, placement),
    )


def _info(image: MachO) -> dict[str, Any]:
    segment = image.segment(PRELINK_INFO)
    return read_prelink_info(
        image.data[segment.file_offset : segment.file_offset + segment.file_size]
    )


def _word(image: MachO, address: int) -> int:
    return struct.unpack("<Q", image.read(address, 8))[0]


def _family_end(setup: Setup, target: str) -> int:
    family = setup.placement.family(target)
    return setup.placement.translate(family.address) + family.size


# -- the plan -------------------------------------------------------------------------------------


def test_the_plan_gives_each_segment_the_aligned_end_of_its_family() -> None:
    setup = _setup()

    planned = {item.segment: item for item in setup.plan.segments}
    assert [item.segment for item in setup.plan.segments] == [name for name, _ in EXTERNAL_TARGETS]
    for segment, target in EXTERNAL_TARGETS:
        assert planned[segment].family == target
        assert planned[segment].address == _family_end(setup, target)
        assert planned[segment].address % ALIGNMENT == 0
        assert planned[segment].place == PLACE_END
        assert planned[segment].between is None
    flags = setup.plan.ld_flags
    assert flags[0::3] == ["-segaddr"] * 5
    assert flags[1::3] == [name for name, _ in EXTERNAL_TARGETS]
    assert flags[2::3] == [f"0x{planned[name].address:x}" for name, _ in EXTERNAL_TARGETS]
    # __PRELINK_TEXT is followed by GAP bytes, less the page the sparse index keeps at its tail.
    assert planned["__TEXT"].room == GAP - ALIGNMENT
    assert planned["__LINKEDIT"].room == NATIVE_BASE - planned["__LINKEDIT"].address


def test_a_library_of_the_plist_becomes_a_root_and_a_kernel_interface_is_accepted() -> None:
    setup = _setup()

    assert setup.closure.roots == ("com.example.alpha", "com.example.beta")
    assert setup.closure.identifiers == ("com.example.alpha", "com.example.beta")
    libraries = external_libraries(setup.info, prelink_entries(collection_info(setup.collection)))
    assert libraries.modules == ("com.example.beta",)
    assert libraries.interfaces == ("com.apple.kpi.libkern",)
    assert libraries.missing_interfaces == ()


def test_an_unknown_library_is_refused() -> None:
    with pytest.raises(ClosureError, match="com.example.nowhere.*neither a module"):
        _setup(plist=external_plist(libraries={"com.example.nowhere": "1.0.0"}))


def test_the_plan_does_not_depend_on_the_kexts_own_keys() -> None:
    plain = _setup()
    with_personality = _setup(
        plist=external_plist(personalities={"Dtv": {"IOClass": "DtvExample"}}),
    )

    assert plain.plan == with_personality.plan


def test_the_command_line_writes_the_plan_and_no_image(tmp_path: Path) -> None:
    built = scene(gap=GAP, module_symbols=EXPORTS)
    kernel = tmp_path / "kernel"
    collection_path = tmp_path / "collection.bin"
    plist = tmp_path / "Info.plist"
    plan_path = tmp_path / "plan.json"
    kernel.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    plist.write_bytes(external_plist())

    status = main(
        [
            "--kernel",
            str(kernel),
            "--collection",
            str(collection_path),
            "--root",
            "com.example.alpha",
            "--external-plist",
            str(plist),
            "--external-plan",
            str(plan_path),
            "--quiet",
        ]
    )

    assert status == 0
    assert sorted(path.name for path in tmp_path.iterdir()) == [
        "Info.plist",
        "collection.bin",
        "kernel",
        "plan.json",
    ]
    plan = json.loads(plan_path.read_text())
    expected = _setup(built).plan
    assert plan["segments"] == {item.segment: f"0x{item.address:x}" for item in expected.segments}
    assert plan["ld_flags"] == expected.ld_flags
    assert plan["placement"] == {name: {"place": "end"} for name, _ in EXTERNAL_TARGETS}
    assert plan["roots"] == ["com.example.alpha", "com.example.beta"]
    assert plan["inputs"]["kernel"]["sha256"] == hashlib.sha256(built.kernel).hexdigest()
    assert plan["inputs"]["collection"]["sha256"] == hashlib.sha256(built.collection).hexdigest()


def test_the_command_line_places_a_kext_linked_at_the_plan(tmp_path: Path) -> None:
    built = scene(gap=GAP, module_symbols=EXPORTS)
    kernel = tmp_path / "kernel"
    collection_path = tmp_path / "collection.bin"
    plist = tmp_path / "Info.plist"
    plan_path = tmp_path / "plan.json"
    kext_path = tmp_path / "DtvExample"
    output = tmp_path / "out" / "kernel.prelinked"
    kernel.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    plist.write_bytes(external_plist())
    common = [
        "--kernel",
        str(kernel),
        "--collection",
        str(collection_path),
        "--root",
        "com.example.alpha",
        "--external-plist",
        str(plist),
        "--quiet",
    ]
    assert main([*common, "--external-plan", str(plan_path)]) == 0
    plan = json.loads(plan_path.read_text())
    kext, _addresses = external_kext(
        {name: int(value, 16) for name, value in plan["segments"].items()}
    )
    kext_path.write_bytes(kext)

    status = main([*common, "--external-kext", str(kext_path), "--output", str(output)])

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    placed = report["external_kext"]
    assert placed["identifier"] == IDENTIFIER
    assert placed["plan"]["segments"] == plan["segments"]
    assert placed["plan"]["ld_flags"] == plan["ld_flags"]
    image = MachO(output.read_bytes())
    assert (
        image.offset_of(int(plan["segments"]["__TEXT"], 16), 32)
        == placed["segments"][0]["file_offset"]
    )


@pytest.mark.parametrize(
    "arguments, message",
    [
        (["--external-kext", "k", "--output", "o"], "need --external-plist"),
        (["--external-plist", "p", "--output", "o"], "needs --external-plan or --external-kext"),
        (["--external-plist", "p", "--external-kext", "k"], "required: --output"),
        (["--external-plist", "p", "--external-kext", "k", "--external-plan", "j"], "not allowed"),
    ],
)
def test_the_command_line_refuses_an_incomplete_external_request(
    arguments: list[str], message: str, capsys: pytest.CaptureFixture[str]
) -> None:
    with pytest.raises(SystemExit) as exited:
        main(["--kernel", "k", "--collection", "c", "--root", "r", *arguments])

    assert exited.value.code == 2
    assert message in capsys.readouterr().err


# -- the placement --------------------------------------------------------------------------------


def test_the_kexts_segments_land_at_their_addresses_and_extend_their_families() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    emission = setup.emit(kext)
    image = MachO(emission.image)

    original = ExternalKext(kext, setup.info)
    slots = {record["site"] for record in addresses["relocations"]}
    for segment in original.segments.values():
        start = addresses["header_end"] if segment.name == "__TEXT" else segment.address
        expected = bytearray(original.read(start, segment.end - start))
        emitted = bytearray(image.read(start, segment.end - start))
        for site in slots:
            if segment.contains(site, 8):
                expected[site - start : site - start + 8] = bytes(8)
                emitted[site - start : site - start + 8] = bytes(8)
        assert emitted == expected, segment.name
    plain = emit(setup.kernel, setup.collection, setup.closure, setup.placement)
    before = MachO(plain.image)
    for segment_name, target in EXTERNAL_TARGETS:
        grown = image.segment(target)
        kext_segment = original.segments[segment_name]
        assert grown.address == before.segment(target).address
        assert grown.size % ALIGNMENT == 0
        assert grown.end >= kext_segment.end
        assert grown.size > before.segment(target).size
        assert (grown.max_protection, grown.initial_protection) == (
            before.segment(target).max_protection,
            before.segment(target).initial_protection,
        )
    # __PRELINK_TEXT keeps the page of the sparse index after the kext's __TEXT.
    text = original.segments["__TEXT"]
    assert image.segment(PRELINK_TEXT).end == align_up(text.end, ALIGNMENT) + ALIGNMENT


def test_external_slots_bind_to_the_kernel_and_to_the_closures_placed_symbol() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    image = MachO(setup.emit(kext).image)

    beta_export = setup.built.addresses["module_symbols"]["com.example.beta"][KEXT_MODULE_IMPORT]
    data = addresses["segments"]["__DATA"]
    data_const = addresses["segments"]["__DATA_CONST"]
    assert _word(image, data + 0x100) == NATIVE[KEXT_KERNEL_IMPORT]
    assert _word(image, data_const + 0x10) == NATIVE[KEXT_KERNEL_IMPORT] + 8
    assert _word(image, data + 0x108) == setup.placement.translate(beta_export) + 0x20


def test_the_local_slot_is_left_as_the_linker_wrote_it() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    image = MachO(setup.emit(kext).image)

    assert _word(image, addresses["segments"]["__DATA_CONST"] + 0x08) == addresses["local_function"]


def test_a_kernel_name_binds_to_the_kernel_even_when_a_module_defines_it_too() -> None:
    exports = {
        "com.example.beta": [
            (KEXT_MODULE_IMPORT, "__DATA_CONST", 0x40),
            (KEXT_KERNEL_IMPORT, "__DATA_CONST", 0x48),
        ]
    }
    setup = _setup(scene(gap=GAP, module_symbols=exports))
    kext, addresses = setup.kext()

    emission = setup.emit(kext)

    image = MachO(emission.image)
    assert _word(image, addresses["segments"]["__DATA"] + 0x100) == NATIVE[KEXT_KERNEL_IMPORT]
    resolved = emission.report["external_kext"]["resolved"]
    assert resolved["kernel_names"] == [KEXT_KERNEL_IMPORT]
    assert resolved["by_module"] == {"com.example.beta": [KEXT_MODULE_IMPORT]}


def test_every_slot_of_the_kext_joins_the_kaslr_offsets() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    emission = setup.emit(kext)
    image = MachO(emission.image)

    offsets = unpack_kaslr_offsets(_info(image)["_PrelinkLinkKASLROffsets"])
    prelink = image.segment(PRELINK_TEXT).address
    sites = [record["site"] - prelink for record in addresses["relocations"]]
    assert set(sites) <= set(offsets)
    assert len(offsets) == emission.report["sites"]["kaslr_offsets"] + len(sites)


def test_the_prelink_info_entry_follows_the_modules_with_its_keys_and_personalities() -> None:
    personalities = {"com.example.beta": {"Beta": {"IOClass": "BetaDriver"}}}
    setup = _setup(
        scene(gap=GAP, module_symbols=EXPORTS, personalities=personalities),
        plist=external_plist(personalities={"Dtv": {"IOClass": "BetaDriver"}}),
    )
    kext, addresses = setup.kext()

    emission = setup.emit(kext, drop_personalities=(("com.example.beta", "BetaDriver"),))

    entries = _info(MachO(emission.image))["_PrelinkInfoDictionary"]
    assert [entry["CFBundleIdentifier"] for entry in entries] == [
        "com.example.alpha",
        "com.example.beta",
        IDENTIFIER,
        "com.apple.kpi.libkern",
    ]
    assert "IOKitPersonalities" not in entries[1]
    entry = entries[2]
    text = addresses["segments"]["__TEXT"]
    assert entry["IOKitPersonalities"] == {"Dtv": {"IOClass": "BetaDriver"}}
    assert entry["OSBundleLibraries"] == {
        "com.example.beta": "1.0.0",
        "com.apple.kpi.libkern": "8.0.0",
    }
    assert entry["_PrelinkExecutableLoadAddr"] == text
    assert entry["_PrelinkExecutableSourceAddr"] == text
    assert entry["_PrelinkExecutableSize"] == PAGE
    assert entry["_PrelinkKmodInfo"] == addresses["kmod_info"]
    assert entry["_PrelinkBundlePath"] == "/System/Library/Extensions/DtvExample.kext"
    assert entry["_PrelinkExecutableRelativePath"] == "Contents/MacOS/DtvExample"


def test_a_kernel_interface_only_the_kext_names_is_emitted_from_the_collection() -> None:
    first = scene(gap=GAP, module_symbols=EXPORTS)
    entries = default_entries(("com.example.alpha", "com.example.beta"), first.addresses)
    iokit = {"CFBundleIdentifier": "com.apple.kpi.iokit", "OSKernelResource": True}
    built = scene(gap=GAP, module_symbols=EXPORTS, info_entries=[*entries, iokit])
    libraries = {"com.example.beta": "1.0.0", "com.apple.kpi.iokit": "8.0.0"}
    setup = _setup(built, plist=external_plist(libraries=libraries))
    kext, _addresses = setup.kext()

    emission = setup.emit(kext)

    identifiers = [
        entry["CFBundleIdentifier"]
        for entry in _info(MachO(emission.image))["_PrelinkInfoDictionary"]
    ]
    assert identifiers[-2:] == ["com.apple.kpi.iokit", "com.apple.kpi.libkern"]
    assert emission.report["closure"]["kernel_interfaces"] == [
        "com.apple.kpi.iokit",
        "com.apple.kpi.libkern",
    ]


def test_a_kpi_the_collection_lacks_is_accepted_with_a_warning() -> None:
    libraries = {"com.example.beta": "1.0.0", "com.apple.kpi.dsep": "8.0.0"}
    setup = _setup(plist=external_plist(libraries=libraries))
    kext, _addresses = setup.kext()

    emission = setup.emit(kext)

    assert emission.report["external_kext"]["libraries"]["missing_interfaces"] == [
        "com.apple.kpi.dsep"
    ]
    assert any("com.apple.kpi.dsep" in warning for warning in emission.report["warnings"])


def test_the_sparse_index_lists_the_kexts_header_last() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    emission = setup.emit(kext)
    image = MachO(emission.image)

    (section,) = [s for s in image.segment(PRELINK_TEXT).sections if s.name == "__macho_list"]
    headers = struct.unpack(f"<{section.size // 8}Q", image.read(section.address, section.size))
    assert headers[-1] == addresses["segments"]["__TEXT"]
    assert list(headers) == sorted(headers)
    assert len(headers) == len(setup.closure) + 1
    assert section.address >= addresses["header_end"]
    assert section.address + section.size <= image.segment(PRELINK_TEXT).end


def test_the_in_image_header_names_where_the_kexts_bytes_are_in_the_output_file() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    emission = setup.emit(kext)
    image = MachO(emission.image)

    text = addresses["segments"]["__TEXT"]
    module = MachO(emission.image, image.offset_of(text, 32))
    original = MachO(kext)
    for segment in module.segments:
        assert segment.address == addresses["segments"][segment.name]
        assert segment.file_offset == image.offset_of(segment.address, 1)
        for section in segment.sections:
            assert section.file_offset == image.offset_of(section.address, 1)
    assert {symbol.name: symbol.value for symbol in module.symbols()} == {
        symbol.name: symbol.value for symbol in original.symbols()
    }
    linkedit = module.segment("__LINKEDIT").file_offset
    source = original.segment("__LINKEDIT").file_offset

    def field(image: MachO, kind: int, at: int) -> int:
        found = image.command(kind)
        assert found is not None
        return struct.unpack_from("<I", image.data, found[0] + at)[0]

    # vmaddr - fileoff is what OSKext derives the linkedit base from: the linker's value is kept,
    # and every offset into __LINKEDIT moved with it.
    for kind, at in ((0x2, 8), (0x2, 16), (0x26, 8), (0xB, 64), (0xB, 72)):
        assert field(module, kind, at) - linkedit == field(original, kind, at) - source
    extreloff, locreloff = field(module, 0xB, 64), field(module, 0xB, 72)
    assert (field(module, 0xB, 68), field(module, 0xB, 76)) == (3, 1)
    source_ext, source_loc = field(original, 0xB, 64), field(original, 0xB, 72)
    assert emission.image[extreloff : extreloff + 24] == kext[source_ext : source_ext + 24]
    assert emission.image[locreloff : locreloff + 8] == kext[source_loc : source_loc + 8]


def test_a_zero_fill_tail_is_written_as_zeros() -> None:
    setup = _setup()
    kext, addresses = setup.kext(file_sizes={"__DATA": 0x1000})

    image = MachO(setup.emit(kext).image)

    data = addresses["segments"]["__DATA"]
    assert image.read(data + 0x1000, PAGE - 0x1000) == bytes(PAGE - 0x1000)


def test_prelink_info_moves_after_a_grown_last_family() -> None:
    kernel = MachO(scene().kernel)
    anchor = align_up(max(segment.end for segment in kernel.segments if segment.size), ALIGNMENT)
    setup = _setup(anchor=anchor)
    kext, addresses = setup.kext()

    plain = MachO(emit(setup.kernel, setup.collection, setup.closure, setup.placement).image)
    image = MachO(setup.emit(kext).image)

    linkedit = image.segment("__PLK_LINKEDIT")
    assert plain.segment(PRELINK_INFO).address == plain.segment("__PLK_LINKEDIT").end
    assert linkedit.end > plain.segment("__PLK_LINKEDIT").end
    assert image.segment(PRELINK_INFO).address == align_up(linkedit.end, ALIGNMENT)
    assert linkedit.end >= addresses["segments"]["__LINKEDIT"] + 1


def test_the_report_describes_the_external_kext() -> None:
    setup = _setup()
    kext, addresses = setup.kext()

    report = setup.emit(kext).report["external_kext"]

    assert report["identifier"] == IDENTIFIER
    assert report["sha256"] == hashlib.sha256(kext).hexdigest()
    assert [segment["name"] for segment in report["segments"]] == [
        name for name, _ in EXTERNAL_TARGETS
    ]
    assert {segment["name"]: segment["family"] for segment in report["segments"]} == dict(
        EXTERNAL_TARGETS
    )
    assert {segment["name"]: int(segment["address"], 16) for segment in report["segments"]} == (
        addresses["segments"]
    )
    assert report["relocations"] == {"external": 3, "local": 1, "kaslr_offsets": 4}
    assert report["resolved"]["kernel"] == 1
    assert report["resolved"]["closure"] == 1
    assert report["resolved"]["kernel_names"] == [KEXT_KERNEL_IMPORT]
    assert report["resolved"]["by_module"] == {"com.example.beta": [KEXT_MODULE_IMPORT]}
    assert report["kmod_info"] == {
        "address": f"0x{addresses['kmod_info']:x}",
        "kmod_address": "0x0",
        "name": "com-darwintv-example",
    }
    assert report["plan"]["ld_flags"] == setup.plan.ld_flags
    assert report["plan"]["placement"] == {name: {"place": "end"} for name, _ in EXTERNAL_TARGETS}
    assert all(
        segment["place"] == "end" and "between" not in segment for segment in report["segments"]
    )
    assert report["warnings"] == []


def test_a_kmod_address_at_the_kexts_own_text_is_accepted() -> None:
    setup = _setup()
    kext, addresses = setup.kext(kmod_address=0)
    text_kext, _ = setup.kext(kmod_address=addresses["segments"]["__TEXT"])

    report = setup.emit(text_kext).report["external_kext"]

    assert int(report["kmod_info"]["kmod_address"], 16) == addresses["segments"]["__TEXT"]
    assert setup.emit(kext).report["external_kext"]["kmod_info"]["kmod_address"] == "0x0"


# -- refusals -------------------------------------------------------------------------------------


@pytest.mark.parametrize(
    "change, message",
    [
        ({"r_type": 2}, "ARM64_RELOC_BRANCH26"),
        ({"pcrel": 1}, "r_pcrel 1"),
        ({"length": 2}, "r_length 2"),
        ({"scattered": True}, "scattered"),
    ],
)
def test_a_relocation_that_is_not_a_64_bit_unsigned_pointer_is_refused(
    change: dict[str, Any], message: str
) -> None:
    setup = _setup()
    kext, _addresses = setup.kext(
        relocations=(KextReloc("__DATA", 0x100, symbol=KEXT_KERNEL_IMPORT, **change),)
    )

    with pytest.raises(UnsupportedFormat, match=message):
        setup.emit(kext)


def test_an_external_relocation_of_a_defined_symbol_is_refused() -> None:
    setup = _setup()
    kext, _addresses = setup.kext(relocations=(KextReloc("__DATA", 0x100, symbol="_kmod_info"),))

    with pytest.raises(UnsupportedFormat, match="_kmod_info.*not an undefined external symbol"):
        setup.emit(kext)


def test_an_unresolved_name_is_refused_and_named() -> None:
    setup = _setup()
    names = [f"_missing_{index:02}" for index in range(12)]
    kext, _addresses = setup.kext(
        imports=(KEXT_KERNEL_IMPORT, *names),
        relocations=tuple(
            KextReloc("__DATA", 0x100 + 8 * index, symbol=name) for index, name in enumerate(names)
        ),
    )

    with pytest.raises(SymbolError) as refused:
        setup.emit(kext)

    message = str(refused.value)
    assert "12 external name(s)" in message
    assert "_missing_00" in message and "_missing_09" in message
    assert "_missing_10" not in message
    assert "and 2 more" in message


def test_a_name_two_modules_define_at_different_addresses_is_refused() -> None:
    exports = {
        "com.example.alpha": [(KEXT_MODULE_IMPORT, "__DATA", 0x40)],
        "com.example.beta": [(KEXT_MODULE_IMPORT, "__DATA_CONST", 0x40)],
    }
    setup = _setup(scene(gap=GAP, module_symbols=exports))
    kext, _addresses = setup.kext()

    with pytest.raises(SymbolError, match="define at different addresses") as refused:
        setup.emit(kext)

    assert "com.example.alpha at 0x" in str(refused.value)
    assert "com.example.beta at 0x" in str(refused.value)


def test_a_segment_not_at_its_planned_address_is_refused() -> None:
    setup = _setup()
    moved = dict(setup.addresses)
    moved["__DATA"] += PAGE
    kext, _addresses = external_kext(moved)

    with pytest.raises(PlacementError) as refused:
        setup.emit(kext)

    message = str(refused.value)
    assert f"__DATA expected 0x{setup.addresses['__DATA']:x}, linked at 0x{moved['__DATA']:x}" in (
        message
    )
    assert "-segaddr __DATA" in message


def test_a_kext_that_does_not_fit_before_the_next_family_is_refused() -> None:
    setup = _setup(scene(module_symbols=EXPORTS))  # no gap: __PLK_DATA_CONST follows at once
    kext, _addresses = setup.kext()

    with pytest.raises(PlacementError, match="does not fit.*__TEXT.*__PLK_DATA_CONST"):
        setup.emit(kext)


def test_a_segment_bigger_than_its_room_is_refused() -> None:
    setup = _setup()
    room = {item.segment: item.room for item in setup.plan.segments}["__DATA"]
    assert room is not None
    kext, _addresses = setup.kext(sizes={"__DATA": room + PAGE})

    with pytest.raises(PlacementError, match="__DATA .*grows __PRELINK_DATA.*__PLK_LINKEDIT"):
        setup.emit(kext)


def test_a_kext_that_would_reach_a_kernel_segment_is_refused() -> None:
    probe = _setup()
    span = _family_end(probe, "__PLK_LINKEDIT") - probe.placement.anchor
    setup = _setup(anchor=NATIVE_BASE - span)
    assert setup.addresses["__LINKEDIT"] == NATIVE_BASE
    kext, _addresses = setup.kext()

    with pytest.raises(PlacementError, match="__LINKEDIT.*the kernel's __TEXT"):
        setup.emit(kext)


def test_a_kext_without_kmod_info_is_refused() -> None:
    setup = _setup()
    kext, _addresses = setup.kext(kmod_info=False)

    with pytest.raises(EmissionError, match="defines no _kmod_info"):
        setup.emit(kext)


def test_a_kmod_address_that_is_neither_zero_nor_its_text_is_refused() -> None:
    setup = _setup()
    kext, _addresses = setup.kext(kmod_address=0x1234)

    with pytest.raises(EmissionError, match="kmod_info.address is 0x1234"):
        setup.emit(kext)


def test_an_arm64e_kext_is_refused() -> None:
    setup = _setup()
    kext, _addresses = setup.kext(subtype=0x80000002)

    with pytest.raises(UnsupportedFormat, match="arm64e"):
        setup.emit(kext)


def test_a_file_that_is_not_a_kext_bundle_is_refused() -> None:
    setup = _setup()
    kext, _addresses = setup.kext(filetype=8)

    with pytest.raises(MachOError, match="not an MH_KEXT_BUNDLE"):
        setup.emit(kext)


def test_a_local_slot_that_points_outside_the_kext_is_refused() -> None:
    setup = _setup()
    kext, _addresses = setup.kext(
        relocations=(KextReloc("__DATA_CONST", 0x08, value=NATIVE_BASE + 0x10),)
    )

    with pytest.raises(EmissionError, match="not inside one of the kext's segments"):
        setup.emit(kext)


def test_a_kext_named_like_a_module_of_the_closure_is_refused() -> None:
    setup = _setup(plist=external_plist(identifier="com.example.beta"), roots=ROOTS)
    kext, _addresses = setup.kext()

    with pytest.raises(ClosureError, match="also a bundle of the closure"):
        setup.emit(kext)


# -- holes ----------------------------------------------------------------------------------------


def _hole_scene(
    *,
    data_const_end_gap: int = 0,
    data_const_beta_offset: int = 3 * PAGE + 0x600,
    data_const_size: int = 4 * PAGE,
    data_end_gap: int = 0,
    data_beta_offset: int = 3 * PAGE + 0x1000,
    data_size: int = 4 * PAGE,
    text_exec_end_gap: int = 2 * PAGE,
    alpha_data_const: bytes | None = None,
    beta_data_const: bytes | None = None,
    alpha_data: bytes | None = None,
    beta_data: bytes | None = None,
) -> Scene:
    """A scene with configurable holes and end gaps in ``__PLK_DATA_CONST``/``__PRELINK_DATA``."""
    seg_bytes: dict[tuple[str, str], bytes] = {}
    if alpha_data_const is not None:
        seg_bytes[("com.example.alpha", "__DATA_CONST")] = alpha_data_const
    if beta_data_const is not None:
        seg_bytes[("com.example.beta", "__DATA_CONST")] = beta_data_const
    if alpha_data is not None:
        seg_bytes[("com.example.alpha", "__DATA")] = alpha_data
    if beta_data is not None:
        seg_bytes[("com.example.beta", "__DATA")] = beta_data
    return scene(
        module_symbols=EXPORTS,
        region_sizes={"__DATA_CONST": data_const_size, "__DATA": data_size},
        region_gaps={
            "__PRELINK_TEXT": GAP,
            "__DATA_CONST": data_const_end_gap,
            "__TEXT_EXEC": text_exec_end_gap,
            "__DATA": data_end_gap,
        },
        module_offsets={
            "com.example.beta": {
                "__DATA_CONST": data_const_beta_offset,
                "__DATA": data_beta_offset,
            }
        },
        segment_bytes=seg_bytes or None,
    )


def test_a_narrow_end_and_wide_hole_places_segments_in_the_hole(tmp_path: Path) -> None:
    alpha_dc = bytes((0xA0 + (i % 0x30)) for i in range(0x400))
    beta_dc = bytes((0xB0 + (i % 0x30)) for i in range(0x400))
    alpha_data = bytes((0xC0 + (i % 0x20)) for i in range(0x400))
    beta_data = bytes((0xD0 + (i % 0x20)) for i in range(0x400))
    built = _hole_scene(
        data_const_end_gap=0,
        data_const_beta_offset=3 * PAGE + 0x600,
        data_end_gap=0,
        data_beta_offset=3 * PAGE + 0x1000,
        alpha_data_const=alpha_dc,
        beta_data_const=beta_dc,
        alpha_data=alpha_data,
        beta_data=beta_data,
    )
    setup = _setup(built)
    planned = {item.segment: item for item in setup.plan.segments}

    # __DATA_CONST: end room is 0, hole is align_up(alpha.end, 0x4000)..beta.start = 0x8600.
    dc_base = setup.placement.translate(setup.placement.family("__PLK_DATA_CONST").address)
    dc_alpha_end = setup.placement.translate(
        built.addresses["segments"]["com.example.alpha"]["__DATA_CONST"] + 0x400
    )
    dc_beta_start = setup.placement.translate(
        built.addresses["segments"]["com.example.beta"]["__DATA_CONST"]
    )
    dc_hole_start = align_up(dc_alpha_end, ALIGNMENT)
    assert dc_hole_start == dc_base + PAGE
    assert planned["__DATA_CONST"] == PlannedSegment(
        segment="__DATA_CONST",
        family="__PLK_DATA_CONST",
        address=dc_hole_start,
        room=dc_beta_start - dc_hole_start,
        place=PLACE_HOLE,
        between=("com.example.alpha", "com.example.beta"),
    )
    assert planned["__DATA_CONST"].room == 2 * PAGE + 0x600

    # __DATA: end room is PAGE (__PRELINK_INFO sits between __DATA and __LINKEDIT), hole is 0x9000.
    data_alpha_end = setup.placement.translate(
        built.addresses["segments"]["com.example.alpha"]["__DATA"] + 0x400
    )
    data_beta_start = setup.placement.translate(
        built.addresses["segments"]["com.example.beta"]["__DATA"]
    )
    data_hole_start = align_up(data_alpha_end, ALIGNMENT)
    assert planned["__DATA"] == PlannedSegment(
        segment="__DATA",
        family="__PRELINK_DATA",
        address=data_hole_start,
        room=data_beta_start - data_hole_start,
        place=PLACE_HOLE,
        between=("com.example.alpha", "com.example.beta"),
    )
    assert planned["__DATA"].room == 2 * PAGE + 0x1000

    # __TEXT, __TEXT_EXEC and __LINKEDIT stay at the end.
    for seg in ("__TEXT", "__TEXT_EXEC", "__LINKEDIT"):
        assert planned[seg].place == PLACE_END
        assert planned[seg].between is None

    # JSON plan document carries "place" and "between" for every segment.
    doc = plan_document(
        setup.plan,
        roots=setup.closure.roots,
        placement=setup.placement,
        inputs={"kernel": ("k", built.kernel), "collection": ("c", built.collection)},
    )
    assert doc["placement"] == {
        "__TEXT": {"place": "end"},
        "__TEXT_EXEC": {"place": "end"},
        "__DATA_CONST": {
            "place": "hole",
            "between": ["com.example.alpha", "com.example.beta"],
        },
        "__DATA": {
            "place": "hole",
            "between": ["com.example.alpha", "com.example.beta"],
        },
        "__LINKEDIT": {"place": "end"},
    }

    # Emit both without and with the external kext (with a zero-fill tail in __DATA too).
    plain = emit(setup.kernel, setup.collection, setup.closure, setup.placement)
    before = MachO(plain.image)
    kext, addresses = setup.kext(file_sizes={"__DATA": 0x1000})
    emission = setup.emit(kext)
    image = MachO(emission.image)

    # Families with hole-placed segments keep their exact size; end-placed families grow.
    for target in ("__PLK_DATA_CONST", "__PRELINK_DATA"):
        assert image.segment(target).address == before.segment(target).address
        assert image.segment(target).size == before.segment(target).size
    for target in (PRELINK_TEXT, "__PLK_TEXT_EXEC", LINKEDIT):
        assert image.segment(target).size > before.segment(target).size

    # Emitted bytes of our hole-placed segments match the kext (with relocated slots and zero tail).
    original = ExternalKext(kext, setup.info)
    slots = {record["site"] for record in addresses["relocations"]}
    for seg_name in ("__DATA_CONST", "__DATA"):
        segment = original.segments[seg_name]
        expected = bytearray(original.read(segment.address, segment.size))
        emitted = bytearray(image.read(segment.address, segment.size))
        for site in slots:
            if segment.contains(site, 8):
                expected[site - segment.address : site - segment.address + 8] = bytes(8)
                emitted[site - segment.address : site - segment.address + 8] = bytes(8)
        assert emitted == expected, seg_name
    # Zero padding between neighbours and our segment, and zero-fill tail inside our __DATA.
    assert image.read(dc_alpha_end, dc_hole_start - dc_alpha_end) == bytes(
        dc_hole_start - dc_alpha_end
    )
    dc_kext_end = original.segments["__DATA_CONST"].end
    assert image.read(dc_kext_end, dc_beta_start - dc_kext_end) == bytes(
        dc_beta_start - dc_kext_end
    )
    data_kext = original.segments["__DATA"]
    assert image.read(data_kext.address + 0x1000, PAGE - 0x1000) == bytes(PAGE - 0x1000)
    assert image.read(data_kext.end, data_beta_start - data_kext.end) == bytes(
        data_beta_start - data_kext.end
    )

    # Both neighbours in __PLK_DATA_CONST and __PRELINK_DATA are byte-for-byte identical to plain.
    for module in ("com.example.alpha", "com.example.beta"):
        for seg_name in ("__DATA_CONST", "__DATA"):
            addr = setup.placement.translate(built.addresses["segments"][module][seg_name])
            assert image.read(addr, 0x400) == before.read(addr, 0x400), (module, seg_name)
            # Confirm the marker bytes (past the kmod_info / pointer site) are genuinely non-zero.
            assert image.read(addr + 0x200, 0x100) != bytes(0x100)

    # Pointer slots inside hole-placed segments are resolved and listed in _PrelinkLinkKASLROffsets.
    beta_export = built.addresses["module_symbols"]["com.example.beta"][KEXT_MODULE_IMPORT]
    assert _word(image, addresses["segments"]["__DATA_CONST"] + 0x08) == addresses["local_function"]
    assert _word(image, addresses["segments"]["__DATA_CONST"] + 0x10) == (
        NATIVE[KEXT_KERNEL_IMPORT] + 8
    )
    assert _word(image, addresses["segments"]["__DATA"] + 0x100) == NATIVE[KEXT_KERNEL_IMPORT]
    assert _word(image, addresses["segments"]["__DATA"] + 0x108) == (
        setup.placement.translate(beta_export) + 0x20
    )
    offsets = unpack_kaslr_offsets(_info(image)["_PrelinkLinkKASLROffsets"])
    prelink = image.segment(PRELINK_TEXT).address
    kext_sites = [record["site"] - prelink for record in addresses["relocations"]]
    assert set(kext_sites) <= set(offsets)
    assert len(offsets) == emission.report["sites"]["kaslr_offsets"] + len(kext_sites)

    # _kmod_info in hole-placed __DATA is intact and named in __PRELINK_INFO.
    entries_by_id = {
        entry["CFBundleIdentifier"]: entry for entry in _info(image)["_PrelinkInfoDictionary"]
    }
    assert entries_by_id[IDENTIFIER]["_PrelinkKmodInfo"] == addresses["kmod_info"]
    assert emission.report["external_kext"]["kmod_info"]["address"] == (
        f"0x{addresses['kmod_info']:x}"
    )

    # Report and CLI round-trip agree on placement metadata.
    report_segs = {item["name"]: item for item in emission.report["external_kext"]["segments"]}
    assert report_segs["__DATA_CONST"]["place"] == "hole"
    assert report_segs["__DATA_CONST"]["between"] == ["com.example.alpha", "com.example.beta"]
    assert report_segs["__DATA"]["place"] == "hole"
    assert report_segs["__DATA"]["between"] == ["com.example.alpha", "com.example.beta"]
    assert report_segs["__TEXT"]["place"] == "end"
    assert "between" not in report_segs["__TEXT"]
    assert emission.report["external_kext"]["plan"]["placement"] == doc["placement"]

    # CLI --external-plan writes the JSON with "placement" and --external-kext consumes it.
    kernel_path = tmp_path / "kernel"
    coll_path = tmp_path / "collection.bin"
    plist_path = tmp_path / "Info.plist"
    plan_path = tmp_path / "plan.json"
    kext_path = tmp_path / "DtvExample"
    out_path = tmp_path / "out" / "kernel.prelinked"
    kernel_path.write_bytes(built.kernel)
    coll_path.write_bytes(built.collection)
    plist_path.write_bytes(external_plist())
    kext_path.write_bytes(kext)
    common = [
        "--kernel",
        str(kernel_path),
        "--collection",
        str(coll_path),
        "--root",
        "com.example.alpha",
        "--external-plist",
        str(plist_path),
        "--quiet",
    ]
    assert main([*common, "--external-plan", str(plan_path)]) == 0
    cli_plan = json.loads(plan_path.read_text())
    assert cli_plan["placement"] == doc["placement"]
    assert main([*common, "--external-kext", str(kext_path), "--output", str(out_path)]) == 0


def test_a_wide_end_at_least_1mib_stays_at_end_despite_a_larger_hole() -> None:
    # End room is exactly 1 MiB (END_ROOM_THRESHOLD); hole is 1 MiB + 1 page (larger!).
    built = _hole_scene(
        data_const_end_gap=END_ROOM_THRESHOLD,
        data_const_beta_offset=END_ROOM_THRESHOLD + 2 * PAGE,
        data_const_size=END_ROOM_THRESHOLD + 3 * PAGE,
    )
    setup = _setup(built)
    dc = setup.plan.planned("__DATA_CONST")

    assert dc.place == PLACE_END
    assert dc.between is None
    assert dc.address == _family_end(setup, "__PLK_DATA_CONST")
    assert dc.room == END_ROOM_THRESHOLD


@pytest.mark.parametrize("end_gap", [3 * PAGE, 2 * PAGE])
def test_an_end_narrower_than_1mib_but_at_least_as_large_as_any_hole_stays_at_end(
    end_gap: int,
) -> None:
    # Hole is 2 pages (0x8000); end_gap is 3 pages (> hole) or 2 pages (== hole), both < 1 MiB.
    built = _hole_scene(
        data_const_end_gap=end_gap,
        data_const_beta_offset=3 * PAGE,
        data_const_size=4 * PAGE,
    )
    setup = _setup(built)
    dc = setup.plan.planned("__DATA_CONST")

    assert end_gap < END_ROOM_THRESHOLD
    assert dc.place == PLACE_END
    assert dc.between is None
    assert dc.address == _family_end(setup, "__PLK_DATA_CONST")
    assert dc.room == end_gap


def test_an_unlimited_end_stays_at_end_despite_a_hole() -> None:
    # Put __PRELINK_DATA last with nothing above it by dropping __PLK_LINKEDIT above the kernel.
    built = _hole_scene(data_beta_offset=3 * PAGE, data_size=4 * PAGE)
    kernel = MachO(built.kernel)
    anchor = align_up(max(segment.end for segment in kernel.segments if segment.size), ALIGNMENT)
    setup = _setup(built, anchor=anchor)
    # Remove __PLK_LINKEDIT from placement so __PRELINK_DATA has unlimited (None) room at its end.
    without_linkedit = replace(
        setup.placement,
        families=tuple(f for f in setup.placement.families if f.target != LINKEDIT),
    )
    # Add back a dummy __PLK_LINKEDIT below? Easier: check with a placement where __PRELINK_DATA
    # is the highest family, by placing __PLK_LINKEDIT below __PRELINK_DATA? No, just verify
    # plan_external when end_room is None by having __PRELINK_DATA above __PLK_LINKEDIT.
    families_by_target = {f.target: f for f in setup.placement.families}
    linkedit = families_by_target[LINKEDIT]
    data_family = families_by_target["__PRELINK_DATA"]
    # Move __PRELINK_DATA's collection base above __PLK_LINKEDIT so nothing follows it.
    shift = align_up(linkedit.end, ALIGNMENT) - data_family.address
    moved_data = replace(
        data_family,
        address=data_family.address + shift,
        segments=tuple(
            PlacedSegment(
                module=p.module,
                segment=replace(p.segment, address=p.segment.address + shift),
            )
            for p in data_family.segments
        ),
    )
    reordered = replace(
        without_linkedit,
        families=tuple(
            moved_data if f.target == "__PRELINK_DATA" else f for f in setup.placement.families
        ),
    )
    plan = plan_external(kernel, setup.closure, reordered)
    data_plan = plan.planned("__DATA")

    assert data_plan.room is None
    assert data_plan.place == PLACE_END
    assert data_plan.between is None


@pytest.mark.parametrize(
    "end_gap, beta_offset",
    [
        # alpha ends at +0x500; beta starts at +0x6000 -> raw gap 0x5b00 > end_gap (0x4000),
        # but aligned hole +0x4000..+0x6000 has room 0x2000 < 0x4000.
        (PAGE, PAGE + 0x2000),
        # alpha ends at +0x500; beta starts at +0x4000 -> raw gap 0x3b00 > end_gap (0),
        # but aligned hole +0x4000..+0x4000 has room 0.
        (0, PAGE),
    ],
)
def test_a_hole_that_loses_its_room_once_aligned_stays_at_end(
    end_gap: int, beta_offset: int
) -> None:
    built = _hole_scene(
        data_const_end_gap=end_gap,
        data_const_beta_offset=beta_offset,
        data_const_size=2 * PAGE,
    )
    setup = _setup(built)
    dc = setup.plan.planned("__DATA_CONST")

    assert dc.place == PLACE_END
    assert dc.between is None
    assert dc.address == _family_end(setup, "__PLK_DATA_CONST")
    assert dc.room == end_gap


def test_two_equal_holes_pick_the_first() -> None:
    # Three modules: alpha (+0x100..+0x500), beta (+0xc000..+0xc400), gamma (+0x18000..+0x18400).
    # Hole 1: +0x4000..+0xc000 (0x8000); Hole 2: +0x10000..+0x18000 (0x8000). End gap: 0.
    built = scene(
        modules=("com.example.alpha", "com.example.beta", "com.example.gamma"),
        module_symbols=EXPORTS,
        region_sizes={"__DATA_CONST": 7 * PAGE},
        region_gaps={"__PRELINK_TEXT": GAP, "__DATA_CONST": 0, "__TEXT_EXEC": 2 * PAGE},
        module_offsets={
            "com.example.beta": {"__DATA_CONST": 3 * PAGE},
            "com.example.gamma": {"__DATA_CONST": 6 * PAGE},
        },
    )
    setup = _setup(built, roots=("com.example.alpha", "com.example.gamma"))
    dc = setup.plan.planned("__DATA_CONST")
    dc_base = setup.placement.translate(setup.placement.family("__PLK_DATA_CONST").address)

    assert dc.place == PLACE_HOLE
    assert dc.address == dc_base + PAGE
    assert dc.room == 2 * PAGE
    assert dc.between == ("com.example.alpha", "com.example.beta")


def test_a_kext_larger_than_its_planned_hole_is_refused() -> None:
    # Hole room is 2 pages + 0x600 (0x8600); a 3-page (0xc000) __DATA_CONST does not fit.
    built = _hole_scene(
        data_const_end_gap=0,
        data_const_beta_offset=3 * PAGE + 0x600,
    )
    setup = _setup(built)
    dc = setup.plan.planned("__DATA_CONST")
    assert dc.place == PLACE_HOLE
    assert dc.room == 2 * PAGE + 0x600
    kext, _addresses = setup.kext(sizes={"__DATA_CONST": 3 * PAGE})

    with pytest.raises(PlacementError) as refused:
        setup.emit(kext)

    message = str(refused.value)
    assert "does not fit" in message
    assert "__DATA_CONST" in message
    assert f"0x{dc.address:x}..0x{dc.address + 3 * PAGE:x}" in message
    assert f"0x{dc.address:x}..0x{dc.address + dc.room:x}" in message
    assert "com.example.alpha" in message and "com.example.beta" in message


def test_grow_placement_refuses_hole_underflow_and_non_neighbour_module_overlap() -> None:
    # Three modules: alpha (+0x100..+0x500), beta (+0x5000..+0x5400), gamma (+0xc000..+0xc400).
    built = scene(
        modules=("com.example.alpha", "com.example.beta", "com.example.gamma"),
        module_symbols=EXPORTS,
        region_sizes={"__DATA_CONST": 4 * PAGE},
        region_gaps={"__PRELINK_TEXT": GAP, "__DATA_CONST": 0, "__TEXT_EXEC": 2 * PAGE},
        module_offsets={
            "com.example.beta": {"__DATA_CONST": PAGE + 0x1000},
            "com.example.gamma": {"__DATA_CONST": 3 * PAGE},
        },
    )
    setup = _setup(built, roots=("com.example.alpha", "com.example.gamma"))
    dc = setup.plan.planned("__DATA_CONST")
    assert dc.place == PLACE_HOLE
    assert dc.between == ("com.example.beta", "com.example.gamma")

    # (a) Segment starts inside the alignment padding before hole_start (overlaps no module,
    #     so only the planned-hole lower bound catches it).
    shifted_addresses = dict(setup.addresses)
    shifted_addresses["__DATA_CONST"] = dc.address - 0x1000
    early_kext = ExternalKext(
        external_kext(shifted_addresses, sizes={"__DATA_CONST": 0x1000})[0], setup.info
    )
    with pytest.raises(PlacementError, match="does not lie inside the planned __PLK_DATA_CONST"):
        grow_placement(setup.placement, setup.kernel, early_kext, setup.plan)

    # (b) Forged plan claims a hole between alpha and gamma spanning right across beta: the kext
    #     lies wholly inside the forged hole bounds, yet grow_placement checks every module segment
    #     of the family and refuses the overlap with beta.
    dc_base = setup.placement.translate(setup.placement.family("__PLK_DATA_CONST").address)
    forged_hole_addr = dc_base + PAGE
    forged_hole_room = 2 * PAGE
    forged_plan = ExternalPlan(
        segments=tuple(
            PlannedSegment(
                segment="__DATA_CONST",
                family="__PLK_DATA_CONST",
                address=forged_hole_addr,
                room=forged_hole_room,
                place=PLACE_HOLE,
                between=("com.example.alpha", "com.example.gamma"),
            )
            if item.segment == "__DATA_CONST"
            else item
            for item in setup.plan.segments
        )
    )
    forged_addresses = {item.segment: item.address for item in forged_plan.segments}
    overlap_kext = ExternalKext(
        external_kext(forged_addresses, sizes={"__DATA_CONST": 2 * PAGE})[0], setup.info
    )
    with pytest.raises(PlacementError) as refused:
        grow_placement(setup.placement, setup.kernel, overlap_kext, forged_plan)

    message = str(refused.value)
    assert "com.example.beta" in message
    assert f"0x{forged_hole_addr:x}..0x{forged_hole_addr + 2 * PAGE:x}" in message


def test_hole_uses_end_of_every_module_segment_below_when_segments_nest() -> None:
    # alpha runs far past beta (nested inside alpha); the hole before gamma must start at
    # align_up(alpha.end, 0x4000), not align_up(beta.end, 0x4000).
    built = _hole_scene(data_const_end_gap=0, data_const_beta_offset=3 * PAGE)
    setup = _setup(built)
    dc_family = setup.placement.family("__PLK_DATA_CONST")
    base = dc_family.address
    alpha_seg = Segment(
        name="__DATA_CONST",
        address=base + 0x100,
        size=2 * PAGE,
        file_offset=0,
        file_size=2 * PAGE,
        max_protection=1,
        initial_protection=1,
        command_offset=0,
        sections=(),
    )
    nested_beta_seg = replace(alpha_seg, address=base + 0x200, size=0x400, file_size=0x400)
    gamma_seg = replace(alpha_seg, address=base + 4 * PAGE, size=0x400, file_size=0x400)
    nested_family = replace(
        dc_family,
        size=5 * PAGE,
        segments=(
            PlacedSegment("com.example.alpha", alpha_seg),
            PlacedSegment("com.example.beta", nested_beta_seg),
            PlacedSegment("com.example.gamma", gamma_seg),
        ),
    )
    # Keep __PLK_TEXT_EXEC right at nested_family.end so end_room is 0.
    te_family = setup.placement.family("__PLK_TEXT_EXEC")
    delta_te = nested_family.end - te_family.address
    shifted_te = replace(
        te_family,
        address=nested_family.end,
        segments=tuple(
            PlacedSegment(p.module, replace(p.segment, address=p.segment.address + delta_te))
            for p in te_family.segments
        ),
    )
    nested_placement = replace(
        setup.placement,
        families=tuple(
            nested_family
            if f.target == "__PLK_DATA_CONST"
            else (shifted_te if f.target == "__PLK_TEXT_EXEC" else f)
            for f in setup.placement.families
        ),
    )
    plan = plan_external(setup.kernel, setup.closure, nested_placement)
    dc = plan.planned("__DATA_CONST")

    expected_start = setup.placement.translate(align_up(alpha_seg.end, ALIGNMENT))
    assert expected_start == setup.placement.translate(base + 3 * PAGE)
    assert dc == PlannedSegment(
        segment="__DATA_CONST",
        family="__PLK_DATA_CONST",
        address=expected_start,
        room=PAGE,
        place=PLACE_HOLE,
        between=("com.example.alpha", "com.example.gamma"),
    )


def test_text_and_linkedit_never_go_in_a_hole() -> None:
    # __PRELINK_TEXT has a 4-page hole between alpha and beta and only 1 page of end room after the
    # sparse index reserve; __PLK_LINKEDIT has an 8-page hole between alpha's __LINKINFO and the
    # shared __LINKEDIT, and we pin the anchor so only 1 page sits between __PLK_LINKEDIT and the
    # kernel's __TEXT.  Neither __TEXT nor __LINKEDIT may use a hole.
    built = scene(
        module_symbols=EXPORTS,
        region_sizes={"__PRELINK_TEXT": 6 * PAGE, "__LINKEDIT": 0x30000},
        region_gaps={"__PRELINK_TEXT": 2 * PAGE, "__DATA_CONST": 2 * PAGE, "__TEXT_EXEC": 2 * PAGE},
        module_offsets={"com.example.beta": {"__TEXT": 5 * PAGE}},
        linkinfo_slices={"com.example.alpha": (0x0, 0x400)},
        linkedit_slices={
            "com.example.alpha": (0x20000, 0x4000),
            "com.example.beta": (0x20000, 0x4000),
        },
    )
    probe = _setup(built)
    span = _family_end(probe, LINKEDIT) - probe.placement.anchor
    # Pin anchor so __PLK_LINKEDIT ends exactly 1 page below NATIVE_BASE (end_room = PAGE << hole).
    setup = _setup(built, anchor=NATIVE_BASE - span - PAGE)

    text = setup.plan.planned("__TEXT")
    linkedit = setup.plan.planned("__LINKEDIT")
    assert text.place == PLACE_END
    assert text.between is None
    assert text.address == _family_end(setup, PRELINK_TEXT)
    assert text.room == 0  # 2*PAGE gap - 1*PAGE layout index - 1*PAGE extra index reserve
    assert linkedit.place == PLACE_END
    assert linkedit.between is None
    assert linkedit.address == _family_end(setup, LINKEDIT)
    assert linkedit.room == PAGE

    # Even if a forged plan asks grow_placement to put __LINKEDIT in a hole, it is refused.
    linkedit_base = setup.placement.translate(setup.placement.family(LINKEDIT).address)
    forged_plan = ExternalPlan(
        segments=tuple(
            PlannedSegment(
                segment="__LINKEDIT",
                family=LINKEDIT,
                address=linkedit_base + PAGE,
                room=4 * PAGE,
                place=PLACE_HOLE,
                between=("com.example.alpha", "com.example.beta"),
            )
            if item.segment == "__LINKEDIT"
            else item
            for item in setup.plan.segments
        )
    )
    forged_kext = ExternalKext(
        external_kext({item.segment: item.address for item in forged_plan.segments})[0],
        setup.info,
    )
    with pytest.raises(PlacementError, match="cannot be placed in a hole of __PLK_LINKEDIT"):
        grow_placement(setup.placement, setup.kernel, forged_kext, forged_plan)


# -- no regression --------------------------------------------------------------------------------


@pytest.mark.parametrize("name", sorted(BASELINE))
def test_without_an_external_kext_the_fixtures_emit_what_they_always_did(name: str) -> None:
    built = scene() if name == "default" else branch_scene()
    kernel = MachO(built.kernel)
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), ("com.example.beta",), collection_image
    )
    placement = choose_placement(kernel, closure)

    emission = emit(kernel, collection_image, closure, placement, allow_missing=name == "branch")

    assert "external_kext" not in emission.report
    report = json.dumps(emission.report, sort_keys=True).encode()
    assert (
        hashlib.sha256(emission.image).hexdigest(),
        hashlib.sha256(report).hexdigest(),
    ) == BASELINE[name]
