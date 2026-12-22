#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Project Malum contributors
# Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465, and derived from
# tools/audio/null/build.sh.
#
# Build DtvHdmiAudio.driver (the HDMI CoreAudio output device) on macOS.
# Default: arm64e for the Pi 5 into build/audio/.
# --host:  host arch into build/audio-host/ for host harness testing.
set -euo pipefail

HOST_BUILD=0
for arg in "$@"; do
	case "$arg" in
	--host)
		HOST_BUILD=1
		;;
	-h|--help)
		echo "usage: $0 [--host]" >&2
		exit 0
		;;
	*)
		echo "unknown argument: $arg" >&2
		exit 2
		;;
	esac
done

HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../../.." && pwd)"

if [[ "$(uname -s)" != Darwin ]]; then
	echo "DtvHdmiAudio builds on macOS with the command line tools. See tools/audio/hdmi/README.md." >&2
	exit 1
fi

SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun -f clang)"

if [[ "$HOST_BUILD" -eq 1 ]]; then
	OUT="${DTV_AUDIO_OUT_DIR:-$PROJECT/build/audio-host}"
	ARCH_FLAGS=(-arch "$(uname -m)" -mmacosx-version-min=13.0)
else
	OUT="${DTV_AUDIO_OUT_DIR:-$PROJECT/build/audio}"
	# Plain -mcpu=cortex-a76 fails under -arch arm64e ("arm64e LR authentication requires
	# ptrauth"); -mcpu=cortex-a76+pauth matches scripts/build-metal-macos.sh and
	# scripts/build-mesa.sh and avoids Cortex-A76-trapping instructions such as SHA3 EOR3.
	ARCH_FLAGS=(-arch arm64e -mcpu=cortex-a76+pauth -mmacosx-version-min=13.0)
fi

# -I kexts/DtvGraphics: the shared ring header dtv_hdmiaudio_ring.h, the one definition both
# this plug-in and the kernel's feed loop are built against.
# -I tools/audio/common: the one rule both plug-ins share (dtv_audio_choice.h).
CFLAGS=("${ARCH_FLAGS[@]}" -isysroot "$SDK" -std=c11 -O2 -g -Wall -Wextra -Werror -fvisibility=hidden
	-I"$PROJECT/kexts/DtvGraphics" -I"$PROJECT/tools/audio/common")

NAME=DtvHdmiAudio
BUNDLE="$OUT/$NAME.driver"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources" "$OUT/obj"

# The board bundle also carries the IOKit reader of the choice rule
# (tools/audio/common/dtv_audio_choice_iokit.c), which defines dtv_audio_platform_get(); the
# host bundle leaves that symbol undefined (-undefined dynamic_lookup) so the host harness
# provides its own fake platform at dlopen time -- the same monitor code, driven through
# every state without touching the registry.
COMMON="$PROJECT/tools/audio/common"
SOURCES=("$HERE/$NAME.c" "$COMMON/dtv_audio_choice.c")
UNDEFINED=()
if [[ "$HOST_BUILD" -eq 0 ]]; then
	SOURCES+=("$COMMON/dtv_audio_choice_iokit.c")
else
	# The host harness defines dtv_audio_platform_get() itself.
	UNDEFINED=("-Wl,-undefined,dynamic_lookup")
fi

# Compile and link separately so clang doesn't drop a .dSYM inside the bundle.
OBJS=()
for src in "${SOURCES[@]}"; do
	obj="$OUT/obj/$(basename "${src%.c}").o"
	"$CC" "${CFLAGS[@]}" -c "$src" -o "$obj"
	OBJS+=("$obj")
done
"$CC" "${CFLAGS[@]}" -bundle -Wl,-exported_symbol,_${NAME}_Create \
	${UNDEFINED[@]+"${UNDEFINED[@]}"} \
	"${OBJS[@]}" -framework CoreFoundation -framework IOKit -o "$BUNDLE/Contents/MacOS/$NAME"

cp "$HERE/Info.plist" "$BUNDLE/Contents/Info.plist"
plutil -lint -s "$BUNDLE/Contents/Info.plist"
cp "$PROJECT/LICENSE" "$BUNDLE/Contents/Resources/LICENSE"

# Sign the whole bundle so the seal covers Info.plist and the licence too.
codesign --force --sign - --timestamp=none "$BUNDLE"
codesign --verify --strict "$BUNDLE"

cdhash() {
	codesign -d -vvv "$1" 2>&1 | sed -n 's/^CDHash=//p'
}

echo "BUNDLE=$BUNDLE"
echo "ARCHS=$(lipo -archs "$BUNDLE/Contents/MacOS/$NAME")"
echo "CDHASH_DRIVER=$(cdhash "$BUNDLE")"
