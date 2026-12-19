#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${1:-$ROOT/build/bcm2712-rpi-5-b.dtb}"
# Pinned to a commit of raspberrypi/firmware: the file on "master" changes with
# every kernel release, which silently breaks the blob check below.
# d38af811 is the 6.18.66 firmware (the DTB was last changed 2026-12-02).
FIRMWARE_COMMIT="d38af811ee125d19492fc0666a29477619b2bc07"
URL="https://raw.githubusercontent.com/raspberrypi/firmware/$FIRMWARE_COMMIT/boot/bcm2712-rpi-5-b.dtb"
EXPECTED_BLOB="8a2e69fd91eb54b5f742a4e0fef22975812cf37f"

mkdir -p "$(dirname "$OUT")"
tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT

curl -fsSL "$URL" -o "$tmp"
got="$(git hash-object "$tmp")"
if [ "$got" != "$EXPECTED_BLOB" ]; then
    echo "error: DTB blob mismatch: $got != $EXPECTED_BLOB" >&2
    exit 1
fi
mv "$tmp" "$OUT"
trap - EXIT
size="$(wc -c <"$OUT" | tr -d ' ')"
echo "==> $OUT ($size bytes, blob $got)"
