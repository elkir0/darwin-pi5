#!/usr/bin/env bash
# build-board-types.sh: DtvTypes.bundle, the picture of the board in "About This Mac", in build/board-types/.
# The installer puts it beside Apple's own (CoreTypes.bundle/Contents/Library, on the Data volume).
# SPDX-License-Identifier: MIT
set -euo pipefail

cd "$(dirname "$0")/.."
SRC="tools/board-types"
BUNDLE="build/board-types/DtvTypes.bundle"

rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/Resources"
plutil -lint -s "$SRC/Info.plist"
cp "$SRC/Info.plist" "$BUNDLE/Contents/Info.plist"
xcrun swift "$SRC/make-icon.swift" "$BUNDLE/Contents/Resources/Board.icns"
echo "built $BUNDLE"
