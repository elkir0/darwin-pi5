"""Place a kext closure in the coalesced prelink segments of the native kernel.

The closure moves as **one rigid body**: a single ``delta`` is added to every segment of every
module.  That is not a simplification, it is the only sound placement.  The kexts of a kernel
collection are *linked* at the addresses the collection gave them, so a kext's ``adrp``/``add``
pair that reaches its own ``__DATA`` from its own ``__TEXT_EXEC`` encodes the difference between
two segments that are tens of megabytes apart; moving one module's segments by different deltas
would rewrite no instruction and break every one of those pairs (hfs.kext alone has 1,555 ``adrp``
targets in its own ``__TEXT``, 431 in its own ``__DATA_CONST`` and 388 in its own ``__DATA``).
A rigid move keeps every PC-relative encoding valid by construction, so the tool needs no
instruction scan and no guess.

Each family of segments -- ``__TEXT_EXEC`` -> ``__PLK_TEXT_EXEC``, ``__TEXT`` -> ``__PRELINK_TEXT``,
``__DATA_CONST`` -> ``__PLK_DATA_CONST``, ``__DATA`` -> ``__PRELINK_DATA``, ``__LINKEDIT`` ->
``__PLK_LINKEDIT`` -- becomes one segment whose base and size are 16 KiB multiples, and the
closure's own offsets inside each family are preserved, exactly as the old-format ``emit()``
copies a coalesced kernelcache.  Between two closure modules a family therefore keeps the holes
where the collection held kexts the closure did not take: they stay zero-filled unless
:mod:`tools.prelink.external` places an external kext segment in one.  A collection's
``__LINKINFO`` (a kext's symbol sets) has no legacy family
of its own, and neither has its ``__LINKEDIT``: every kext of a collection points at the one
collection-wide linkedit slice, so both kinds of bytes travel in ``__PLK_LINKEDIT``, the segment
XNU maps for coalesced kext linkedit data (``osfmk/arm64/arm_vm_init.c:1437``), so nothing is
dropped.  The ``__LINKEDIT`` extents of the closure must form one gapless union -- overlapping
extents merge to their union, disjoint ones are refused -- because one ``__PLK_LINKEDIT`` cannot
hold two slices without inventing the bytes between them.

A module whose own base the collection did not 16 KiB align keeps its misalignment, because a
shared delta cannot change it; the emitted ``__PRELINK_TEXT,__macho_list`` index is what makes that
legal for XNU (``osfmk/kern/kalloc.c`` walks the index instead of stepping 16 KiB at a time).
``require_aligned=True`` turns that misalignment into a refusal for callers who want the old rule.
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass

from tools.prelink.closure import Closure
from tools.prelink.errors import PlacementError
from tools.prelink.macho import MachO, Segment, align_up

ALIGNMENT = 0x4000
PRELINK_TEXT = "__PRELINK_TEXT"
PRELINK_INFO = "__PRELINK_INFO"
LINKEDIT = "__PLK_LINKEDIT"
COALESCED_TARGETS = (
    (PRELINK_TEXT, "__TEXT"),
    ("__PLK_DATA_CONST", "__DATA_CONST"),
    ("__PLK_TEXT_EXEC", "__TEXT_EXEC"),
    ("__PRELINK_DATA", "__DATA"),
)
# A legacy prelinked kernel has no coalesced __LINKINFO and no per-kext __LINKEDIT.  A collection
# keeps a kext's symbol sets in __LINKINFO and every kext's __LINKEDIT points at the one
# collection-wide slice, so both go to the one coalesced segment XNU reserves for kext linkedit
# data rather than being dropped on the floor.
EXTRA_SEGMENT_TARGETS = {"__LINKINFO": LINKEDIT, "__LINKEDIT": LINKEDIT}
SEGMENT_TARGETS = {source: target for target, source in COALESCED_TARGETS} | EXTRA_SEGMENT_TARGETS
TVOS_PLACEHOLDER_SEGMENTS = tuple(name for name, _source in COALESCED_TARGETS) + (PRELINK_INFO,)


@dataclass(frozen=True, slots=True)
class PlacedSegment:
    """One module segment, at the address the collection gave it."""

    module: str
    segment: Segment

    @property
    def address(self) -> int:
        return self.segment.address

    @property
    def end(self) -> int:
        return self.segment.end


@dataclass(frozen=True, slots=True)
class Family:
    """The module segments of one coalesced target, and the span they need."""

    target: str
    sources: tuple[str, ...]
    address: int
    size: int
    segments: tuple[PlacedSegment, ...]

    @property
    def end(self) -> int:
        return self.address + self.size


@dataclass(frozen=True, slots=True)
class Placement:
    """Where the whole closure goes: one delta, one family per coalesced target, one header per
    module.

    ``headers`` pairs each module identifier with the address its Mach-O header has in the emitted
    image, lowest address first -- the order the ``__macho_list`` index and XNU's walk require.
    """

    delta: int
    anchor: int
    reason: str
    families: tuple[Family, ...]
    headers: tuple[tuple[str, int], ...]

    def translate(self, address: int) -> int:
        """The address ``address`` (collection coordinates) has in the emitted image."""
        return address + self.delta

    def family(self, target: str) -> Family:
        for family in self.families:
            if family.target == target:
                return family
        raise PlacementError(f"the placement has no {target} family")

    def family_of(self, address: int) -> Family | None:
        for family in self.families:
            for placed in family.segments:
                if placed.segment.address <= address < placed.end:
                    return family
        return None

    def misaligned_modules(self) -> tuple[tuple[str, int], ...]:
        """Modules whose new base is not a 16 KiB multiple, with the address they landed at."""
        return tuple(
            (identifier, address) for identifier, address in self.headers if address % ALIGNMENT
        )


def choose_placement(
    kernel: MachO,
    closure: Closure,
    *,
    anchor: int | None = None,
    require_aligned: bool = False,
) -> Placement:
    """Lay the closure out in the native kernel's coalesced segments.

    The anchor is where the closure's lowest family base lands.  Without one the tool tries the
    kernel's ``__PRELINK_TEXT`` address -- the 48 MiB the ARM64 linker reserves for kexts at
    ``0xfffffff004004000`` (``makedefs/MakeInc.def:371``) -- and then the first 16 KiB boundary
    above every non-empty segment of the kernel.
    """
    families = _families(closure)
    filled = tuple(family.target for family in families)
    _check_placeholders(kernel, filled)
    occupied = [
        (segment.name, segment.address, segment.end)
        for segment in kernel.segments
        if segment.size and segment.name not in filled
    ]
    if not occupied:
        raise PlacementError("the native kernel has no segment of its own to avoid")
    bases = tuple((component.identifier, component.address) for component in closure.components)
    lowest = min(families, key=lambda family: family.address)
    candidates: list[tuple[int, str]] = []
    if anchor is not None:
        candidates.append((anchor, "pinned"))
    else:
        candidates.append((kernel.segment(PRELINK_TEXT).address, "placeholder"))
        candidates.append(
            (align_up(max(end for _name, _start, end in occupied), ALIGNMENT), "above-kernel")
        )
    problems: list[str] = []
    for candidate, reason in candidates:
        try:
            return _place(families, bases, candidate, reason, occupied, lowest, require_aligned)
        except PlacementError as exc:
            problems.append(f"{reason} anchor {candidate:#x}: {exc}")
    raise PlacementError(
        "no anchor gives a collision-free layout for this closure: " + "; ".join(problems)
    )


def _check_placeholders(kernel: MachO, filled: tuple[str, ...]) -> None:
    if kernel.has_segment("__PRELINK") or not kernel.has_segment(PRELINK_TEXT):
        raise PlacementError(
            "the native kernel is not a coalesced-prelink kernel: it has no __PRELINK_TEXT segment"
        )
    if PRELINK_TEXT not in filled:
        raise PlacementError("no module of the closure has a __TEXT segment to place")
    for name in filled:
        found = [segment for segment in kernel.segments if segment.name == name]
        if len(found) != 1:
            raise PlacementError(
                f"the native kernel has {len(found)} {name} segments, not the one empty "
                "placeholder the ARM64 linker emits"
            )
        segment = found[0]
        if segment.size or segment.file_size:
            raise PlacementError(
                f"the native kernel's {name} segment is not empty ({segment.size:#x} bytes); "
                "it already holds a prelink"
            )
        if len(segment.sections) != 1:
            raise PlacementError(
                f"the native kernel's {name} placeholder has {len(segment.sections)} sections, "
                "not one"
            )


def _families(closure: Closure) -> tuple[Family, ...]:
    members: dict[str, list[PlacedSegment]] = {target: [] for target, _source in COALESCED_TARGETS}
    for component in closure.components:
        for segment in component.image.segments:
            if not segment.size:
                continue
            target = SEGMENT_TARGETS.get(segment.name)
            if target is None:
                raise PlacementError(
                    f"{component.identifier} has a {segment.name} segment, which has no coalesced "
                    "target in a prelinked kernel"
                )
            members.setdefault(target, []).append(
                PlacedSegment(module=component.identifier, segment=segment)
            )
    _check_linkedit_union(members.get(LINKEDIT, ()))
    families: list[Family] = []
    for target, placed in members.items():
        if not placed:
            continue
        start = min(item.address for item in placed)
        start -= start % ALIGNMENT
        end = align_up(max(item.end for item in placed), ALIGNMENT)
        if target == PRELINK_TEXT:
            # The sparse header index lives at the tail of this segment (kalloc.c reads it), so the
            # family has to be big enough to hold one address per module after the last module.
            end = align_up(end + 8 * len(closure.components) + 8, ALIGNMENT)
        families.append(
            Family(
                target=target,
                sources=tuple(sorted({item.segment.name for item in placed})),
                address=start,
                size=end - start,
                segments=tuple(sorted(placed, key=lambda item: item.address)),
            )
        )
    families.sort(key=lambda family: family.address)
    return tuple(families)


def _check_linkedit_union(placed: Sequence[PlacedSegment]) -> None:
    """Refuse a closure whose modules name disjoint ``__LINKEDIT`` slices.

    Every kext of a collection points its ``__LINKEDIT`` at the same collection-wide slice, so the
    extents usually coincide.  Overlapping extents merge to their union, but two slices with a gap
    between them cannot share one ``__PLK_LINKEDIT`` without inventing the bytes of the gap, so
    they are refused however small the gap is.
    """
    extents = sorted(
        (
            item.segment.address,
            item.segment.end,
            item.segment.file_offset - item.segment.address,
            item.module,
        )
        for item in placed
        if item.segment.name == "__LINKEDIT"
    )
    end: int | None = None
    file_delta: int | None = None
    for address, stop, delta, module in extents:
        if end is None or file_delta is None:
            end, file_delta = stop, delta
        elif address <= end:
            if address < end and delta != file_delta:
                raise PlacementError(
                    f"{module} names __LINKEDIT at {address:#x} backed by file offset "
                    f"{address + delta:#x}, which another module maps to a different file offset "
                    "at the same address; the shared slice is ambiguous"
                )
            end = max(end, stop)
        else:
            raise PlacementError(
                f"the closure's __LINKEDIT slices are disjoint: {module} starts at {address:#x} "
                f"but the previous one ends at {end:#x}, a gap of {address - end:#x} bytes; one "
                f"{LINKEDIT} segment cannot hold both"
            )


def _place(
    families: tuple[Family, ...],
    bases: tuple[tuple[str, int], ...],
    anchor: int,
    reason: str,
    occupied: list[tuple[str, int, int]],
    lowest: Family,
    require_aligned: bool,
) -> Placement:
    if anchor % ALIGNMENT:
        raise PlacementError(f"the anchor must be a 16 KiB multiple, not {anchor:#x}")
    if not 0 <= anchor < 1 << 64:
        raise PlacementError(f"the anchor {anchor:#x} is outside the 64-bit address space")
    delta = anchor - lowest.address
    spans: list[tuple[str, int, int]] = []
    for family in families:
        start = family.address + delta
        end = start + family.size
        if not 0 <= start < end <= 1 << 64:
            raise PlacementError(f"{family.target} would run past the 64-bit address space")
        if start % ALIGNMENT:
            raise PlacementError(f"{family.target} would start at {start:#x}, not 16 KiB aligned")
        for name, begin, stop in occupied:
            if start < stop and begin < end:
                raise PlacementError(
                    f"{family.target} at {start:#x}..{end:#x} collides with the kernel's {name} at "
                    f"{begin:#x}..{stop:#x}"
                )
        spans.append((family.target, start, end))
    for index, (name, start, end) in enumerate(spans):
        for other_name, other_start, other_end in spans[index + 1 :]:
            if start < other_end and other_start < end:
                raise PlacementError(f"{name} and {other_name} overlap at {start:#x}")
    prelink = next((start for name, start, _end in spans if name == PRELINK_TEXT), None)
    if prelink is None:
        raise PlacementError(f"no {PRELINK_TEXT} family was placed")
    for name, start, end in spans:
        if start < prelink:
            raise PlacementError(
                f"{name} would sit at {start:#x}, below {PRELINK_TEXT} at {prelink:#x}; "
                "_PrelinkLinkKASLROffsets holds 32-bit offsets from __PRELINK_TEXT"
            )
        if end - prelink > 0xFFFFFFFF:
            raise PlacementError(
                f"{name} reaches {end - prelink:#x} bytes past {PRELINK_TEXT}, which does not fit "
                "the 32-bit offsets of _PrelinkLinkKASLROffsets"
            )
    headers = tuple(
        sorted(((identifier, address + delta) for identifier, address in bases), key=lambda i: i[1])
    )
    if require_aligned:
        for identifier, address in headers:
            if address % ALIGNMENT:
                raise PlacementError(
                    f"{identifier} would start at {address:#x}, which is "
                    f"{address % ALIGNMENT:#x} past a 16 KiB boundary; the collection did not "
                    "align it and one delta cannot fix that"
                )
    return Placement(delta=delta, anchor=anchor, reason=reason, families=families, headers=headers)


__all__ = [
    "ALIGNMENT",
    "COALESCED_TARGETS",
    "EXTRA_SEGMENT_TARGETS",
    "LINKEDIT",
    "PRELINK_INFO",
    "PRELINK_TEXT",
    "SEGMENT_TARGETS",
    "TVOS_PLACEHOLDER_SEGMENTS",
    "Family",
    "PlacedSegment",
    "Placement",
    "choose_placement",
]
