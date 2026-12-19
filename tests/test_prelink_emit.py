"""Tests for :mod:`tools.prelink.emit` and the command line, end to end on synthetic images."""

from __future__ import annotations

import json
import struct
from collections.abc import Mapping, Sequence
from pathlib import Path
from typing import Any

import pytest
from prelink_fixtures import (
    DEFAULT_LINKEDIT_SLICE,
    KERNEL_CODE,
    KERNEL_SYMBOLS,
    MARKER_SYMBOL,
    MODULE_SIZE,
    NATIVE_BASE,
    NATIVE_PRELINK_TEXT,
    NATIVE_SYMBOLS,
    PAGE,
    ROOT_SEGMENTS,
    Scene,
    Site,
    collection,
    mach_header,
    metaclass_symbol,
    module_address,
    nat_kernel,
    scene,
)

from tools.prelink.__main__ import main
from tools.prelink.closure import resolve_closure
from tools.prelink.emit import check_native_kernel, emit
from tools.prelink.errors import EmissionError, PlacementError, PrelinkError, SymbolError
from tools.prelink.layout import ALIGNMENT, LINKEDIT, PRELINK_TEXT, choose_placement
from tools.prelink.macho import MH_FILESET, MachO, align_up
from tools.prelink.metadata import (
    collection_info,
    kaslr_offsets,
    prelink_entries,
    read_prelink_info,
    unpack_kaslr_offsets,
    write_prelink_info,
)

FILLED = (
    "__PRELINK_TEXT",
    "__PLK_TEXT_EXEC",
    "__PLK_DATA_CONST",
    "__PRELINK_DATA",
    "__PLK_LINKEDIT",
    "__PRELINK_INFO",
)


def _prepare(built=None):
    built = built or scene()
    kernel = MachO(built.kernel)
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), ("com.example.beta",), collection_image
    )
    placement = choose_placement(kernel, closure)
    return built, kernel, collection_image, closure, placement


def test_the_emitted_image_fills_the_coalesced_segments_and_reads_back() -> None:
    built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    for name in FILLED:
        segment = image.segment(name)
        assert segment.size > 0
        assert segment.size % ALIGNMENT == 0
        assert segment.file_size == segment.size
        assert segment.file_offset % ALIGNMENT == 0
        assert segment.max_protection & segment.initial_protection == segment.initial_protection
    assert image.segment("__PLK_TEXT_EXEC").initial_protection & 4  # executable
    assert image.segment(PRELINK_TEXT).address == NATIVE_PRELINK_TEXT
    assert emission.report["output"]["segments"][PRELINK_TEXT]["size"] > 0
    assert emission.report["placement"]["anchor_reason"] == "placeholder"
    assert emission.report["closure"]["components"] == [
        "com.example.alpha",
        "com.example.beta",
    ]
    assert emission.report["closure"]["kernel_interfaces"] == ["com.apple.kpi.libkern"]
    assert len(emission.report["extents"]) == 8
    assert (
        emission.report["inputs"]["kernel"]["sha256"]
        == __import__("hashlib").sha256(built.kernel).hexdigest()
    )
    # The one collection-wide linkedit slice fills __PLK_LINKEDIT, shared by both modules.
    linkedit = emission.report["linkedit"]
    assert linkedit["segment"] == "__PLK_LINKEDIT"
    assert linkedit["shared_by"] == 2
    assert linkedit["modules"] == ["com.example.alpha", "com.example.beta"]
    assert linkedit["size"] == image.segment("__PLK_LINKEDIT").size
    assert linkedit["file_offset"] == image.segment("__PLK_LINKEDIT").file_offset
    assert int(linkedit["address"], 16) == image.segment("__PLK_LINKEDIT").address
    assert (
        linkedit["source_file_offset"]
        == built.addresses["linkedit"]["com.example.alpha"]["file_offset"]
    )


def test_every_pointer_site_is_rebased_or_bound_to_the_native_kernel() -> None:
    built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    native = {
        "_kernel_alpha": NATIVE_BASE + 0x8000 + 0x10,
        "_kernel_beta": NATIVE_BASE + 0x8000 + 0x40,
    }
    seen = {"closure": 0, "kernel": 0}
    for site in built.addresses["sites"]:
        value = struct.unpack("<Q", image.read(site["address"] + placement.delta, 8))[0]
        if placement.family_of(site["target"]) is not None:
            assert value == site["target"] + placement.delta
            seen["closure"] += 1
        else:
            name = next(
                name
                for name, address in built.addresses["kernel"].items()
                if address == site["target"]
            )
            assert value == native[name]
            seen["kernel"] += 1
    assert seen == {"closure": 2, "kernel": 2}
    assert emission.report["sites"] == {
        "total": 4,
        "by_class": {"closure": 2, "kernel": 2, "unresolved": 0},
        "by_family": {"__PLK_DATA_CONST": 2, "__PRELINK_DATA": 2},
        "by_module": {"com.example.alpha": 2, "com.example.beta": 2},
        "kernel_symbol_names": 2,
        "kaslr_offsets": 4,
    }


def test_the_prelink_info_names_every_module_and_rebases_its_kmod() -> None:
    _built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)
    segment = image.segment("__PRELINK_INFO")
    info = read_prelink_info(
        emission.image[segment.file_offset : segment.file_offset + segment.size]
    )

    assert sorted(info) == ["_PrelinkInfoDictionary", "_PrelinkKCID", "_PrelinkLinkKASLROffsets"]
    assert len(info["_PrelinkKCID"]) == 16
    entries = {entry["CFBundleIdentifier"]: entry for entry in info["_PrelinkInfoDictionary"]}
    assert sorted(entries) == ["com.apple.kpi.libkern", "com.example.alpha", "com.example.beta"]
    for identifier in ("com.example.alpha", "com.example.beta"):
        entry = entries[identifier]
        assert entry["_PrelinkExecutableLoadAddr"] == placement.translate(
            next(c.address for c in closure.components if c.identifier == identifier)
        )
        assert entry["_PrelinkExecutableSize"] == MODULE_SIZE["__TEXT"]
        assert entry["_PrelinkKmodInfo"] == placement.translate(
            next(c.kmod_info for c in closure.components if c.identifier == identifier)
        )
    assert entries["com.apple.kpi.libkern"]["OSKernelResource"] is True
    assert "com.apple.kernel" not in entries  # the kernel entry is not a module to place
    # The kmod's own address field points at its module's new header.
    for identifier in ("com.example.alpha", "com.example.beta"):
        address = entries[identifier]["_PrelinkKmodInfo"]
        offset = image.offset_of(address, 200) + 156
        assert (
            struct.unpack("<Q", emission.image[offset : offset + 8])[0]
            == entries[identifier]["_PrelinkExecutableLoadAddr"]
        )


def test_the_kaslr_offset_table_lists_every_rebased_site_from_prelink_text() -> None:
    _built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)
    segment = image.segment("__PRELINK_INFO")
    info = read_prelink_info(
        emission.image[segment.file_offset : segment.file_offset + segment.size]
    )
    offsets = unpack_kaslr_offsets(info["_PrelinkLinkKASLROffsets"])
    base = image.segment(PRELINK_TEXT).address

    assert len(offsets) == 4
    assert len(set(offsets)) == 4
    for offset in offsets:
        site = base + offset
        assert image.segment(PRELINK_TEXT).address <= site < 1 << 64
        assert placement.family_of(site - placement.delta) is not None


def test_the_sparse_index_holds_the_module_headers_lowest_first() -> None:
    _built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)
    prelink = image.segment(PRELINK_TEXT)
    index = next(section for section in prelink.sections if section.name == "__macho_list")

    values = struct.unpack(
        f"<{index.size // 8}Q", emission.image[index.file_offset : index.file_offset + index.size]
    )
    assert list(values) == sorted(address for _identifier, address in placement.headers)
    assert index.address + index.size <= prelink.address + prelink.size
    assert emission.report["sparse_index"]["size"] == index.size


def test_a_site_in_the_middle_of_a_kernel_symbol_is_a_named_error() -> None:
    built = scene(
        sites=(Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x20),),
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match="inside the kernel symbol _kernel_alpha") as refused:
        emit(kernel, collection_image, closure, placement)

    site = module_address("com.example.beta", "__DATA", 0x100)
    assert f"{site:#x}" in str(refused.value)  # the site
    assert "com.example.beta" in str(refused.value)  # the module
    assert f"{KERNEL_CODE + 0x20:#x}" in str(refused.value)  # the address


def test_an_unresolved_kernel_name_is_listed_and_kept_only_when_allowed() -> None:
    symbols = (*collection()[1]["kernel"].items(),)
    del symbols
    from prelink_fixtures import KERNEL_SYMBOLS

    missing = KERNEL_SYMBOLS + (("_kernel_missing", KERNEL_CODE + 0x80, 2),)
    built = scene(
        kernel_symbols=missing,
        sites=(Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x80),),
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(SymbolError, match="do not resolve"):
        emit(kernel, collection_image, closure, placement)

    emission = emit(kernel, collection_image, closure, placement, allow_missing=True)
    assert emission.report["unresolved"] == {
        "count": 1,
        "names": ["_kernel_missing"],
        "sites": [
            {
                "site": f"{module_address('com.example.beta', '__DATA', 0x100):#x}",
                "module": "com.example.beta",
                "target": f"{KERNEL_CODE + 0x80:#x}",
                "reason": "no name of the kernel target is defined by the native kernel",
                "names": ["_kernel_missing"],
            }
        ],
    }
    image = MachO(emission.image)
    kept = struct.unpack(
        "<Q", image.read(module_address("com.example.beta", "__DATA", 0x100) + placement.delta, 8)
    )[0]
    assert kept == KERNEL_CODE + 0x80  # left at the address it named in the collection


def test_a_pointer_that_leaves_the_closure_is_an_unresolved_site() -> None:
    built = scene()
    built = built.with_collection(
        collection(
            sites=(
                Site(
                    "com.example.alpha",
                    "__DATA",
                    0x100,
                    module_address("com.example.beta", "__TEXT_EXEC", 0x18),
                ),
            )
        )[0]
    )
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), ("com.example.alpha",), collection_image
    )
    kernel = MachO(built.kernel)
    placement = choose_placement(kernel, closure)

    with pytest.raises(SymbolError, match="neither in the closure nor in the kernel"):
        emit(kernel, collection_image, closure, placement)


def test_the_native_kernel_must_carry_the_sparse_prelink_abi() -> None:
    _built, kernel, _collection, _closure, _placement = _prepare()

    check_native_kernel(kernel)
    with pytest.raises(EmissionError, match=MARKER_SYMBOL):
        check_native_kernel(MachO(nat_kernel(marker=2)))
    with pytest.raises(EmissionError, match="not an MH_EXECUTE"):
        check_native_kernel(MachO(scene().collection))
    assert MachO(scene().collection).filetype == MH_FILESET


def test_the_header_must_have_room_for_the_index_section() -> None:
    built = scene(slack=0)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(EmissionError, match="no room for the .* load commands"):
        emit(kernel, collection_image, closure, placement)


def test_the_prelink_info_round_trips_through_apple_signed_integers() -> None:
    address = 0xFFFFFE0007621F70  # bit 63 set: Apple writes this as a negative decimal
    blob = write_prelink_info(
        {
            "_PrelinkInfoDictionary": [
                {"CFBundleIdentifier": "com.example.alpha", "_PrelinkExecutableLoadAddr": address}
            ],
            "_PrelinkKCID": bytes(16),
        }
    )

    assert f">{address - (1 << 64)}<".encode() in blob
    parsed = read_prelink_info(blob)
    assert parsed["_PrelinkInfoDictionary"][0]["_PrelinkExecutableLoadAddr"] == address
    assert unpack_kaslr_offsets(kaslr_offsets([0, 8, 0x10])) == (0, 8, 0x10)


def test_the_command_line_writes_an_image_and_a_report(tmp_path: Path) -> None:
    built = scene()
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
        ]
    )

    assert status == 0
    assert output.is_file()
    report = json.loads(output.with_suffix(".json").read_text())
    assert report["tool"] == "tools.prelink"
    assert report["closure"]["components"] == ["com.example.alpha", "com.example.beta"]
    assert MachO(output.read_bytes()).segment(PRELINK_TEXT).size > 0
    linkedit = report["linkedit"]
    assert linkedit["segment"] == "__PLK_LINKEDIT"
    assert linkedit["shared_by"] == 2
    assert linkedit["modules"] == ["com.example.alpha", "com.example.beta"]
    emitted = MachO(output.read_bytes()).segment("__PLK_LINKEDIT")
    assert int(linkedit["address"], 16) == emitted.address
    assert linkedit["size"] == emitted.size
    assert linkedit["file_offset"] == emitted.file_offset
    assert linkedit["source_file_offset"] == ROOT_SEGMENTS["__LINKEDIT"] + DEFAULT_LINKEDIT_SLICE[0]


def test_the_command_line_prints_the_linkedit_span(tmp_path: Path, capsys) -> None:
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
        ]
    )

    assert status == 0
    printed = capsys.readouterr().out
    assert "__PLK_LINKEDIT" in printed
    assert "shared by 2 module(s)" in printed
    source = ROOT_SEGMENTS["__LINKEDIT"] + DEFAULT_LINKEDIT_SLICE[0]
    assert f"from file offset {source:#x}" in printed


def test_the_command_line_exits_non_zero_when_it_refuses(tmp_path: Path) -> None:
    from prelink_fixtures import KERNEL_SYMBOLS

    built = scene(
        kernel_symbols=KERNEL_SYMBOLS + (("_kernel_missing", KERNEL_CODE + 0x80, 2),),
        sites=(Site("com.example.beta", "__DATA", 0x100, KERNEL_CODE + 0x80),),
    )
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    output = tmp_path / "kernel.prelinked"
    arguments = [
        "--kernel",
        str(kernel_path),
        "--collection",
        str(collection_path),
        "--root",
        "com.example.beta",
        "--output",
        str(output),
    ]

    assert main(arguments) == 1
    assert not output.exists()
    assert main([*arguments, "--allow-missing"]) == 0
    assert output.exists()


def test_the_command_line_refuses_a_colliding_anchor(tmp_path: Path) -> None:
    built = scene()
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)

    status = main(
        [
            "--kernel",
            str(kernel_path),
            "--collection",
            str(collection_path),
            "--root",
            "com.example.beta",
            "--anchor",
            hex(NATIVE_BASE),
            "--output",
            str(tmp_path / "kernel.prelinked"),
        ]
    )

    assert status == 1
    assert not (tmp_path / "kernel.prelinked").exists()


def test_a_refusal_is_a_prelink_error_so_callers_can_catch_it_in_one_place() -> None:
    assert issubclass(EmissionError, PrelinkError)
    assert issubclass(SymbolError, PrelinkError)
    broken = mach_header(MH_FILESET, 0, 0)
    assert MachO(broken + bytes(PAGE)).filetype == MH_FILESET


def test_the_emitted_linkedit_holds_the_collections_slice_byte_for_byte() -> None:
    built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)
    plk = image.segment(LINKEDIT)

    for info in built.addresses["linkedit"].values():
        address = info["address"] + placement.delta
        assert plk.contains(address, info["size"])
        assert (
            image.read(address, info["size"])
            == built.collection[info["file_offset"] : info["file_offset"] + info["size"]]
        )
        # The fixture's linkedit content is keyed by the file offset: the byte at file offset f
        # is f & 0xFF, so the first and last byte of the slice say where they came from.
        assert image.read(address, 1) == bytes([info["file_offset"] & 0xFF])
        assert image.read(address + info["size"] - 1, 1) == bytes(
            [(info["file_offset"] + info["size"] - 1) & 0xFF]
        )


def test_the_module_headers_rebase_their_linkedit_command_but_not_its_file_offset() -> None:
    _built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    originals = {component.identifier: component.image for component in closure.components}
    for identifier, address in placement.headers:
        module = MachO(emission.image, image.offset_of(address, 32))
        original = originals[identifier]
        for segment in module.segments:
            before = original.segment(segment.name)
            assert segment.address == before.address + placement.delta
            # fileoff, filesize and the symtab offsets stay collection values
            assert segment.file_offset == before.file_offset
            assert segment.size == before.size
            assert segment.file_size == before.file_size


def test_the_kernels_own_linkedit_segment_is_untouched() -> None:
    built, kernel, collection_image, closure, placement = _prepare()

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    before = MachO(built.kernel).segment("__LINKEDIT")
    after = image.segment("__LINKEDIT")
    assert (after.address, after.size, after.file_offset, after.file_size) == (
        before.address,
        before.size,
        before.file_offset,
        before.file_size,
    )
    command = before.command_offset
    assert emission.image[command : command + 72] == built.kernel[command : command + 72]


def test_two_modules_with_different_slices_share_one_linkedit_span() -> None:
    built = scene(
        linkedit_slices={
            "com.example.alpha": (0x800, 0x8000),
            "com.example.beta": (0x8000, 0x4000),
        }
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)
    plk = image.segment(LINKEDIT)

    assert emission.report["linkedit"]["shared_by"] == 2
    family = placement.family(LINKEDIT)
    assert plk.address == placement.translate(family.address)
    assert plk.size == family.size
    beta = built.addresses["linkedit"]["com.example.beta"]
    assert family.end == align_up(beta["address"] + beta["size"], ALIGNMENT)
    for info in built.addresses["linkedit"].values():
        address = info["address"] + placement.delta
        assert plk.contains(address, info["size"])
        assert (
            image.read(address, info["size"])
            == built.collection[info["file_offset"] : info["file_offset"] + info["size"]]
        )


def test_disjoint_linkedit_slices_are_refused_before_anything_is_emitted() -> None:
    built = scene(
        linkedit_slices={
            "com.example.alpha": (0x800, 0x1000),
            "com.example.beta": (0x4000, 0x1000),
        }
    )
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), ("com.example.beta",), collection_image
    )

    with pytest.raises(PlacementError, match="disjoint"):
        choose_placement(MachO(built.kernel), closure)


def test_a_module_with_an_empty_linkedit_is_placed_without_one() -> None:
    built = scene(linkedit_slices={"com.example.beta": None})
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    assert emission.report["linkedit"]["shared_by"] == 1
    assert emission.report["linkedit"]["modules"] == ["com.example.alpha"]
    info = built.addresses["linkedit"]["com.example.alpha"]
    address = info["address"] + placement.delta
    assert image.segment(LINKEDIT).contains(address, info["size"])
    assert (
        image.read(address, info["size"])
        == built.collection[info["file_offset"] : info["file_offset"] + info["size"]]
    )
    # beta's own header still declares an empty linkedit, its vmaddr rebased like the others.
    beta = next(c for c in closure.components if c.identifier == "com.example.beta")
    header = dict(placement.headers)[beta.identifier]
    module = MachO(emission.image, image.offset_of(header, 32))
    assert module.segment("__LINKEDIT").size == 0
    assert (
        module.segment("__LINKEDIT").address
        == beta.image.segment("__LINKEDIT").address + placement.delta
    )


def test_the_legacy_empty_linkedit_collection_emits_an_empty_plk_linkedit() -> None:
    built = scene(linkedit_slices={"com.example.alpha": None, "com.example.beta": None})
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)
    image = MachO(emission.image)

    assert emission.report["linkedit"] is None
    assert image.segment(LINKEDIT).size == 0
    assert image.segment(LINKEDIT).file_size == 0


def test_drop_personality_removes_the_named_personality_and_keeps_the_module() -> None:
    built = scene(
        personalities={
            "com.example.alpha": {
                "OurDisplay": {"IOClass": "DtvDisplay", "IOProviderClass": "IOResources"},
                "TheirCPU": {"IOClass": "AppleARMCPU", "IOProviderClass": "IOService"},
            }
        }
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(
        kernel,
        collection_image,
        closure,
        placement,
        drop_personalities=(("com.example.alpha", "AppleARMCPU"),),
    )
    image = MachO(emission.image)
    segment = image.segment("__PRELINK_INFO")
    info = read_prelink_info(
        emission.image[segment.file_offset : segment.file_offset + segment.size]
    )
    entries = {entry["CFBundleIdentifier"]: entry for entry in info["_PrelinkInfoDictionary"]}
    alpha = entries["com.example.alpha"]

    assert sorted(alpha["IOKitPersonalities"]) == ["OurDisplay"]
    assert alpha["IOKitPersonalities"]["OurDisplay"]["IOClass"] == "DtvDisplay"
    # The module itself is still placed: code, exports and kmod entry are untouched.
    assert alpha["_PrelinkExecutableLoadAddr"] == placement.translate(
        next(c.address for c in closure.components if c.identifier == "com.example.alpha")
    )
    assert alpha["_PrelinkExecutableSize"] == MODULE_SIZE["__TEXT"]
    assert "OSBundleLibraries" in alpha
    assert emission.report["dropped_personalities"] == [
        {"module": "com.example.alpha", "io_class": "AppleARMCPU"}
    ]


def test_drop_personality_that_matches_nothing_is_an_error() -> None:
    built = scene(
        personalities={
            "com.example.alpha": {"TheirCPU": {"IOClass": "AppleARMCPU"}},
        }
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(EmissionError, match="matches no IOKit personality"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            drop_personalities=(("com.example.beta", "AppleARMCPU"),),
        )
    with pytest.raises(EmissionError, match="matches no IOKit personality"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            drop_personalities=(("com.example.alpha", "AppleARMIODevice"),),
        )


def _scene_with_metaclasses(
    kernel_classes: Sequence[str],
    module_classes: Mapping[str, Sequence[str]],
    **scene_kwargs: Any,
) -> Scene:
    """A scene whose kernel and modules define the metaclass object of every class they name."""
    native = NATIVE_SYMBOLS + tuple(
        (metaclass_symbol(name), NATIVE_BASE + 0x8000 + 0x80 + 8 * index, 3, True)
        for index, name in enumerate(kernel_classes)
    )
    module_symbols = {
        module: tuple(
            (metaclass_symbol(name), "__DATA_CONST", 0x10 + 8 * index)
            for index, name in enumerate(names)
        )
        for module, names in module_classes.items()
    }
    return scene(native_symbols=native, module_symbols=module_symbols, **scene_kwargs)


def test_a_metaclass_the_kernel_also_defines_is_refused_before_anything_is_written() -> None:
    built = _scene_with_metaclasses(("FooDriver",), {"com.example.alpha": ("FooDriver",)})
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(EmissionError) as refused:
        emit(kernel, collection_image, closure, placement)

    symbol = metaclass_symbol("FooDriver")
    assert str(refused.value) == (
        f"module com.example.alpha defines class FooDriver ({symbol}), which the kernel already "
        "defines: OSMetaClass would panic on the duplicate at boot (1 collision; "
        "--allow-class-collision to emit anyway)"
    )


def test_allow_class_collision_emits_and_lists_the_collisions_sorted() -> None:
    built = _scene_with_metaclasses(
        ("ZetaDriver", "AlphaDriver"),
        {"com.example.alpha": ("ZetaDriver",), "com.example.beta": ("AlphaDriver",)},
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(EmissionError, match="2 collisions"):
        emit(kernel, collection_image, closure, placement)

    emission = emit(kernel, collection_image, closure, placement, allow_class_collision=True)

    assert emission.report["class_collisions"] == [
        {
            "module": "com.example.alpha",
            "class": "ZetaDriver",
            "symbol": metaclass_symbol("ZetaDriver"),
        },
        {
            "module": "com.example.beta",
            "class": "AlphaDriver",
            "symbol": metaclass_symbol("AlphaDriver"),
        },
    ]
    warnings = [
        warning for warning in emission.report["warnings"] if "--allow-class-collision" in warning
    ]
    assert len(warnings) == 1
    assert "2 class collision(s)" in warnings[0]
    assert "com.example.alpha defines class ZetaDriver" in warnings[0]
    assert "com.example.beta defines class AlphaDriver" in warnings[0]
    # The image is still emitted, filled as the same scene without a collision fills it.
    assert MachO(emission.image).segment(PRELINK_TEXT).size > 0


def test_a_metaclass_the_kernel_does_not_define_is_no_collision() -> None:
    built = _scene_with_metaclasses((), {"com.example.alpha": ("FooDriver",)})
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)

    assert emission.report["class_collisions"] == []
    assert not any("collision" in warning for warning in emission.report["warnings"])


def test_a_symbol_whose_length_prefix_is_wrong_is_not_a_metaclass() -> None:
    # `<len>` must be the length of the name after it: 5 is not the length of "FooDriver".
    lookalike = "__ZN5FooDriver10gMetaClassE"
    built = scene(
        kernel_symbols=KERNEL_SYMBOLS + ((lookalike, KERNEL_CODE + 0x100, 2),),
        native_symbols=NATIVE_SYMBOLS + ((lookalike, NATIVE_BASE + 0x8000 + 0x100, 3, True),),
        module_symbols={"com.example.alpha": ((lookalike, "__DATA_CONST", 0x10),)},
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)

    assert emission.report["class_collisions"] == []


def test_a_metaclass_defined_outside_the_closure_is_not_a_collision() -> None:
    built = _scene_with_metaclasses(
        ("GammaDriver",),
        {"com.example.gamma": ("GammaDriver",)},
        modules=("com.example.alpha", "com.example.beta", "com.example.gamma"),
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(kernel, collection_image, closure, placement)

    assert "com.example.gamma" not in emission.report["closure"]["components"]
    assert emission.report["class_collisions"] == []


def test_a_metaclass_the_collection_names_only_in_its_kernel_table_is_attributed_by_span() -> None:
    symbol = metaclass_symbol("FooDriver")
    inside_alpha = module_address("com.example.alpha", "__DATA_CONST", 0x10)
    built = scene(
        kernel_symbols=KERNEL_SYMBOLS + ((symbol, inside_alpha, 3),),
        native_symbols=NATIVE_SYMBOLS + ((symbol, NATIVE_BASE + 0x8000 + 0x80, 3, True),),
    )
    _built, kernel, collection_image, closure, placement = _prepare(built)

    with pytest.raises(EmissionError, match="com.example.alpha defines class FooDriver"):
        emit(kernel, collection_image, closure, placement)


def test_the_command_line_refuses_a_class_collision_unless_it_is_allowed(
    tmp_path: Path, capsys
) -> None:
    built = _scene_with_metaclasses(("FooDriver",), {"com.example.alpha": ("FooDriver",)})
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    output = tmp_path / "kernel.prelinked"
    arguments = [
        "--kernel",
        str(kernel_path),
        "--collection",
        str(collection_path),
        "--root",
        "com.example.beta",
        "--output",
        str(output),
    ]

    assert main(arguments) == 1
    assert not output.exists()
    refused = capsys.readouterr().err
    assert "com.example.alpha" in refused
    assert "FooDriver" in refused
    assert metaclass_symbol("FooDriver") in refused

    assert main([*arguments, "--allow-class-collision"]) == 0
    assert output.exists()
    warned = capsys.readouterr().err
    assert "warning" in warned
    assert "class collision" in warned
    assert "com.example.alpha defines class FooDriver" in warned
    report = json.loads(output.with_suffix(".json").read_text())
    assert report["class_collisions"] == [
        {
            "module": "com.example.alpha",
            "class": "FooDriver",
            "symbol": metaclass_symbol("FooDriver"),
        }
    ]


def test_kernel_symbols_lets_the_check_see_a_class_the_stripped_kernel_does_not_export() -> None:
    # The stripped kernel keeps only its exports; its driver's metaclass is in the unstripped one.
    stripped = _scene_with_metaclasses((), {"com.example.alpha": ("FooDriver",)})
    unstripped = _scene_with_metaclasses(("FooDriver",), {"com.example.alpha": ("FooDriver",)})
    _built, kernel, collection_image, closure, placement = _prepare(stripped)
    _unused, full_kernel, _c, _cl, _p = _prepare(unstripped)

    assert emit(kernel, collection_image, closure, placement).report["class_collisions"] == []
    with pytest.raises(EmissionError, match="defines class FooDriver"):
        emit(kernel, collection_image, closure, placement, kernel_symbols_image=full_kernel)
    emission = emit(
        kernel,
        collection_image,
        closure,
        placement,
        kernel_symbols_image=full_kernel,
        allow_class_collision=True,
    )
    assert emission.report["class_collision_scope"] == "unstripped"
    assert [record["class"] for record in emission.report["class_collisions"]] == ["FooDriver"]


def test_kernel_symbols_of_another_link_is_refused() -> None:
    built = _scene_with_metaclasses((), {"com.example.alpha": ("FooDriver",)})
    _built, kernel, collection_image, closure, placement = _prepare(built)
    _unused, other, _c, _cl, _p = _prepare(built)
    other.uuid = lambda: b"\x01" * 16  # type: ignore[method-assign]

    with pytest.raises(EmissionError, match="LC_UUID"):
        emit(kernel, collection_image, closure, placement, kernel_symbols_image=other)
