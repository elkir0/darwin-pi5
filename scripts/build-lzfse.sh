#!/usr/bin/env bash
# Build Apple's LZFSE decoder for the computers that have none: Linux and Windows, where the
# installer opens macOS's restore image without a Mac (tools/installer/lzfse.py).
#
#   scripts/build-lzfse.sh [OUT]     default: build/lzfse
#
# The sources are those of https://github.com/lzfse/lzfse (BSD-3-Clause, Apple Inc.), at one commit.
# Zig is the compiler, for it links for the three systems from here; nothing else is needed. With
# DTV_LZFSE_MAC=1 it is built for this Mac too: the tests then run the same code as Linux does.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:-$ROOT/build/lzfse}"
COMMIT=e634ca58b4821d9f3d560cdc6df5dec02ffc93fd
SOURCE="$ROOT/third_party/lzfse"

if [ ! -d "$SOURCE/.git" ]; then
    git clone --quiet https://github.com/lzfse/lzfse "$SOURCE"
fi
git -C "$SOURCE" -c advice.detachedHead=false checkout --quiet "$COMMIT"
[ -z "$(git -C "$SOURCE" status --porcelain)" ] || { echo "error: $SOURCE was changed" >&2; exit 1; }

FILES=()
for name in lzfse_decode lzfse_decode_base lzfse_fse lzvn_decode_base; do FILES+=("src/$name.c"); done

build() { # target, folder, file
    mkdir -p "$OUT/$2"
    # -ffile-prefix-map, --strip-all: no path of this computer in what is given to others
    (cd "$SOURCE" && zig cc -target "$1" -mcpu=baseline -O2 -std=c99 -shared -fPIC -fvisibility=default \
        -ffile-prefix-map="$SOURCE"=lzfse -Wl,--strip-all -o "$OUT/$2/$3" "${FILES[@]}")
    rm -f "$OUT/$2"/*.pdb "$OUT/$2"/*.lib
    echo "==> $OUT/$2/$3 ($(wc -c <"$OUT/$2/$3" | tr -d ' ') bytes)"
}

build x86_64-linux-gnu.2.17 linux-x86_64 liblzfse.so
build aarch64-linux-gnu.2.17 linux-aarch64 liblzfse.so
build x86_64-windows-gnu windows-x86_64 liblzfse.dll
if [ "${DTV_LZFSE_MAC:-0}" = 1 ]; then
    mkdir -p "$OUT-mac"  # beside: the kit takes nothing that its list does not name
    (cd "$SOURCE" && xcrun clang -O2 -std=c99 -dynamiclib -o "$OUT-mac/liblzfse.dylib" "${FILES[@]}")
fi
cp "$SOURCE/LICENSE" "$OUT/LZFSE.txt"
