"""Itanium C++ names the tool reads: vtable and constructor symbols, method parts, demangling.

Only classes of the global namespace are handled, which is what a kernel class is: a member
function of class ``C`` is mangled ``__ZN[K]<len(C)>C<rest>`` in a Mach-O symbol table (one leading
underscore more than the ABI's ``_Z``), and ``<rest>`` -- the *method part* -- is what an override
in a subclass repeats.  It does not always repeat it byte for byte: Itanium substitutions number
the names already seen, so ``IOService::probe(IOService*, int*)`` is ``5probeEPS_Pi`` while
``Child::probe(IOService*, int*)`` is ``5probeEP9IOServicePi``.  Two method parts are therefore the
same method when their mangled parts are equal *or* their demangled parts are; the demangled form
is read through ``c++filt``, run once per batch of names.
"""

from __future__ import annotations

import re
import shutil
import subprocess
from collections.abc import Iterable, Mapping
from dataclasses import dataclass
from typing import Final

from tools.kexthdr.errors import DemangleError

PURE_VIRTUAL: Final = "___cxa_pure_virtual"
DESTRUCTOR_PARTS: Final = frozenset({"D0Ev", "D1Ev", "D2Ev"})
GET_META_CLASS_PART: Final = "12getMetaClassEv"
# The demanglers tried in order; ``-_`` strips the Mach-O leading underscore on every one of them.
DEMANGLERS: Final[tuple[tuple[str, ...], ...]] = (
    ("xcrun", "c++filt"),
    ("c++filt",),
    ("llvm-cxxfilt",),
)
IDENTIFIER: Final = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
_MEMBER: Final = re.compile(r"__ZN([rVK]*)([RO]?)(\d+)")


def vtable_symbol(class_name: str) -> str:
    """``__ZTV<len><Class>``, the vtable of a class of the global namespace."""
    return f"__ZTV{len(class_name)}{class_name}"


def metaclass_constructor_symbols(class_name: str) -> tuple[str, str]:
    """The base-object and complete-object constructors of ``Class::MetaClass``, in that order."""
    token = f"{len(class_name)}{class_name}"
    return f"__ZN{token}9MetaClassC2Ev", f"__ZN{token}9MetaClassC1Ev"


def is_class_name(name: str) -> bool:
    """True when ``name`` can be a class of the global namespace."""
    return IDENTIFIER.fullmatch(name) is not None


@dataclass(frozen=True, slots=True)
class MemberName:
    """A mangled member function name split into owner class, qualifiers and method part."""

    owner: str
    qualifiers: str
    rest: str

    @property
    def part(self) -> str:
        """The method part with its qualifiers, e.g. ``K12getMetaClassEv``."""
        return self.qualifiers + self.rest

    @property
    def destructor(self) -> bool:
        return not self.qualifiers and self.rest in DESTRUCTOR_PARTS

    @property
    def get_meta_class(self) -> bool:
        return self.qualifiers == "K" and self.rest == GET_META_CLASS_PART


def member_name(symbol: str) -> MemberName | None:
    """Split ``__ZN[K]<len>Class<rest>``; ``None`` for any other shape (C names, nested owners)."""
    match = _MEMBER.match(symbol)
    if match is None:
        return None
    length = int(match.group(3))
    start = match.end()
    owner = symbol[start : start + length]
    rest = symbol[start + length :]
    if len(owner) != length or not is_class_name(owner) or not rest or rest[0] == "E":
        # Nothing, or the end of the nested name, right after the owner: not a member function.
        return None
    return MemberName(owner=owner, qualifiers=match.group(1) + match.group(2), rest=rest)


def reserved_method(symbol: str) -> tuple[str, str] | None:
    """``(owner, method)`` when ``symbol`` is a padding slot ``Owner::_RESERVEDOwner<N>()``.

    ``OSMetaClassDeclareReservedUnused`` declares these ``virtual void`` placeholders so a later ABI
    can give the slot to a new method of the same class.
    """
    member = member_name(symbol)
    if member is None or member.qualifiers:
        return None
    digits = re.match(r"\d+", member.rest)
    if digits is None:
        return None
    length = int(digits.group())
    method = member.rest[digits.end() : digits.end() + length]
    tail = member.rest[digits.end() + length :]
    if tail != "Ev" or re.fullmatch(rf"_RESERVED{re.escape(member.owner)}\d+", method) is None:
        return None
    return member.owner, method


def owned_by(symbol: str | None, class_name: str) -> bool:
    """True when ``symbol`` is a member function of ``class_name`` itself."""
    if symbol is None:
        return False
    member = member_name(symbol)
    return member is not None and member.owner == class_name


@dataclass(frozen=True, slots=True)
class Method:
    """A demangled member function: ``owner::name(parameters) [const]``."""

    owner: str
    name: str
    parameters: tuple[str, ...]
    const: bool

    @property
    def part(self) -> str:
        """The demangled text after ``owner::``, comparable across classes."""
        suffix = " const" if self.const else ""
        return f"{self.name}({', '.join(self.parameters)}){suffix}"


def parse_method(demangled: str, owner: str) -> Method:
    """Parse ``owner::name(T1, T2) const`` as ``c++filt`` prints it.

    Refuses volatile and ref-qualified methods and anything that is not a call signature, rather
    than guess a declaration for it.
    """
    text = demangled.strip()
    prefix = owner + "::"
    if not text.startswith(prefix):
        raise DemangleError(f"{demangled!r} is not a member function of {owner}")
    body = text[len(prefix) :]
    const = False
    if body.endswith(" const"):
        const = True
        body = body[: -len(" const")]
    if body.endswith((" volatile", "&")):
        raise DemangleError(f"{demangled!r}: volatile or ref-qualified methods are not supported")
    if not body.endswith(")"):
        raise DemangleError(f"{demangled!r} does not end with a parameter list")
    depth = 0
    opening = -1
    for index in range(len(body) - 1, -1, -1):
        char = body[index]
        if char == ")":
            depth += 1
        elif char == "(":
            depth -= 1
            if depth == 0:
                opening = index
                break
    if opening <= 0:
        raise DemangleError(f"{demangled!r} has no method name before its parameter list")
    name = body[:opening]
    return Method(
        owner=owner,
        name=name,
        parameters=split_parameters(body[opening + 1 : -1]),
        const=const,
    )


def split_parameters(text: str) -> tuple[str, ...]:
    """Split a demangled parameter list at its top-level commas; ``()`` and ``(void)`` are empty."""
    parameters: list[str] = []
    depth = 0
    current: list[str] = []
    for char in text:
        if char in "(<[":
            depth += 1
        elif char in ")>]":
            depth -= 1
        if char == "," and depth == 0:
            parameters.append("".join(current).strip())
            current = []
            continue
        current.append(char)
    last = "".join(current).strip()
    if last:
        parameters.append(last)
    if parameters == ["void"]:
        return ()
    if any(not parameter for parameter in parameters):
        raise DemangleError(f"parameter list {text!r} has an empty parameter")
    return tuple(parameters)


def demangled_part(demangled: str | None, owner: str) -> str | None:
    """The demangled text after ``owner::``, or ``None`` when it is not a member of ``owner``."""
    if demangled is None:
        return None
    prefix = owner + "::"
    return demangled[len(prefix) :] if demangled.startswith(prefix) else None


def same_method(
    child: str, parent: str, demangled: Mapping[str, str], *, child_owner: str | None = None
) -> bool:
    """True when ``child`` (a member of some class) overrides the method ``parent`` names."""
    child_member = member_name(child)
    parent_member = member_name(parent)
    if child_member is None or parent_member is None:
        return False
    if child_owner is not None and child_member.owner != child_owner:
        return False
    if child_member.part == parent_member.part:
        return True
    child_text = demangled_part(demangled.get(child), child_member.owner)
    parent_text = demangled_part(demangled.get(parent), parent_member.owner)
    return child_text is not None and child_text == parent_text


def find_demangler() -> tuple[str, ...] | None:
    """The first demangler found on ``PATH`` (``xcrun c++filt``, ``c++filt``, ``llvm-cxxfilt``)."""
    for command in DEMANGLERS:
        executable = shutil.which(command[0])
        if executable is None:
            continue
        if command[0] == "xcrun":
            probe = subprocess.run(
                [executable, "--find", command[1]], capture_output=True, check=False
            )
            if probe.returncode != 0:
                continue
        return (executable, *command[1:])
    return None


class Demangler:
    """Demangle Mach-O C++ symbols in batches through one ``c++filt`` subprocess per batch."""

    def __init__(self, command: tuple[str, ...]) -> None:
        self.command = command
        self._cache: dict[str, str] = {}

    @classmethod
    def find(cls) -> Demangler | None:
        command = find_demangler()
        return None if command is None else cls(command)

    def demangle(self, names: Iterable[str]) -> dict[str, str]:
        """Map every name to its demangled form; names that are not C++ map to themselves."""
        wanted = sorted({name for name in names if name.startswith("__Z")} - set(self._cache))
        if wanted:
            result = subprocess.run(
                [*self.command, "-_"],
                input="\n".join(wanted) + "\n",
                capture_output=True,
                text=True,
                check=False,
            )
            lines = result.stdout.splitlines()
            if result.returncode != 0 or len(lines) != len(wanted):
                raise DemangleError(
                    f"{' '.join(self.command)} returned {len(lines)} lines for {len(wanted)} "
                    f"names (exit {result.returncode}): {result.stderr.strip()}"
                )
            self._cache.update(zip(wanted, lines, strict=True))
        return {name: self._cache.get(name, name) for name in names}


__all__ = [
    "DEMANGLERS",
    "DESTRUCTOR_PARTS",
    "PURE_VIRTUAL",
    "Demangler",
    "MemberName",
    "Method",
    "demangled_part",
    "find_demangler",
    "is_class_name",
    "member_name",
    "metaclass_constructor_symbols",
    "owned_by",
    "parse_method",
    "reserved_method",
    "same_method",
    "split_parameters",
    "vtable_symbol",
]
