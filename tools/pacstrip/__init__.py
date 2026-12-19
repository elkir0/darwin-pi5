"""Static arm64e -> arm64 rewriter for Mach-O files (mission M0).

Rewrites pointer-authentication (PAC) instructions of an arm64e slice to their
non-PAC equivalents on a core without FEAT_PAuth (Cortex-A76), four bytes for
four bytes, inside the Mach-O instruction sections only.  The encodings were
validated against the host clang's integrated assembler (arm64e target) and the
counts against ``otool -tv`` on the reference binaries; see
``docs/research/2026-12-10-m0-first-attempt.md``.

No Apple binary enters this repository: the tool reads and writes files given
on the command line, and the tests use synthetic fixtures only.
"""

from tools.pacstrip.rewrite import (
    Category,
    MachOError,
    RewriteResult,
    Section,
    classify_word,
    rewrite_macho,
    rewrite_word,
)

__all__ = [
    "Category",
    "MachOError",
    "RewriteResult",
    "Section",
    "classify_word",
    "rewrite_macho",
    "rewrite_word",
]
