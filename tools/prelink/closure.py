"""Close the ``OSBundleLibraries`` graph of a kernel collection under one or more roots.

The dependency graph lives in ``__PRELINK_INFO``: each entry names the bundles it links against in
``OSBundleLibraries``.  A ``com.apple.kpi.*`` pseudo-kext carries ``OSKernelResource`` and no code:
its symbols are the kernel's own, so it is a *kernel interface* of the closure, never a module.
A *codeless* kext -- an ``Info.plist`` and no executable, which the collection marks with the load
address ``kOSKextCodelessKextLoadAddr`` -- only brings personalities and libraries: it is followed
like any other and its entry is emitted verbatim, with nothing to place.
A library can also be *stood in for* by the kernel (``stand_ins``): its code and what only it needs
stay out, the few symbols its users bind are looked up by name among the kernel's exports, and the
emitted entries no longer list it.
Anything a module needs that the collection does not hold -- or holds without an executable -- is
refused by name, because a closure the tool cannot place must not be silently truncated.
"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from typing import Any, Final

from tools.prelink.errors import ClosureError, MachOError
from tools.prelink.macho import MH_KEXT_BUNDLE, MachO
from tools.prelink.metadata import (
    BUNDLE_IDENTIFIER_KEY,
    BUNDLE_LIBRARIES_KEY,
    KERNEL_RESOURCE_KEY,
    PRELINK_EXECUTABLE_LOAD_KEY,
    PRELINK_EXECUTABLE_SIZE_KEY,
    PRELINK_KMOD_INFO_KEY,
)

# kOSKextCodelessKextLoadAddr, libkern/libkern/OSKextLibPrivate.h.
CODELESS_LOAD_ADDRESS: Final = 0x7FFFFFFFFFFFFFFF


@dataclass(frozen=True, slots=True)
class Component:
    """One kext of the closure, with the image the collection holds for it."""

    identifier: str
    image: MachO
    entry: Mapping[str, Any]
    libraries: tuple[str, ...]

    @property
    def address(self) -> int:
        """Load address of the module's Mach-O header, in collection coordinates."""
        return int(self.entry[PRELINK_EXECUTABLE_LOAD_KEY])

    @property
    def size(self) -> int:
        """Mapped size of the module's executable image, as the kernel reads it."""
        return int(self.entry[PRELINK_EXECUTABLE_SIZE_KEY])

    @property
    def kmod_info(self) -> int:
        """Address of the module's ``kmod_info`` structure, in collection coordinates."""
        return int(self.entry[PRELINK_KMOD_INFO_KEY])


@dataclass(frozen=True, slots=True)
class Closure:
    """The modules to place and the kernel interfaces they bind to."""

    roots: tuple[str, ...]
    components: tuple[Component, ...]
    interfaces: tuple[Mapping[str, Any], ...]
    codeless: tuple[Mapping[str, Any], ...] = ()
    stand_ins: tuple[Component, ...] = ()

    def __len__(self) -> int:
        return len(self.components)

    @property
    def identifiers(self) -> tuple[str, ...]:
        return tuple(component.identifier for component in self.components)

    @property
    def codeless_identifiers(self) -> tuple[str, ...]:
        return tuple(str(entry[BUNDLE_IDENTIFIER_KEY]) for entry in self.codeless)

    @property
    def interface_identifiers(self) -> tuple[str, ...]:
        return tuple(str(entry[BUNDLE_IDENTIFIER_KEY]) for entry in self.interfaces)


def is_codeless(entry: Mapping[str, Any]) -> bool:
    """Whether a collection entry is a kext without an executable (``OSKext.cpp``'s own test)."""
    return (
        entry.get(PRELINK_EXECUTABLE_LOAD_KEY) == CODELESS_LOAD_ADDRESS
        and PRELINK_EXECUTABLE_SIZE_KEY not in entry
    )


def resolve_closure(
    entries: Mapping[str, dict[str, Any]],
    roots: tuple[str, ...],
    collection: MachO,
    stand_ins: Sequence[str] = (),
) -> Closure:
    """Close ``roots`` over ``OSBundleLibraries`` and parse every module it reaches.

    ``stand_ins`` names libraries left out of the closure because the kernel defines the symbols
    their users bind; one that no module of the closure lists is refused, as is one that is a root.
    """
    if not roots:
        raise ClosureError("the closure needs at least one --root")
    stood: set[str] = set()
    selected: list[str] = []
    codeless: dict[str, Mapping[str, Any]] = {}
    interfaces: dict[str, Mapping[str, Any]] = {}
    pending = list(roots)
    seen: set[str] = set()
    while pending:
        identifier = pending.pop()
        if identifier in seen:
            continue
        seen.add(identifier)
        if identifier in stand_ins:
            if identifier in roots:
                raise ClosureError(f"{identifier} is both a --root and a --stand-in")
            stood.add(identifier)
            continue
        entry = entries.get(identifier)
        if entry is None:
            raise ClosureError(
                f"{identifier} is required by the closure but the collection has no "
                f"{BUNDLE_IDENTIFIER_KEY} for it: the closure leaves the collection"
            )
        if entry.get(KERNEL_RESOURCE_KEY) is True:
            if identifier in roots:
                raise ClosureError(
                    f"{identifier} is a kernel interface ({KERNEL_RESOURCE_KEY}), not a kext "
                    "to place"
                )
            interfaces[identifier] = entry
            continue
        libraries = entry.get(BUNDLE_LIBRARIES_KEY) or {}
        if not isinstance(libraries, Mapping):
            raise ClosureError(
                f"{identifier} declares {BUNDLE_LIBRARIES_KEY} that is not a dictionary"
            )
        if is_codeless(entry):
            codeless[identifier] = entry
        else:
            selected.append(identifier)
        pending.extend(sorted(libraries))
    if unused := sorted(set(stand_ins) - stood):
        raise ClosureError(f"no module of the closure needs --stand-in {', '.join(unused)}")
    components = tuple(
        _component(identifier, entries[identifier], collection) for identifier in sorted(selected)
    )
    return Closure(
        roots=tuple(roots),
        components=components,
        interfaces=tuple(interfaces[identifier] for identifier in sorted(interfaces)),
        codeless=tuple(codeless[identifier] for identifier in sorted(codeless)),
        stand_ins=tuple(
            _component(identifier, entries[identifier], collection) for identifier in sorted(stood)
        ),
    )


def _component(identifier: str, entry: Mapping[str, Any], collection: MachO) -> Component:
    for key in (PRELINK_EXECUTABLE_LOAD_KEY, PRELINK_EXECUTABLE_SIZE_KEY, PRELINK_KMOD_INFO_KEY):
        if key not in entry:
            raise ClosureError(
                f"{identifier} has no {key}: a collection that does not prelink this module's "
                "executable cannot be closed with its code"
            )
        if not isinstance(entry[key], int) or entry[key] <= 0:
            raise ClosureError(f"{identifier} declares a non-address {key}: {entry[key]!r}")
    found = [item for item in collection.entries if item.identifier == identifier]
    if len(found) != 1:
        raise ClosureError(
            f"{identifier} is selected by the closure but the collection holds {len(found)} "
            "fileset entries for it"
        )
    try:
        image = MachO(collection.data, found[0].file_offset)
    except MachOError as exc:
        raise ClosureError(f"{identifier} has no readable Mach-O header: {exc}") from exc
    if image.filetype != MH_KEXT_BUNDLE:
        raise ClosureError(
            f"{identifier} is Mach-O filetype {image.filetype}, not an MH_KEXT_BUNDLE "
            f"({MH_KEXT_BUNDLE})"
        )
    if image.base_address != int(entry[PRELINK_EXECUTABLE_LOAD_KEY]):
        raise ClosureError(
            f"{identifier} declares load address "
            f"{int(entry[PRELINK_EXECUTABLE_LOAD_KEY]):#x} but its header is linked at "
            f"{image.base_address:#x}"
        )
    libraries = entry.get(BUNDLE_LIBRARIES_KEY) or {}
    return Component(
        identifier=identifier,
        image=image,
        entry=entry,
        libraries=tuple(sorted(libraries)),
    )


__all__ = ["CODELESS_LOAD_ADDRESS", "Closure", "Component", "is_codeless", "resolve_closure"]
