"""Tests for :mod:`tools.prelink.layout`: one delta, one family per target, no collision."""

from __future__ import annotations

import dataclasses
from types import SimpleNamespace

import pytest
from prelink_fixtures import (
    COLLECTION_BASE,
    DEFAULT_LINKEDIT_SLICE,
    NATIVE_BASE,
    NATIVE_PRELINK_TEXT,
    ROOT_SEGMENTS,
    mach_header,
    scene,
)

from tools.prelink.closure import resolve_closure
from tools.prelink.errors import PlacementError
from tools.prelink.layout import ALIGNMENT, LINKEDIT, PRELINK_TEXT, choose_placement
from tools.prelink.macho import MH_EXECUTE, MachO, align_up
from tools.prelink.metadata import collection_info, prelink_entries


def _scene_closure(built=None) -> tuple[object, MachO, object]:
    built = built or scene()
    collection = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection)), ("com.example.beta",), collection
    )
    return built, MachO(built.kernel), closure


def test_the_families_are_16kib_multiples_and_keep_one_delta() -> None:
    built, kernel, closure = _scene_closure()

    placement = choose_placement(kernel, closure)

    assert [family.target for family in placement.families] == [
        PRELINK_TEXT,
        "__PLK_DATA_CONST",
        "__PLK_TEXT_EXEC",
        "__PRELINK_DATA",
        LINKEDIT,
    ]
    assert placement.delta % ALIGNMENT == 0
    for family in placement.families:
        assert family.address % ALIGNMENT == 0
        assert family.size % ALIGNMENT == 0
        assert placement.translate(family.address) % ALIGNMENT == 0
    assert placement.anchor == kernel.segment(PRELINK_TEXT).address
    assert placement.reason == "placeholder"
    # One delta for the whole closure: every module keeps its own offsets.
    for family in placement.families:
        for placed in family.segments:
            assert placement.family_of(placed.address) is family
            assert placement.translate(placed.address) == placed.address + placement.delta


def test_the_closure_lands_in_the_48mib_hole_the_linker_reserved() -> None:
    _built, kernel, closure = _scene_closure()

    placement = choose_placement(kernel, closure)

    assert placement.anchor == NATIVE_PRELINK_TEXT
    assert placement.translate(placement.families[0].address) == NATIVE_PRELINK_TEXT


def test_headers_are_reported_lowest_first_and_a_16kib_module_is_named() -> None:
    _built, kernel, closure = _scene_closure()

    placement = choose_placement(kernel, closure)

    addresses = [address for _identifier, address in placement.headers]
    assert addresses == sorted(addresses)
    assert len(addresses) == 2
    # The fixture links its modules 0x100 past a 16 KiB boundary, as macOS's collection does.
    assert placement.misaligned_modules()


def test_an_unaligned_module_is_refused_when_the_caller_requires_alignment() -> None:
    _built, kernel, closure = _scene_closure()

    with pytest.raises(PlacementError, match="16 KiB boundary"):
        choose_placement(kernel, closure, require_aligned=True)


def test_a_pinned_anchor_that_overlaps_a_kernel_segment_is_refused_by_name() -> None:
    _built, kernel, closure = _scene_closure()

    with pytest.raises(PlacementError, match="collides with the kernel's __TEXT"):
        choose_placement(kernel, closure, anchor=NATIVE_BASE)


def test_an_anchor_that_is_not_16kib_aligned_is_refused() -> None:
    _built, kernel, closure = _scene_closure()

    with pytest.raises(PlacementError, match="16 KiB multiple"):
        choose_placement(kernel, closure, anchor=NATIVE_PRELINK_TEXT + 0x100)


def test_a_kernel_that_already_holds_a_prelink_is_refused() -> None:
    built, _kernel, closure = _scene_closure()
    raw = bytearray(built.kernel)
    root = MachO(bytes(raw))
    command = root.segment(PRELINK_TEXT).command_offset
    raw[command + 32 : command + 40] = (0x100).to_bytes(8, "little")  # vmsize

    with pytest.raises(PlacementError, match="not empty"):
        choose_placement(MachO(bytes(raw)), closure)


def test_a_kernel_without_the_placeholders_is_refused() -> None:
    built, _kernel, closure = _scene_closure()
    header = mach_header(MH_EXECUTE, 0, 0)
    del built

    with pytest.raises(PlacementError, match="no __PRELINK_TEXT segment"):
        choose_placement(MachO(header), closure)


def test_a_module_segment_without_a_coalesced_target_is_refused() -> None:
    _built, kernel, closure = _scene_closure()
    component = closure.components[0]
    renamed = dataclasses.replace(component.image.segments[1], name="__KLD")
    image = SimpleNamespace(
        segments=(component.image.segments[0], renamed, *component.image.segments[2:]),
        base_address=component.image.base_address,
    )
    forced = dataclasses.replace(closure, components=(dataclasses.replace(component, image=image),))

    with pytest.raises(PlacementError, match="__KLD segment"):
        choose_placement(kernel, forced)


def test_a_collection_is_not_a_kernel_and_has_no_placeholders() -> None:
    built = scene()
    collection = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection)), ("com.example.beta",), collection
    )

    with pytest.raises(PlacementError, match="not empty"):
        choose_placement(collection, closure)


def _linkedit_family(built, placement):
    return placement.family(LINKEDIT), built.addresses["linkedit"]


def test_the_linkedit_family_lands_at_the_shared_slice_plus_one_delta() -> None:
    built, kernel, closure = _scene_closure()

    placement = choose_placement(kernel, closure)
    family, slices = _linkedit_family(built, placement)

    alpha = slices["com.example.alpha"]
    assert alpha == slices["com.example.beta"]  # one collection-wide slice, shared
    linkedit_base = COLLECTION_BASE + ROOT_SEGMENTS["__LINKEDIT"]
    assert alpha["address"] == linkedit_base + DEFAULT_LINKEDIT_SLICE[0]
    assert alpha["size"] == DEFAULT_LINKEDIT_SLICE[1]
    # The family spans the slice, 16 KiB aligned, and moves by the one delta.
    assert family.address == alpha["address"] - alpha["address"] % ALIGNMENT
    assert family.end == align_up(alpha["address"] + alpha["size"], ALIGNMENT)
    assert family.size % ALIGNMENT == 0
    assert placement.translate(family.address) == family.address + placement.delta
    assert placement.translate(family.address) % ALIGNMENT == 0
    assert sorted(placed.module for placed in family.segments) == [
        "com.example.alpha",
        "com.example.beta",
    ]


def test_a_pinned_anchor_that_hits_the_kernels_own_linkedit_is_refused() -> None:
    _built, kernel, closure = _scene_closure()
    kernel_linkedit = kernel.segment("__LINKEDIT")

    with pytest.raises(PlacementError, match="collides with the kernel's __LINKEDIT"):
        choose_placement(kernel, closure, anchor=kernel_linkedit.address)


def test_two_modules_with_overlapping_slices_merge_to_their_union() -> None:
    built = scene(
        linkedit_slices={
            "com.example.alpha": (0x800, 0x8000),
            "com.example.beta": (0x8000, 0x4000),
        }
    )
    _built, kernel, closure = _scene_closure(built)

    placement = choose_placement(kernel, closure)
    family, slices = _linkedit_family(built, placement)

    alpha, beta = slices["com.example.alpha"], slices["com.example.beta"]
    assert family.address == alpha["address"] - alpha["address"] % ALIGNMENT
    assert family.end == align_up(beta["address"] + beta["size"], ALIGNMENT)
    modules = {"com.example.alpha", "com.example.beta"}
    assert {placed.module for placed in family.segments} == modules


def test_disjoint_linkedit_slices_are_refused_however_small_the_gap() -> None:
    built = scene(
        linkedit_slices={
            "com.example.alpha": (0x800, 0x1000),
            "com.example.beta": (0x4000, 0x1000),
        }
    )
    _built, kernel, closure = _scene_closure(built)

    with pytest.raises(PlacementError, match="disjoint.*gap of 0x2800"):
        choose_placement(kernel, closure)


def test_a_module_with_an_empty_linkedit_is_ignored() -> None:
    built = scene(linkedit_slices={"com.example.beta": None})
    _built, kernel, closure = _scene_closure(built)

    placement = choose_placement(kernel, closure)
    family, slices = _linkedit_family(built, placement)

    assert slices["com.example.beta"]["size"] == 0
    assert [placed.module for placed in family.segments] == ["com.example.alpha"]
    assert (
        family.address
        == slices["com.example.alpha"]["address"]
        - slices["com.example.alpha"]["address"] % ALIGNMENT
    )


def test_a_closure_where_every_linkedit_is_empty_has_no_linkedit_family() -> None:
    built = scene(
        linkedit_slices={"com.example.alpha": None, "com.example.beta": None},
    )
    _built, kernel, closure = _scene_closure(built)

    placement = choose_placement(kernel, closure)

    assert LINKEDIT not in [family.target for family in placement.families]
