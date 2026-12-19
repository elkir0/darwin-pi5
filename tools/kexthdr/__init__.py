"""Declare Apple kext classes for our kexts from their vtables, and check a built kext against them.

ADR 0020, point 3: a kext of ours subclasses an Apple class that lives in a kext of Apple's kernel
collection.  For the compiler to lay out the subclass's vtable exactly like Apple's, it needs a
declaration of the Apple classes whose virtual functions sit in the same slots and link to the same
symbols.  Nothing of Apple's may be stored in the repository, so the declaration is generated at
build time from the author's collection, into ``build/`` only:

    collection = Collection.from_path(Path("kc-vma2.bin"))
    kernel = MachO.from_path(Path("kernel.unstripped"))
    result = generate(collection, kernel, ["IOService", "IOMobileFramebuffer",
                      "IOMobileFramebufferLegacy"], Demangler.find())

:mod:`tools.kexthdr.vtable` reads vtables and registered sizes, :mod:`tools.kexthdr.symbols` handles
mangled and demangled names, :mod:`tools.kexthdr.generate` checks a chain and writes the header, and
:mod:`tools.kexthdr.kext` reads a linked kext's vtable through its relocations and compares it with
Apple's.  ``python -m tools.kexthdr`` runs all of it.  Slot numbers follow the C++ ABI: slot 0 is
the word at the vtable symbol + 16.
"""

from __future__ import annotations

from tools.kexthdr.errors import (
    ChainError,
    DemangleError,
    KextError,
    KexthdrError,
    MetaClassError,
    RootAbiError,
    VtableError,
)
from tools.kexthdr.generate import Generation, check_prefix, check_root_abi, generate
from tools.kexthdr.kext import Comparison, KextBundle, compare
from tools.kexthdr.symbols import Demangler, find_demangler, parse_method
from tools.kexthdr.vtable import Collection, Slot, Vtable, kernel_vtable, registered_size

__all__ = [
    "ChainError",
    "Collection",
    "Comparison",
    "DemangleError",
    "Demangler",
    "Generation",
    "KexthdrError",
    "KextBundle",
    "KextError",
    "MetaClassError",
    "RootAbiError",
    "Slot",
    "Vtable",
    "VtableError",
    "check_prefix",
    "check_root_abi",
    "compare",
    "find_demangler",
    "generate",
    "kernel_vtable",
    "parse_method",
    "registered_size",
]
