#!/usr/bin/env bash
# build.sh OUT: build the lab probe dtv-csprobe for the macOS 27 guest (arm64, no pointer authentication),
# signed ad hoc, as an --extra directory of scripts/mkroot-macos.sh: OUT/usr/local/bin/dtv-csprobe.
# Its guest path is in ../paths.txt; dtv-logread runs it.
set -euo pipefail

out=${1:?usage: build.sh OUT}
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p "$out/usr/local/bin"
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=27.0 -O2 -Wall -Wextra -Werror \
    -o "$out/usr/local/bin/dtv-csprobe" "$here/dtv-csprobe.c"
codesign -f -s - "$out/usr/local/bin/dtv-csprobe"
echo "$out/usr/local/bin/dtv-csprobe"
