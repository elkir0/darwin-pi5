"""Refusals this tool raises on purpose, each one named after what it rejects.

Every error carries a message that names the address, module or site it refused, so a failed run
can be diagnosed without a debugger.  ``python -m tools.prelink`` prints the message and exits
non-zero; library callers catch :class:`PrelinkError` and nothing else.
"""

from __future__ import annotations


class PrelinkError(Exception):
    """Base class for every refusal of the prelinker."""


class MachOError(PrelinkError):
    """A Mach-O image is malformed, truncated or outside the layout this tool reads."""


class UnsupportedFormat(MachOError):
    """A load command or pointer encoding the tool understands the shape of but refuses to guess."""


class CollectionError(PrelinkError):
    """The kernel collection is not the kind of MH_FILESET this tool can read."""


class ClosureError(PrelinkError):
    """A dependency root leaves the collection, or a module cannot be placed."""


class PlacementError(PrelinkError):
    """The closure cannot be laid out in the kernel's coalesced segments."""


class SymbolError(PrelinkError):
    """An address does not name a kernel symbol, or a name does not resolve uniquely."""


class EmissionError(PrelinkError):
    """The output image cannot be built from the inputs it was given."""


__all__ = [
    "ClosureError",
    "CollectionError",
    "EmissionError",
    "MachOError",
    "PlacementError",
    "PrelinkError",
    "SymbolError",
    "UnsupportedFormat",
]
