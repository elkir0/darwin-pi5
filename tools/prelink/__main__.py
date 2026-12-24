"""Command-line interface for ``python -m tools.prelink``.

    python -m tools.prelink --kernel kernel.padded --collection kc.bin \\
        --root com.apple.filesystems.hfs.kext --output out/kernel.prelinked

Reads a non-fileset kernel whose five coalesced segments are empty and a kernel collection, closes
the ``--root`` kexts over ``OSBundleLibraries``, places the closure with one delta and writes the
prelinked image plus a JSON report next to it.  Nothing of Apple's is stored here: both inputs are
read from the paths given on the command line, and the image is written where asked.

Every caveat the report lists under ``warnings`` is also printed on stderr, so an image the kernel
may refuse at boot is never emitted silently -- ``--allow-class-collision`` is the one that emits a
closure whose class the kernel already defines.

One kext of ours joins the image in two runs (ADR 0020).  ``--external-plist Info.plist
--external-plan plan.json`` adds the kext's libraries to the roots, places the closure and writes
the address of each of its segments -- either the 16 KiB-aligned end of its family or its largest
16 KiB-aligned interior hole -- with the ``ld -kext -segaddr`` flags, and no image;
``--external-plist Info.plist --external-kext linked`` emits the image with the kext linked at
those addresses placed in its planned spots.

Three options serve the security kexts of ADR 0023's P1.  ``--rebind MODULE:OLD=NEW`` (repeatable)
binds the one pointer site of ``MODULE`` that targets the kernel symbol ``OLD`` to the kernel
symbol ``NEW`` instead -- the slot Sandbox's ``_sysctlbyname`` pointer has to move to.  A pointer
fixup whose target lies strictly inside a kernel symbol is refused unless
``--allow-interior-pointers`` is given, in which case it binds to the symbol's address plus the
delta and is logged.  ``--fips-reseal`` recomputes corecrypto's kernel FIPS HMAC (HMAC-SHA256,
one zero byte as key, over the emitted ``__TEXT_EXEC,__text``) into its ``__TEXT,__fips_hmacs``
after the PAC rewrite and the branch relocation changed those bytes.

``--probe-score BUNDLE_ID:IOClass=N`` (repeatable) poses ``IOProbeScore = N`` in that one
personality of the emitted ``__PRELINK_INFO``, so IOKit probes the service first in its matching
pass: Q177's deadlock had APFS's ``start`` waiting on the ``IOBSD`` pass that AMFI's ``start`` was
delaying, while a container mount in another thread held APFS's global mutex.

Exit status: 0 when an image (or a plan) was written, 1 when the tool refused (the message names the
address, module or site it refused), 2 when the command line itself is wrong.
"""

from __future__ import annotations

import argparse
import json
import sys
from collections.abc import Sequence
from pathlib import Path

from tools.prelink.barriers import widen_barriers
from tools.prelink.closure import resolve_closure
from tools.prelink.emit import emit
from tools.prelink.errors import PrelinkError
from tools.prelink.external import (
    ExternalKext,
    external_roots,
    plan_document,
    plan_external,
    read_external_info,
)
from tools.prelink.layout import choose_placement
from tools.prelink.macho import MachO
from tools.prelink.metadata import collection_info, prelink_entries
from tools.prelink.pac import PacResult, rewrite_closure_pac

PROGRAM = "python -m tools.prelink"


def parse_address(text: str) -> int:
    """Parse a hexadecimal (``0x...``) or decimal address."""
    try:
        value = int(text, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"{text!r} is not an address") from exc
    if not 0 <= value < 1 << 64:
        raise argparse.ArgumentTypeError(f"{text!r} does not fit in 64 bits")
    return value


def _personality_pair(value: str) -> tuple[str, str]:
    """One ``BUNDLE_ID:IOClass`` argument of ``--drop-personality``, split at its last colon."""
    module, colon, io_class = value.rpartition(":")
    if not colon or not module or not io_class:
        raise argparse.ArgumentTypeError(
            f"{value!r} is not BUNDLE_ID:IOClass, the shape --drop-personality takes"
        )
    return module, io_class


def _probe_score_triple(value: str) -> tuple[str, str, int]:
    """One ``BUNDLE_ID:IOClass=N`` argument of ``--probe-score``, split at its last colon."""
    module, colon, rest = value.rpartition(":")
    io_class, equals, score = rest.partition("=")
    if not colon or not equals or not module or not io_class or not score:
        raise argparse.ArgumentTypeError(
            f"{value!r} is not BUNDLE_ID:IOClass=N, the shape --probe-score takes"
        )
    if not (score.isascii() and score.isdigit()):
        raise argparse.ArgumentTypeError(f"{value!r}: N is not a non-negative integer: {score!r}")
    return module, io_class, int(score, 10)


def _rebind_triple(value: str) -> tuple[str, str, str]:
    """One ``MODULE:OLD=NEW`` argument of ``--rebind``."""
    module, colon, rest = value.partition(":")
    old, equals, new = rest.partition("=")
    if not colon or not equals or not module or not old or not new:
        raise argparse.ArgumentTypeError(
            f"{value!r} is not MODULE:OLD=NEW, the shape --rebind takes"
        )
    return module, old, new


def build_parser() -> argparse.ArgumentParser:
    """The command line this tool accepts."""
    parser = argparse.ArgumentParser(
        prog=PROGRAM, description=__doc__.splitlines()[0] if __doc__ else None
    )
    parser.add_argument(
        "--kernel",
        required=True,
        type=Path,
        help="non-fileset kernel with five empty coalesced segments",
    )
    parser.add_argument(
        "--collection",
        required=True,
        type=Path,
        help="MH_FILESET collection to take the closure from",
    )
    parser.add_argument(
        "--root",
        required=True,
        action="append",
        metavar="BUNDLE_ID",
        help="bundle identifier to close over; repeat for several roots",
    )
    parser.add_argument(
        "--output",
        type=Path,
        help="prelinked image to write (required unless --external-plan is given)",
    )
    parser.add_argument(
        "--report",
        type=Path,
        help="JSON report to write (default: the output path with a .json suffix)",
    )
    parser.add_argument(
        "--anchor",
        type=parse_address,
        metavar="ADDRESS",
        help="pin where the closure's lowest segment lands; must be a 16 KiB multiple",
    )
    parser.add_argument(
        "--data-word",
        action="append",
        type=parse_address,
        default=[],
        metavar="ADDRESS",
        help="a word of a closure module's code section that the operator has read as data (a "
        "table inside __text): copied unchanged, never taken for a branch; the collection's "
        "unslid address; repeatable",
    )
    parser.add_argument(
        "--allow-missing",
        action="store_true",
        help="emit an image even when a pointer target names no export of the kernel",
    )
    parser.add_argument(
        "--require-aligned-modules",
        action="store_true",
        help="refuse a module the collection did not 16 KiB align (the emitted "
        "__macho_list index is what makes that legal, osfmk/kern/kalloc.c)",
    )
    parser.add_argument(
        "--rewrite-pac",
        action="store_true",
        help="rewrite the PAC instructions of every module of the closure (the kexts of the "
        "collection are arm64e, the board's core has no FEAT_PAuth) in a copy of the collection, "
        "before layout and emit, so the emitted kernel carries arm64 code",
    )
    parser.add_argument(
        "--drop-personality",
        action="append",
        default=[],
        metavar="BUNDLE_ID:IOClass",
        help="remove one IOKit personality from the emitted __PRELINK_INFO, keeping the module's "
        "code and exports: what a kext the closure only needs as a library asks for when its own "
        "drivers would claim our hardware; repeat for several personalities",
    )
    parser.add_argument(
        "--probe-score",
        action="append",
        type=_probe_score_triple,
        default=[],
        metavar="BUNDLE_ID:IOClass=N",
        help="set IOProbeScore = N (an integer, the way Apple writes it in an Info.plist) in the "
        "IOKit personality of BUNDLE_ID whose IOClass is given, and in no other personality: IOKit "
        "sorts the candidates of one matching pass by descending probe score, so that service "
        "starts first (Q177: in the IOBSD pass that AMFI's start delays, APFS's start must run "
        "before a container mount in another thread takes APFS's global mutex, or the boot "
        "panics 'Failed to mount root device'); repeatable",
    )
    parser.add_argument(
        "--allow-class-collision",
        action="store_true",
        help="emit an image even when a module of the closure defines an IOKit metaclass object "
        "the kernel already defines: OSMetaClass panics at boot on the duplicate class, so the "
        "run is refused by default and the collisions are listed in the report",
    )
    parser.add_argument(
        "--kernel-symbols",
        type=Path,
        help="the unstripped image of --kernel (same LC_UUID): the class collision check reads "
        "there the metaclass objects of the kernel's own drivers, which a stripped kernel drops",
    )
    parser.add_argument(
        "--rebind",
        action="append",
        type=_rebind_triple,
        default=[],
        metavar="MODULE:OLD=NEW",
        help="bind the one pointer site of MODULE that targets the kernel symbol OLD to the "
        "kernel symbol NEW instead (NEW must be an export of --kernel); repeatable",
    )
    parser.add_argument(
        "--allow-interior-pointers",
        action="store_true",
        help="bind a pointer fixup whose target lies strictly inside a kernel symbol to that "
        "symbol's address plus the delta, and log it in the report; branches keep requiring an "
        "exact symbol",
    )
    parser.add_argument(
        "--stand-in",
        action="append",
        default=[],
        metavar="BUNDLE_ID",
        help="leave this library, and what only it needs, out of the closure: the symbols its "
        "users bind are the kernel's own exports of the same names, and the emitted entries no "
        "longer list it; repeatable",
    )
    parser.add_argument(
        "--outer-shareable",
        action="append",
        default=[],
        metavar="BUNDLE_ID",
        help="widen the inner-shareable barriers (dmb ish, dmb ishst, dmb ishld and the dsb forms) "
        "of this module to outer-shareable: what a driver written for a bus inside the coherency "
        "of the caches needs when its device is a PCI Express master outside it; repeatable",
    )
    parser.add_argument(
        "--fips-reseal",
        action="store_true",
        help="when the closure holds com.apple.kec.corecrypto, recompute its kernel FIPS HMAC "
        "(HMAC-SHA256, one zero byte as key, over the emitted __TEXT_EXEC,__text) into "
        "__TEXT,__fips_hmacs, after the PAC rewrite and the branch relocation",
    )
    parser.add_argument(
        "--external-plist",
        type=Path,
        metavar="INFO_PLIST",
        help="Info.plist of one kext of ours: its OSBundleLibraries that are modules of the "
        "collection join the roots; needed by --external-plan and --external-kext",
    )
    external = parser.add_mutually_exclusive_group()
    external.add_argument(
        "--external-plan",
        type=Path,
        metavar="PLAN_JSON",
        help="write the JSON plan -- one address per segment of the kext, at the 16 KiB-aligned "
        "end of its family or in its largest interior hole, and the ld -kext -segaddr flags -- "
        "and exit without writing an image",
    )
    external.add_argument(
        "--external-kext",
        type=Path,
        metavar="KEXT",
        help="the kext of --external-plist, linked by ld -kext at the addresses of the plan: "
        "placed in its planned family spots, its pointers resolved and listed for KASLR",
    )
    parser.add_argument("--quiet", action="store_true", help="write nothing on success")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    """Run the prelinker; return the process exit status."""
    parser = build_parser()
    args = parser.parse_args(argv)
    if (args.external_plan or args.external_kext) and args.external_plist is None:
        parser.error("--external-plan and --external-kext need --external-plist")
    if args.external_plist is not None and not (args.external_plan or args.external_kext):
        parser.error("--external-plist needs --external-plan or --external-kext")
    if args.output is None and args.external_plan is None:
        parser.error("the following arguments are required: --output")
    pac_results: list[PacResult] | None = None
    try:
        kernel = MachO.from_path(args.kernel)
        collection = MachO.from_path(args.collection)
        source_collection = collection.data
        roots = tuple(args.root)
        info = None
        if args.external_plist is not None:
            info = read_external_info(args.external_plist.read_bytes(), str(args.external_plist))
            roots = external_roots(info, prelink_entries(collection_info(collection)), roots)
        if args.rewrite_pac:
            entries = prelink_entries(collection_info(collection))
            closure = resolve_closure(entries, roots, collection, tuple(args.stand_in))
            patched, pac_results = rewrite_closure_pac(collection.data, closure)
            # The rewrite changes no load command and no offset, so the closure it computes is
            # the one the original gave: re-open the patched copy and resolve and emit on it.
            collection = MachO.from_bytes(patched)
        entries = prelink_entries(collection_info(collection))
        closure = resolve_closure(entries, roots, collection, tuple(args.stand_in))
        barriers: dict[str, int] = {}
        if args.outer_shareable:
            widened, barriers = widen_barriers(collection.data, closure, args.outer_shareable)
            collection = MachO.from_bytes(widened)
            entries = prelink_entries(collection_info(collection))
            closure = resolve_closure(entries, roots, collection, tuple(args.stand_in))
        placement = choose_placement(
            kernel, closure, anchor=args.anchor, require_aligned=args.require_aligned_modules
        )
        if args.external_plan is not None:
            document = plan_document(
                plan_external(kernel, closure, placement),
                roots=roots,
                placement=placement,
                inputs={
                    "kernel": (str(args.kernel), kernel.data),
                    "collection": (str(args.collection), source_collection),
                },
            )
            args.external_plan.parent.mkdir(parents=True, exist_ok=True)
            args.external_plan.write_text(json.dumps(document, indent=1) + "\n")
            if not args.quiet:
                print(
                    f"{args.external_plan}: plan for {info.identifier if info else 'the kext'}, "
                    f"{len(closure)} module(s) from {len(roots)} root(s): "
                    + " ".join(document["ld_flags"])
                )
            return 0
        external = None
        if args.external_kext is not None and info is not None:
            external = ExternalKext(
                args.external_kext.read_bytes(), info, name=str(args.external_kext)
            )
        emission = emit(
            kernel,
            collection,
            closure,
            placement,
            allow_missing=args.allow_missing,
            input_names={"kernel": str(args.kernel), "collection": str(args.collection)},
            drop_personalities=tuple(_personality_pair(value) for value in args.drop_personality),
            probe_scores=tuple(args.probe_score),
            allow_class_collision=args.allow_class_collision,
            kernel_symbols_image=(
                MachO.from_path(args.kernel_symbols) if args.kernel_symbols is not None else None
            ),
            external=external,
            data_words=tuple(args.data_word),
            rebinds=tuple(args.rebind),
            allow_interior_pointers=args.allow_interior_pointers,
            fips_reseal=args.fips_reseal,
        )
    except PrelinkError as exc:
        print(f"{PROGRAM}: {exc}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"{PROGRAM}: {exc}", file=sys.stderr)
        return 1
    if barriers:
        emission.report["outer_shareable"] = barriers
    if pac_results is not None:
        emission.report["pac"] = [
            {
                "identifier": result.identifier,
                "words_changed": result.words_changed,
                "leftovers": result.leftovers,
            }
            for result in pac_results
        ]
    report_path = args.report or args.output.with_suffix(".json")
    for warning in emission.report["warnings"]:
        print(f"{PROGRAM}: warning: {warning}", file=sys.stderr)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(emission.image)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(emission.report, indent=1) + "\n")
    if not args.quiet:
        sites = emission.report["sites"]
        unresolved = emission.report["unresolved"]["count"]
        branches = emission.report["branches"]["relocated"]
        linkedit = emission.report["linkedit"]
        span = ""
        if linkedit is not None:
            span = (
                f", {linkedit['segment']} {linkedit['address']} size {linkedit['size']:#x} "
                f"from file offset {linkedit['source_file_offset']:#x}, "
                f"shared by {linkedit['shared_by']} module(s)"
            )
        if pac_results is not None:
            words = sum(result.words_changed for result in pac_results)
            span += f", PAC rewritten: {words} words in {len(pac_results)} modules"
        placed = emission.report.get("external_kext")
        if placed is not None:
            relocations = placed["relocations"]
            span += (
                f", external kext {placed['identifier']}: {relocations['external']} external and "
                f"{relocations['local']} local pointer(s)"
            )
        fips = emission.report.get("fips_reseal")
        if fips is not None:
            span += (
                f", FIPS re-sealed: {fips['module']} {fips['hashed_section']} "
                f"{fips['hashed_size']:#x} bytes"
            )
        rebinds = emission.report.get("rebinds")
        if rebinds:
            span += f", {len(rebinds)} rebind(s)"
        interior = emission.report.get("interior_pointers")
        if interior:
            span += f", {len(interior)} interior pointer(s)"
        print(
            f"{args.output}: {len(emission.image)} bytes, "
            f"{len(closure)} module(s) from {len(closure.roots)} root(s), "
            f"{sites['total']} pointer site(s), {unresolved} unresolved, "
            f"branches relocated: {branches}{span}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
