"""Widen the inner-shareable barriers of a module to outer-shareable.

Apple's drivers order what they write in shared memory against a register write, or two reads of an
event ring, with ``dmb ish``: on Apple silicon the PCI Express masters are inside the coherency of
the caches.  On a BCM2712 they are not, and the Arm architecture orders an access for an observer
outside the inner shareable domain only with an outer-shareable barrier.  Project Malum widens the
same barriers of ``AppleUSBXHCI`` to the full system (``malum-kext/apple_usb_patches.py``, MIT).

A barrier is one instruction word, and the domain two bits of it, so nothing moves: the rewrite is
made in a copy of the collection, like :mod:`tools.prelink.pac`'s.
"""

from __future__ import annotations

import struct
from collections.abc import Sequence
from typing import Final

from tools.prelink.closure import Closure
from tools.prelink.errors import EmissionError
from tools.prelink.macho import INSTRUCTION_SECTION_FLAGS

# DSB and DMB (Arm ARM, C6.2): 1101 0101 0000 0011 0011 CRm 1 0L 11111; CRm<3:2> is the domain,
# 10 inner shareable, 00 outer shareable, CRm<1:0> the accesses (01 loads, 10 stores, 11 all).
# CRm<1:0> = 00 is not a DMB option, and for DSB it is another instruction (SSBB, PSSBB).
BARRIER_MASK: Final = 0xFFFFF0DF
BARRIER_BITS: Final = 0xD503309F
DOMAIN_SHIFT: Final = 10
DOMAIN_INNER: Final = 2


def widened(word: int) -> int | None:
    """The outer-shareable form of an inner-shareable ``dmb`` or ``dsb``, or ``None``."""
    if word & BARRIER_MASK != BARRIER_BITS or not word >> 8 & 3:
        return None
    if word >> DOMAIN_SHIFT & 3 != DOMAIN_INNER:
        return None
    return word & ~(3 << DOMAIN_SHIFT)


def widen_barriers(
    collection_bytes: bytes | bytearray, closure: Closure, modules: Sequence[str]
) -> tuple[bytearray, dict[str, int]]:
    """Widen the barriers of ``modules`` in a copy; returns it and the count of each module.

    A module that is not in the closure, or that has no such barrier, is refused: the option would
    do nothing, and only the hardware would say so.
    """
    buffer = bytearray(collection_bytes)
    counts: dict[str, int] = {}
    components = {component.identifier: component for component in closure.components}
    for identifier in modules:
        component = components.get(identifier)
        if component is None:
            raise EmissionError(f"--outer-shareable {identifier}: no such module in the closure")
        count = 0
        for section in component.image.sections:
            if not section.flags & INSTRUCTION_SECTION_FLAGS:
                continue
            for offset in range(section.file_offset, section.file_offset + section.size - 3, 4):
                word = widened(struct.unpack_from("<I", buffer, offset)[0])
                if word is not None:
                    struct.pack_into("<I", buffer, offset, word)
                    count += 1
        if not count:
            raise EmissionError(f"--outer-shareable {identifier}: it has no such barrier")
        counts[identifier] = count
    return buffer, counts


__all__ = ["widen_barriers", "widened"]
