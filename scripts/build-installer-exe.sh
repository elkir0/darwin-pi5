#!/usr/bin/env bash
# build-installer-exe.sh [--kit DIR] [--python DIR] [--packages DIR] [--test]: builds the ZIP of
# "darwin-pi5 Installer" for Windows 10 (1903 or later) and Windows 11, into build/installer-exe/:
# darwin-pi5-Installer-windows.zip and its .sha256. A person takes everything out of the ZIP and
# opens the program by a double click.
#
# It is the shell of tools/window/windows (C#, .NET Framework 4.8, Windows Forms, WebView2), built
# by the dotnet SDK from the two packages of --packages (build/nuget by default): nothing is
# downloaded. With it go the window of tools/window/ui (without its demo), and the kit and a
# Python for Windows (scripts/app-python.py --system windows) when they are given.
#
# --test makes a build for a window under test: DTV_INSTALLER_ENGINE is read there, and only
# there. Such a build is never given to a user: the program runs as administrator.
#
# SPDX-License-Identifier: MIT
set -euo pipefail

usage() {
	echo "usage: $0 [--kit DIR] [--python DIR] [--packages DIR] [--test]" >&2
	exit 2
}

kit=""
python=""
packages=""
test=0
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
		--packages)
			[[ $# -ge 2 ]] || usage
			packages=$2
			shift 2
			;;
		--test)
			test=1
			shift
			;;
		*)
			usage
			;;
	esac
done

cd "$(dirname "$0")/.."
SRC="tools/window"
WIN="$SRC/windows"
UI="$SRC/ui"
NAME="darwin-pi5 Installer"
OUT="build/installer-exe"
WORK="$OUT/work"
STAGE="$WORK/stage"
ZIP="$OUT/darwin-pi5-Installer-windows.zip"
[[ $test -eq 1 ]] && ZIP="$OUT/darwin-pi5-Installer-windows-test.zip"
PACKAGES=${packages:-build/nuget}
WEBVIEW2="microsoft.web.webview2.1.0.4443.33.nupkg"
REFERENCE="microsoft.netframework.referenceassemblies.net48.1.0.3.nupkg"

fail() {
	echo "build-installer-exe: $*" >&2
	exit 1
}

[[ -f $PACKAGES/$WEBVIEW2 ]] || fail "$PACKAGES has not $WEBVIEW2"
[[ -f $PACKAGES/$REFERENCE ]] || fail "$PACKAGES has not $REFERENCE"
command -v dotnet >/dev/null || fail "dotnet is not here: the dotnet SDK builds the shell"
command -v unzip >/dev/null || fail "unzip is not here: the packages are opened with it"
if [[ -n $kit && ! -f $kit/darwin-pi5-install ]]; then
	fail "$kit is not a kit: darwin-pi5-install is not there"
fi
if [[ -n $python && ! -f $python/python.exe ]]; then
	fail "$python is not a Python for Windows: python.exe is not there"
fi

# The version of the kit, as the program says it: numbers alone, and the whole text beside.
version=$(sed -n 's/^version = "\([^"]*\)"$/\1/p' pyproject.toml | head -n 1)
[[ -n $version ]] || fail "no version in pyproject.toml"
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

# A build that fails leaves no ZIP: an old one would be taken for the new.
rm -rf "$WORK" "$ZIP" "$ZIP.sha256"
mkdir -p "$WORK/src" "$WORK/reference" "$STAGE/$NAME/app/lib" "$STAGE/$NAME/app/ui" "$STAGE/$NAME/app/licences"

# ---- the shell ------------------------------------------------------------------------------
# The sources are copied to the build: the files the SDK writes stay out of the tree of the
# sources. The reference assemblies of .NET Framework 4.8 are taken from their package and opened
# under build/: the project is told where (their folder is the one that holds .NETFramework/).
cp "$WIN"/* "$WORK/src/"
unzip -q "$PACKAGES/$REFERENCE" 'build/.NETFramework/*' -d "$WORK/reference"
[[ -d $WORK/reference/build/.NETFramework/v4.8 ]] || fail "$REFERENCE has not the reference assemblies of .NET Framework 4.8"
here=$PWD
# nuget.config has one source, the folder of the packages, and reads it from the environment: an
# absolute path, since a relative one would be read against the folder of that file.
[[ -d $PACKAGES ]] || fail "$PACKAGES is not a folder"
DARWIN_PI5_PACKAGES=$(cd "$PACKAGES" && pwd)
export DARWIN_PI5_PACKAGES
defines=""
[[ $test -eq 1 ]] && defines="-p:DefineConstants=WITH_FAKE_ENGINE"
dotnet restore "$WORK/src/DarwinPi5Installer.csproj" --packages "$WORK/packages" >/dev/null
dotnet build "$WORK/src/DarwinPi5Installer.csproj" --no-restore -c:Release \
	"-p:ReferenceAssemblies=$here/$WORK/reference/build/" \
	"-p:Version=$full" "-p:FileVersion=$short.$build" $defines -o "$WORK/built" >/dev/null
cp "$WORK/built/$NAME.exe" "$WORK/built/$NAME.exe.config" "$STAGE/$NAME/"

# ---- WebView2: the two libraries that are managed, and the loader, 64 bits ----------------
unzip -q -j "$PACKAGES/$WEBVIEW2" \
	'lib/net462/Microsoft.Web.WebView2.Core.dll' \
	'lib/net462/Microsoft.Web.WebView2.WinForms.dll' \
	'runtimes/win-x64/native/WebView2Loader.dll' \
	-d "$STAGE/$NAME/app/lib"
unzip -q -p "$PACKAGES/$WEBVIEW2" LICENSE.txt >"$STAGE/$NAME/app/licences/WEBVIEW2.txt"

# ---- the window: its page, its style, its scripts, its words ----------------------------------
WORDS="scripts/installer-words.sh" # the maker of words.js, shared with the build of the Mac
shopt -s nullglob
for file in "$UI"/*.html "$UI"/*.css "$UI"/*.js; do
	name=$(basename "$file")
	[[ $name == demo.js || $name == words.js ]] && continue # never from the sources
	cp "$file" "$STAGE/$NAME/app/ui/"
done
bash "$WORDS" "$UI" "$STAGE/$NAME/app/ui/words.js"
# The shell reads its own words (its question before the end) from the same files as the window.
mkdir -p "$STAGE/$NAME/app/ui/words"
cp "$UI"/words/*.json "$STAGE/$NAME/app/ui/words/"
cp "$SRC/licences/PYTHON-WINDOWS.txt" "$STAGE/$NAME/app/licences/PYTHON.txt"

# ---- the kit and the Python -------------------------------------------------------------------
if [[ -n $kit ]]; then
	cp -R "$kit" "$STAGE/$NAME/app/kit"
fi
if [[ -n $python ]]; then
	cp -R "$python" "$STAGE/$NAME/app/python"
	# Its licences are in app/licences, with the others: here they would be there twice.
	rm -f "$STAGE/$NAME/app/python/LICENCES.txt"
fi

# ---- the ZIP -----------------------------------------------------------------------------------
python3 scripts/pack-installer-exe.py "$STAGE" "$WIN/read-me.txt" "$ZIP"
