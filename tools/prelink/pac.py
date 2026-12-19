"""Rewrite the PAC instructions of a closure's kexts inside a kernel collection, in memory.

The kexts of Apple's ``MH_FILESET`` collection are arm64e: their code carries
pointer-authentication instructions (``pacibsp``, ``retab``, ``braa``...), and the Cortex-A76
has no FEAT_PAuth, so a kext's first function would die.
:func:`tools.pacstrip.rewrite.rewrite_macho` rewrites those encodings
four bytes for four bytes inside the instruction sections of a Mach-O -- but it needs a Mach-O whose
own header lists the segments and sections.

A fileset entry is a Mach-O image at ``fileoff`` whose segment commands carry **absolute**
collection file offsets, so the trick is to lay that module's header and load commands at offset 0
of a copy of the collection, run the rewriter there -- it then rewrites the module's sections at
their absolute offsets, in place -- and put the collection's own first bytes back.  The result keeps
the file size and every offset, so the closure, the placement and the emit read it unchanged.

The first 64 KiB of a collection hold its own header and load commands, which the temporary header
at offset 0 overwrites; no module's instruction section may lie in that range, or restoring it
would undo the rewrite, so such a module is refused.  A module that is not arm64e has no PAC to
rewrite and is refused as well; a module with no instruction section at all is reported with zero
counts rather than refused.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass
from typing import Final

from tools.pacstrip.rewrite import (
    S_ATTR_PURE_INSTRUCTIONS,
    S_ATTR_SOME_INSTRUCTIONS,
    Category,
    rewrite_macho,
)
from tools.pacstrip.rewrite import (
    MachOError as PacstripError,
)
from tools.prelink.closure import Closure, Component
from tools.prelink.errors import EmissionError, MachOError
from tools.prelink.macho import CPU_TYPE_ARM64, MH_MAGIC_64, MachO, Section

# The collection's own header and load commands live in the first 64 KiB of the file.
PROTECTED_PREFIX: Final = 0x10000
# CPU_SUBTYPE_ARM64E and every arm64e variant carry a capability bit in the top byte.
ARM64E_CAPABILITY_MASK: Final = 0xFF000000
INSTRUCTION_FLAGS: Final = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS
# The categories the rewriter replaces with a different encoding.  HINT-space PAC (pacibsp and
# friends) executes as NOP on the A76 and the ARMv8.3+ encodings are left alone by design;
# LDRAA without a one-for-one equivalent is a leftover, counted and left for the EL0 trap.
REWRITTEN_CATEGORIES: Final = (
    Category.RET,
    Category.ERET,
    Category.BR,
    Category.BLR,
    Category.PACGA,
    Category.PAC_REG,
    Category.LDRAA,
    Category.PSTATE,
)


@dataclass(frozen=True, slots=True)
class PacResult:
    """What the rewrite did to one module of the closure.

    ``words_changed`` counts the instruction words whose encoding the rewriter replaced;
    ``instructions`` is how many words the module's instruction sections hold; ``leftovers`` counts
    the PAC encodings with no one-for-one equivalent (``LDRAA_NO_EQUIV``), which are left alone.
    """

    identifier: str
    words_changed: int
    instructions: int
    leftovers: int


def rewrite_closure_pac(
    collection_bytes: bytes | bytearray, closure: Closure
) -> tuple[bytearray, list[PacResult]]:
    """Rewrite the PAC instructions of every module of ``closure`` in a copy of the collection.

    Returns the patched copy -- same size, same offsets, only instruction words changed -- and one
    :class:`PacResult` per module, in the closure's order.  Modules outside the closure are not
    touched.  Raises :class:`EmissionError` for a module that is not arm64e, for one whose
    instruction section lies in the collection's own first 64 KiB, or for anything the rewriter
    refuses.
    """
    buffer = bytearray(collection_bytes)
    results = [_rewrite_module(buffer, component) for component in closure.components]
    return buffer, results


def _rewrite_module(buffer: bytearray, component: Component) -> PacResult:
    """Rewrite one module's instruction sections in place, via a temporary header at offset 0."""
    identifier = component.identifier
    offset = component.image.offset
    if offset + 32 > len(buffer):
        raise EmissionError(
            f"{identifier} has its Mach-O header at {offset:#x}, past the end of the "
            f"{len(buffer):#x}-byte collection"
        )
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from(
        "<IiiIIIII", buffer, offset
    )
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise EmissionError(
            f"{identifier} has magic {magic:#x} and CPU type {cputype:#x} at {offset:#x}, not a "
            f"64-bit arm64 Mach-O header ({MH_MAGIC_64:#x}, {CPU_TYPE_ARM64:#x})"
        )
    if not cpusubtype & ARM64E_CAPABILITY_MASK:
        subtype = cpusubtype & 0xFFFFFFFF
        raise EmissionError(
            f"{identifier} is arm64 (cpusubtype {subtype:#x}), not arm64e: its code "
            "carries no PAC instructions to rewrite"
        )
    commands_end = offset + 32 + sizeofcmds
    if commands_end > len(buffer):
        raise EmissionError(
            f"{identifier} has load commands at {offset:#x} that end at {commands_end:#x}, "
            f"past the end of the {len(buffer):#x}-byte collection"
        )
    header = bytearray(32 + sizeofcmds)
    struct.pack_into(
        "<IiiIIIII",
        header,
        0,
        magic,
        cputype,
        cpusubtype,
        filetype,
        ncmds,
        sizeofcmds,
        flags,
        reserved,
    )
    header[32:] = buffer[offset + 32 : commands_end]
    protected = max(PROTECTED_PREFIX, len(header))
    for section in _instruction_sections(header, identifier):
        if section.size and section.file_offset < protected:
            raise EmissionError(
                f"{identifier} has an instruction section {section.segment},{section.name} at file "
                f"offset {section.file_offset:#x}..{section.file_offset + section.size:#x}, inside "
                f"the first {protected:#x} bytes the collection's own header lives in; the rewrite "
                "cannot touch it there"
            )
    saved = bytes(buffer[:protected])
    buffer[: len(header)] = header
    try:
        rewrite_results = rewrite_macho(buffer, arch="arm64e", rewrite=True)
    except PacstripError as exc:
        raise EmissionError(f"{identifier}: {exc}") from exc
    finally:
        buffer[: len(saved)] = saved
    if len(rewrite_results) != 1:
        raise EmissionError(
            f"{identifier}: the rewriter returned {len(rewrite_results)} results, not one"
        )
    result = rewrite_results[0]
    return PacResult(
        identifier=identifier,
        words_changed=sum(result.counts.get(category, 0) for category in REWRITTEN_CATEGORIES),
        instructions=result.instructions,
        leftovers=result.counts.get(Category.LDRAA_NO_EQUIV, 0),
    )


def _instruction_sections(header: bytes, identifier: str) -> tuple[Section, ...]:
    """The instruction-flagged sections a module's load commands declare, offsets absolute."""
    try:
        image = MachO(bytes(header), 0)
    except MachOError as exc:
        raise EmissionError(f"{identifier} has no readable Mach-O header: {exc}") from exc
    return tuple(section for section in image.sections if section.flags & INSTRUCTION_FLAGS)


__all__ = ["PacResult", "rewrite_closure_pac"]
