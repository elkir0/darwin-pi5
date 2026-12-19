"""Refusals of ``tools.kexthdr``, each named after what it rejects.

Every message names the class, slot, symbol or address it refused, so a failed run can be diagnosed
from its output alone.  ``python -m tools.kexthdr`` prints the message and exits 1; library callers
catch :class:`KexthdrError` (and :class:`tools.prelink.errors.PrelinkError` for malformed Mach-O
input read through :mod:`tools.prelink.macho`).
"""

from __future__ import annotations


class KexthdrError(Exception):
    """Base class for every refusal of this tool."""


class VtableError(KexthdrError):
    """A vtable symbol is missing, ambiguous, or not shaped like a primary kernel vtable."""


class RootAbiError(KexthdrError):
    """Our kernel's root class vtable differs from the collection kernel's one."""


class ChainError(KexthdrError):
    """A class of the chain is not consistent with its parent's vtable."""


class MetaClassError(KexthdrError):
    """The size a class registers cannot be read from its ``MetaClass`` constructor."""


class DemangleError(KexthdrError):
    """No demangler is available, or its output cannot be read back."""


class KextError(KexthdrError):
    """A linked kext bundle is not the ``ld -kext`` shape this tool reads."""


__all__ = [
    "ChainError",
    "DemangleError",
    "KexthdrError",
    "KextError",
    "MetaClassError",
    "RootAbiError",
    "VtableError",
]
