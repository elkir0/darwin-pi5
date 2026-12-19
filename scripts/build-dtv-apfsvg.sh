#!/usr/bin/env bash
# build-dtv-apfsvg.sh — build tools/apfsvg/dtv-apfsvg.c for arm64 and sign it ad hoc.
#
# The tool is copied into a macOS 27 arm64 guest and run as root there; the host builds it for the
# same ABI with `clang -arch arm64`.  No IOKit header is needed: the source opens IOKit.framework
# with dlopen.
#
#   scripts/build-dtv-apfsvg.sh [--out PATH]
#
# PATH defaults to ~/dev/darwintv-apple/macos27/work/mission-apfs/bin/dtv-apfsvg.  A path under the
# repository is refused: a compiled binary never enters it (AGENTS.md).
#
# Prints the path, the size, `file` and `codesign -dvv` of the binary.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE="$ROOT/tools/apfsvg/dtv-apfsvg.c"
DEFAULT_OUT="$HOME/dev/darwintv-apple/macos27/work/mission-apfs/bin/dtv-apfsvg"
OUT="$DEFAULT_OUT"

usage() {
    cat <<EOF
usage: scripts/build-dtv-apfsvg.sh [--out PATH]

  --out PATH   where to write the binary
               (default: $DEFAULT_OUT)
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --out)
            [ "$#" -ge 2 ] || {
                echo "error: --out needs a path" >&2
                exit 2
            }
            OUT="$2"
            shift 2
            ;;
        -h | --help)
            usage
            exit 0
            ;;
        *)
            echo "error: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

[ -f "$SOURCE" ] || {
    echo "error: no source: $SOURCE" >&2
    exit 1
}
for tool in clang codesign file; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "error: $tool not found" >&2
        exit 1
    }
done

[ ! -d "$OUT" ] || {
    echo "error: --out names a directory: $OUT" >&2
    exit 2
}
mkdir -p "$(dirname "$OUT")"
# The real path, so that a --out under the repository is caught through a symbolic link too.
OUT="$(cd "$(dirname "$OUT")" && pwd -P)/$(basename "$OUT")"
ROOT_REAL="$(cd "$ROOT" && pwd -P)"
case "$OUT" in
    "$ROOT_REAL"/*)
        echo "error: refusing a --out under the repository: $OUT" >&2
        echo "       the binary is built into the lab, e.g. $DEFAULT_OUT" >&2
        exit 2
        ;;
esac

# The warning flags the repository builds its C with (AGENTS.md).
clang -arch arm64 -O2 -Wall -Wextra -Werror -o "$OUT" "$SOURCE"
# Ad hoc: the guest's TrustCache can then carry the CDHash, as the upstream tool is used.
codesign -s - -f "$OUT"

echo "== binary: $OUT"
echo "== size: $(stat -f%z "$OUT") bytes"
echo "== file: $(file -b "$OUT")"
echo "== codesign -dvv:"
codesign -dvv "$OUT" 2>&1
