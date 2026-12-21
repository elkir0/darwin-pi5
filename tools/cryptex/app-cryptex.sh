#!/usr/bin/env bash
# app-cryptex.sh — extract the macOS App cryptex (Safari) from an IPSW into a cpio archive.
#
# Usage:
#   tools/cryptex/app-cryptex.sh IPSW OUT_DIR
#   tools/cryptex/app-cryptex.sh --manifest-only IPSW
set -euo pipefail

usage() {
	echo "usage: $0 IPSW OUT_DIR" >&2
	echo "       $0 --manifest-only IPSW" >&2
	exit 2
}

manifest_lookup() {
	python3 - "$1" <<'PY'
import plistlib
import sys
import zipfile

path = sys.argv[1]
try:
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as zf:
            raw = zf.read("BuildManifest.plist")
    else:
        with open(path, "rb") as fh:
            raw = fh.read()
    manifest = plistlib.loads(raw)
except (OSError, KeyError, zipfile.BadZipFile, plistlib.InvalidFileException) as exc:
    sys.exit(f"app-cryptex: cannot read BuildManifest.plist from {path}: {exc}")

try:
    entry = manifest["BuildIdentities"][0]["Manifest"]["Cryptex1,AppOS"]
    member = entry["Info"]["Path"]
    digest = entry["Digest"]
except (KeyError, IndexError, TypeError):
    sys.exit("app-cryptex: BuildManifest.plist lacks BuildIdentities[0].Manifest['Cryptex1,AppOS']")

if not isinstance(member, str) or not member or not isinstance(digest, (bytes, bytearray)):
    sys.exit("app-cryptex: invalid Cryptex1,AppOS entry in BuildManifest.plist")

print(f"{member} {digest.hex()}")
PY
}

[ $# -eq 2 ] || usage

if [ "$1" = "--manifest-only" ]; then
	ipsw=$2
	[ -f "$ipsw" ] || { echo "app-cryptex: not a file: $ipsw" >&2; exit 1; }
	manifest_lookup "$ipsw"
	exit 0
fi

case "$1" in
-*) usage ;;
esac

ipsw=$1
out=$2
[ -f "$ipsw" ] || { echo "app-cryptex: not a file: $ipsw" >&2; exit 1; }

line=$(manifest_lookup "$ipsw")
read -r member _digest <<< "$line"

work=$(mktemp -d)
mnt="$work/mnt"
mounted=0
cleanup() {
	if [ "$mounted" -eq 1 ]; then
		hdiutil detach "$mnt" >/dev/null 2>&1 || hdiutil detach -force "$mnt" >/dev/null 2>&1 || true
	fi
	rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

img="$work/$(basename "$member")"
if ! unzip -q -j "$ipsw" "$member" -d "$work" 2>/dev/null || [ ! -f "$img" ]; then
	echo "app-cryptex: member '$member' not found in $ipsw" >&2
	exit 1
fi

ftype=$(file -b "$img")
case "$ftype" in
*"Apple File System"*) ;;
*)
	echo "app-cryptex: '$member' is not a raw APFS image ($ftype)" >&2
	exit 1
	;;
esac

mkdir -p "$out" "$mnt"
mounted=1
hdiutil attach -readonly -nobrowse -mountpoint "$mnt" "$img" >/dev/null
rm -f "$out/app.cpgz"
ditto -c "$mnt" "$out/app.cpgz"
hdiutil detach "$mnt" >/dev/null
mounted=0

count=$(cpio -it < "$out/app.cpgz" 2>/dev/null | grep -Ev '(^|/)\._' | sort -u | wc -l | tr -d ' ')
printf '%s\n' "$count" > "$out/app.count"
(cd "$out" && shasum -a 256 app.cpgz) > "$out/app.sha256"
echo "app-cryptex: wrote $out/app.cpgz ($count entries)"
