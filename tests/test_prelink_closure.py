"""Tests for :mod:`tools.prelink.closure`: the ``OSBundleLibraries`` closure of a collection."""

from __future__ import annotations

import pytest
from prelink_fixtures import default_entries, scene

from tools.prelink.closure import resolve_closure
from tools.prelink.errors import ClosureError, CollectionError
from tools.prelink.macho import MachO
from tools.prelink.metadata import collection_info, prelink_entries


def _entries(scene_entries=None):
    built = scene()
    collection = MachO(built.collection)
    entries = prelink_entries(collection_info(collection))
    if scene_entries is not None:
        entries = {**entries, **scene_entries}
    return entries, collection


def test_closure_walks_libraries_transitively_and_keeps_interfaces_apart() -> None:
    entries, collection = _entries()

    closure = resolve_closure(entries, ("com.example.beta",), collection)

    assert closure.identifiers == ("com.example.alpha", "com.example.beta")
    assert closure.interface_identifiers == ("com.apple.kpi.libkern",)
    assert len(closure) == 2
    assert closure.components[0].libraries == ("com.apple.kpi.libkern",)
    assert closure.components[1].libraries == ("com.apple.kpi.libkern", "com.example.alpha")
    assert closure.roots == ("com.example.beta",)


def test_closure_of_one_root_leaves_its_dependents_out() -> None:
    entries, collection = _entries()

    closure = resolve_closure(entries, ("com.example.alpha",), collection)

    assert closure.identifiers == ("com.example.alpha",)


def test_a_dependency_the_collection_does_not_hold_is_refused_by_name() -> None:
    entries, collection = _entries()
    entries["com.example.beta"] = {
        **entries["com.example.beta"],
        "OSBundleLibraries": {"com.example.missing": "1.0.0"},
    }

    with pytest.raises(ClosureError, match="com.example.missing.*leaves the collection"):
        resolve_closure(entries, ("com.example.beta",), collection)


def test_a_root_that_is_a_kernel_interface_is_not_a_module() -> None:
    entries, collection = _entries()

    with pytest.raises(ClosureError, match="kernel interface"):
        resolve_closure(entries, ("com.apple.kpi.libkern",), collection)


def test_a_module_without_an_executable_is_refused() -> None:
    entries, collection = _entries()
    entries["com.example.alpha"] = {
        key: value
        for key, value in entries["com.example.alpha"].items()
        if key != "_PrelinkExecutableSize"
    }

    with pytest.raises(ClosureError, match="_PrelinkExecutableSize"):
        resolve_closure(entries, ("com.example.alpha",), collection)


def test_a_load_address_that_disagrees_with_the_header_is_refused() -> None:
    entries, collection = _entries()
    entries["com.example.alpha"] = {
        **entries["com.example.alpha"],
        "_PrelinkExecutableLoadAddr": entries["com.example.alpha"]["_PrelinkExecutableLoadAddr"]
        + 0x100,
    }

    with pytest.raises(ClosureError, match="linked at"):
        resolve_closure(entries, ("com.example.alpha",), collection)


def test_an_empty_root_list_is_refused() -> None:
    entries, collection = _entries()

    with pytest.raises(ClosureError, match="at least one --root"):
        resolve_closure(entries, (), collection)


def test_the_info_dictionary_refuses_duplicates_and_missing_identifiers() -> None:
    with pytest.raises(CollectionError, match="twice"):
        prelink_entries(
            {
                "_PrelinkInfoDictionary": [
                    {"CFBundleIdentifier": "com.example.alpha"},
                    {"CFBundleIdentifier": "com.example.alpha"},
                ]
            }
        )
    with pytest.raises(CollectionError, match="no identifier"):
        prelink_entries({"_PrelinkInfoDictionary": [{"CFBundleExecutable": "alpha"}]})
    with pytest.raises(CollectionError, match="_PrelinkInfoDictionary"):
        prelink_entries({})


def test_default_entries_describe_the_fixture_collection() -> None:
    built = scene()
    addresses = built.addresses

    entries = default_entries(("com.example.alpha", "com.example.beta"), addresses)

    assert [entry["CFBundleIdentifier"] for entry in entries] == [
        "com.example.alpha",
        "com.example.beta",
        "com.apple.kpi.libkern",
    ]
    assert entries[1]["OSBundleLibraries"]["com.example.alpha"] == "1.0.0"
