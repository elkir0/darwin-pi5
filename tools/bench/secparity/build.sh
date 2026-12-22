#!/bin/sh
# build.sh OUTDIR — build the secparity bench into OUTDIR.
#
# Builds secparity.c six ways (linker signature only, ad-hoc, hardened runtime,
# unsigned, one byte tampered after signing, last 64 signature bytes zeroed) plus
# probe.dylib, and copies secparity.sh next to them, so OUTDIR is self-contained:
# copy it to a Mac or to the guest and run secparity.sh there.  Nothing is
# installed and nothing outside OUTDIR is written.
#
# SPDX-License-Identifier: MIT
set -eu

if [ $# -ne 1 ]; then
	echo "usage: build.sh OUTDIR" >&2
	exit 2
fi
out=$1
dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
src=$dir/secparity.c

cc() {
	xcrun clang -arch arm64 -mmacosx-version-min=13.0 -Wall -Wextra -Werror -O2 "$@"
}

mkdir -p "$out"

# sp-linker: what the linker produces on its own (its own ad-hoc signature).
cc -o "$out/sp-linker" "$src" -lsandbox

cp "$out/sp-linker" "$out/sp-adhoc"
codesign -s - -f "$out/sp-adhoc" >/dev/null

cp "$out/sp-linker" "$out/sp-hardened"
codesign -s - -f -o runtime "$out/sp-hardened" >/dev/null

cp "$out/sp-linker" "$out/sp-unsigned"
codesign --remove-signature "$out/sp-unsigned" >/dev/null

# sp-tampered: one byte of the hello literal (in __TEXT) changed after signing.
# sp-truncated: the last 64 bytes, inside the signature, zeroed.
cp "$out/sp-adhoc" "$out/sp-tampered"
cp "$out/sp-adhoc" "$out/sp-truncated"
python3 - "$out/sp-tampered" "$out/sp-truncated" <<'EOF'
import subprocess
import sys

tampered, truncated = sys.argv[1], sys.argv[2]

with open(tampered, "rb") as f:
    data = f.read()
needle = b"hello\x00"
count = data.count(needle)
if count != 1:
    sys.exit(f"build.sh: expected exactly one hello literal in the binary, found {count}")
offset = data.find(needle)
with open(tampered, "r+b") as f:
    f.seek(offset)
    f.write(bytes([data[offset] ^ 0x02]))

with open(truncated, "r+b") as f:
    f.seek(-64, 2)
    f.write(b"\x00" * 64)

for path in (tampered, truncated):
    if subprocess.run(["codesign", "-v", path], capture_output=True).returncode == 0:
        sys.exit(f"build.sh: {path} still verifies; the edit did not invalidate the signature")
EOF

for b in sp-linker sp-adhoc sp-hardened; do
	if ! codesign -v "$out/$b" >/dev/null 2>&1; then
		echo "build.sh: $b does not verify" >&2
		exit 1
	fi
done
if codesign -v "$out/sp-unsigned" >/dev/null 2>&1; then
	echo "build.sh: sp-unsigned still verifies" >&2
	exit 1
fi

# probe.dylib: the same source with -DSECPARITY_PROBE_DYLIB (constructor only).
cc -dynamiclib -DSECPARITY_PROBE_DYLIB -o "$out/probe.dylib" "$src"
codesign -s - -f "$out/probe.dylib" >/dev/null

cp "$dir/secparity.sh" "$out/secparity.sh"
echo "build.sh: built the secparity bench in $out"
