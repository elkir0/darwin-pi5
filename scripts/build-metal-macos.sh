#!/usr/bin/env bash
# build-metal-macos.sh: build DarwinTV's Metal device bundle (DtvMetal.bundle) and its
# discovery probe (dtv-metal-probe) for macOS 13.5+ (ADR 0013; Q119).
#
# --arch arm64 (the default) writes build/gpu/metal-macos/; --arch arm64e writes
# build/gpu/metal-macos-arm64e/, the slice a WindowServer of Apple can load: dyld refuses
# an arm64 image in an arm64e process, and Apple's WindowServer is arm64e on both routes
# (macOS 13.5, m5-v22d; macOS 27.2.1); libdtv-air.dylib is built arm64e as well
# (build-mesa.sh --macos-guest).
#
# The device source is the tvOS one, unshared by a copy: TARGET_OS_OSX switches the two
# answers that differ (the -featureProfile default and the two _MTLDevice SPI methods,
# -_setAcceleratorService: and -acceleratorPort) and nothing else.
#
# SPDX-License-Identifier: MIT

set -euo pipefail

usage() {
	cat <<'EOF'
Usage: scripts/build-metal-macos.sh [--arch arm64|arm64e] [--help]

  --arch ARCH    Mach-O architecture of the bundle and the probe (default: arm64).
                 arm64 writes build/gpu/metal-macos/, arm64e (with -mcpu=cortex-a76+pauth,
                 as the other arm64e targets of the tree) build/gpu/metal-macos-arm64e/.

Build the macOS Metal device bundle and the discovery probe, in <dir>:
  - <dir>/DtvMetal.bundle/Contents/MacOS/DtvMetal  (ARCH MH_BUNDLE, ad-hoc signed)
  - <dir>/DtvMetal.bundle/Contents/Info.plist       (platform MacOSX, min 13.0)
  - <dir>/rw_null_air.h, <dir>/rw_depth_air.h, <dir>/rw_ycbcr_{load,luma,chroma}_air.h
                                                    (Metal 3.0 / macOS 13.0 AIR, embedded)
  - <dir>/dtv-metal-probe                           (ARCH MH_EXECUTE, ad-hoc signed)
  - <dir>/heap-probe                                (ARCH MH_EXECUTE, ad-hoc signed; the board's MTLHeap test)
  - <dir>/msaa-probe                                (ARCH MH_EXECUTE, ad-hoc signed; the 4x
                                                     MSAA render-and-resolve test)
  - <dir>/float-probe                               (ARCH MH_EXECUTE, ad-hoc signed; what the
                                                     GPU answers for NaN, infinities, zeros and
                                                     tiny numbers)
  - <dir>/hevc-probe                                (ARCH MH_EXECUTE, ad-hoc signed; the HEVC
                                                     decoder from a command line, without a display)

Requires Xcode with the MacOSX SDK and Metal toolchain (`xcrun --sdk macosx`).
EOF
}

ARCH=arm64
while [ "$#" -gt 0 ]; do
	case "$1" in
	-h | --help)
		usage
		exit 0
		;;
	--arch)
		if [ "$#" -lt 2 ]; then
			echo "error: --arch needs a value (arm64 or arm64e)" >&2
			exit 2
		fi
		ARCH="$2"
		shift 2
		;;
	--arch=*)
		ARCH="${1#--arch=}"
		shift
		;;
	*)
		echo "error: unknown argument: $1" >&2
		usage >&2
		exit 2
		;;
	esac
done

case "$ARCH" in
arm64)
	OUT_NAME=metal-macos
	ARCH_TARGET=arm64-apple-macos13.0
	ARCH_FLAGS=(-target "$ARCH_TARGET")
	;;
arm64e)
	OUT_NAME=metal-macos-arm64e
	ARCH_TARGET=arm64e-apple-macos13.0
	# -mcpu=cortex-a76+pauth: the A76 of the board authenticates pointers and the rest of
	# the arm64e userland of the tree is built the same way (build-mesa.sh --macos-guest
	# builds libdtv-air.dylib with it).
	ARCH_FLAGS=(-target "$ARCH_TARGET" -mcpu=cortex-a76+pauth)
	;;
*)
	echo "error: unknown --arch: $ARCH (arm64 or arm64e)" >&2
	exit 2
	;;
esac

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
METAL_SRC_DIR="$ROOT/tools/gpu/metal"
DEVICE_SRC="$METAL_SRC_DIR/DtvMetalDevice.m"
DRAWABLE_SRC="$METAL_SRC_DIR/drawable.m"
STITCHABLE_SRC="$METAL_SRC_DIR/stitchable.m"
GLCOREIR_SRC="$METAL_SRC_DIR/glcoreir.m"
GLDRAWABLE_SRC="$METAL_SRC_DIR/gldrawable.m"
REFLECTION_SRC="$METAL_SRC_DIR/DtvMetalReflection.m"
YCBCR_SRC="$METAL_SRC_DIR/ycbcr_target.m"
PLIST_SRC="$METAL_SRC_DIR/Info-macos.plist"
PROBE_SRC="$METAL_SRC_DIR/dtv_metal_probe.m"
HEAP_PROBE_SRC="$METAL_SRC_DIR/tests/heap_probe.m"
MSAA_PROBE_SRC="$METAL_SRC_DIR/tests/msaa_probe.m"
FLOAT_PROBE_SRC="$METAL_SRC_DIR/tests/float_probe.m"
# The user side of the HEVC decoder (tools/video/hevc), linked into the bundle, and its probe.
HEVC_DIR="$ROOT/tools/video/hevc"
HEVC_PROBE_SRC="$ROOT/tools/video/hevcprobe.c"
HEVC_READER_SRC="$ROOT/tools/video/hevcread.c"
HEVC_PICTURE_MD5_SRC="$ROOT/tools/video/picture_md5.c"

OUT_DIR="$ROOT/build/gpu/$OUT_NAME"
BUNDLE_DIR="$OUT_DIR/DtvMetal.bundle"
CONTENTS_DIR="$BUNDLE_DIR/Contents"
BUNDLE_BIN="$CONTENTS_DIR/MacOS/DtvMetal"
BUNDLE_PLIST="$CONTENTS_DIR/Info.plist"
PROBE_BIN="$OUT_DIR/dtv-metal-probe"
HEAP_PROBE_BIN="$OUT_DIR/heap-probe"
MSAA_PROBE_BIN="$OUT_DIR/msaa-probe"
FLOAT_PROBE_BIN="$OUT_DIR/float-probe"
HEVC_PROBE_BIN="$OUT_DIR/hevc-probe"
HEVC_OBJ_DIR="$OUT_DIR/hevc"

SDK="$(xcrun --sdk macosx --show-sdk-path)"
CLANG="$(xcrun --sdk macosx -f clang)"
METALLIB="$(xcrun --sdk macosx -f metallib)"
# Use the metal binary alongside metallib in Metal.xctoolchain when present: on
# Xcode 26/27, XcodeDefault.xctoolchain/usr/bin/metal is a shim that can fail to
# locate the cryptex-mounted Metal toolchain under xcrun.
METAL_SIBLING="$(dirname "$METALLIB")/metal"
if [ -x "$METAL_SIBLING" ]; then
	METAL="$METAL_SIBLING"
else
	METAL="$(xcrun --sdk macosx -f metal)"
fi

# -Wall -Wextra -Werror, no exception: the macOS SDK is the complete one
# (IOKit.framework and Metal.tbd both present, so no .tbd stub is needed here),
# and this source compiles clean under those warnings for it.
MACOS_OBJC_FLAGS=(
	-isysroot "$SDK"
	"${ARCH_FLAGS[@]}"
	-fno-objc-arc
	-O2
	-Wall
	-Wextra
	-Werror
)

MACOS_METAL_FLAGS=(
	-isysroot "$SDK"
	-std=metal3.0
	-mmacosx-version-min=13.0
)

# The user side of the HEVC decoder: C11, the bundle's warnings as errors, and hidden visibility,
# as nothing of it is exported. It links to what the bundle already links (IOKit, CoreFoundation):
# VideoToolbox, CoreMedia and CoreVideo are looked up with dlsym in a program that has them, so
# that no program loads them for the decoder.
MACOS_HEVC_FLAGS=(
	-isysroot "$SDK"
	"${ARCH_FLAGS[@]}"
	-std=gnu11
	-fvisibility=hidden
	-O2
	-Wall
	-Wextra
	-Werror
)
HEVC_SOURCES=(
	lib/hevc_layout.c lib/decoder.c lib/params.c lib/slice.c lib/emit.c
	src/provider.c src/engine.c src/kept.c src/software.c src/sand.c src/kern_dtv.c plugin/hook.c
)
HEVC_OBJECTS=()

mkdir -p "$CONTENTS_DIR/MacOS" "$HEVC_OBJ_DIR"

# 1. Compile NAME.metal -> NAME.air -> NAME_air.h, the fragment shaders embedded in the
#    device as C arrays: rw_null, the stand-in of dtvmetal_generic=2, rw_depth, the one
#    of a pipeline that draws depth alone, and the three of a render target of two planes
#    (dtvmetal_ycbcr=1). One entry point a module, as libdtv-air wants.
#    The AIR is architecture-independent; it is rebuilt in each output tree so that the
#    device of one tree is compiled with nothing but its own files.
for name in rw_null rw_depth rw_ycbcr_load rw_ycbcr_luma rw_ycbcr_chroma; do
	echo "==> Building $OUT_DIR/${name}_air.h (Metal 3.0 / macOS 13.0 AIR)"
	"$METAL" "${MACOS_METAL_FLAGS[@]}" -c "$METAL_SRC_DIR/$name.metal" -o "$OUT_DIR/$name.air"
	python3 - "$OUT_DIR/$name.air" "$OUT_DIR/${name}_air.h" "$name" <<'PY'
import sys
data, name = open(sys.argv[1], "rb").read(), sys.argv[3]
rows = [", ".join(f"0x{b:02x}" for b in data[i : i + 16]) for i in range(0, len(data), 16)]
with open(sys.argv[2], "w", encoding="utf-8") as f:
    f.write(f"/* Generated from tools/gpu/metal/{name}.metal by scripts/build-metal-macos.sh. */\n")
    f.write(f"static const unsigned char {name}_air[] = {{\n\t" + ",\n\t".join(rows) + "\n};\n")
    f.write(f"static const unsigned int {name}_air_len = {len(data)}u;\n")
PY
done

# 1b. Compile the user side of the HEVC decoder (tools/video/hevc) for the same architecture.
echo "==> Compiling the HEVC decoder's user side ($HEVC_DIR, C11 $ARCH)"
for source in "${HEVC_SOURCES[@]}"; do
	object="$HEVC_OBJ_DIR/$(basename "${source%.c}").o"
	"$CLANG" "${MACOS_HEVC_FLAGS[@]}" -c "$HEVC_DIR/$source" -o "$object"
	HEVC_OBJECTS+=("$object")
done

# 2. Build the bundle's executable, with the HEVC decoder's user side (tools/video/hevc) linked
#    in: its constructor registers the decoder with VideoToolbox in a program that has it.
#    Metal.framework of the macOS SDK exports
#    _MTLDevice and the _MTL* base classes, so they link directly. libdtv-air.dylib
#    is dlopen()ed at run time and must NOT be linked here: the device has to be
#    accepted at discovery on a root where the library is absent.
echo "==> Building $BUNDLE_BIN (macOS $ARCH MH_BUNDLE)"
"$CLANG" "${MACOS_OBJC_FLAGS[@]}" \
	-bundle \
	-I"$METAL_SRC_DIR" \
	-I"$OUT_DIR" \
	-framework CoreFoundation \
	-framework Foundation \
	-framework IOKit \
	-framework IOSurface \
	-framework Metal \
	-lobjc \
	"$DEVICE_SRC" \
	"$DRAWABLE_SRC" \
	"$STITCHABLE_SRC" \
	"$GLCOREIR_SRC" \
	"$GLDRAWABLE_SRC" \
	"$REFLECTION_SRC" \
	"$YCBCR_SRC" \
	"${HEVC_OBJECTS[@]}" \
	-o "$BUNDLE_BIN"

cp "$PLIST_SRC" "$BUNDLE_PLIST"

echo "==> Signing $BUNDLE_DIR"
codesign --force --sign - "$BUNDLE_DIR"

# 3. Build dtv-metal-probe (MH_EXECUTE). Same source as the tvOS probe; TARGET_OS_OSX
#    selects the IOAccelerator match and the read-only property path.
echo "==> Building $PROBE_BIN (macOS $ARCH MH_EXECUTE)"
"$CLANG" "${MACOS_OBJC_FLAGS[@]}" \
	-framework CoreFoundation \
	-framework Foundation \
	-framework IOKit \
	-framework Metal \
	-lobjc \
	"$PROBE_SRC" \
	-o "$PROBE_BIN"

echo "==> Signing $PROBE_BIN"
codesign --force --sign - "$PROBE_BIN"

# 4. Build heap-probe (MH_EXECUTE): the board-side MTLHeap test (tools/gpu/metal/tests/
#    heap_probe.m). Same -target as the bundle, so --arch arm64e writes the arm64e slice the
#    board's userland runs. It needs only Foundation and Metal: it talks to the device through
#    the public protocol, exactly as an application does.
echo "==> Building $HEAP_PROBE_BIN (macOS $ARCH MH_EXECUTE)"
"$CLANG" "${MACOS_OBJC_FLAGS[@]}" \
	-framework Foundation \
	-framework Metal \
	-lobjc \
	"$HEAP_PROBE_SRC" \
	-o "$HEAP_PROBE_BIN"

echo "==> Signing $HEAP_PROBE_BIN"
codesign --force --sign - "$HEAP_PROBE_BIN"

# 5. Build msaa-probe (MH_EXECUTE): the 4x MSAA render-and-resolve test
#    (tools/gpu/metal/tests/msaa_probe.m). Same -target as the bundle, so --arch arm64e
#    writes the arm64e slice the board's userland runs. It needs only Foundation and
#    Metal: it talks to the device through the public protocol, exactly as an application
#    does, and it runs against whichever device the machine answers (DtvMetalDevice on
#    the board, Apple's own GPU on a Mac).
echo "==> Building $MSAA_PROBE_BIN (macOS $ARCH MH_EXECUTE)"
"$CLANG" "${MACOS_OBJC_FLAGS[@]}" \
	-framework Foundation \
	-framework Metal \
	-lobjc \
	"$MSAA_PROBE_SRC" \
	-o "$MSAA_PROBE_BIN"

echo "==> Signing $MSAA_PROBE_BIN"
codesign --force --sign - "$MSAA_PROBE_BIN"

# 6. Build float-probe (MH_EXECUTE): what the GPU answers for NaN, infinities, zeros and tiny
#    numbers (tools/gpu/metal/tests/float_probe.m). Same -target as the bundle, so --arch arm64e
#    writes the arm64e slice the board's userland runs. It needs only Foundation and Metal: it
#    talks to the device through the public protocol, exactly as an application does, and it runs
#    against whichever device the machine answers (DtvMetalDevice on the board, Apple's own GPU
#    on a Mac). --source prints its shader and exits before any Metal call.
echo "==> Building $FLOAT_PROBE_BIN (macOS $ARCH MH_EXECUTE)"
"$CLANG" "${MACOS_OBJC_FLAGS[@]}" \
	-framework Foundation \
	-framework Metal \
	-lobjc \
	"$FLOAT_PROBE_SRC" \
	-o "$FLOAT_PROBE_BIN"

echo "==> Signing $FLOAT_PROBE_BIN"
codesign --force --sign - "$FLOAT_PROBE_BIN"

# 7. Build hevc-probe (MH_EXECUTE): tools/video/hevcprobe.c, the HEVC decoder from a command line,
#    without a display. It reads an MP4 or MOV file with CoreMedia alone (tools/video/hevcread.c),
#    hashes each picture (tools/video/picture_md5.c), decodes with VideoToolbox, and links Metal
#    for one call, MTLCreateSystemDefaultDevice(), so that the bundle of the board is loaded and
#    its decoder registered before the first sample. On a Mac it runs against Apple's own decoders,
#    which is its test (tests/test_hevc_user.py).
echo "==> Building $HEVC_PROBE_BIN (macOS $ARCH MH_EXECUTE)"
"$CLANG" "${MACOS_OBJC_FLAGS[@]}" \
	-std=gnu11 \
	-framework CoreFoundation \
	-framework CoreMedia \
	-framework CoreVideo \
	-framework VideoToolbox \
	-framework Metal \
	-lobjc \
	"$HEVC_PROBE_SRC" \
	"$HEVC_READER_SRC" \
	"$HEVC_PICTURE_MD5_SRC" \
	-o "$HEVC_PROBE_BIN"

echo "==> Signing $HEVC_PROBE_BIN"
codesign --force --sign - "$HEVC_PROBE_BIN"

echo "==> Produced:"
echo "    $BUNDLE_DIR"
echo "    $PROBE_BIN"
echo "    $HEAP_PROBE_BIN"
echo "    $MSAA_PROBE_BIN"
echo "    $FLOAT_PROBE_BIN"
echo "    $HEVC_PROBE_BIN"
