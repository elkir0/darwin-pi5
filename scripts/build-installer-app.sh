#!/usr/bin/env bash
# build-installer-app.sh [--kit DIR] [--python DIR] [--ui-only DIR]: builds "darwin-pi5 Installer.app"
# into build/installer-app/ (arm64, macOS 14.0+, ad hoc signature): the shell of tools/window/mac, the
# window of tools/window/ui with its words made into words.js (a page of file:// cannot fetch a file),
# the icon drawn by tools/window/icon, and the kit and a Python when they are given.
# --ui-only DIR writes the window alone, with its demo, into DIR: to see it in a browser.
# SPDX-License-Identifier: MIT
set -euo pipefail

usage() {
	echo "usage: $0 [--kit DIR] [--python DIR] [--ui-only DIR]" >&2
	exit 2
}

kit=""
python=""
ui_only=""
while [[ $# -gt 0 ]]; do
	case "$1" in
		--kit)
			[[ $# -ge 2 ]] || usage
			kit=$2
			shift 2
			;;
		--python)
			[[ $# -ge 2 ]] || usage
			python=$2
			shift 2
			;;
		--ui-only)
			[[ $# -ge 2 ]] || usage
			ui_only=$2
			shift 2
			;;
		*)
			usage
			;;
	esac
done

cd "$(dirname "$0")/.."
SRC="tools/window"
UI="$SRC/ui"
NAME="darwin-pi5 Installer"
EXECUTABLE="darwin-pi5-installer"
OUT="build/installer-app"
APP="$OUT/$NAME.app"

shopt -s nullglob

# words.js: the words of every language of ui/words, in one file that a page of file:// can read.
# JSON is part of JavaScript: the files are put side by side, nothing is read or written otherwise.
words_js() {
	local out=$1
	{
		echo -n "window.WORDS = {"
		local first=1 file
		for file in "$UI"/words/*.json; do
			[[ $first -eq 0 ]] && echo -n ","
			first=0
			echo -n "\"$(basename "$file" .json)\":"
			cat "$file"
		done
		echo "};"
	} >"$out"
}

# The window: its page, its style, its scripts. `demo.js` stays out of the application.
copy_ui() {
	local dest=$1 with_demo=$2 file name
	mkdir -p "$dest"
	for file in "$UI"/*.html "$UI"/*.css "$UI"/*.js; do
		name=$(basename "$file")
		[[ $name == demo.js && $with_demo -eq 0 ]] && continue
		[[ $name == words.js ]] && continue # made here, never from the sources
		cp "$file" "$dest/"
	done
	words_js "$dest/words.js"
}

if [[ -n $ui_only ]]; then
	copy_ui "$ui_only" 1
	echo "the window is in $ui_only/index.html?demo (add &step=4, &lang=fr, or ?demo=fail-write)"
	exit 0
fi

if [[ -n $kit && ! -f $kit/darwin-pi5-install ]]; then
	echo "build-installer-app: $kit is not a kit: darwin-pi5-install is not there" >&2
	exit 1
fi
if [[ -n $python && ! -e $python ]]; then
	echo "build-installer-app: $python is not there" >&2
	exit 1
fi

# The version of the kit, as the bundle wants it: numbers alone, and the whole text beside.
version=$(sed -n 's/^version = "\([^"]*\)"$/\1/p' pyproject.toml | head -n 1)
if [[ -z $version ]]; then
	echo "build-installer-app: no version in pyproject.toml" >&2
	exit 1
fi
short=${version%%[a-z]*}
rest=${version#"$short"}
case $rest in
	"") full=$short ;;
	b*) full="$short-beta.${rest#b}" ;;
	a*) full="$short-alpha.${rest#a}" ;;
	rc*) full="$short-rc.${rest#rc}" ;;
	*) full="$short-$rest" ;;
esac
build=${rest#[a-z]}
build=${build:-1}

mkdir -p "$OUT"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

xcrun swiftc -O -target arm64-apple-macos14.0 -parse-as-library \
	"$SRC"/mac/*.swift -o "$APP/Contents/MacOS/$EXECUTABLE"

cp "$SRC/Info.plist" "$APP/Contents/Info.plist"
plutil -replace CFBundleShortVersionString -string "$short" "$APP/Contents/Info.plist"
plutil -replace CFBundleVersion -string "$build" "$APP/Contents/Info.plist"
plutil -replace DPInstallerVersion -string "$full" "$APP/Contents/Info.plist"

xcrun swift "$SRC/icon/make-icon.swift" "$APP/Contents/Resources/AppIcon.icns"

copy_ui "$APP/Contents/Resources/ui" 0
# The shell reads its own words (its menus, its question) from the same files as the window.
mkdir -p "$APP/Contents/Resources/ui/words"
cp "$UI"/words/*.json "$APP/Contents/Resources/ui/words/"

if [[ -n $kit ]]; then
	cp -R "$kit" "$APP/Contents/Resources/kit"
fi
if [[ -n $python ]]; then
	cp -R "$python" "$APP/Contents/Resources/python"
fi

codesign --force --sign - --options runtime --timestamp=none "$APP"
echo "built $APP"
