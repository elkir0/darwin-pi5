"""Neutralise the ``EndpointSecurity`` boot task of a ``launchd`` binary — ADR 0015.

On the macOS route the multi-user boot stops at launchd's ``EndpointSecurity``
boot task: ``endpointsecurityd --init`` waits thirty seconds for the
``EndpointSecurityDriver`` service of Apple's
``com.apple.iokit.EndpointSecurity`` kext, which our kernel does not load, exits
242, and launchd panics on a required boot task.  ADR 0015 allows flipping that
one boolean — Apple's own ``RequireSuccess`` key, read with
``xpc_dictionary_get_bool`` — locally, on the images this recipe builds: the
task still runs and still fails, nothing answers in its place, and no other
boot task, AMFI or Sandbox is touched.

``launchd`` embeds its boot-task table as an XML property list in the
``__TEXT,__config`` Mach-O section; in a fat binary both slices carry the same
entry.  That section has a fixed size, so the edit keeps the byte length
exactly: ``<true/>`` becomes ``<false/>`` (+1 byte) and the line loses one tab
of indentation, leaving ``\t\t<false/>``.  ``state`` is what the image's
fingerprint reads: ``required``, ``neutralised`` or ``absent``.

To reverse: build the image again without ``--neutralise-endpointsecurity``
(the default — the one switch of ADR 0015), which leaves Apple's bytes as
shipped and writes no marker; byte-wise, the inverse edit (``<false/>`` back to
``<true/>`` plus the tab) restores the original exactly.  Nothing here parses
Mach-O: the whole file's bytes are searched, fat or thin.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from collections.abc import Callable
from pathlib import Path

ES_TASK = "EndpointSecurity"

_KEY = f"<key>{ES_TASK}</key>".encode()
_OPEN = b"<dict>"
_CLOSE = b"</dict>"
# The RequireSuccess pair inside the EndpointSecurity dict, and its false form:
# same length, one tab less on the <false/> line, because __config is fixed-size.
_TRUE_PAIR = b"\t\t\t<key>RequireSuccess</key>\n\t\t\t<true/>"
_FALSE_PAIR = b"\t\t\t<key>RequireSuccess</key>\n\t\t<false/>"


class NeutraliseError(Exception):
    """The edit cannot be made (or was already made); nothing was written."""


def _dict_span(data: bytes, open_at: int) -> tuple[int, int]:
    """The span of the ``<dict>`` opening at ``open_at``, to its matching ``</dict>``."""
    depth = 1
    position = open_at + len(_OPEN)
    while depth > 0:
        next_open = data.find(_OPEN, position)
        next_close = data.find(_CLOSE, position)
        if next_close == -1:
            return open_at, len(data)  # unclosed: the rest of the bytes
        if 0 <= next_open < next_close:
            depth += 1
            position = next_open + len(_OPEN)
        else:
            depth -= 1
            position = next_close + len(_CLOSE)
    return open_at, position


def _task_spans(data: bytes) -> tuple[int, list[tuple[int, int]]]:
    """How many ``<key>EndpointSecurity</key>`` the bytes hold, and each one's dict span."""
    keys = 0
    spans: list[tuple[int, int]] = []
    position = 0
    while (key_at := data.find(_KEY, position)) >= 0:
        keys += 1
        position = key_at + len(_KEY)
        open_at = data.find(_OPEN, key_at)
        if open_at != -1:
            spans.append(_dict_span(data, open_at))
    return keys, spans


def neutralise_config(data: bytes) -> tuple[bytes, int]:
    """Flip every ``RequireSuccess`` true of the EndpointSecurity dict to false.

    Returns the new bytes — always the same length as ``data`` — and how many
    pairs were replaced.  Raises ``NeutraliseError`` when there is no
    EndpointSecurity entry, when its dict carries no ``RequireSuccess`` at
    all, or when it is already neutralised.
    """
    keys, spans = _task_spans(data)
    if keys == 0:
        raise NeutraliseError(f"no <key>{ES_TASK}</key> boot task in these bytes")
    replacements: list[tuple[int, int]] = []
    neutralised = 0
    without = 0
    for start, end in spans:
        if data.find(_TRUE_PAIR, start, end) >= 0:
            position = start
            while (hit := data.find(_TRUE_PAIR, position, end)) >= 0:
                replacements.append((hit, hit + len(_TRUE_PAIR)))
                position = hit + 1
        elif data.find(_FALSE_PAIR, start, end) >= 0:
            neutralised += 1
        else:
            without += 1
    if not replacements:
        if neutralised:
            raise NeutraliseError(
                f"the {ES_TASK} boot task is already neutralised (RequireSuccess=false)"
            )
        if without:
            raise NeutraliseError(f"the {ES_TASK} boot task's dict has no RequireSuccess key")
        raise NeutraliseError(f"no <key>{ES_TASK}</key> boot task in these bytes")
    edited = bytearray(data)
    for start, end in replacements:
        edited[start:end] = _FALSE_PAIR
    result = bytes(edited)
    assert len(result) == len(data), "the __config section is fixed-size"
    return result, len(replacements)


def state(data: bytes) -> str:
    """The fingerprint's reading of these bytes: required, neutralised or absent."""
    keys, spans = _task_spans(data)
    if keys == 0:
        return "absent"
    for start, end in spans:
        if data.find(_TRUE_PAIR, start, end) >= 0:
            return "required"
    for start, end in spans:
        if data.find(_FALSE_PAIR, start, end) >= 0:
            return "neutralised"
    return "absent"


# What a re-signature keeps of the signature it replaces.  Apple's programs carry entitlements
# (notifyd's com.apple.private.xpc.launchd.ios-system-session, xpcproxy's spawn rights...), which
# launchd and the daemons read from the signature blob; an ad hoc signature written without
# them leaves every one of those checks to fail.  The identifier is the bundle identifier launchd
# compares a boot task's with (com.apple.<name>).  The flags are NOT preserved: Apple's programs are
# signed with enforcement flags (kill, hard), and the pages of our rewritten dyld cache do not match
# the hashes of any signature, so a process that kept them is killed on its first invalid page
# (CS_KILLED, namespace 3 subcode 2: endpointsecurityd in the first boot with them).
PRESERVED_METADATA = "entitlements,identifier"


def codesign_argv(path: Path) -> list[str]:
    """The command that signs ``path`` ad hoc and keeps what Apple's signature said about it."""
    return ["codesign", "-f", "-s", "-", f"--preserve-metadata={PRESERVED_METADATA}", str(path)]


def codesign_adhoc(path: Path) -> None:
    """Re-sign ``path`` ad hoc, the way the recipe signs every rewritten binary."""
    result = subprocess.run(codesign_argv(path), check=False, capture_output=True, text=True)
    if result.returncode != 0:
        raise NeutraliseError(
            f"{' '.join(codesign_argv(path))}: exit {result.returncode}: {result.stderr.strip()}"
        )


def apply_to_launchd(path: Path, resign: Callable[[Path], object] = codesign_adhoc) -> int:
    """Neutralise the EndpointSecurity boot task in ``path``, in place, then re-sign.

    The file keeps its mode.  ``resign`` runs after the write, so a failed
    signature is reported on the edited file; it is injectable for tests.
    Returns the number of replacements (one per Mach-O slice).
    """
    data = path.read_bytes()
    edited, count = neutralise_config(data)
    mode = path.stat().st_mode
    path.write_bytes(edited)
    os.chmod(path, mode)
    resign(path)
    return count


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="tools.rootimage.neutralise",
        description="Neutralise the EndpointSecurity boot task of a launchd binary (ADR 0015).",
    )
    parser.add_argument("launchd", type=Path, help="the launchd binary whose __config is edited")
    parser.add_argument(
        "--check",
        action="store_true",
        help="only print the state: exit 0 neutralised, 1 required, 2 absent",
    )
    parser.add_argument(
        "--no-resign", action="store_true", help="edit without re-signing afterwards"
    )
    args = parser.parse_args(argv)
    try:
        data = args.launchd.read_bytes()
    except OSError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    if args.check:
        reading = state(data)
        print(reading)
        return {"neutralised": 0, "required": 1}.get(reading, 2)

    def no_resign(path: Path) -> None:
        return None

    resign: Callable[[Path], object] = no_resign if args.no_resign else codesign_adhoc
    try:
        count = apply_to_launchd(args.launchd, resign=resign)
    except NeutraliseError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    print(
        f"neutralised: {ES_TASK} boot task RequireSuccess=false in {args.launchd} "
        f"({count} occurrence(s))"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
