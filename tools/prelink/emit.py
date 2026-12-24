"""Emit a prelinked kernel image: the closure's code in the kernel's coalesced segments.

The output is a *copy* of the native kernel with its empty coalesced segments filled and one payload
appended, following the old-format ``emit()`` of the reference kit:

* every coalesced segment gets its ``vmaddr``/``vmsize``/``fileoff``/``filesize``, its one section
  and the protections XNU maps it with (``osfmk/arm64/arm_vm_init.c:1370-1447``);
* every module's Mach-O header sits at its new address inside ``__PRELINK_TEXT`` with rebased
  segment and section ``vmaddr``s -- that is what ``osfmk/kern/kalloc.c`` walks through the
  ``__PRELINK_TEXT,__macho_list`` index this module also writes; the rebased ``__LINKEDIT``
  ``vmaddr`` is what makes ``OSKext::start()`` find the module's linkedit at its new address, so
  the closure's one collection-wide linkedit slice is also copied into ``__PLK_LINKEDIT`` at
  ``original_vmaddr + delta`` (keeping ``fileoff - vmaddr`` consistent for the symtab offsets);
* every chained pointer of the collection whose site is in the closure is rewritten to a *plain*
  64-bit address: ``target + delta`` inside the closure, or the address of the same symbol in the
  native kernel for a target in ``com.apple.kernel``.  A fileset stores pointers as chain words; a
  prelinked kernel stores addresses that XNU slides at boot, so the encoding has to go, and the
  sites are listed in ``_PrelinkLinkKASLROffsets``;
* every direct ``B``/``BL`` of the closure's executable code whose target leaves the closure is
  rewritten to the same symbol of the native kernel: the rigid move keeps the branches that stay
  inside the closure correct by construction, but a ``bl`` into the collection kernel's
  ``__TEXT_EXEC`` encodes a displacement that the move breaks, so its imm26 is recomputed from the
  new pc to the native kernel's address of the symbol the collection target named;
* ``__PRELINK_INFO`` is rebuilt with one entry per module -- ``_PrelinkExecutableLoadAddr``,
  ``_PrelinkExecutableSize``, ``_PrelinkKmodInfo``, the kmod's own ``address`` field rebased -- and
  the kernel-interface entries of the closure copied verbatim.

Only a rigid move keeps the kexts linkable, so ``delta`` is a single number; see
:mod:`tools.prelink.layout`.
"""

from __future__ import annotations

import copy
import hashlib
import hmac
import re
import struct
from bisect import bisect_right
from collections import Counter
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from tools.prelink.closure import Closure
from tools.prelink.errors import (
    ClosureError,
    EmissionError,
    MachOError,
    PlacementError,
    SymbolError,
)
from tools.prelink.external import (
    ExternalKext,
    ExternalPlaced,
    add_external_interfaces,
    external_libraries,
    external_prelink_entry,
    external_report,
    grow_placement,
    place_external,
    plan_external,
    rebase_external_header,
    verify_external,
)
from tools.prelink.layout import (
    ALIGNMENT,
    LINKEDIT,
    PRELINK_INFO,
    PRELINK_TEXT,
    SEGMENT_TARGETS,
    Family,
    PlacedSegment,
    Placement,
)
from tools.prelink.macho import (
    INSTRUCTION_SECTION_FLAGS,
    LC_FILESET_ENTRY,
    LC_SEGMENT_64,
    MASK_64,
    MH_EXECUTE,
    MH_FILESET,
    Fixup,
    MachO,
    Section,
    SymbolTable,
    align_up,
    sign_extend,
)
from tools.prelink.metadata import (
    BUNDLE_IDENTIFIER_KEY,
    BUNDLE_LIBRARIES_KEY,
    IO_CLASS_KEY,
    IO_PROBE_SCORE_KEY,
    IOKIT_PERSONALITIES_KEY,
    KCID_SIZE,
    PRELINK_DICTIONARY_KEY,
    PRELINK_EXECUTABLE_LOAD_KEY,
    PRELINK_EXECUTABLE_SIZE_KEY,
    PRELINK_EXECUTABLE_SOURCE_KEY,
    PRELINK_KASLR_OFFSETS_KEY,
    PRELINK_KCID_KEY,
    PRELINK_KMOD_INFO_KEY,
    collection_info,
    kaslr_offsets,
    prelink_entries,
    write_prelink_info,
)

SPARSE_INDEX_SECTION = "__macho_list"
SPARSE_PRELINK_ABI_SYMBOL = "_kalloc_sparse_prelink_index_version"
SPARSE_PRELINK_ABI_VERSION = 1
KERNEL_ENTRY_IDENTIFIER = "com.apple.kernel"
# osfmk/mach/kmod.h with `#pragma pack(push, 4)`: `address` follows `reference_list`.
KMOD_INFO_ADDRESS_OFFSET = 156
KMOD_INFO_MINIMUM_SIZE = 196
CLOSURE = "closure"
KERNEL = "kernel"
UNRESOLVED = "unresolved"
# AArch64 B/BL: bits 31-26 are 000101 (B) or 100101 (BL); the low 26 bits are a signed word offset.
BRANCH_MASK = 0x7C000000
BRANCH_OPCODE = 0x14000000
BRANCH_IMM_BITS = 26
BRANCH_IMM_LIMIT = 1 << (BRANCH_IMM_BITS - 1)  # +-128 MiB of byte displacement
BRANCH_OPCODE_BITS = 0xFC000000
# AArch64 ADRP: bits 31-24 are op 1 0 immlo 1 0 0 0 0; immhi:immlo is a signed page offset.
ADRP_MASK = 0x9F000000
ADRP_OPCODE = 0x90000000
ADRP_REPORT_SITES = 10
# An IOKit class is registered by its metaclass object, the Itanium mangling of
# `<name>::gMetaClass`: the decimal length prefix must be the length of the name that follows it.
METACLASS_SYMBOL = re.compile(r"__ZN(\d+)(\w+)10gMetaClassE")
COLLISIONS_REPORTED = 4
# corecrypto's kernel FIPS self-test (fipspost_get_hmac.c) checks HMAC-SHA256, keyed with one zero
# byte, of the kext's own __TEXT_EXEC,__text against the 32 bytes of its __TEXT,__fips_hmacs.  The
# PAC rewrite and the branch relocation both change __text, so the seal is recomputed over the
# emitted bytes.  Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b
# tools/build-support/kc/kc-build.py:720-731 (BSD-2-Clause-Patent)
CORECRYPTO_IDENTIFIER = "com.apple.kec.corecrypto"
FIPS_TEXT_SEGMENT = "__TEXT_EXEC"
FIPS_TEXT_SECTION = "__text"
FIPS_HMAC_SEGMENT = "__TEXT"
FIPS_HMAC_SECTION = "__fips_hmacs"
FIPS_HMAC_KEY = b"\x00"
FIPS_HMAC_SIZE = 32


@dataclass(frozen=True, slots=True)
class Emission:
    """An emitted image and the report that describes how it was built."""

    image: bytes
    report: dict[str, Any]


@dataclass(frozen=True, slots=True)
class _Binding:
    """What one pointer site became."""

    kind: str
    target: int
    name: str | None = None
    reason: str | None = None
    names: tuple[str, ...] = ()
    # Set when the site lands strictly inside a kernel symbol and --allow-interior-pointers bound
    # it to the symbol's address plus this delta.
    interior_delta: int | None = None
    # Set when a --rebind replaced the kernel symbol the site named with another one.
    rebind_from: str | None = None


@dataclass(frozen=True, slots=True)
class _SegmentPatch:
    """The numbers a filled coalesced segment declares."""

    address: int
    size: int
    file_offset: int
    max_protection: int
    initial_protection: int
    sections: int


@dataclass
class _Bookkeeping:
    """Counters the report needs, filled while the sites are rewritten."""

    sites: Counter[str] = field(
        default_factory=lambda: Counter({CLOSURE: 0, KERNEL: 0, UNRESOLVED: 0})
    )
    families: Counter[str] = field(default_factory=Counter)
    modules: Counter[str] = field(default_factory=Counter)
    kernel_names: Counter[str] = field(default_factory=Counter)
    unresolved: list[dict[str, Any]] = field(default_factory=list)
    offsets: list[int] = field(default_factory=list)
    rebinds: list[dict[str, Any]] = field(default_factory=list)
    interior: list[dict[str, Any]] = field(default_factory=list)


@dataclass(frozen=True, slots=True)
class _BranchReloc:
    """One B/BL whose target left the closure and was re-pointed at the native kernel."""

    site: int
    module: str
    target: int
    name: str
    new_target: int


@dataclass
class _BranchBook:
    """What the branch scan of the closure's code found and did."""

    relocated: list[_BranchReloc] = field(default_factory=list)
    unresolved: list[dict[str, Any]] = field(default_factory=list)
    other_kext: int = 0
    other_kext_sites: list[tuple[int, int]] = field(default_factory=list)
    inside: int = 0
    adrp_outside: int = 0
    adrp_sites: list[int] = field(default_factory=list)
    data_words: list[dict[str, Any]] = field(default_factory=list)


def emit(
    kernel: MachO,
    collection: MachO,
    closure: Closure,
    placement: Placement,
    *,
    allow_missing: bool = False,
    input_names: Mapping[str, str] | None = None,
    drop_personalities: Sequence[tuple[str, str]] = (),
    probe_scores: Sequence[tuple[str, str, int]] = (),
    allow_class_collision: bool = False,
    kernel_symbols_image: MachO | None = None,
    external: ExternalKext | None = None,
    data_words: Sequence[int] = (),
    rebinds: Sequence[tuple[str, str, str]] = (),
    allow_interior_pointers: bool = False,
    fips_reseal: bool = False,
) -> Emission:
    """Build the prelinked image and its report.

    ``allow_missing`` keeps going when a pointer target names no export of the native kernel; the
    site keeps the address it named in the collection and the report lists it under ``unresolved``.
    A site that falls inside a kernel symbol is refused either way: the tool will not guess a name.
    The same holds for the direct B/BL of the closure's code that land in the kernel: they are
    re-pointed at the native kernel's address of the same symbol, and a target that names no symbol
    is refused unless ``allow_missing`` lists it under ``branches.unresolved`` and leaves it.

    ``data_words`` lists, by their unslid address in the collection, the words of the closure's
    code sections the operator has read as data -- a constant table kept inside ``__text``, whose
    bits may look like a B/BL.  Each listed word is copied unchanged and never taken for a branch:
    it is recorded under ``branches.data_words`` in the report and skipped by the scan and by the
    verification alike.  A listed address that is not a B/BL-looking word of a file-backed
    instruction section of a closure module is refused: the tool does not guess which word is data.

    A module that defines an IOKit metaclass object the native kernel also defines is refused
    before anything is written: ``OSMetaClass`` panics at boot on the duplicate class.  The
    collisions are listed under ``class_collisions`` in the report, and ``allow_class_collision``
    emits the image anyway, recording them as a warning.  A stripped kernel keeps only its exported
    names, and the metaclass objects of its own drivers are not exported: ``kernel_symbols_image``,
    the unstripped image of the same link (same ``LC_UUID``), lets the check see them too.

    ``external`` is one kext of ours, linked by ``ld -kext`` at the addresses
    :func:`tools.prelink.external.plan_external` gives this kernel, collection and closure (ADR
    0020): its vmaddrs are checked against the plan recomputed here, each segment either extends
    its family at the end or fills a planned hole inside it without growing the family, its
    pointer slots are resolved and listed with the closure's KASLR offsets, and its ``Info.plist``
    becomes one more ``__PRELINK_INFO`` entry after the closure's modules, which
    ``drop_personalities`` does not touch.  The closure must already hold the libraries of the
    kext that are modules of the collection (:func:`tools.prelink.external.external_roots`); the
    kernel interfaces it names are added to the emitted entries when the closure lacks them.

    ``probe_scores`` lists ``(bundle identifier, IOClass, score)`` triples (``--probe-score
    BUNDLE_ID:IOClass=N``): every IOKit personality of that module whose ``IOClass`` is named
    gets ``IOProbeScore = N``, an integer the way Apple writes it in an ``Info.plist``, and no
    other personality is touched.  IOKit sorts the candidates of one matching pass by descending
    ``IOProbeScore``, so the service starts first in the pass (Q177: in the ``IOBSD`` pass that
    AMFI's start delays, APFS's start must run before a container mount in another thread
    takes APFS's global mutex).  A triple that matches no personality is an error, like a
    ``--drop-personality`` pair that matches nothing; the report lists ``probe_scores`` with the
    old score (``null`` when the personality had none) and the new one.

    ``rebinds`` lists ``(module, old, new)`` triples (``--rebind MODULE:OLD=NEW``): in the module
    whose bundle id is ``module``, the one pointer site whose target names the kernel symbol
    ``old`` is bound to the kernel symbol ``new`` instead.  ``new`` must be an export of the
    native kernel, and exactly one site must match, otherwise the run is refused naming the
    count.  Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b
    tools/build-support/kc/kc-build.py:245-251 and tools/build-support/collection.py:59-75
    (BSD-2-Clause-Patent)

    ``allow_interior_pointers`` (``--allow-interior-pointers``) lets a pointer fixup whose target
    lies strictly inside a kernel symbol bind to that symbol's address plus the delta, and logs
    the site in the report; without it such a site is refused.  Branches keep requiring an exact
    symbol either way.  Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b
    tools/build-support/kc/kc_reloc.py:39-54 (BSD-2-Clause-Patent)

    ``fips_reseal`` (``--fips-reseal``) re-seals corecrypto's kernel FIPS HMAC after the rewrite:
    when the closure holds ``com.apple.kec.corecrypto``, HMAC-SHA256 keyed with one zero byte is
    computed over the final emitted bytes of its ``__TEXT_EXEC,__text`` and written over the 32
    bytes of its ``__TEXT,__fips_hmacs``; a missing section is an error naming it, the report
    records the old and new values and the range hashed, and :func:`_verify` re-computes it.
    """
    check_native_kernel(kernel)
    kernel_symbols = SymbolTable(kernel)
    rebind_map: dict[str, dict[str, str]] = {}
    for module, old, new in rebinds:
        if not kernel_symbols.defines(new):
            raise SymbolError(
                f"--rebind {module}:{old}={new}: the native kernel does not export {new}, so the "
                "rebind has no target"
            )
        known = rebind_map.setdefault(module, {})
        if old in known and known[old] != new:
            raise EmissionError(
                f"--rebind {module}:{old}={new} contradicts an earlier --rebind of the same "
                f"symbol to {known[old]}"
            )
        known[old] = new
    kernel_image = _collection_kernel_image(collection)
    collection_symbols = SymbolTable(kernel_image)
    owners = _Owners(closure)
    collision_tables = [kernel_symbols]
    if kernel_symbols_image is not None:
        if kernel_symbols_image.uuid() != kernel.uuid():
            raise EmissionError(
                "the --kernel-symbols image is not the kernel's own unstripped image: their "
                "LC_UUID differ, so its symbols would name another link"
            )
        collision_tables.append(SymbolTable(kernel_symbols_image))
    class_collisions = _class_collisions(closure, collection_symbols, owners, collision_tables)
    if class_collisions and not allow_class_collision:
        raise EmissionError(_class_collision_message(class_collisions))
    external_plan = None
    libraries = None
    if external is not None:
        entries = prelink_entries(collection_info(collection))
        libraries = external_libraries(external.info, entries)
        missing = sorted(set(libraries.modules) - set(closure.identifiers))
        if missing:
            raise ClosureError(
                f"the closure does not hold {', '.join(missing)}, which {external.identifier} "
                "lists in OSBundleLibraries: close the roots over the kext's libraries first"
            )
        closure = add_external_interfaces(closure, entries, external.info)
        external_plan = plan_external(kernel, closure, placement)
        external.check_plan(external_plan)
        placement = grow_placement(placement, kernel, external, external_plan)
    kernel_spans = _SpanIndex(
        (segment.address, segment.end) for segment in kernel_image.segments if segment.mapped
    )
    families = {family.target: family for family in placement.families}
    prelink = families[PRELINK_TEXT]
    prelink_address = placement.translate(prelink.address)
    blobs = _copy_segments(collection, placement)
    placed: ExternalPlaced | None = None
    if external is not None:
        placed = place_external(external, placement, blobs, kernel_symbols, closure)
    book = _rewrite_sites(
        collection,
        placement,
        owners,
        kernel_spans,
        collection_symbols,
        kernel_symbols,
        blobs,
        rebinds=rebind_map,
        allow_interior_pointers=allow_interior_pointers,
        stand_ins=_StandIns(closure) if closure.stand_ins else None,
    )
    if book.unresolved and not allow_missing:
        record = book.unresolved[0]
        raise SymbolError(
            f"{len(book.unresolved)} pointer site(s) of the closure do not resolve; first: site "
            f"{record['site']} in {record['module']} targets {record['target']} -- "
            f"{record['reason']}. Rerun with --allow-missing to emit an image anyway"
        )
    branches = _rewrite_branches(
        closure,
        placement,
        owners,
        kernel_spans,
        collection_symbols,
        kernel_symbols,
        blobs,
        data_words=data_words,
    )
    if branches.unresolved and not allow_missing:
        record = branches.unresolved[0]
        raise SymbolError(
            f"{len(branches.unresolved)} branch(es) of the closure do not resolve; first: site "
            f"{record['site']} in {record['module']} targets {record['target']} -- "
            f"{record['reason']}. Rerun with --allow-missing to emit an image anyway"
        )
    _rebase_module_headers(collection, closure, placement, blobs, prelink)
    kmod = _rebase_kmod_addresses(closure, placement, blobs)
    index_address, index_size = _write_sparse_index(placement, blobs, prelink, prelink_address)
    info, dropped, scored = _prelink_info_bytes(
        kernel,
        collection,
        closure,
        placement,
        book.offsets if placed is None else [*book.offsets, *placed.offsets],
        drop_personalities,
        probe_scores,
        () if external is None else (external_prelink_entry(external),),
    )
    protections = _protections(placement, kernel)
    output = bytearray(kernel.data)
    patches: dict[str, _SegmentPatch] = {}
    for family in sorted(placement.families, key=lambda item: placement.translate(item.address)):
        file_offset = _append(output, blobs[family.target])
        patches[family.target] = _SegmentPatch(
            address=placement.translate(family.address),
            size=family.size,
            file_offset=file_offset,
            max_protection=protections[family.target][0],
            initial_protection=protections[family.target][1],
            sections=2 if family.target == PRELINK_TEXT else 1,
        )
    external_offsets: dict[str, int] = {}
    if external is not None:
        external_offsets = rebase_external_header(
            output,
            external,
            {target: (patch.address, patch.file_offset) for target, patch in patches.items()},
        )
    highest = max(
        [patch.address + patch.size for patch in patches.values()]
        + [segment.end for segment in kernel.segments if segment.size]
    )
    patches[PRELINK_INFO] = _SegmentPatch(
        address=align_up(highest, ALIGNMENT),
        size=align_up(len(info), ALIGNMENT),
        file_offset=_append_padded(output, info, align_up(len(info), ALIGNMENT)),
        max_protection=protections[PRELINK_INFO][0],
        initial_protection=protections[PRELINK_INFO][1],
        sections=1,
    )
    _rebuild_commands(kernel, output, patches, index_address, index_size)
    fips_record = _fips_reseal(output, patches, closure, placement) if fips_reseal else None
    image = MachO(bytes(output))
    headers = tuple(address for _identifier, address in placement.headers)
    _verify(
        image,
        patches,
        (index_address, index_size, headers),
        collection,
        closure,
        placement,
        branches,
        external=None
        if external is None or placed is None
        else (external, placed, external_offsets),
        fips=fips_record,
    )
    external_section = None
    if (
        external is not None
        and placed is not None
        and external_plan is not None
        and libraries is not None
    ):
        external_section = external_report(
            external, external_plan, placed, external_offsets, libraries
        )
    report = _report(
        kernel=kernel,
        collection=collection,
        image=image,
        closure=closure,
        placement=placement,
        book=book,
        branches=branches,
        patches=patches,
        index=(index_address, index_size),
        kmod=kmod,
        info_size=len(info),
        input_names=input_names or {},
        dropped_personalities=dropped,
        class_collisions=class_collisions,
        class_collision_scope="unstripped" if kernel_symbols_image is not None else "exported",
        external=external_section,
    )
    if fips_reseal:
        # None when the closure holds no corecrypto: the option asked, nothing was to seal.
        report["fips_reseal"] = fips_record
    if rebinds:
        report["rebinds"] = [dict(record) for record in book.rebinds]
    if probe_scores:
        # Only a run that was given --probe-score carries the key: without one the report is the
        # one this tool always wrote.
        report["probe_scores"] = [dict(record) for record in scored]
    if allow_interior_pointers:
        report["interior_pointers"] = [dict(record) for record in book.interior]
    return Emission(image=bytes(output), report=report)


def check_native_kernel(kernel: MachO) -> None:
    """Refuse a native image that is not the non-fileset kernel this tool can fill."""
    if kernel.filetype != MH_EXECUTE or kernel.command_count_of(LC_FILESET_ENTRY):
        raise EmissionError(
            f"the native kernel is Mach-O filetype {kernel.filetype}, not an MH_EXECUTE "
            f"({MH_EXECUTE}) without fileset entries: this tool fills the coalesced segments of a "
            "kernel, not of a collection"
        )
    symbols = SymbolTable(kernel)
    try:
        address = symbols.address_of(SPARSE_PRELINK_ABI_SYMBOL)
    except SymbolError as exc:
        raise EmissionError(
            f"the native kernel does not export {SPARSE_PRELINK_ABI_SYMBOL}; without the sparse "
            "prelink index XNU walks __PRELINK_TEXT in 16 KiB steps and cannot read this layout"
        ) from exc
    version = struct.unpack("<I", kernel.read(address, 4))[0]
    if version != SPARSE_PRELINK_ABI_VERSION:
        raise EmissionError(
            f"the native kernel reports {SPARSE_PRELINK_ABI_SYMBOL} = {version}, "
            f"not {SPARSE_PRELINK_ABI_VERSION}"
        )


class _SpanIndex:
    """A sorted set of address ranges, queried by containment."""

    def __init__(self, spans: Iterable[tuple[int, int]]) -> None:
        self.spans = sorted(spans)
        self._starts = [start for start, _end in self.spans]

    def contains(self, address: int) -> bool:
        index = bisect_right(self._starts, address) - 1
        return index >= 0 and address < self.spans[index][1]


class _Owners:
    """Which module, and which coalesced family, owns an address of the collection."""

    def __init__(self, closure: Closure) -> None:
        self._spans: list[tuple[int, int, str, str]] = []
        for component in closure.components:
            for segment in component.image.segments:
                if not segment.mapped:
                    continue
                if segment.name not in SEGMENT_TARGETS:
                    raise EmissionError(
                        f"{component.identifier} has a {segment.name} segment, which no coalesced "
                        "target maps"
                    )
                self._spans.append(
                    (
                        segment.address,
                        segment.end,
                        component.identifier,
                        SEGMENT_TARGETS[segment.name],
                    )
                )
        self._spans.sort()
        self._starts = [start for start, _end, _module, _target in self._spans]

    def find(self, address: int) -> tuple[str, str] | None:
        """Return ``(module, coalesced target)`` for ``address``, or ``None`` when it is outside."""
        index = bisect_right(self._starts, address) - 1
        if index < 0:
            return None
        start, end, module, target = self._spans[index]
        return None if address >= end else (module, target)


class _StandIns:
    """The libraries the kernel stands in for: the names of an address of theirs."""

    def __init__(self, closure: Closure) -> None:
        self._spans = [
            (segment.address, segment.end, component.identifier, SymbolTable(component.image))
            for component in closure.stand_ins
            for segment in component.image.segments
            if segment.mapped
        ]

    def names_at(self, address: int) -> tuple[str, tuple[str, ...]] | None:
        """``(module, names)`` when ``address`` is in a stand-in, whether it has a name or not."""
        for start, end, module, symbols in self._spans:
            if start <= address < end:
                return module, symbols.names_at(address)
        return None


def _metaclass_class(symbol: str) -> str | None:
    """The class a ``__ZN<len><name>10gMetaClassE`` symbol names, or ``None``.

    The decimal length prefix has to be the length of the name that follows it.  That is what makes
    the class name exact, and what rejects a symbol that only looks like a metaclass object.
    """
    match = METACLASS_SYMBOL.fullmatch(symbol)
    if match is None:
        return None
    class_name = match.group(2)
    return class_name if int(match.group(1)) == len(class_name) else None


def _defined_metaclasses(
    closure: Closure,
    collection_symbols: SymbolTable,
    owners: _Owners,
) -> dict[tuple[str, str], dict[str, str]]:
    """Every metaclass object a module of the closure defines, keyed by ``(module, class)``.

    A kext of a collection carries its own ``LC_SYMTAB`` -- the ``__LINKEDIT`` it points at is the
    slice the whole collection shares -- so that table holds the module's own definitions.  A
    symbol of the collection's kernel table that falls inside a module's segments defines that
    module too, and is attributed by the same spans that name every pointer site's module.
    """
    found: dict[tuple[str, str], dict[str, str]] = {}

    def record(module: str, symbol: str) -> None:
        class_name = _metaclass_class(symbol)
        if class_name is not None:
            found.setdefault(
                (module, class_name),
                {"module": module, "class": class_name, "symbol": symbol},
            )

    for component in closure.components:
        for symbol in component.image.symbols():
            record(component.identifier, symbol.name)
    in_closure = set(closure.identifiers)
    for symbol in collection_symbols.symbols:
        if _metaclass_class(symbol.name) is None:
            continue
        owner = owners.find(symbol.value)
        if owner is not None and owner[0] in in_closure:
            record(owner[0], symbol.name)
    return found


def _class_collisions(
    closure: Closure,
    collection_symbols: SymbolTable,
    owners: _Owners,
    kernel_tables: Sequence[SymbolTable],
) -> list[dict[str, str]]:
    """The metaclass objects a module of the closure defines and the kernel defines too, sorted.

    ``OSMetaClass::addClass`` panics at boot on a class the kernel already registered
    (``"class X is a duplicate"``), so the host has to name them before an image is written.
    """
    return sorted(
        (
            record
            for record in _defined_metaclasses(closure, collection_symbols, owners).values()
            if any(table.defines(record["symbol"]) for table in kernel_tables)
        ),
        key=lambda record: (record["module"], record["class"]),
    )


def _class_collision_message(collisions: Sequence[Mapping[str, str]]) -> str:
    """The refusal: every collision, why it matters, and the option that emits anyway."""
    listed = ", ".join(
        f"module {record['module']} defines class {record['class']} ({record['symbol']})"
        for record in collisions[:COLLISIONS_REPORTED]
    )
    if len(collisions) > COLLISIONS_REPORTED:
        listed += f" and {len(collisions) - COLLISIONS_REPORTED} more"
    plural = "collision" if len(collisions) == 1 else "collisions"
    return (
        f"{listed}, which the kernel already defines: OSMetaClass would panic on the duplicate at "
        f"boot ({len(collisions)} {plural}; --allow-class-collision to emit anyway)"
    )


def _class_collision_warning(collisions: Sequence[Mapping[str, str]]) -> str:
    """What the report and stderr say when the caller chose to emit a colliding closure anyway."""
    listed = "; ".join(
        f"{record['module']} defines class {record['class']} ({record['symbol']})"
        for record in collisions
    )
    return (
        f"{len(collisions)} class collision(s) emitted anyway by --allow-class-collision: {listed};"
        " OSMetaClass panics at boot on a class the kernel already defines"
    )


def _copy_segments(collection: MachO, placement: Placement) -> dict[str, bytearray]:
    """One zero-filled blob per coalesced segment, holding its modules' bytes at their offsets."""
    blobs = {family.target: bytearray(family.size) for family in placement.families}
    for family in placement.families:
        for placed in _placed_once(family):
            start = placed.segment.address - family.address
            data = collection.read(placed.segment.address, placed.segment.file_size)
            blobs[family.target][start : start + len(data)] = data
    return blobs


def _placed_once(family: Family) -> tuple[PlacedSegment, ...]:
    """The members of a family, with the shared linkedit slice placed only once.

    Every module of a collection points its ``__LINKEDIT`` at the same collection-wide slice, so the
    ``__PLK_LINKEDIT`` family copies each distinct slice once; a ``__LINKINFO`` that lies inside
    that span is already carried there and is not written twice.  A ``__LINKINFO`` outside the
    span is placed at its own offset, and the gap between the two stays zero, as for the other
    families.
    """
    if family.target != LINKEDIT:
        return family.segments
    slices = [
        (placed.segment.address, placed.segment.address + placed.segment.file_size)
        for placed in family.segments
        if placed.segment.name == "__LINKEDIT"
    ]
    seen: set[tuple[int, int, int]] = set()
    ordered: list[PlacedSegment] = []
    for placed in family.segments:
        segment = placed.segment
        if segment.name == "__LINKEDIT":
            key = (segment.address, segment.file_size, segment.file_offset)
            if key in seen:
                continue
            seen.add(key)
        elif any(
            low <= segment.address and segment.address + segment.file_size <= high
            for low, high in slices
        ):
            continue
        ordered.append(placed)
    return tuple(ordered)


def _rewrite_sites(
    collection: MachO,
    placement: Placement,
    owners: _Owners,
    kernel_spans: _SpanIndex,
    collection_symbols: SymbolTable,
    kernel_symbols: SymbolTable,
    blobs: dict[str, bytearray],
    *,
    rebinds: Mapping[str, Mapping[str, str]] = (),
    allow_interior_pointers: bool = False,
    stand_ins: _StandIns | None = None,
) -> _Bookkeeping:
    """Rewrite every chained pointer site of the closure into a plain 64-bit address.

    ``rebinds`` maps module -> {OLD: NEW}: a site of that module whose target names the kernel
    symbol OLD is bound to NEW instead, and exactly one site per triple must match.  A site that
    lands strictly inside a kernel symbol is bound to the symbol's address plus the delta when
    ``allow_interior_pointers`` is set, and logged; without it the refusal of :func:`_bind` stands.
    """
    families = {family.target: family for family in placement.families}
    prelink_address = placement.translate(families[PRELINK_TEXT].address)
    book = _Bookkeeping()
    counts: Counter[tuple[str, str]] = Counter()
    for fixup in collection.iter_fixups():
        found = owners.find(fixup.site)
        if found is None:
            continue
        module, target = found
        binding = _bind(
            fixup,
            module=module,
            owners=owners,
            placement=placement,
            kernel_spans=kernel_spans,
            collection_symbols=collection_symbols,
            kernel_symbols=kernel_symbols,
            allow_interior=allow_interior_pointers,
            stand_ins=stand_ins,
        )
        rebind = _rebind_of(
            fixup,
            module=module,
            kernel_spans=kernel_spans,
            collection_symbols=collection_symbols,
            rebinds=rebinds,
        )
        if rebind is not None:
            old, new = rebind
            counts[(module, old)] += 1
            binding = _Binding(
                kind=KERNEL,
                target=kernel_symbols.address_of(new),
                name=new,
                rebind_from=old,
            )
            book.rebinds.append(
                {
                    "module": module,
                    "site": _address(fixup.site),
                    "old": old,
                    "new": new,
                    "target": _address(binding.target),
                }
            )
        if binding.interior_delta is not None:
            book.interior.append(
                {
                    "module": module,
                    "site": _address(fixup.site),
                    "symbol": binding.name,
                    "delta": binding.interior_delta,
                }
            )
        if binding.kind == UNRESOLVED:
            book.unresolved.append(_unresolved(fixup, module, binding))
        book.sites[binding.kind] += 1
        book.families[target] += 1
        book.modules[module] += 1
        if binding.name is not None:
            book.kernel_names[binding.name] += 1
        start = fixup.site - families[target].address
        blobs[target][start : start + 8] = struct.pack("<Q", binding.target & MASK_64)
        book.offsets.append(placement.translate(fixup.site) - prelink_address)
    for module, olds in rebinds.items():
        for old, new in olds.items():
            count = counts.get((module, old), 0)
            if count != 1:
                raise SymbolError(
                    f"--rebind {module}:{old}={new}: {count} binding site(s) of {module} target "
                    f"the kernel symbol {old}; exactly one is required"
                )
    return book


def _rebind_of(
    fixup: Fixup,
    *,
    module: str,
    kernel_spans: _SpanIndex,
    collection_symbols: SymbolTable,
    rebinds: Mapping[str, Mapping[str, str]],
) -> tuple[str, str] | None:
    """The ``(OLD, NEW)`` rebind this site falls under, or ``None``.

    A site falls under a rebind when its target lies in the kernel and names OLD there, the way
    the OnePlus builder finds the slot (its ``extra_rebinds`` matches the target against the
    addresses the old kernel defines OLD at).  Upstream:
    yzddmr6/onepluspad-2pro-macos 5c7882b tools/build-support/collection.py:59-75
    (BSD-2-Clause-Patent)
    """
    if fixup.target is None or not kernel_spans.contains(int(fixup.target)):
        return None
    names = collection_symbols.names_at(int(fixup.target))
    matches = [(old, new) for old, new in rebinds.get(module, {}).items() if old in names]
    if len(matches) > 1:
        raise EmissionError(
            f"pointer site {fixup.site:#x} in {module} targets {int(fixup.target):#x}, where "
            + ", ".join(old for old, _new in matches)
            + " all start: the rebinds are ambiguous"
        )
    return matches[0] if matches else None


def _bind(
    fixup: Fixup,
    *,
    module: str,
    owners: _Owners,
    placement: Placement,
    kernel_spans: _SpanIndex,
    collection_symbols: SymbolTable,
    kernel_symbols: SymbolTable,
    allow_interior: bool = False,
    stand_ins: _StandIns | None = None,
) -> _Binding:
    if fixup.target is None:
        return _Binding(kind=UNRESOLVED, target=0, reason="foreign-collection")
    target = int(fixup.target)
    if owners.find(target) is not None:
        return _Binding(kind=CLOSURE, target=placement.translate(target))
    stood = stand_ins.names_at(target) if stand_ins is not None else None
    if stood is not None:
        for name in stood[1]:
            try:
                return _Binding(kind=KERNEL, target=kernel_symbols.address_of(name), name=name)
            except SymbolError:
                continue
        return _Binding(
            kind=UNRESOLVED, target=target, reason=f"stand-in {stood[0]}", names=stood[1]
        )
    if kernel_spans.contains(target):
        names = collection_symbols.names_at(target)
        for name in names:
            try:
                return _Binding(kind=KERNEL, target=kernel_symbols.address_of(name), name=name)
            except SymbolError:
                continue
        if names:
            return _Binding(kind=UNRESOLVED, target=target, reason="kernel-symbol", names=names)
        found = collection_symbols.extent(target)
        if found is not None:
            symbol, size = found
            delta = target - symbol.value
            if allow_interior and 0 < delta < size:
                # A pointer into the middle of a kernel symbol binds to the symbol's address
                # plus the same delta.  Upstream: yzddmr6/onepluspad-2pro-macos 5c7882b
                # tools/build-support/kc/kc_reloc.py:39-54 (BSD-2-Clause-Patent)
                try:
                    base = kernel_symbols.address_of(symbol.name)
                except SymbolError:
                    return _Binding(
                        kind=UNRESOLVED, target=target, reason="kernel-symbol", names=(symbol.name,)
                    )
                return _Binding(
                    kind=KERNEL, target=base + delta, name=symbol.name, interior_delta=delta
                )
            raise SymbolError(
                f"pointer site {fixup.site:#x} in {module} targets {target:#x}, inside the kernel "
                f"symbol {symbol.name} at {symbol.value:#x}: the tool cannot name the middle "
                "of a symbol (--allow-interior-pointers binds it to the symbol's address plus "
                "the delta)"
            )
        return _Binding(kind=UNRESOLVED, target=target, reason="no-symbol")
    return _Binding(kind=UNRESOLVED, target=target, reason="outside-closure")


def _scanned_words(
    closure: Closure,
    placement: Placement,
    blobs: dict[str, bytearray],
) -> Iterable[tuple[int, str, int, bytearray]]:
    """Yield ``(pc, module, start, blob)`` for every word the branch scan reads, in scan order.

    The scan reads the copy of each family in ``blobs`` and only the sections flagged as
    instructions (``__text``, ``__stubs``, ``__auth_stubs`` and friends), every 4-byte word of
    them that the module's file actually backs.
    """
    for component in closure.components:
        for segment in component.image.segments:
            if not segment.mapped:
                continue
            family = placement.family_of(segment.address)
            if family is None:  # pragma: no cover - every mapped segment has a family
                raise EmissionError(
                    f"{component.identifier} has a {segment.name} segment the placement "
                    "does not hold"
                )
            blob = blobs[family.target]
            for section in segment.sections:
                if not section.flags & INSTRUCTION_SECTION_FLAGS or section.size < 4:
                    continue
                for offset in range(0, section.size & ~3, 4):
                    pc = section.address + offset
                    if pc + 4 > segment.address + segment.file_size:
                        continue  # not backed by the file, not code the image carries
                    start = pc - family.address
                    if start < 0 or start + 4 > len(blob):  # pragma: no cover - bounds guard
                        continue
                    yield pc, component.identifier, start, blob


def _rewrite_branches(
    closure: Closure,
    placement: Placement,
    owners: _Owners,
    kernel_spans: _SpanIndex,
    collection_symbols: SymbolTable,
    kernel_symbols: SymbolTable,
    blobs: dict[str, bytearray],
    *,
    data_words: Iterable[int] = (),
) -> _BranchBook:
    """Rewrite every direct B/BL of the closure's code whose target leaves the closure.

    The rigid move keeps a PC-relative branch whose target stays inside the closure correct, so
    only the branches that leave it are touched: one that lands in the collection kernel is
    re-pointed at the native kernel's address of the symbol the collection target named; one that
    lands in another kext is reported and left alone.  ADRP pages that leave the closure are
    counted, not relocated.

    A kext may keep a constant table inside ``__text``, and a word of it can carry the B/BL bits
    and land in the middle of a kernel symbol, which the scan below would refuse.  ``data_words``
    lists those words by their unslid address in the collection -- the operator read each one as
    data, the tool does not guess -- and every listed word is skipped before it is decoded: copied
    unchanged, counted in no branch bucket, recorded under ``book.data_words``.  A listed address
    that is not a 4-byte-aligned, file-backed word of an instruction section of a closure module,
    or whose word does not carry the B/BL bits, is refused, so a stale or mistyped list fails
    loudly instead of passing silently.
    """
    listed = tuple(data_words)
    for address in listed:
        if address % 4:
            raise EmissionError(
                f"data word {address:#x} is not 4-byte aligned: a word of a code section is"
            )
    counts = Counter(listed)
    for address, count in counts.items():
        if count != 1:
            raise EmissionError(
                f"data word {address:#x} is listed {count} times; the scan visits each word of a "
                "code section exactly once"
            )
    wanted = set(listed)
    scanned = (
        {
            pc: (module, start, blob)
            for pc, module, start, blob in _scanned_words(closure, placement, blobs)
            if pc in wanted
        }
        if wanted
        else {}
    )
    for address in listed:
        if address not in scanned:
            raise EmissionError(
                f"data word {address:#x} is not a word of an instruction section of a closure "
                "module that the branch scan reads: the list is stale or mistyped"
            )
        module, start, blob = scanned[address]
        word = struct.unpack_from("<I", blob, start)[0]
        if (word & BRANCH_MASK) != BRANCH_OPCODE:
            raise EmissionError(
                f"data word {address:#x} in {module} is {word:#010x}, which does not carry the "
                "B/BL bits a branch word has: listing it as data is a mistake"
            )
    book = _BranchBook()
    for pc, module, start, blob in _scanned_words(closure, placement, blobs):
        word = struct.unpack_from("<I", blob, start)[0]
        if pc in wanted:
            book.data_words.append(
                {"site": _address(pc), "module": module, "word": f"0x{word:08x}"}
            )
            continue
        if (word & BRANCH_MASK) == BRANCH_OPCODE:
            target = pc + sign_extend(word & 0x3FFFFFF, BRANCH_IMM_BITS) * 4
            if owners.find(target) is not None:
                book.inside += 1
            elif kernel_spans.contains(target):
                _relocate_branch(
                    word,
                    pc=pc,
                    start=start,
                    module=module,
                    target=target,
                    blob=blob,
                    placement=placement,
                    collection_symbols=collection_symbols,
                    kernel_symbols=kernel_symbols,
                    book=book,
                )
            else:
                book.other_kext += 1
                book.other_kext_sites.append((pc, target))
        elif (word & ADRP_MASK) == ADRP_OPCODE:
            page = (pc & ~0xFFF) + sign_extend(_adrp_imm(word), 21) * 0x1000
            if owners.find(page) is None:
                book.adrp_outside += 1
                if len(book.adrp_sites) < ADRP_REPORT_SITES:
                    book.adrp_sites.append(pc)
    return book


def _adrp_imm(word: int) -> int:
    """The signed 21-bit page offset of an ADRP word (immhi:immlo)."""
    immhi = (word >> 5) & 0x7FFFF
    immlo = (word >> 29) & 0x3
    return (immhi << 2) | immlo


def _relocate_branch(
    word: int,
    *,
    pc: int,
    start: int,
    module: str,
    target: int,
    blob: bytearray,
    placement: Placement,
    collection_symbols: SymbolTable,
    kernel_symbols: SymbolTable,
    book: _BranchBook,
) -> None:
    """Resolve one kernel-bound branch to a native symbol and rewrite its imm26, or record it."""
    names = collection_symbols.names_at(target)
    chosen: tuple[str, int] | None = None
    for name in names:
        try:
            chosen = (name, kernel_symbols.address_of(name))
            break
        except SymbolError:
            continue
    if chosen is None:
        if not names:
            enclosing = collection_symbols.enclosing(target)
            if enclosing is not None:
                raise SymbolError(
                    f"branch site {pc:#x} in {module} targets {target:#x}, inside the kernel "
                    f"symbol {enclosing.name} at {enclosing.value:#x}: the tool will not guess a "
                    "name"
                )
            reason = "no kernel symbol starts at the target"
        else:
            reason = "no name of the kernel target is defined by the native kernel"
        book.unresolved.append(
            {
                "kind": "branch",
                "site": _address(pc),
                "module": module,
                "target": _address(target),
                "reason": reason,
                "names": list(names),
            }
        )
        return
    name, new_target = chosen
    new_pc = placement.translate(pc)
    displacement = new_target - new_pc
    if displacement % 4:
        raise EmissionError(
            f"branch site {pc:#x} in {module} calls {name} at {new_target:#x}, which is not "
            f"4-byte aligned from its new pc {new_pc:#x}"
        )
    imm26 = displacement // 4
    if not -BRANCH_IMM_LIMIT <= imm26 < BRANCH_IMM_LIMIT:
        raise PlacementError(
            f"branch site {pc:#x} in {module} calls {name} at {new_target:#x}: from its new pc "
            f"{new_pc:#x} the displacement {displacement:#x} does not fit the signed 26-bit "
            "immediate of a B/BL (+-128 MiB); this placement cannot carry the branch"
        )
    struct.pack_into("<I", blob, start, (word & BRANCH_OPCODE_BITS) | (imm26 & 0x3FFFFFF))
    book.relocated.append(
        _BranchReloc(site=pc, module=module, target=target, name=name, new_target=new_target)
    )


def _rebase_module_headers(
    collection: MachO,
    closure: Closure,
    placement: Placement,
    blobs: dict[str, bytearray],
    prelink: Any,
) -> None:
    """Move every module's Mach-O header, and its segment/section addresses, by the one delta."""
    blob = blobs[prelink.target]
    new_headers = dict(placement.headers)
    for component in closure.components:
        address = new_headers[component.identifier]
        header = collection.offset_of(component.address, 32)
        start = component.address - prelink.address
        if address != placement.translate(component.address):  # pragma: no cover - invariant
            raise EmissionError(f"the placement moved {component.identifier} by a different delta")
        for segment in component.image.segments:
            if segment.address:
                offset = start + segment.command_offset - header
                struct.pack_into(
                    "<Q", blob, offset + 24, (segment.address + placement.delta) & MASK_64
                )
            for section in segment.sections:
                if section.address:
                    offset = start + section.command_offset - header
                    struct.pack_into(
                        "<Q", blob, offset + 32, (section.address + placement.delta) & MASK_64
                    )


def _rebase_kmod_addresses(
    closure: Closure,
    placement: Placement,
    blobs: dict[str, bytearray],
) -> dict[str, dict[str, str]]:
    """Point each ``kmod_info.address`` at its module's new header (``OSKext.cpp:2062``)."""
    result: dict[str, dict[str, str]] = {}
    for component in closure.components:
        address = component.kmod_info
        family = next(
            (
                candidate
                for candidate in placement.families
                if any(
                    placed.segment.address <= address < placed.end for placed in candidate.segments
                )
            ),
            None,
        )
        if family is None:
            raise EmissionError(
                f"{component.identifier} declares _PrelinkKmodInfo {address:#x}, which is outside "
                "the closure's own segments"
            )
        blob = blobs[family.target]
        start = address - family.address
        if start + KMOD_INFO_MINIMUM_SIZE > len(blob):
            raise EmissionError(
                f"{component.identifier} has a kmod_info that runs past the end of {family.target}"
            )
        stored = struct.unpack_from("<Q", blob, start + KMOD_INFO_ADDRESS_OFFSET)[0]
        if stored != component.address:
            raise EmissionError(
                f"{component.identifier} kmod_info.address is {stored:#x}, not the module's header "
                f"at {component.address:#x}; its kmod_info is not the packed arm64 layout"
            )
        new_address = placement.translate(component.address)
        struct.pack_into("<Q", blob, start + KMOD_INFO_ADDRESS_OFFSET, new_address)
        result[component.identifier] = {
            "kmod_info": _address(placement.translate(address)),
            "address": _address(new_address),
        }
    return result


def _write_sparse_index(
    placement: Placement,
    blobs: dict[str, bytearray],
    prelink: Any,
    prelink_address: int,
) -> tuple[int, int]:
    """Write the ``__macho_list`` header index at the tail of ``__PRELINK_TEXT``."""
    headers = sorted(address for _identifier, address in placement.headers)
    size = 8 * len(headers)
    address = (prelink_address + prelink.size - size) & ~7
    occupied = max(placement.translate(placed.end) for placed in prelink.segments)
    if address < occupied:
        raise EmissionError(
            f"no room for the {size}-byte sparse header index in {PRELINK_TEXT}: it would start at "
            f"{address:#x}, below the last module end {occupied:#x}"
        )
    blob = blobs[prelink.target]
    start = address - prelink_address
    struct.pack_into(f"<{len(headers)}Q", blob, start, *headers)
    return address, size


def _protections(placement: Placement, kernel: MachO) -> dict[str, tuple[int, int]]:
    """Protections of each coalesced segment: the maximum of the placeholder and its modules."""
    result: dict[str, tuple[int, int]] = {}
    for family in placement.families:
        placeholder = kernel.segment(family.target)
        max_prot = placeholder.max_protection
        init_prot = placeholder.initial_protection
        for placed in family.segments:
            max_prot = max(max_prot, placed.segment.max_protection)
            init_prot = max(init_prot, placed.segment.initial_protection)
        result[family.target] = (max_prot & 7, init_prot & 7)
    if not result.get("__PLK_TEXT_EXEC", (0, 0))[1] & 4:
        raise EmissionError(
            "__PLK_TEXT_EXEC would not be executable; the modules' __TEXT_EXEC segments declare no "
            "execute permission, which a prelinked kext needs"
        )
    result[PRELINK_INFO] = (3, 3)
    return result


def _drop_personality(entry: dict[str, Any], io_class: str) -> bool:
    """Remove the ``IOKitPersonalities`` whose ``IOClass`` is ``io_class`` from one entry."""
    personalities = entry.get(IOKIT_PERSONALITIES_KEY)
    if not isinstance(personalities, dict):
        return False
    doomed = [
        key
        for key, value in personalities.items()
        if isinstance(value, dict) and value.get(IO_CLASS_KEY) == io_class
    ]
    for key in doomed:
        del personalities[key]
    if not personalities:
        del entry[IOKIT_PERSONALITIES_KEY]
    return bool(doomed)


def _set_probe_score(entry: dict[str, Any], io_class: str, score: int) -> tuple[bool, int | None]:
    """Pose ``IOProbeScore = score`` in one entry's personalities whose ``IOClass`` is ``io_class``.

    Returns whether one matched and the score it already carried (``None`` when it had none); no
    other personality of the entry is touched.
    """
    personalities = entry.get(IOKIT_PERSONALITIES_KEY)
    if not isinstance(personalities, dict):
        return False, None
    matched = [
        value
        for value in personalities.values()
        if isinstance(value, dict) and value.get(IO_CLASS_KEY) == io_class
    ]
    if not matched:
        return False, None
    old = next(
        (
            value
            for value in (personality.get(IO_PROBE_SCORE_KEY) for personality in matched)
            if isinstance(value, int) and not isinstance(value, bool)
        ),
        None,
    )
    for personality in matched:
        personality[IO_PROBE_SCORE_KEY] = score
    return True, old


def _prelink_info_bytes(
    kernel: MachO,
    collection: MachO,
    closure: Closure,
    placement: Placement,
    offsets: list[int],
    drop_personalities: Sequence[tuple[str, str]] = (),
    probe_scores: Sequence[tuple[str, str, int]] = (),
    external_entries: Sequence[Mapping[str, Any]] = (),
) -> tuple[bytes, list[dict[str, str]], list[dict[str, Any]]]:
    """The ``__PRELINK_INFO`` payload: one entry per module, the codeless kexts and the kernel
    interfaces verbatim.

    ``drop_personalities`` names ``(bundle identifier, IOClass)`` pairs whose IOKit personality is
    removed from the emitted entry: the module keeps its code, its symbols and its exports, which is
    what a kext the closure only needs as a library asks for, and stops matching the hardware it was
    written for.  A pair that matches no personality is an error: a name that does nothing would be
    found out only by the next boot.

    ``probe_scores`` names ``(bundle identifier, IOClass, score)`` triples whose personality gets
    ``IOProbeScore = score``, an integer serialized the way Apple writes it; IOKit sorts one
    matching pass by descending probe score, so the service starts first (Q177).  A triple that
    matches no personality is an error, like a drop pair.  Both apply to the closure's modules
    only.

    ``external_entries`` follow the closure's modules, after the personalities are dropped: the
    entry of a kext of ours keeps the personalities its ``Info.plist`` gives.
    """
    entries: list[dict[str, Any]] = []
    for component in closure.components:
        entry = copy.deepcopy(dict(component.entry))
        entry[PRELINK_EXECUTABLE_LOAD_KEY] = placement.translate(component.address)
        entry[PRELINK_EXECUTABLE_SOURCE_KEY] = placement.translate(component.address)
        entry[PRELINK_EXECUTABLE_SIZE_KEY] = component.size
        entry[PRELINK_KMOD_INFO_KEY] = placement.translate(component.kmod_info)
        entries.append(entry)
    entries.extend(copy.deepcopy(dict(entry)) for entry in closure.codeless)
    for entry in entries:
        # OSKext refuses to load a kext one of whose libraries is in no entry.
        for component in closure.stand_ins:
            libraries = entry.get(BUNDLE_LIBRARIES_KEY)
            if isinstance(libraries, dict):
                libraries.pop(component.identifier, None)
    dropped: list[dict[str, str]] = []
    for module, io_class in drop_personalities:
        matching = [
            entry
            for entry in entries
            if entry.get(BUNDLE_IDENTIFIER_KEY) == module and _drop_personality(entry, io_class)
        ]
        if not matching:
            raise EmissionError(
                f"--drop-personality {module}:{io_class} matches no IOKit personality of the "
                "closure: check the bundle identifier and the IOClass"
            )
        dropped.append({"module": module, "io_class": io_class})
    scored: list[dict[str, Any]] = []
    for module, io_class, score in probe_scores:
        old: int | None = None
        matched = False
        for entry in entries:
            if entry.get(BUNDLE_IDENTIFIER_KEY) != module:
                continue
            found, entry_old = _set_probe_score(entry, io_class, score)
            if found:
                matched = True
                if old is None:
                    old = entry_old
        if not matched:
            raise EmissionError(
                f"--probe-score {module}:{io_class}={score} matches no IOKit personality of the "
                "closure: check the bundle identifier and the IOClass"
            )
        scored.append(
            {"module": module, "io_class": io_class, "old_score": old, "new_score": score}
        )
    entries.extend(dict(entry) for entry in external_entries)
    entries.extend(dict(entry) for entry in closure.interfaces)
    info = {
        PRELINK_DICTIONARY_KEY: entries,
        PRELINK_KASLR_OFFSETS_KEY: kaslr_offsets(offsets),
        PRELINK_KCID_KEY: hashlib.sha256(kernel.data + collection.data).digest()[:KCID_SIZE],
    }
    return write_prelink_info(info), dropped, scored


def _append(output: bytearray, blob: bytes | bytearray) -> int:
    """Append ``blob`` on a 16 KiB file boundary and return its file offset."""
    return _append_padded(output, blob, len(blob))


def _append_padded(output: bytearray, blob: bytes | bytearray, size: int) -> int:
    """Append ``blob`` on a 16 KiB boundary, zero-filled to ``size``, and return its offset.

    A segment declares ``filesize`` = its ``vmsize``; a file that stops at the last byte of the
    payload declares a segment that runs past its end, and every reader of the image says so -- the
    payload packer of this repository stops on ``segment __PRELINK_INFO extends past the file``.
    """
    if size < len(blob):
        raise EmissionError(f"a segment of {size:#x} bytes cannot hold its {len(blob):#x} bytes")
    file_offset = align_up(len(output), ALIGNMENT)
    output.extend(bytes(file_offset - len(output)))
    output.extend(blob)
    output.extend(bytes(size - len(blob)))
    return file_offset


def _rebuild_commands(
    kernel: MachO,
    output: bytearray,
    patches: Mapping[str, _SegmentPatch],
    index_address: int,
    index_size: int,
) -> None:
    """Rewrite the load commands with the filled segments and the sparse index section."""
    index_file_offset = _file_offset_of(patches, index_address)
    commands: list[bytes] = []
    for kind, offset, length in kernel.commands:
        blob = bytearray(output[offset : offset + length])
        if kind == LC_SEGMENT_64:
            name = blob[8:24].split(b"\0", 1)[0].decode()
            patch = patches.get(name)
            if patch is not None:
                struct.pack_into(
                    "<4Q", blob, 24, patch.address, patch.size, patch.file_offset, patch.size
                )
                struct.pack_into("<2I", blob, 56, patch.max_protection, patch.initial_protection)
                struct.pack_into(
                    "<QQI", blob, 72 + 32, patch.address, patch.size, patch.file_offset
                )
                if name == PRELINK_TEXT:
                    struct.pack_into("<I", blob, 64, patch.sections)
                    struct.pack_into("<I", blob, 4, length + 80)
                    blob.extend(
                        struct.pack(
                            "<16s16sQQIIIIIIII",
                            SPARSE_INDEX_SECTION.encode(),
                            PRELINK_TEXT.encode(),
                            index_address,
                            index_size,
                            index_file_offset,
                            3,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                        )
                    )
        commands.append(bytes(blob))
    rebuilt = b"".join(commands)
    first_payload = min(
        section.file_offset
        for segment in kernel.segments
        for section in segment.sections
        if section.size and section.file_offset
    )
    if 32 + len(rebuilt) > first_payload:
        raise EmissionError(
            f"the native Mach-O header has no room for the {len(rebuilt):#x} bytes of load "
            f"commands the sparse index section needs: its first payload starts at "
            f"{first_payload:#x}"
        )
    struct.pack_into("<I", output, 16, len(commands))
    struct.pack_into("<I", output, 20, len(rebuilt))
    output[32 : 32 + len(rebuilt)] = rebuilt


def _file_offset_of(patches: Mapping[str, _SegmentPatch], address: int) -> int:
    for patch in patches.values():
        if patch.address <= address < patch.address + patch.size:
            return patch.file_offset + address - patch.address
    raise EmissionError(f"the sparse index at {address:#x} is outside every filled segment")


def _section_of(image: MachO, identifier: str, segment_name: str, section_name: str) -> Section:
    """The one ``segment,section`` of a module, refusing an absent or duplicated one by name."""
    if not image.has_segment(segment_name):
        raise EmissionError(
            f"{identifier} has no {segment_name} segment, so no {segment_name},{section_name} "
            "section"
        )
    found = [
        section for section in image.segment(segment_name).sections if section.name == section_name
    ]
    if len(found) != 1:
        raise EmissionError(
            f"{identifier} has {len(found)} {segment_name},{section_name} sections, not one"
        )
    return found[0]


def _fips_reseal(
    output: bytearray,
    patches: Mapping[str, _SegmentPatch],
    closure: Closure,
    placement: Placement,
) -> dict[str, Any] | None:
    """Re-seal corecrypto's kernel FIPS HMAC over the emitted bytes of its ``__text``.

    Called after every rewrite of the payload -- the PAC rewrite ran on the collection before
    emit, the pointer sites and branches were rewritten into the blobs this image was assembled
    from -- so the hashed range is the final one the kernel will map.  HMAC-SHA256 keyed with one
    zero byte over ``__TEXT_EXEC,__text`` is written over the 32 bytes at the start of
    ``__TEXT,__fips_hmacs``, where the FIPS self-test reads it.  Upstream:
    yzddmr6/onepluspad-2pro-macos 5c7882b tools/build-support/kc/kc-build.py:720-731
    (BSD-2-Clause-Patent)

    Returns the record for the report and :func:`_verify`, or ``None`` when the closure holds no
    corecrypto.  A missing section is an error naming it.
    """
    component = next(
        (item for item in closure.components if item.identifier == CORECRYPTO_IDENTIFIER), None
    )
    if component is None:
        return None
    identifier = component.identifier
    text = _section_of(component.image, identifier, FIPS_TEXT_SEGMENT, FIPS_TEXT_SECTION)
    holder = _section_of(component.image, identifier, FIPS_HMAC_SEGMENT, FIPS_HMAC_SECTION)
    if holder.size < FIPS_HMAC_SIZE:
        raise EmissionError(
            f"{identifier}'s {FIPS_HMAC_SEGMENT},{FIPS_HMAC_SECTION} is {holder.size:#x} bytes, "
            f"too small for the {FIPS_HMAC_SIZE}-byte HMAC its FIPS self-test reads"
        )
    text_patch = patches.get(SEGMENT_TARGETS[FIPS_TEXT_SEGMENT])
    hmac_patch = patches.get(SEGMENT_TARGETS[FIPS_HMAC_SEGMENT])
    if text_patch is None or hmac_patch is None:
        raise EmissionError(
            f"{identifier} has a {FIPS_TEXT_SEGMENT} and a {FIPS_HMAC_SEGMENT} segment, but the "
            "placement holds no coalesced segment for one of them"
        )
    text_address = placement.translate(text.address)
    text_offset = text_patch.file_offset + text_address - text_patch.address
    if text_offset + text.size > text_patch.file_offset + text_patch.size:
        raise EmissionError(
            f"{identifier}'s {FIPS_TEXT_SEGMENT},{FIPS_TEXT_SECTION} at {text_address:#x} runs "
            f"past the emitted {text_patch.address:#x}+{text_patch.size:#x}"
        )
    hmac_address = placement.translate(holder.address)
    hmac_offset = hmac_patch.file_offset + hmac_address - hmac_patch.address
    if hmac_offset + FIPS_HMAC_SIZE > hmac_patch.file_offset + hmac_patch.size:
        raise EmissionError(
            f"{identifier}'s {FIPS_HMAC_SEGMENT},{FIPS_HMAC_SECTION} at {hmac_address:#x} runs "
            f"past the emitted {hmac_patch.address:#x}+{hmac_patch.size:#x}"
        )
    hashed = bytes(output[text_offset : text_offset + text.size])
    old = bytes(output[hmac_offset : hmac_offset + FIPS_HMAC_SIZE])
    mac = hmac.new(FIPS_HMAC_KEY, hashed, hashlib.sha256).digest()
    output[hmac_offset : hmac_offset + FIPS_HMAC_SIZE] = mac
    return {
        "module": identifier,
        "hashed_section": f"{FIPS_TEXT_SEGMENT},{FIPS_TEXT_SECTION}",
        "hashed_address": _address(text_address),
        "hashed_size": text.size,
        "hashed_file_offset": text_offset,
        "hmac_section": f"{FIPS_HMAC_SEGMENT},{FIPS_HMAC_SECTION}",
        "hmac_address": _address(hmac_address),
        "old": old.hex(),
        "new": mac.hex(),
    }


def _verify(
    image: MachO,
    patches: Mapping[str, _SegmentPatch],
    index: tuple[int, int, tuple[int, ...]],
    collection: MachO,
    closure: Closure,
    placement: Placement,
    branches: _BranchBook,
    *,
    external: tuple[ExternalKext, ExternalPlaced, Mapping[str, int]] | None = None,
    fips: Mapping[str, Any] | None = None,
) -> None:
    """Read the emitted image back and check its segments, index, linkedit and branches.

    ``external`` adds the kext of ours: its in-image header, its bytes and every relocated slot.
    ``fips`` adds the re-sealed corecrypto HMAC: it is recomputed over the emitted ``__text`` and
    compared with both the emitted ``__fips_hmacs`` and the value the report recorded.
    """
    index_address, index_size, headers = index
    if image.filetype != MH_EXECUTE:
        raise EmissionError(
            f"the emitted image is Mach-O filetype {image.filetype}, not MH_EXECUTE"
        )
    for name, patch in patches.items():
        segment = image.segment(name)
        if (segment.address, segment.size, segment.file_offset, segment.file_size) != (
            patch.address,
            patch.size,
            patch.file_offset,
            patch.size,
        ):
            raise EmissionError(f"the emitted {name} segment does not declare what was written")
    sections = [
        section
        for section in image.segment(PRELINK_TEXT).sections
        if section.name == SPARSE_INDEX_SECTION
    ]
    if len(sections) != 1 or sections[0].address != index_address or sections[0].size != index_size:
        raise EmissionError(
            f"the emitted {PRELINK_TEXT} has no {SPARSE_INDEX_SECTION} index of {index_size:#x} "
            f"bytes at {index_address:#x}"
        )
    for segment in image.segments:
        if segment.file_size and segment.file_offset + segment.file_size > len(image.data):
            raise EmissionError(
                f"the emitted {segment.name} declares {segment.file_size:#x} bytes at "
                f"{segment.file_offset:#x}, past the end of the {len(image.data):#x}-byte file"
            )
    written = struct.unpack(f"<{len(headers)}Q", image.read(index_address, index_size))
    if tuple(written) != headers:
        raise EmissionError(
            f"the emitted {SPARSE_INDEX_SECTION} index does not hold the {len(headers)} module "
            "headers"
        )
    _verify_linkedit(image, patches, collection, closure, placement)
    _verify_branches(image, collection, closure, placement, branches)
    if fips is not None:
        _verify_fips(image, fips)
    if external is not None:
        verify_external(image, *external)


def _verify_fips(image: MachO, record: Mapping[str, Any]) -> None:
    """Re-compute the corecrypto FIPS HMAC over the emitted image and check the seal.

    The HMAC-SHA256 keyed with one zero byte over the recorded range of ``__TEXT_EXEC,__text``
    must equal both the ``__fips_hmacs`` bytes the image now carries and the ``new`` value the
    report recorded when the seal was written.
    """
    text_address = int(record["hashed_address"], 16)
    text_size = int(record["hashed_size"])
    hmac_address = int(record["hmac_address"], 16)
    mac = hmac.new(FIPS_HMAC_KEY, image.read(text_address, text_size), hashlib.sha256).digest()
    if mac.hex() != record["new"]:
        raise EmissionError(
            f"the recomputed FIPS HMAC over {record['module']}'s {record['hashed_section']} at "
            f"{text_address:#x} ({text_size:#x} bytes) is {mac.hex()}, not the recorded "
            f"{record['new']}"
        )
    sealed = image.read(hmac_address, FIPS_HMAC_SIZE)
    if sealed != mac:
        raise EmissionError(
            f"the emitted {record['module']} {record['hmac_section']} at {hmac_address:#x} holds "
            f"{sealed.hex()}, not the HMAC-SHA256 of its {record['hashed_section']} ({mac.hex()})"
        )


def _verify_branches(
    image: MachO,
    collection: MachO,
    closure: Closure,
    placement: Placement,
    branches: _BranchBook,
) -> None:
    """Read the emitted image back and check every relocated branch and the in-closure count.

    Each relocated site must still decode to a B/BL whose target is the native kernel's address of
    the symbol the collection target had, and the number of B/BL that stay inside the closure
    must be the number the collection held: the rigid move keeps those, so a different count means
    the scan rewrote something it should not have.

    The words the operator listed as data are skipped here too, translated by the same delta, and
    each one must be byte for byte the word the collection held: a listed data word is copied
    unchanged, never relocated.
    """
    kernel_symbols = SymbolTable(image)
    collection_symbols = SymbolTable(_collection_kernel_image(collection))
    data_sites = {int(record["site"], 16): record for record in branches.data_words}
    for site, record in data_sites.items():
        new_pc = placement.translate(site)
        word = struct.unpack("<I", image.read(new_pc, 4))[0]
        if f"0x{word:08x}" != record["word"]:
            raise EmissionError(
                f"the emitted image holds {word:#010x} at the listed data word {new_pc:#x} (site "
                f"{site:#x} in {record['module']}), not the collection's {record['word']}: a word "
                "listed as data must be copied unchanged"
            )
    emitted_data = {placement.translate(site) for site in data_sites}
    for record in branches.relocated:
        new_pc = placement.translate(record.site)
        word = struct.unpack("<I", image.read(new_pc, 4))[0]
        if (word & BRANCH_MASK) != BRANCH_OPCODE:
            raise EmissionError(
                f"the emitted branch at {new_pc:#x} (site {record.site:#x} in {record.module}, "
                f"{record.name}) is no longer a B/BL: {word:#010x}"
            )
        decoded = new_pc + sign_extend(word & 0x3FFFFFF, BRANCH_IMM_BITS) * 4
        if decoded != record.new_target:
            raise EmissionError(
                f"the emitted branch at {new_pc:#x} (site {record.site:#x} in {record.module}, "
                f"{record.name}) decodes to {decoded:#x}, not to the native kernel's "
                f"{record.name} at {record.new_target:#x}"
            )
        if record.name not in collection_symbols.names_at(record.target):
            raise EmissionError(
                f"the collection target {record.target:#x} of branch site {record.site:#x} does "
                f"not name {record.name}"
            )
        if kernel_symbols.address_of(record.name) != record.new_target:
            raise EmissionError(
                f"the emitted image does not define {record.name} at {record.new_target:#x}"
            )
    owners = _Owners(closure)
    headers = dict(placement.headers)
    inside = 0
    for component in closure.components:
        module = MachO(image.data, image.offset_of(headers[component.identifier], 32))
        for segment in module.segments:
            if not segment.mapped:
                continue
            for section in segment.sections:
                if not section.flags & INSTRUCTION_SECTION_FLAGS:
                    continue
                for offset in range(0, section.size & ~3, 4):
                    pc = section.address + offset
                    if pc + 4 > segment.address + segment.file_size:
                        continue
                    word = struct.unpack("<I", image.read(pc, 4))[0]
                    if pc in emitted_data:
                        continue  # a listed data word, checked byte for byte above
                    if (word & BRANCH_MASK) != BRANCH_OPCODE:
                        continue
                    target = pc + sign_extend(word & 0x3FFFFFF, BRANCH_IMM_BITS) * 4
                    if owners.find(target - placement.delta) is not None:
                        inside += 1
    if inside != branches.inside:
        raise EmissionError(
            f"the emitted image holds {inside} B/BL inside the closure, but the collection held "
            f"{branches.inside}: the rigid move must keep those branches unchanged"
        )


def _verify_linkedit(
    image: MachO,
    patches: Mapping[str, _SegmentPatch],
    collection: MachO,
    closure: Closure,
    placement: Placement,
) -> None:
    """Check every module's rebased ``__LINKEDIT`` against the collection's slice.

    Each module's ``__LINKEDIT`` vm range must lie inside the emitted ``__PLK_LINKEDIT``, and the
    bytes at ``vmaddr + k`` must equal the collection's bytes at ``fileoff + k`` for a sample of
    offsets that includes the first and the last byte of the slice.
    """
    if LINKEDIT not in patches:
        return
    segment = image.segment(LINKEDIT)
    for component in closure.components:
        linkedit = next(
            (item for item in component.image.segments if item.name == "__LINKEDIT"), None
        )
        if linkedit is None or not linkedit.size:
            continue
        address = placement.translate(linkedit.address)
        if not segment.contains(address, linkedit.size):
            raise EmissionError(
                f"{component.identifier} has its __LINKEDIT at {address:#x}.."
                f"{address + linkedit.size:#x} outside the emitted {LINKEDIT} "
                f"{segment.address:#x}..{segment.end:#x}"
            )
        if not linkedit.file_size:
            continue
        for offset in sorted({0, linkedit.file_size // 2, linkedit.file_size - 1}):
            emitted = image.read(address + offset, 1)
            start = linkedit.file_offset + offset
            source = collection.data[start : start + 1]
            if emitted != source:
                raise EmissionError(
                    f"the emitted {LINKEDIT} holds {emitted.hex()} at {component.identifier}'s "
                    f"__LINKEDIT+{offset:#x} ({address + offset:#x}), but the collection holds "
                    f"{source.hex()} at file offset {start:#x}"
                )


def _collection_kernel_image(collection: MachO) -> MachO:
    """The ``com.apple.kernel`` entry, whose symbol table names every kernel address."""
    if collection.filetype != MH_FILESET:
        raise EmissionError(
            f"the collection is Mach-O filetype {collection.filetype}, not an MH_FILESET "
            f"({MH_FILESET})"
        )
    found = [entry for entry in collection.entries if entry.identifier == KERNEL_ENTRY_IDENTIFIER]
    if len(found) != 1:
        raise EmissionError(
            f"the collection holds {len(found)} {KERNEL_ENTRY_IDENTIFIER} entries, not one"
        )
    try:
        return MachO(collection.data, found[0].file_offset)
    except MachOError as exc:
        raise EmissionError(
            f"{KERNEL_ENTRY_IDENTIFIER} has no readable Mach-O header: {exc}"
        ) from exc


def _unresolved(fixup: Fixup, module: str, binding: _Binding) -> dict[str, Any]:
    return {
        "site": _address(fixup.site),
        "module": module,
        "target": _address(fixup.target),
        "reason": _reason(binding),
        "names": list(binding.names),
    }


def _reason(binding: _Binding) -> str:
    return {
        "foreign-collection": "the pointer names another kernel collection of this boot",
        "kernel-symbol": "no name of the kernel target is defined by the native kernel",
        "no-symbol": "no kernel symbol starts at the target",
        "outside-closure": "the target is neither in the closure nor in the kernel",
    }.get(binding.reason or "", binding.reason or "unresolved")


def _address(value: int | None) -> str:
    return "unresolved" if value is None else f"0x{value:x}"


def _linkedit_report(
    placement: Placement,
    patches: Mapping[str, _SegmentPatch],
) -> dict[str, Any] | None:
    """The one collection-wide linkedit slice, as the emitted image carries it.

    ``source_file_offset`` is where the span's bytes are read from in the collection, and
    ``shared_by`` counts the modules whose ``__LINKEDIT`` points at that span.
    """
    family = next((item for item in placement.families if item.target == LINKEDIT), None)
    if family is None:
        return None
    patch = patches[LINKEDIT]
    members = [placed for placed in family.segments if placed.segment.name == "__LINKEDIT"]
    return {
        "segment": LINKEDIT,
        "address": _address(patch.address),
        "size": patch.size,
        "file_offset": patch.file_offset,
        "collection_base": _address(family.address),
        "source_file_offset": min(placed.segment.file_offset for placed in members),
        "shared_by": len({placed.module for placed in members}),
        "modules": sorted({placed.module for placed in members}),
    }


def _report(
    *,
    kernel: MachO,
    collection: MachO,
    image: MachO,
    closure: Closure,
    placement: Placement,
    book: _Bookkeeping,
    branches: _BranchBook,
    patches: Mapping[str, _SegmentPatch],
    index: tuple[int, int],
    kmod: Mapping[str, Mapping[str, str]],
    info_size: int,
    input_names: Mapping[str, str],
    dropped_personalities: Sequence[Mapping[str, str]] = (),
    class_collisions: Sequence[Mapping[str, str]] = (),
    class_collision_scope: str = "exported",
    external: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    unresolved_names = sorted({name for record in book.unresolved for name in record["names"]})
    misaligned = placement.misaligned_modules()
    warnings: list[str] = []
    if misaligned:
        warnings.append(
            "the collection did not 16 KiB align "
            + ", ".join(f"{identifier} ({address:#x})" for identifier, address in misaligned)
            + "; one delta cannot change a module's own alignment, and the emitted __macho_list "
            "index is what makes it legal (osfmk/kern/kalloc.c)"
        )
    if branches.other_kext:
        listed = ", ".join(
            f"{site:#x} -> {target:#x}" for site, target in branches.other_kext_sites[:8]
        )
        warnings.append(
            f"{branches.other_kext} branch(es) of the closure land in a kext outside the closure "
            f"and the kernel; left unchanged: {listed}"
        )
    sizes = {target: patch.size for target, patch in patches.items()}
    if bool(sizes.get("__PLK_DATA_CONST")) != bool(sizes.get("__PLK_TEXT_EXEC")):
        warnings.append(
            "only one of __PLK_DATA_CONST and __PLK_TEXT_EXEC holds bytes; arm_vm_init.c:2072 "
            "asserts that both are empty or both are present"
        )
    if class_collisions:
        warnings.append(_class_collision_warning(class_collisions))
    if external is not None:
        warnings.extend(external["warnings"])
    report: dict[str, Any] = {
        "tool": "tools.prelink",
        "abi": {"sparse_prelink_index": SPARSE_PRELINK_ABI_VERSION},
        "inputs": {
            "kernel": {
                "name": input_names.get("kernel", ""),
                "bytes": len(kernel.data),
                "sha256": hashlib.sha256(kernel.data).hexdigest(),
            },
            "collection": {
                "name": input_names.get("collection", ""),
                "bytes": len(collection.data),
                "sha256": hashlib.sha256(collection.data).hexdigest(),
                "kernel_entry": KERNEL_ENTRY_IDENTIFIER,
                "entries": len(collection.entries),
            },
        },
        "closure": {
            "roots": list(closure.roots),
            "components": list(closure.identifiers),
            "kernel_interfaces": list(closure.interface_identifiers),
        },
        "placement": {
            "delta": _address(placement.delta & MASK_64),
            "anchor": _address(placement.anchor),
            "anchor_reason": placement.reason,
            "rigid_move": True,
            "families": [
                {
                    "target": family.target,
                    "sources": list(family.sources),
                    "collection_base": _address(family.address),
                    "image_base": _address(placement.translate(family.address)),
                    "size": family.size,
                    "modules": [placed.module for placed in family.segments],
                }
                for family in placement.families
            ],
            "segments": {
                name: {
                    "address": _address(patch.address),
                    "size": patch.size,
                    "file_offset": patch.file_offset,
                    "max_protection": patch.max_protection,
                    "initial_protection": patch.initial_protection,
                }
                for name, patch in sorted(patches.items())
            },
            "modules": {
                component.identifier: {
                    "collection_address": _address(component.address),
                    "image_address": _address(placement.translate(component.address)),
                    "aligned_16k": not placement.translate(component.address) % ALIGNMENT,
                }
                for component in closure.components
            },
            "misaligned_modules": [
                {"module": identifier, "address": _address(address)}
                for identifier, address in misaligned
            ],
        },
        "linkedit": _linkedit_report(placement, patches),
        "extents": [
            {
                "module": component.identifier,
                "segment": segment.name,
                "collection_address": _address(segment.address),
                "image_address": _address(placement.translate(segment.address)),
                "size": segment.size,
            }
            for component in closure.components
            for segment in component.image.segments
            if segment.mapped
        ],
        "sites": {
            "total": sum(book.sites.values()),
            "by_class": dict(sorted(book.sites.items())),
            "by_family": dict(sorted(book.families.items())),
            "by_module": dict(sorted(book.modules.items())),
            "kernel_symbol_names": len(book.kernel_names),
            "kaslr_offsets": len(book.offsets),
        },
        "branches": {
            "relocated": len(branches.relocated),
            "distinct_targets": len({record.new_target for record in branches.relocated}),
            "unresolved": branches.unresolved,
            "other_kext": branches.other_kext,
            "data_words": [dict(record) for record in branches.data_words],
            "adrp_outside": {
                "count": branches.adrp_outside,
                "sites": [_address(site) for site in branches.adrp_sites],
            },
        },
        "unresolved": {
            "count": len(book.unresolved),
            "names": unresolved_names,
            "sites": book.unresolved,
        },
        "kmod": dict(kmod),
        "sparse_index": {
            "address": _address(index[0]),
            "size": index[1],
            "headers": [_address(address) for _identifier, address in placement.headers],
        },
        "output": {
            "bytes": len(image.data),
            "sha256": hashlib.sha256(image.data).hexdigest(),
            "info_bytes": info_size,
            "segments": {
                segment.name: {
                    "address": _address(segment.address),
                    "size": segment.size,
                    "file_offset": segment.file_offset,
                }
                for segment in image.segments
                if segment.name in patches
            },
        },
        "dropped_personalities": [dict(record) for record in dropped_personalities],
        "class_collisions": [dict(record) for record in class_collisions],
        "class_collision_scope": class_collision_scope,
        "warnings": warnings,
    }
    if closure.codeless:
        # Like external_kext below: a closure without a codeless kext keeps the report it had.
        report["codeless"] = list(closure.codeless_identifiers)
    if closure.stand_ins:
        report["stand_ins"] = [component.identifier for component in closure.stand_ins]
    if external is not None:
        # Only a run that places a kext of ours carries the key: without one the report is the
        # one this tool always wrote.
        report["external_kext"] = dict(external)
    return report


__all__ = ["Emission", "check_native_kernel", "emit"]
