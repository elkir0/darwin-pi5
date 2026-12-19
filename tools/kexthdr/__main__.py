"""Command-line interface for ``python -m tools.kexthdr``.

    python -m tools.kexthdr dump --collection kc.bin --class IOMobileFramebufferLegacy
    python -m tools.kexthdr generate --collection kc.bin --kernel kernel.unstripped \\
        --chain IOService:IOMobileFramebuffer:IOMobileFramebufferLegacy \\
        --pure-names-from AppleParavirtDisplay --output build/kexts/gen/IOMobileFramebufferLegacy.h
    python -m tools.kexthdr generate --collection kc.bin --kernel kernel.unstripped \\
        --chain IOService:IONetworkController:IOEthernetController \\
        --pure-name 362=__ZN20IOEthernetController18getHardwareAddressEP17IOEthernetAddress \\
        --output build/kexts/gen/IOEthernetController.h
    python -m tools.kexthdr check --collection kc.bin --class IOMobileFramebufferLegacy \\
        --kext build/kexts/DtvMobileFramebuffer --kext-class DtvMobileFramebuffer

``dump`` prints a class's vtable, one line per slot (C++ ABI numbering: slot 0 is the word at the
vtable symbol + 16).  ``generate`` checks a class chain against our kernel and the collection and
writes a C++ header declaring its Apple classes (into ``build/``, never committed).  ``check``
compares a linked kext's class vtable with Apple's, slot by slot.

Exit status: 0 on success, 1 when the tool refused or ``check`` found a mismatch, 2 when the
command line itself is wrong.
"""

from __future__ import annotations

import argparse
import json
import shlex
import sys
from collections.abc import Sequence
from pathlib import Path

from tools.kexthdr.errors import DemangleError, KexthdrError
from tools.kexthdr.generate import generate
from tools.kexthdr.kext import KextBundle, compare
from tools.kexthdr.symbols import Demangler, is_class_name
from tools.kexthdr.vtable import Collection
from tools.prelink.errors import PrelinkError
from tools.prelink.macho import MachO

PROGRAM = "python -m tools.kexthdr"


def _class_name(text: str) -> str:
    if not is_class_name(text):
        raise argparse.ArgumentTypeError(
            f"{text!r} is not a C++ class name of the global namespace"
        )
    return text


def _chain(text: str) -> list[str]:
    names = text.split(":")
    if len(names) < 2:
        raise argparse.ArgumentTypeError(
            f"{text!r}: the chain is Root:Class[:Class...], the root first"
        )
    for name in names:
        _class_name(name)
    if len(set(names)) != len(names):
        raise argparse.ArgumentTypeError(f"{text!r} names a class twice")
    return names


def _pure_name(text: str) -> tuple[int, str]:
    slot, separator, symbol = text.partition("=")
    if not separator or not slot.isdigit() or not symbol:
        raise argparse.ArgumentTypeError(
            f"{text!r}: SLOT=MANGLED_SYMBOL, e.g. "
            "362=__ZN20IOEthernetController18getHardwareAddressEP17IOEthernetAddress"
        )
    return int(slot), symbol


def build_parser() -> argparse.ArgumentParser:
    """The command line this tool accepts."""
    parser = argparse.ArgumentParser(
        prog=PROGRAM,
        description="Read Apple kext class vtables from a kernel collection, generate a C++ "
        "declaration of them and check a built kext against them.",
    )
    commands = parser.add_subparsers(dest="command", required=True, metavar="COMMAND")

    dump = commands.add_parser("dump", help="print a class's vtable, one line per slot")
    dump.add_argument("--collection", required=True, type=Path, help="MH_FILESET collection")
    dump.add_argument("--class", dest="class_name", required=True, type=_class_name)
    dump.set_defaults(handler=run_dump)

    gen = commands.add_parser("generate", help="write a C++ header declaring a class chain")
    gen.add_argument("--collection", required=True, type=Path, help="MH_FILESET collection")
    gen.add_argument(
        "--kernel", required=True, type=Path, help="our unstripped arm64 kernel (root class ABI)"
    )
    gen.add_argument(
        "--chain",
        required=True,
        type=_chain,
        help="Root:Class[:Class...]: a class of our kernel, then Apple classes, each the parent "
        "of the next",
    )
    gen.add_argument(
        "--pure-names-from",
        type=_class_name,
        metavar="CLASS",
        help="a subclass of the last chain class whose methods name the pure slots",
    )
    gen.add_argument(
        "--pure-name",
        action="append",
        default=[],
        type=_pure_name,
        metavar="SLOT=MANGLED_SYMBOL",
        help="name one pure slot of the last chain class by its method's mangled symbol, "
        "when no class of the collection implements it",
    )
    gen.add_argument("--output", required=True, type=Path, help="header to write (under build/)")
    gen.add_argument("--report", type=Path, help="JSON report to write")
    gen.set_defaults(handler=run_generate)

    check = commands.add_parser("check", help="compare a linked kext's vtable with Apple's")
    check.add_argument("--collection", required=True, type=Path, help="MH_FILESET collection")
    check.add_argument("--class", dest="class_name", required=True, type=_class_name)
    check.add_argument("--kext", required=True, type=Path, help="MH_KEXT_BUNDLE linked by ld -kext")
    check.add_argument("--kext-class", required=True, type=_class_name)
    check.set_defaults(handler=run_check)
    return parser


def run_dump(args: argparse.Namespace, _argv: Sequence[str]) -> int:
    collection = Collection.from_path(args.collection)
    table = collection.vtable(args.class_name)
    demangler = Demangler.find()
    names = {name for slot in table.slots for name in slot.names}
    demangled = demangler.demangle(names) if demangler else {}
    if demangler is None:
        print(
            f"{PROGRAM}: no demangler (xcrun c++filt, c++filt, llvm-cxxfilt): mangled names only",
            file=sys.stderr,
        )
    for slot in table.slots:
        label = slot.label()
        text = "" if slot.pure or slot.symbol is None else demangled.get(slot.symbol, "")
        print(f"{slot.index:4d}  {label}" + (f"  {text}" if text and text != label else ""))
    pure = table.pure_slots()
    print(
        f"{args.class_name}: vtable {table.address:#x}, {len(table)} slots (0..{len(table) - 1}), "
        f"{len(pure)} pure" + (f": {' '.join(map(str, pure))}" if pure else ""),
        file=sys.stderr,
    )
    return 0


def run_generate(args: argparse.Namespace, argv: Sequence[str]) -> int:
    demangler = Demangler.find()
    if demangler is None:
        raise DemangleError(
            "generate needs a demangler: none of xcrun c++filt, c++filt, llvm-cxxfilt was found"
        )
    collection = Collection.from_path(args.collection)
    kernel = MachO.from_path(args.kernel)
    result = generate(
        collection,
        kernel,
        args.chain,
        demangler,
        pure_names_from=args.pure_names_from,
        pure_name_symbols=dict(args.pure_name),
        command=f"{PROGRAM} {shlex.join(argv)}",
        kernel_path=args.kernel,
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(result.header)
    report = dict(result.report, output=str(args.output))
    if args.report is not None:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2) + "\n")
    for line in result.summary:
        print(line)
    print(f"wrote {args.output}" + (f" and {args.report}" if args.report else ""))
    return 0


def run_check(args: argparse.Namespace, _argv: Sequence[str]) -> int:
    collection = Collection.from_path(args.collection)
    apple = collection.vtable(args.class_name)
    bundle = KextBundle.from_path(args.kext)
    ours = bundle.vtable(args.kext_class)
    demangler = Demangler.find()
    names = {name for table in (apple, ours) for slot in table.slots for name in slot.names}
    demangled = demangler.demangle(names) if demangler else {}
    result = compare(apple, ours, args.kext_class, demangled)
    print(result.summary())
    for line in result.mismatches:
        print(f"mismatch: {line}")
    return 0 if result.ok else 1


def main(argv: Sequence[str] | None = None) -> int:
    arguments = list(sys.argv[1:] if argv is None else argv)
    parser = build_parser()
    args = parser.parse_args(arguments)
    try:
        return int(args.handler(args, arguments))
    except (KexthdrError, PrelinkError, OSError) as exc:
        print(f"{PROGRAM}: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
