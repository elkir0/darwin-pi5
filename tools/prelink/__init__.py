"""Prelink a kext closure of an ``MH_FILESET`` collection into a non-fileset DarwinTV kernel.

A kernel collection keeps every kext as a fileset entry linked at collection addresses; a prelinked
kernel keeps them inside five coalesced segments of its own image, with a plist that tells XNU
where each module went.  This package turns the first into the second:

    collection = MachO.from_path(Path("kc-mac14g.bin"))
    kernel = MachO.from_path(Path("kernel.padded"))
    closure = resolve_closure(prelink_entries(collection_info(collection)), roots, collection)
    placement = choose_placement(kernel, closure)
    emission = emit(kernel, collection, closure, placement)

:mod:`tools.prelink.macho` reads Mach-O images, :mod:`tools.prelink.metadata` the ``__PRELINK_INFO``
property list, :mod:`tools.prelink.closure` the dependency closure, :mod:`tools.prelink.layout` the
placement and :mod:`tools.prelink.emit` the image.  :mod:`tools.prelink.external` plans and places
one kext of ours, linked by ``ld -kext`` at the addresses it gives (ADR 0020).
``python -m tools.prelink`` runs all of it.
"""

from __future__ import annotations

from tools.prelink.closure import Closure, Component, resolve_closure
from tools.prelink.emit import Emission, check_native_kernel, emit
from tools.prelink.errors import (
    ClosureError,
    CollectionError,
    EmissionError,
    MachOError,
    PlacementError,
    PrelinkError,
    SymbolError,
    UnsupportedFormat,
)
from tools.prelink.external import (
    ExternalKext,
    ExternalPlan,
    external_roots,
    plan_external,
    read_external_info,
)
from tools.prelink.layout import ALIGNMENT, Placement, choose_placement
from tools.prelink.macho import Fixup, MachO, Segment, Symbol, SymbolTable
from tools.prelink.metadata import (
    collection_info,
    prelink_entries,
    read_prelink_info,
    write_prelink_info,
)

__all__ = [
    "ALIGNMENT",
    "Closure",
    "ClosureError",
    "CollectionError",
    "Component",
    "Emission",
    "EmissionError",
    "ExternalKext",
    "ExternalPlan",
    "Fixup",
    "MachO",
    "MachOError",
    "Placement",
    "PlacementError",
    "PrelinkError",
    "Segment",
    "Symbol",
    "SymbolError",
    "SymbolTable",
    "UnsupportedFormat",
    "check_native_kernel",
    "choose_placement",
    "collection_info",
    "emit",
    "external_roots",
    "plan_external",
    "prelink_entries",
    "read_external_info",
    "read_prelink_info",
    "resolve_closure",
    "write_prelink_info",
]
