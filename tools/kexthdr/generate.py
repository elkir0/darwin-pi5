"""Check a class chain against the collection and write a C++ declaration of its Apple classes.

The chain is ``Root:A:B...``: ``Root`` is a class of our kernel (``IOService``), each following
class is a class of the collection whose parent is the one before.  :func:`generate` checks:

1. **The root ABI.**  The root's vtable read in our unstripped kernel and in the collection's kernel
   entry must have the same length and name the same symbol in every slot.  The kernel entry of a
   collection keeps only exported symbols, so a private function -- the root's complete-object
   destructor ``D1Ev`` -- has no name there.  Such a slot is accepted only when our kernel names it
   ``__ZN<len>XD1Ev`` and the next slot names ``__ZN<len>XD0Ev`` in both vtables: the Itanium ABI
   always emits the complete-object destructor right before the deleting one.  Every accepted slot
   is listed in the report; any other difference is refused.
2. **The chain.**  Each Apple class's slots below its parent's length must name the parent's
   symbol, implement a parent's pure slot, or override the parent's method (same mangled or
   demangled method part).  New slots must be the class's own methods or pure.
3. **The sizes** each class registers with ``OSMetaClass``, and the root's in the collection.

The header declares, for each Apple class and in slot order: overrides of root slots with their
demangled parameters and the root's return type (``decltype``); every other slot the class defines
as a placeholder virtual ``__kexthdr_slot_<N>`` carrying Apple's mangled symbol as ``asm`` label;
and, for every slot still pure in the *last* class, ``__kexthdr_pure_<N>[_<name>]``.  Placeholders
and pure slots share one generic signature -- seven ``uint64_t`` arguments after ``this``, returning
``uint64_t`` -- so a subclass can override any of them, receive x1..x7 and call Apple's
implementation through the parent's placeholder; the ``asm`` label alone decides the vtable
linkage.  A slot pure in an intermediate class and implemented by a later class of the chain is
declared there as a pure placeholder (``__kexthdr_slot_<N>(...) = 0``), so the pure names are
exactly the slots a subclass of the last class must implement.  Each class is padded to the size
its ``MetaClass`` constructor registers and checked with ``static_assert``.
"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Final

from tools.kexthdr.errors import ChainError, DemangleError, RootAbiError, VtableError
from tools.kexthdr.symbols import (
    IDENTIFIER,
    Demangler,
    member_name,
    owned_by,
    parse_method,
    reserved_method,
    same_method,
)
from tools.kexthdr.vtable import Collection, Slot, Vtable, kernel_vtable
from tools.prelink.macho import MachO

MAX_DIFFERENCES: Final = 8
GENERIC_ARGUMENTS: Final = 7
GENERIC_PARAMETERS: Final = ", ".join(["uint64_t"] * GENERIC_ARGUMENTS)
SLOT_NUMBERING: Final = "C++ ABI: slot 0 is the word at the vtable symbol + 16"
DESTRUCTOR_RULE: Final = (
    "unnamed in the collection's kernel entry (exports only); our kernel names the "
    "complete-object destructor and the next slot is the deleting destructor in both"
)


def _hex(value: int) -> str:
    return f"{value:#x}"


@dataclass(frozen=True, slots=True)
class RootCheck:
    """The result of comparing the root's vtable in our kernel and in the collection."""

    root: str
    collection_vtable: int
    kernel_vtable: int
    slots: int
    accepted_unnamed: tuple[tuple[int, str], ...]

    def report(self) -> dict[str, Any]:
        return {
            "result": "equal",
            "slots_compared": self.slots,
            "collection_vtable": _hex(self.collection_vtable),
            "kernel_vtable": _hex(self.kernel_vtable),
            "accepted_unnamed": [
                {"slot": index, "kernel_symbol": name, "rule": DESTRUCTOR_RULE}
                for index, name in self.accepted_unnamed
            ],
        }


def _complete_destructor(kernel: Vtable, collection: Vtable, index: int) -> str | None:
    """Our kernel's ``D1Ev`` name at ``index`` when ``index + 1`` is its ``D0Ev`` in both tables."""
    if index + 1 >= len(kernel):
        return None
    for name in kernel.slots[index].names:
        member = member_name(name)
        if member is None or member.qualifiers or member.rest != "D1Ev":
            continue
        deleting = f"__ZN{len(member.owner)}{member.owner}D0Ev"
        if (
            deleting in kernel.slots[index + 1].names
            and deleting in collection.slots[index + 1].names
        ):
            return name
    return None


def check_root_abi(collection: Vtable, kernel: Vtable) -> tuple[Vtable, RootCheck]:
    """Compare the root's two vtables; return the collection's one with unnamed slots named.

    Raises :class:`RootAbiError` listing the first differences when the lengths or a name differ.
    """
    differences: list[str] = []
    accepted: list[tuple[int, str]] = []
    merged: list[Slot] = []
    for ours, theirs in zip(kernel.slots, collection.slots, strict=False):
        if set(ours.names) & set(theirs.names):
            merged.append(theirs)
            continue
        if not theirs.names and theirs.target is not None:
            name = _complete_destructor(kernel, collection, ours.index)
            if name is not None:
                accepted.append((ours.index, name))
                merged.append(Slot(index=theirs.index, target=theirs.target, names=ours.names))
                continue
        differences.append(
            f"slot {ours.index}: our kernel {ours.label()}, the collection {theirs.label()}"
        )
    if len(kernel) != len(collection) or differences:
        head = (
            f"{kernel.class_name}: our kernel's vtable at {kernel.address:#x} has {len(kernel)} "
            f"slots, the collection's at {collection.address:#x} has {len(collection)}"
        )
        shown = differences[:MAX_DIFFERENCES]
        more = len(differences) - len(shown)
        lines = [head, *shown] + ([f"... and {more} more differing slots"] if more > 0 else [])
        raise RootAbiError("; ".join(lines) if len(lines) < 3 else "\n  ".join(lines))
    check = RootCheck(
        root=kernel.class_name,
        collection_vtable=collection.address,
        kernel_vtable=kernel.address,
        slots=len(kernel),
        accepted_unnamed=tuple(accepted),
    )
    return Vtable(collection.class_name, collection.address, tuple(merged)), check


def kernel_vtable_of(kernel: MachO, class_name: str) -> Vtable | None:
    """``class_name``'s vtable in our unstripped kernel, or ``None`` when the kernel has no such
    class: the classes of the kexts are not in it."""
    try:
        return kernel_vtable(kernel, class_name)
    except VtableError:
        return None


def name_from_kernel(collection: Vtable, kernel: Vtable) -> tuple[Vtable, list[dict[str, Any]]]:
    """``(the collection's table with its unnamed slots named by our kernel's, those slots)``.

    A class of the kernel itself (``IONVRAMController``, not a class of a kext) overrides
    methods of its parent that the kernel entry of the collection does not export: their slots
    have a target and no name, as the root's destructor has.  Our unstripped kernel names them.
    A name is taken only where the two tables have as many slots and agree, name for name, on
    every slot the collection names; our kernel's name is then kept for an unnamed slot, and
    listed.  Any other difference raises :class:`ChainError`: the tables are not one class's.
    """
    who = collection.class_name
    if len(kernel) != len(collection):
        raise ChainError(
            f"{who}'s vtable in our kernel has {len(kernel)} slots, the collection's "
            f"{len(collection)}"
        )
    named: list[dict[str, Any]] = []
    merged: list[Slot] = []
    for theirs, ours in zip(collection.slots, kernel.slots, strict=True):
        if set(ours.names) & set(theirs.names):
            merged.append(theirs)
        elif not ours.names:
            raise ChainError(f"slot {theirs.index} of {who} ({theirs.label()}) has no symbol")
        elif theirs.names:
            raise ChainError(
                f"slot {theirs.index} of {who}: our kernel {ours.label()}, the collection "
                f"{theirs.label()}"
            )
        else:
            named.append({"slot": theirs.index, "kernel_symbol": ours.symbol or ours.names[0]})
            merged.append(Slot(index=theirs.index, target=theirs.target, names=ours.names))
    return Vtable(who, collection.address, tuple(merged)), named


def rebound_symbol(ours: Slot, theirs: Slot) -> tuple[str, str] | None:
    """``(reserved method, child's symbol)`` when the collection rebinds a padding slot.

    The parent's slot is a padding method ``X::_RESERVEDX<N>()`` and the child's slot names another
    method of the same class ``X``: the collection's linker binds a kext's reference to the reserved
    slot to the method that later took it.  Apple's 13.5 collection binds
    ``OSMetaClassBase::_RESERVEDOSMetaClassBase3()`` to ``OSMetaClassBase::Dispatch(IORPC)`` in
    every kext vtable, an alias XNU's x86_64 export list spells out.
    """
    for parent_name in theirs.names:
        reserved = reserved_method(parent_name)
        if reserved is None:
            continue
        for name in ours.names:
            member = member_name(name)
            if member is not None and member.owner == reserved[0]:
                return reserved[1], name
    return None


def check_prefix(
    child: Vtable, parent: Vtable, demangled: Mapping[str, str], *, owner: str | None
) -> list[dict[str, Any]]:
    """Check that ``child`` extends ``parent``'s vtable; return the rebound padding slots.

    With ``owner`` (a chain class), overrides must be methods of ``owner`` itself and new slots
    must be its own methods or pure.  Without it (the ``--pure-names-from`` class, which may derive
    from the last chain class through classes of its own), any method that overrides the parent's
    one is accepted and unnamed slots (local functions it does not export) are skipped.  A padding
    slot the collection rebinds (:func:`rebound_symbol`) is accepted and listed in the result.
    """
    who = child.class_name
    rebound: list[dict[str, Any]] = []
    if len(child) < len(parent):
        raise ChainError(
            f"{who}'s vtable has {len(child)} slots, fewer than its parent "
            f"{parent.class_name}'s {len(parent)}"
        )
    for theirs, ours in zip(parent.slots, child.slots, strict=False):
        index = ours.index
        if set(ours.names) & set(theirs.names):
            continue
        if not ours.names:
            if owner is None:
                continue  # a local function the naming class does not export: nothing to name
            raise ChainError(f"slot {index} of {who} ({ours.label()}) has no symbol")
        if ours.pure:
            raise ChainError(
                f"slot {index} of {who} is pure where {parent.class_name} has {theirs.label()}"
            )
        owns = owner is not None and any(owned_by(name, owner) for name in ours.names)
        found = None if owns or theirs.pure else rebound_symbol(ours, theirs)
        if found is not None:
            rebound.append(
                {"slot": index, "class": who, "parent_symbol": theirs.symbol, "symbol": found[1]}
            )
            continue
        candidates = [
            name
            for name in ours.names
            if (owned_by(name, owner) if owner else member_name(name) is not None)
        ]
        if not candidates:
            raise ChainError(
                f"slot {index} of {who} names {ours.label()}, neither {parent.class_name}'s "
                f"{theirs.label()} nor a method of {owner or 'a class'}"
            )
        if theirs.pure:
            continue
        if any(
            same_method(name, other, demangled) for name in candidates for other in theirs.names
        ):
            continue
        raise ChainError(
            f"slot {index} of {who}: {candidates[0]} does not override "
            f"{parent.class_name}'s {theirs.label()}"
        )
    if owner is None:
        return rebound
    for ours in child.slots[len(parent) :]:
        if ours.pure or any(owned_by(name, owner) for name in ours.names):
            continue
        raise ChainError(
            f"new slot {ours.index} of {who} names {ours.label()}, not a method of {owner}"
        )
    return rebound


@dataclass(slots=True)
class ChainClass:
    """One Apple class of the chain with everything the header needs."""

    name: str
    parent: str
    vtable: Vtable
    size: int
    size_symbol: str
    root_overrides: list[dict[str, Any]] = field(default_factory=list)
    rebound: list[dict[str, Any]] = field(default_factory=list)
    kernel_named: list[dict[str, Any]] = field(default_factory=list)
    declarations: int = 0

    def own_slots(self, root_length: int) -> list[int]:
        return [
            slot.index
            for slot in self.vtable.slots[root_length:]
            if any(owned_by(name, self.name) for name in slot.names)
        ]


@dataclass(frozen=True, slots=True)
class PureName:
    """The name ``--pure-names-from`` gives a pure slot: the method's base name and its text."""

    base: str | None
    demangled: str | None


@dataclass(frozen=True, slots=True)
class Generation:
    """A generated header with its report and the summary lines the command prints."""

    header: str
    report: dict[str, Any]
    summary: tuple[str, ...]


def slot_name(index: int) -> str:
    return f"__kexthdr_slot_{index}"


def pure_name(index: int, names: Mapping[int, PureName]) -> str:
    found = names.get(index)
    base = found.base if found else None
    return f"__kexthdr_pure_{index}_{base}" if base else f"__kexthdr_pure_{index}"


def _owned_symbol(slot: Slot, class_name: str) -> str:
    for name in slot.names:
        if owned_by(name, class_name):
            return name
    raise ChainError(f"slot {slot.index} of {class_name} names no method of {class_name}")


def _pure_names(
    source: Vtable, pure: Sequence[int], demangled: Mapping[str, str]
) -> dict[int, PureName]:
    names: dict[int, PureName] = {}
    for index in pure:
        slot = source.slots[index]
        member_symbols = [name for name in slot.names if member_name(name) is not None]
        if slot.pure or not member_symbols:
            what = "pure too" if slot.pure else "an unnamed local function"
            names[index] = PureName(base=None, demangled=f"{source.class_name}: {what}")
            continue
        names[index] = pure_name_from_symbol(member_symbols[0], demangled)
    return names


def pure_name_from_symbol(symbol: str, demangled: Mapping[str, str]) -> PureName:
    """The name one explicit ``--pure-name SLOT=SYMBOL`` gives a pure slot.

    The method's base name and its demangled text are derived exactly as
    :func:`_pure_names` derives them from the ``--pure-names-from`` class's symbols.  A symbol
    that does not demangle is refused: without its text no base name can be derived.
    """
    text = demangled.get(symbol, symbol)
    if text == symbol:
        raise DemangleError(
            f"{symbol} does not demangle; a pure slot is named by its method's mangled symbol"
        )
    member = member_name(symbol)
    base: str | None = None
    if member is not None:
        try:
            method = parse_method(text, member.owner)
        except DemangleError:
            method = None
        if method is not None and IDENTIFIER.fullmatch(method.name):
            base = method.name
    return PureName(base=base, demangled=text)


def _root_override(
    root: str, symbol: str, owner: str, demangled: Mapping[str, str]
) -> tuple[str, str]:
    """``(declaration, demangled text)`` of an override of a root slot."""
    text = demangled.get(symbol)
    if text is None or text == symbol:
        raise DemangleError(
            f"{symbol} was not demangled; it is needed to declare {owner}'s override"
        )
    method = parse_method(text, owner)
    if not IDENTIFIER.fullmatch(method.name):
        raise ChainError(f"{text}: cannot declare an override of a root slot named {method.name!r}")
    cv = "const " if method.const else ""
    arguments = ", ".join(f"__kexthdr_declval<{parameter}>()" for parameter in method.parameters)
    returned = f"decltype(static_cast<{cv}{root} *>(nullptr)->{method.name}({arguments}))"
    suffix = " const" if method.const else ""
    parameters = ", ".join(method.parameters)
    return (
        f"virtual {returned} {method.name}({parameters}){suffix} APPLE_KEXT_OVERRIDE;",
        text,
    )


def _class_lines(
    item: ChainClass,
    parent: Vtable,
    parent_size: int,
    root: Vtable,
    later: Sequence[ChainClass],
    pure_left: set[int],
    pure_names: Mapping[int, PureName],
    demangled: Mapping[str, str],
) -> list[str]:
    name = item.name
    lines = [f"class {name} : public {item.parent} {{", f"\tOSDeclareAbstractStructors({name});"]
    lines.append("public:")
    root_name = root.class_name
    for slot in item.vtable.slots:
        index = slot.index
        inherited = index < len(parent) and set(slot.names) & set(parent.slots[index].names)
        if inherited:
            continue
        if slot.pure:
            if index in pure_left:
                found = pure_names.get(index)
                note = f"; {found.demangled}" if found and found.demangled else ""
                lines.append(f"\t// slot {index}: pure{note}")
                lines.append(
                    f"\tvirtual uint64_t {pure_name(index, pure_names)}({GENERIC_PARAMETERS}) = 0;"
                )
            else:
                implementer = next(
                    (
                        _owned_symbol(other.vtable.slots[index], other.name)
                        for other in later
                        if not other.vtable.slots[index].pure
                    ),
                    None,
                )
                text = demangled.get(implementer, implementer) if implementer else "?"
                lines.append(f"\t// slot {index}: pure in {name}; implemented by {text}")
                lines.append(f"\tvirtual uint64_t {slot_name(index)}({GENERIC_PARAMETERS}) = 0;")
            item.declarations += 1
            continue
        if not any(owned_by(other, name) for other in slot.names):
            bound = rebound_symbol(slot, parent.slots[index]) if index < len(parent) else None
            if bound is None:
                raise ChainError(f"slot {index} of {name} names no method of {name}")
            reserved_name, bound_symbol = bound
            reserved = parent.slots[index].symbol or reserved_name
            lines.append(
                f"\t// slot {index}: {demangled.get(reserved, reserved)} is bound to "
                f"{demangled.get(bound_symbol, bound_symbol)} in Apple's {name}"
            )
            if index < len(root):
                lines.append(
                    f"\tvirtual void {reserved_name}() APPLE_KEXT_OVERRIDE "
                    f'__asm__("{bound_symbol}");'
                )
            else:
                lines.append(
                    f"\tvirtual uint64_t {slot_name(index)}({GENERIC_PARAMETERS}) "
                    f'APPLE_KEXT_OVERRIDE __asm__("{bound_symbol}");'
                )
            item.declarations += 1
            continue
        symbol = _owned_symbol(slot, name)
        member = member_name(symbol)
        if index < len(root):
            if member is not None and (member.destructor or member.get_meta_class):
                continue  # declared by OSDeclareAbstractStructors
            declaration, text = _root_override(root_name, symbol, name, demangled)
            item.root_overrides.append({"slot": index, "symbol": symbol, "demangled": text})
            lines.append(f"\t// slot {index}: {text}")
            lines.append(f"\t{declaration}")
        else:
            override = " APPLE_KEXT_OVERRIDE" if index < len(parent) else ""
            lines.append(f"\t// slot {index}: {demangled.get(symbol, symbol)}")
            lines.append(
                f"\tvirtual uint64_t {slot_name(index)}({GENERIC_PARAMETERS}){override} "
                f'__asm__("{symbol}");'
            )
        item.declarations += 1
    if item.size < parent_size:
        raise ChainError(
            f"{name} registers {item.size:#x} bytes, less than its parent {item.parent}'s "
            f"{parent_size:#x}"
        )
    if item.size > parent_size:
        lines.append("private:")
        lines.append(f"\tuint8_t __kexthdr_ivars_{name}[{item.size:#x} - {parent_size:#x}];")
    lines.append("};")
    lines.append(
        f'static_assert(sizeof({name}) == {item.size:#x}, "{name}: the declared size is not the '
        f'{item.size:#x} bytes its MetaClass constructor registers");'
    )
    return lines


def generate(
    collection: Collection,
    kernel: MachO,
    chain: Sequence[str],
    demangler: Demangler,
    *,
    pure_names_from: str | None = None,
    pure_name_symbols: Mapping[int, str] | None = None,
    command: str = "",
    kernel_path: Path | None = None,
) -> Generation:
    """Run every check of the module docstring and build the header, its report and a summary."""
    if len(chain) < 2:
        raise ChainError("the chain needs the root class and at least one class of the collection")
    root_name = chain[0]
    kernel_root = kernel_vtable(kernel, root_name, kernel_path)
    root, root_check = check_root_abi(collection.vtable(root_name), kernel_root)
    vtables = [collection.vtable(name) for name in chain[1:]]
    # A class of the kernel has its vtable in our kernel too: a slot its kernel entry does not
    # name is named by our kernel (name_from_kernel).  A class of a kext is in the kernel's
    # no more than its parent, and is read in the collection alone.
    kernel_named: dict[str, list[dict[str, Any]]] = {}
    for index, name in enumerate(chain[1:]):
        in_kernel = kernel_vtable_of(kernel, name)
        if in_kernel is not None and name != chain[0]:
            vtables[index], kernel_named[name] = name_from_kernel(vtables[index], in_kernel)
    source = collection.vtable(pure_names_from) if pure_names_from else None
    explicit = dict(pure_name_symbols or {})
    every = [root, *vtables, *([source] if source else [])]
    demangled = demangler.demangle(
        {name for table in every for slot in table.slots for name in slot.names}
        | set(explicit.values())
    )

    rebound: dict[str, list[dict[str, Any]]] = {}
    parent = root
    for table, name in zip(vtables, chain[1:], strict=True):
        rebound[name] = check_prefix(table, parent, demangled, owner=name)
        parent = table
    last = vtables[-1]
    if source is not None:
        check_prefix(source, last, demangled, owner=None)

    root_size, root_size_symbol, _address = collection.registered_size(root_name)
    classes: list[ChainClass] = []
    for position, table in enumerate(vtables, start=1):
        size, size_symbol, _ = collection.registered_size(chain[position])
        classes.append(
            ChainClass(
                name=chain[position],
                parent=chain[position - 1],
                vtable=table,
                size=size,
                size_symbol=size_symbol,
                rebound=rebound[chain[position]],
                kernel_named=kernel_named.get(chain[position], []),
            )
        )
    pure_left = set(last.pure_slots())
    pure_names = _pure_names(source, sorted(pure_left), demangled) if source else {}
    for slot, symbol in sorted(explicit.items()):
        if slot not in pure_left:
            raise ChainError(
                f"slot {slot} is not pure in {chain[-1]}; a pure name is given only for a pure "
                f"slot (its pure slots: {' '.join(map(str, sorted(pure_left))) or 'none'})"
            )
        pure_names[slot] = pure_name_from_symbol(symbol, demangled)

    names = ", ".join(chain[1:])
    lines = [
        "#pragma once",
        "// Generated by tools/kexthdr from the author's kernel collection: DO NOT COMMIT.",
        f"// It declares Apple's {names} with their virtual functions in Apple's vtable slots;",
        "// everything in it is read from the collection at build time; it lives in build/ only.",
        "//",
        f"// Command: {command}" if command else "// Command: (library call)",
        f"// Collection: {collection.path}" if collection.path else "// Collection: (in memory)",
        f"// Kernel: {kernel_path}" if kernel_path else "// Kernel: (in memory)",
        "//",
        f"// Slot numbers follow the C++ ABI ({SLOT_NUMBERING.split(': ', 1)[1]}).",
        "// Placeholders take seven integer arguments after `this` and return uint64_t; their asm",
        "// label is Apple's symbol, which alone decides the vtable linkage.  The pure",
        f"// placeholders are the slots a subclass of {chain[-1]} must implement.",
        "",
        "#include <IOKit/IOService.h>",
        "#include <libkern/c++/OSMetaClass.h>",
        "",
        "// uint8_t and uint64_t come from <stdint.h>, which <IOKit/IOTypes.h> includes.",
        "",
        "template <class T> T &&__kexthdr_declval() noexcept;",
        "",
        f"static_assert(sizeof({root_name}) == {root_size:#x}, \"{root_name}: our kernel's size is "
        f"not the {root_size:#x} bytes Apple's {root_name}::MetaClass registers\");",
    ]
    parent = root
    parent_size = root_size
    for position, item in enumerate(classes):
        lines.append("")
        lines.extend(
            _class_lines(
                item,
                parent,
                parent_size,
                root,
                classes[position + 1 :],
                pure_left,
                pure_names,
                demangled,
            )
        )
        parent = item.vtable
        parent_size = item.size
    header = "\n".join(lines) + "\n"

    class_reports: list[dict[str, Any]] = []
    summary = [
        f"root {root_name}: {len(root)} slots, name-equal in our kernel "
        f"({root_check.kernel_vtable:#x}) "
        f"and the collection ({root_check.collection_vtable:#x}), size {root_size:#x}"
    ]
    for index, name in root_check.accepted_unnamed:
        summary.append(
            f"  slot {index}: unnamed in the collection's kernel entry, accepted as {name} "
            "(the next slot is the deleting destructor in both)"
        )
    previous = root
    for item in classes:
        own = item.own_slots(len(root))
        pure = item.vtable.pure_slots()
        class_reports.append(
            {
                "class": item.name,
                "parent": item.parent,
                "vtable": _hex(item.vtable.address),
                "slots": len(item.vtable),
                "first_new_slot": len(previous),
                "first_own_slot": own[0] if own else None,
                "pure_slots": pure,
                "size": _hex(item.size),
                "size_symbol": item.size_symbol,
                "root_overrides": item.root_overrides,
                "rebound_padding_slots": item.rebound,
                "kernel_named_slots": item.kernel_named,
                "declarations": item.declarations,
            }
        )
        for note in item.kernel_named:
            symbol = note["kernel_symbol"]
            summary.append(
                f"  slot {note['slot']}: unnamed in the collection's kernel entry, named "
                f"{demangled.get(symbol, symbol)} in our kernel"
            )
        summary.append(
            f"{item.name}: vtable {item.vtable.address:#x}, {len(item.vtable)} slots "
            f"(new from {len(previous)}, own from {own[0] if own else '-'}), {len(pure)} pure, "
            f"size {item.size:#x}, {len(item.root_overrides)} root overrides"
        )
        for note in item.rebound:
            summary.append(
                f"  slot {note['slot']}: {item.parent}'s padding {note['parent_symbol']} is "
                f"{note['symbol']} in Apple's {item.name} (declared as such)"
            )
        previous = item.vtable
    summary.append(
        f"pure in {chain[-1]}: {len(pure_left)} slots: "
        + " ".join(
            f"{index}"
            + (
                f" ({pure_names[index].base})"
                if index in pure_names and pure_names[index].base
                else ""
            )
            for index in sorted(pure_left)
        )
    )
    report = {
        "tool": "python -m tools.kexthdr generate",
        "command": command,
        "collection": str(collection.path) if collection.path else None,
        "kernel": str(kernel_path) if kernel_path else None,
        "chain": list(chain),
        "slot_numbering": SLOT_NUMBERING,
        "root": {
            "class": root_name,
            "slots": len(root),
            "size": _hex(root_size),
            "size_symbol": root_size_symbol,
            "abi_check": root_check.report(),
        },
        "classes": class_reports,
        "pure_left": sorted(pure_left),
        "pure_names_from": (
            None
            if source is None
            else {
                "class": source.class_name,
                "vtable": _hex(source.address),
                "slots": len(source),
                "names": {
                    str(index): {"base": found.base, "demangled": found.demangled}
                    for index, found in sorted(pure_names.items())
                },
            }
        ),
        "pure_names": (
            None
            if not explicit
            else {
                str(slot): {
                    "symbol": symbol,
                    "base": pure_names[slot].base,
                    "demangled": pure_names[slot].demangled,
                }
                for slot, symbol in sorted(explicit.items())
            }
        ),
    }
    return Generation(header=header, report=report, summary=tuple(summary))


__all__ = [
    "GENERIC_PARAMETERS",
    "SLOT_NUMBERING",
    "ChainClass",
    "Generation",
    "PureName",
    "RootCheck",
    "check_prefix",
    "check_root_abi",
    "generate",
    "kernel_vtable_of",
    "name_from_kernel",
    "pure_name",
    "pure_name_from_symbol",
    "slot_name",
]
