#!/usr/bin/env bash
# build-companion.sh [--core-only]: builds Pi Companion's helper, launchd job and app bundle
# into build/companion/ (arm64, macOS 14.0+, ad hoc signature).
# SPDX-License-Identifier: MIT
set -euo pipefail

core_only=0
while [[ $# -gt 0 ]]; do
	case "$1" in
	--core-only)
		core_only=1
		shift
		;;
	*)
		echo "usage: $0 [--core-only]" >&2
		exit 2
		;;
	esac
done

cd "$(dirname "$0")/.."
SRC="tools/companion"
OUT="build/companion"
mkdir -p "$OUT"

shopt -s nullglob
CORE_FILES=("$SRC"/Sources/Core/*.swift)
HELPER_FILES=("$SRC"/Sources/Helper/*.swift)

if [[ ${#CORE_FILES[@]} -eq 0 ]]; then
	echo "build-companion: no Core Swift sources in $SRC/Sources/Core" >&2
	exit 1
fi
if [[ ${#HELPER_FILES[@]} -eq 0 ]]; then
	echo "build-companion: no Helper Swift sources in $SRC/Sources/Helper" >&2
	exit 1
fi

xcrun swiftc -O -target arm64-apple-macos14.0 \
	"${CORE_FILES[@]}" "${HELPER_FILES[@]}" \
	-o "$OUT/dtv-companion-helper"
codesign --force --sign - --options runtime --timestamp=none "$OUT/dtv-companion-helper"
cp "$SRC/org.darwin-pi5.companion.plist" "$OUT/org.darwin-pi5.companion.plist"
echo "built $OUT/dtv-companion-helper"

if [[ $core_only -eq 0 && -d "$SRC/Sources/App" ]]; then
	APP_FILES=("$SRC"/Sources/App/*.swift)
	if [[ ${#APP_FILES[@]} -eq 0 ]]; then
		echo "build-companion: no App Swift sources in $SRC/Sources/App" >&2
		exit 1
	fi
	APP="$OUT/Pi Companion.app"
	rm -rf "$APP"
	mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

	app_flags=()
	if [[ ! -f "$SRC/Sources/App/main.swift" ]]; then
		app_flags+=(-parse-as-library)
	fi

	xcrun swiftc -O -target arm64-apple-macos14.0 "${app_flags[@]}" \
		"${CORE_FILES[@]}" "${APP_FILES[@]}" \
		-o "$APP/Contents/MacOS/PiCompanion"
	cp "$SRC/Info.plist" "$APP/Contents/Info.plist"

	for lproj in "$SRC"/Resources/*.lproj; do
		cp -R "$lproj" "$APP/Contents/Resources/"
	done

	if [[ -f "$SRC/Resources/AppIcon.icns" ]]; then
		cp "$SRC/Resources/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
	elif [[ -f "$SRC/AppIcon.icns" ]]; then
		cp "$SRC/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"
	fi

	# the entitlement lets the button "Restart" speak to loginwindow under the hardened runtime
	codesign --force --sign - --options runtime --timestamp=none \
		--entitlements "$SRC/PiCompanion.entitlements" "$APP"
	echo "built $APP"
fi
