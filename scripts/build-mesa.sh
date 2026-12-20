#!/usr/bin/env bash
# build-mesa.sh: build DarwinTV's Mesa-based GPU artifacts:
#   --host        macOS host softpipe build of libdtv-air.dylib and air_metal_test
#                 in build/gpu/host/
#   --host-v3d    macOS host build of libdtv-air.dylib with gallium v3d+softpipe over a
#                 fake kernel (tools/gpu/dryrun), and v3d-dryrun, in build/gpu/host-v3d/:
#                 the Pi 5's shaders and command lists, with no GPU
#   --macos-guest macOS 13.0 arm64e softpipe build of libdtv-air.dylib and
#                 air_metal_test in build/gpu/macos-guest/, install name
#                 /usr/local/lib/libdtv-air.dylib
#   --macos-guest-v3d
#                 macOS 13.0 arm64e build of dtvdrm, gallium v3d+softpipe,
#                 libdtv-air.dylib (same install name) and dtv-v3d-clear in
#                 build/gpu/macos-guest-v3d/: the guest's library with the Pi 5's GPU
#   --tvos        tvOS arm64 build of dtvdrm, gallium v3d+softpipe, libdtv-air.dylib
#                 and dtv-v3d-clear in build/gpu/
# Default (no flag): build both host and tvOS.

set -euo pipefail

usage() {
	cat <<'EOF'
Usage: build-mesa.sh [--host] [--host-v3d] [--macos-guest] [--macos-guest-v3d] [--tvos] [--help]

Options:
  --host         Build host macOS softpipe libdtv-air.dylib and air_metal_test
  --host-v3d     Build host macOS libdtv-air.dylib (v3d+softpipe, Mesa's assertions on) over a
                 fake kernel, and v3d-dryrun, in build/gpu/host-v3d/: it compiles the shaders
                 and builds the command lists of a draw for the Pi 5's GPU, and runs nothing
  --macos-guest  Build macOS 13.0 arm64e softpipe libdtv-air.dylib and air_metal_test
                 for the guest (install name /usr/local/lib/libdtv-air.dylib)
  --macos-guest-v3d
                 Build macOS 13.0 arm64e libdtv-air.dylib (v3d+softpipe, dtvdrm linked,
                 install name /usr/local/lib/libdtv-air.dylib) and dtv-v3d-clear for the
                 guest on the Pi 5, in build/gpu/macos-guest-v3d/; without a GPU (QEMU) the
                 library falls back to softpipe, and dtvmetal_software=1 still forces it
  --tvos         Build tvOS arm64 libdtv-air.dylib (v3d+softpipe) and dtv-v3d-clear
  --help         Show this help message

With no flags, both host and tvOS targets are built.
EOF
}

BUILD_HOST=0
BUILD_HOST_V3D=0
BUILD_MACOS_GUEST=0
BUILD_MACOS_GUEST_V3D=0
BUILD_TVOS=0
if [ "$#" -eq 0 ]; then
	BUILD_HOST=1
	BUILD_TVOS=1
else
	while [ "$#" -gt 0 ]; do
		case "$1" in
			--host)
				BUILD_HOST=1
				;;
			--host-v3d)
				BUILD_HOST_V3D=1
				;;
			--macos-guest)
				BUILD_MACOS_GUEST=1
				;;
			--macos-guest-v3d)
				BUILD_MACOS_GUEST_V3D=1
				;;
			--tvos)
				BUILD_TVOS=1
				;;
			-h|--help)
				usage
				exit 0
				;;
			*)
				echo "error: unknown option '$1'" >&2
				usage >&2
				exit 2
				;;
		esac
		shift
	done
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MESA_SRC="$ROOT/third_party/mesa"
PATCH_DIR="$ROOT/tools/gpu/mesa-patches"
AIR_DIR="$ROOT/tools/gpu/air"
DTVDRM_DIR="$ROOT/tools/gpu/dtvdrm"
CLEAR_SRC="$ROOT/tools/gpu/clear/dtv_v3d_clear.c"
DRYRUN_DIR="$ROOT/tools/gpu/dryrun"

GPU_OUT_DIR="$ROOT/build/gpu"
HOST_OUT_DIR="$GPU_OUT_DIR/host"
HOST_V3D_OUT_DIR="$GPU_OUT_DIR/host-v3d"
MACOS_GUEST_OUT_DIR="$GPU_OUT_DIR/macos-guest"
MACOS_GUEST_V3D_OUT_DIR="$GPU_OUT_DIR/macos-guest-v3d"

VENV_BIN="$ROOT/.venv/bin"
MESON="$VENV_BIN/meson"
NINJA="/opt/homebrew/bin/ninja"
PKG_CONFIG="/opt/homebrew/bin/pkg-config"

if [ ! -x "$MESON" ]; then
	echo "error: $MESON not found; run scripts/bootstrap.sh" >&2
	exit 1
fi
if [ ! -x "$NINJA" ]; then
	NINJA="$(command -v ninja)"
fi
if [ ! -x "$PKG_CONFIG" ]; then
	PKG_CONFIG="$(command -v pkg-config || command -v pkgconf)"
fi
if [ ! -d "$MESA_SRC/.git" ]; then
	echo "error: $MESA_SRC not found; run scripts/fetch-mesa.sh" >&2
	exit 1
fi
if [ ! -d "$AIR_DIR" ]; then
	echo "error: $AIR_DIR not found" >&2
	exit 1
fi

export PATH="$VENV_BIN:/opt/homebrew/bin:$PATH"

MESA_COMMON_OPTS=(
	--buildtype=release
	-Ddefault_library=static
	-Dvulkan-drivers=[]
	-Dplatforms=[]
	-Dglx=disabled
	-Degl=disabled
	-Dgbm=disabled
	-Dopengl=false
	-Dgles1=disabled
	-Dgles2=disabled
	-Dglvnd=disabled
	-Dllvm=disabled
	-Ddraw-use-llvm=false
	-Dvalgrind=disabled
	-Dlibunwind=disabled
	-Dzstd=disabled
	-Dzlib=enabled
	-Dexpat=enabled
	-Dxmlconfig=disabled
	-Dshader-cache=disabled
	-Dlmsensors=disabled
	-Ddisplay-info=disabled
	-Dallow-kcmp=disabled
	-Dbuild-tests=false
	-Dvideo-codecs=[]
	-Dgallium-va=disabled
	-Dgallium-rusticl=false
	-Dgallium-mediafoundation=disabled
	-Dmicrosoft-clc=disabled
	-Dspirv-tools=disabled
	-Dperfetto=false
	-Dteflon=false
	-Dtorx=false
	-Dintel-rt=disabled
	-Dintel-elk=false
	-Dpanfrost-rust=false
)

prepare_mesa_src() {
	echo "==> Resetting third_party/mesa and applying patches"
	git -C "$MESA_SRC" checkout -- .
	git -C "$MESA_SRC" clean -fdx
	shopt -s nullglob
	for patch in "$PATCH_DIR"/*.patch; do
		echo "    applying $(basename "$patch")"
		git -C "$MESA_SRC" apply --whitespace=nowarn "$patch"
	done

	echo "==> Copying tools/gpu/air into third_party/mesa/src/compiler/air"
	local dest="$MESA_SRC/src/compiler/air"
	rm -rf "$dest"
	mkdir -p "$dest"
	for src in "$AIR_DIR"/*.c "$AIR_DIR"/*.h "$AIR_DIR"/meson.build; do
		cp "$src" "$dest/"
	done
	shopt -u nullglob
}

# meson_configure DIR ARGS...: set up Mesa in DIR, or reconfigure it in place, and
# start over from an empty build directory if the reconfigure fails.
meson_configure() {
	local mesa_build="$1"
	shift

	if [ -f "$mesa_build/build.ninja" ]; then
		if ! "$MESON" setup --reconfigure --clearcache "$mesa_build" "$MESA_SRC" "$@"; then
			rm -rf "$mesa_build"
			"$MESON" setup "$mesa_build" "$MESA_SRC" "$@"
		fi
	else
		"$MESON" setup "$mesa_build" "$MESA_SRC" "$@"
	fi
}

build_host() {
	local build_root="$ROOT/build/mesa-host"
	local mesa_build="$build_root/mesa"
	local native_file="$build_root/macos-host.native"
	local empty_pc="$build_root/pkgconfig"

	local sdk clang clangxx ar strip
	sdk="$(xcrun --sdk macosx --show-sdk-path)"
	clang="$(xcrun --sdk macosx -f clang)"
	clangxx="$(xcrun --sdk macosx -f clang++)"
	ar="$(xcrun --sdk macosx -f ar)"
	strip="$(xcrun --sdk macosx -f strip)"

	mkdir -p "$build_root" "$empty_pc" "$HOST_OUT_DIR"

	cat >"$native_file" <<EOF
[binaries]
c = '$clang'
cpp = '$clangxx'
objc = '$clang'
objcpp = '$clangxx'
ar = '$ar'
strip = '$strip'
pkg-config = 'false'
cmake = 'false'

[built-in options]
c_args = ['-isysroot', '$sdk']
cpp_args = ['-isysroot', '$sdk']
objc_args = ['-isysroot', '$sdk']
objcpp_args = ['-isysroot', '$sdk']
c_link_args = ['-isysroot', '$sdk']
cpp_link_args = ['-isysroot', '$sdk']
objc_link_args = ['-isysroot', '$sdk']
objcpp_link_args = ['-isysroot', '$sdk']

[properties]
pkg_config_libdir = '$empty_pc'
EOF

	local meson_opts=(
		--native-file "$native_file"
		"${MESA_COMMON_OPTS[@]}"
		-Dtools=dtv-clif
		-Dgallium-drivers=softpipe
	)

	echo "==> Configuring Mesa (host macOS softpipe) in $mesa_build"
	meson_configure "$mesa_build" "${meson_opts[@]}"

	echo "==> Building host libdtv-air.dylib, air_metal_test and dtv-clif"
	"$NINJA" -C "$mesa_build" \
		src/gallium/libdtv-air.dylib \
		src/gallium/air_metal_test \
		src/broadcom/dtv-clif

	cp "$mesa_build/src/gallium/libdtv-air.dylib" "$HOST_OUT_DIR/libdtv-air.dylib"
	cp "$mesa_build/src/gallium/air_metal_test" "$HOST_OUT_DIR/air_metal_test"
	cp "$mesa_build/src/broadcom/dtv-clif" "$HOST_OUT_DIR/dtv-clif"
	codesign -f -s - \
		"$HOST_OUT_DIR/libdtv-air.dylib" \
		"$HOST_OUT_DIR/air_metal_test" \
		"$HOST_OUT_DIR/dtv-clif"

	echo "==> Produced (host):"
	echo "    $HOST_OUT_DIR/libdtv-air.dylib"
	echo "    $HOST_OUT_DIR/air_metal_test"
	echo "    $HOST_OUT_DIR/dtv-clif"
}

# build_host_v3d: Mesa's v3d driver on the Mac, with no GPU: build_host's library with gallium v3d
# next to softpipe, over dtvdrm as in build_macos_guest_v3d, and under dtvdrm the fake kernel of
# tools/gpu/dryrun in place of IOKit (both -DDTVDRM_TEST). v3d-dryrun makes one draw with it.
# debugoptimized, so that Mesa's assertions are on: the guest's release build has none.
build_host_v3d() {
	local build_root="$ROOT/build/mesa-host-v3d"
	local dtvdrm_build="$build_root/dtvdrm"
	local pkgconfig_dir="$build_root/pkgconfig"
	local mesa_build="$build_root/mesa"
	local native_file="$build_root/macos-host-v3d.native"
	local air_dylib="$HOST_V3D_OUT_DIR/libdtv-air.dylib"
	local dryrun_bin="$HOST_V3D_OUT_DIR/v3d-dryrun"

	local sdk clang clangxx ar strip ld
	sdk="$(xcrun --sdk macosx --show-sdk-path)"
	clang="$(xcrun --sdk macosx -f clang)"
	clangxx="$(xcrun --sdk macosx -f clang++)"
	ar="$(xcrun --sdk macosx -f ar)"
	strip="$(xcrun --sdk macosx -f strip)"
	ld="$(xcrun --sdk macosx -f ld)"

	local c_flags=(-isysroot "$sdk" -std=c11 -O2 -g -Wall -Wextra -Werror)

	mkdir -p "$dtvdrm_build" "$pkgconfig_dir" "$HOST_V3D_OUT_DIR"

	# 1. libdtvdrm.a: dtvdrm and the fake kernel, linked into one object. Nothing refers to the
	#    fake kernel (its constructor puts it in place), so as an object of its own in the
	#    archive it would be left out of the library.
	echo "==> Building libdtvdrm.a (macOS host, fake kernel)"
	local src
	for src in "$DTVDRM_DIR/dtvdrm.c" "$DRYRUN_DIR/fake_kernel.c"; do
		"$clang" "${c_flags[@]}" -DDTVDRM_TEST \
			-I"$DTVDRM_DIR" \
			-I"$MESA_SRC/include/drm-uapi" \
			-c "$src" \
			-o "$dtvdrm_build/$(basename "$src" .c).o"
	done
	"$ld" -r \
		"$dtvdrm_build/dtvdrm.o" \
		"$dtvdrm_build/fake_kernel.o" \
		-o "$dtvdrm_build/dtvdrm_fake.o"
	rm -f "$dtvdrm_build/libdtvdrm.a"
	"$ar" rcs "$dtvdrm_build/libdtvdrm.a" "$dtvdrm_build/dtvdrm_fake.o"

	# 2. libdrm.pc pointing Mesa at tools/gpu/dtvdrm and libdtvdrm.a.
	cat >"$pkgconfig_dir/libdrm.pc" <<EOF
prefix=$ROOT
includedir=$DTVDRM_DIR
uapidir=$MESA_SRC/include/drm-uapi
libdir=$dtvdrm_build

Name: libdrm
Description: DarwinTV libdrm shim over a fake kernel, for Mesa v3d (macOS host)
Version: 2.4.133
Libs: -L\${libdir} -ldtvdrm -framework IOKit -framework CoreFoundation
Cflags: -I\${includedir} -I\${uapidir}
EOF

	# 3. The --host native file, with pkg-config pointed at libdrm.pc.
	cat >"$native_file" <<EOF
[binaries]
c = '$clang'
cpp = '$clangxx'
objc = '$clang'
objcpp = '$clangxx'
ar = '$ar'
strip = '$strip'
pkg-config = '$PKG_CONFIG'
cmake = 'false'

[built-in options]
c_args = ['-isysroot', '$sdk']
cpp_args = ['-isysroot', '$sdk']
objc_args = ['-isysroot', '$sdk']
objcpp_args = ['-isysroot', '$sdk']
c_link_args = ['-isysroot', '$sdk']
cpp_link_args = ['-isysroot', '$sdk']
objc_link_args = ['-isysroot', '$sdk']
objcpp_link_args = ['-isysroot', '$sdk']

[properties]
pkg_config_libdir = '$pkgconfig_dir'
EOF

	# (the last --buildtype is the one Meson takes; shader-cache comes after
	# MESA_COMMON_OPTS's disabled for the same reason: only the v3d variants
	# get the disk cache, dtvmetal_cache=1 / RWA_SHADER_CACHE=1 turns it on)
	local meson_opts=(
		--native-file "$native_file"
		"${MESA_COMMON_OPTS[@]}"
		--buildtype=debugoptimized
		-Dshader-cache=enabled
		-Dtools=[]
		"-Dgallium-drivers=v3d,softpipe"
	)

	echo "==> Configuring Mesa (host macOS v3d+softpipe, fake kernel) in $mesa_build"
	meson_configure "$mesa_build" "${meson_opts[@]}"

	echo "==> Building libdtv-air.dylib (host, v3d)"
	"$NINJA" -C "$mesa_build" src/gallium/libdtv-air.dylib
	cp "$mesa_build/src/gallium/libdtv-air.dylib" "$air_dylib"

	# 4. v3d-dryrun, beside the library it loads.
	echo "==> Building $dryrun_bin (host)"
	local dryrun_obj="$build_root/draw.o"
	"$clang" "${c_flags[@]}" \
		-I"$AIR_DIR" \
		-I"$DRYRUN_DIR" \
		-c "$DRYRUN_DIR/draw.c" \
		-o "$dryrun_obj"
	"$clang" -isysroot "$sdk" \
		"$dryrun_obj" \
		"$air_dylib" \
		-Wl,-rpath,@loader_path \
		-o "$dryrun_bin"

	codesign -f -s - "$air_dylib" "$dryrun_bin"

	echo "==> Produced (host, v3d with no GPU):"
	echo "    $air_dylib"
	echo "    $dryrun_bin"
}

# build_macos_guest: the same softpipe library as build_host, but for the macOS
# 13.5 arm64 guest that dlopens /usr/local/lib/libdtv-air.dylib. Its own build
# directory, -mmacosx-version-min=13.0 and -arch arm64 throughout, and the install
# name the guest looks for (meson gives a native build @rpath/libdtv-air.dylib, so
# install_name_tool sets it after the link).
build_macos_guest() {
	local build_root="$ROOT/build/mesa-macos-guest"
	local mesa_build="$build_root/mesa"
	local cross_file="$build_root/macos-guest.cross"
	local empty_pc="$build_root/pkgconfig"
	local install_name="/usr/local/lib/libdtv-air.dylib"

	local sdk clang clangxx ar strip
	sdk="$(xcrun --sdk macosx --show-sdk-path)"
	clang="$(xcrun --sdk macosx -f clang)"
	clangxx="$(xcrun --sdk macosx -f clang++)"
	ar="$(xcrun --sdk macosx -f ar)"
	strip="$(xcrun --sdk macosx -f strip)"

	mkdir -p "$build_root" "$empty_pc" "$MACOS_GUEST_OUT_DIR"

	cat >"$cross_file" <<EOF
[binaries]
c = '$clang'
cpp = '$clangxx'
objc = '$clang'
objcpp = '$clangxx'
ar = '$ar'
strip = '$strip'
pkg-config = 'false'
cmake = 'false'

[built-in options]
c_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
cpp_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
objc_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
objcpp_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
c_link_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
cpp_link_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
objc_link_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']
objcpp_link_args = ['-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0']

[properties]
pkg_config_libdir = '$empty_pc'

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
EOF

	local meson_opts=(
		--cross-file "$cross_file"
		"${MESA_COMMON_OPTS[@]}"
		-Dtools=[]
		-Dgallium-drivers=softpipe
	)

	echo "==> Configuring Mesa (macOS 13.0 arm64e guest softpipe) in $mesa_build"
	meson_configure "$mesa_build" "${meson_opts[@]}"

	echo "==> Building guest libdtv-air.dylib and air_metal_test"
	"$NINJA" -C "$mesa_build" \
		src/gallium/libdtv-air.dylib \
		src/gallium/air_metal_test

	cp "$mesa_build/src/gallium/libdtv-air.dylib" "$MACOS_GUEST_OUT_DIR/libdtv-air.dylib"
	cp "$mesa_build/src/gallium/air_metal_test" "$MACOS_GUEST_OUT_DIR/air_metal_test"
	install_name_tool -id "$install_name" "$MACOS_GUEST_OUT_DIR/libdtv-air.dylib"
	codesign -f -s - \
		"$MACOS_GUEST_OUT_DIR/libdtv-air.dylib" \
		"$MACOS_GUEST_OUT_DIR/air_metal_test"

	echo "==> Produced (macOS guest):"
	echo "    $MACOS_GUEST_OUT_DIR/libdtv-air.dylib (deployment target 13.0, install name $install_name)"
	echo "    $MACOS_GUEST_OUT_DIR/air_metal_test"
}

# build_macos_guest_v3d: build_macos_guest's library with the Pi 5's GPU in it, as build_tvos
# builds tvOS's: gallium v3d next to softpipe, over dtvdrm (tools/gpu/dtvdrm, the libdrm stand-in
# on DtvV3D's user client), and dtv-v3d-clear, the first GPU proof without WindowServer. The target
# is --macos-guest's (arm64e with -mcpu=cortex-a76+pauth, as WindowServer loads no arm64 image;
# deployment target 13.0; install name /usr/local/lib/libdtv-air.dylib; ad hoc signed, not
# stripped), in its own build and output directories. GALLIUM_V3D, which turns on air_metal.c's v3d
# screen, is driver_v3d's own compile argument (src/gallium/drivers/v3d/meson.build). The macOS SDK
# has IOKit, so there is no stub as for tvOS.
build_macos_guest_v3d() {
	local build_root="$ROOT/build/mesa-macos-guest-v3d"
	local dtvdrm_build="$build_root/dtvdrm"
	local pkgconfig_dir="$build_root/pkgconfig"
	local mesa_build="$build_root/mesa"
	local cross_file="$build_root/macos-guest-v3d.cross"
	local install_name="/usr/local/lib/libdtv-air.dylib"
	local air_dylib="$MACOS_GUEST_V3D_OUT_DIR/libdtv-air.dylib"
	local clear_bin="$MACOS_GUEST_V3D_OUT_DIR/dtv-v3d-clear"

	local sdk clang clangxx ar strip
	sdk="$(xcrun --sdk macosx --show-sdk-path)"
	clang="$(xcrun --sdk macosx -f clang)"
	clangxx="$(xcrun --sdk macosx -f clang++)"
	ar="$(xcrun --sdk macosx -f ar)"
	strip="$(xcrun --sdk macosx -f strip)"

	local guest_flags=(
		-isysroot "$sdk"
		-arch arm64e
		-mcpu=cortex-a76+pauth
		-mmacosx-version-min=13.0
	)
	local meson_flags="'-isysroot', '$sdk', '-arch', 'arm64e', '-mcpu=cortex-a76+pauth', '-mmacosx-version-min=13.0'"

	# The Mesa libraries dtv-v3d-clear links, in link order (each before what it uses), and
	# built by name: libdtv-air.dylib does not need them as separate targets.
	local v3d_libs=(
		src/gallium/winsys/v3d/drm/libv3dwinsys.a
		src/gallium/drivers/v3d/libv3d.a
		src/gallium/drivers/v3d/libv3d-v42.a
		src/gallium/drivers/v3d/libv3d-v71.a
		src/broadcom/libbroadcom_v3d.a
		src/broadcom/libv3d_neon.a
		src/broadcom/cle/libbroadcom_cle.a
		src/broadcom/compiler/libbroadcom_compiler.a
		src/broadcom/qpu/libbroadcom_qpu.a
		src/broadcom/perfcntrs/libbroadcom_perfcntrs.a
		src/broadcom/perfcntrs/libv3d-perfcntrs-v42.a
		src/broadcom/perfcntrs/libv3d-perfcntrs-v71.a
		src/gallium/auxiliary/libgallium.a
		src/compiler/nir/libnir.a
		src/compiler/libcompiler.a
		src/util/libxmlconfig.a
		src/util/libmesa_util.a
		src/util/libmesa_util_simd.a
		src/util/blake3/libblake3.a
		src/c11/impl/libmesa_util_c11.a
	)

	mkdir -p "$dtvdrm_build" "$pkgconfig_dir" "$MACOS_GUEST_V3D_OUT_DIR"

	# 1. libdtvdrm.a for the guest.
	echo "==> Building libdtvdrm.a (macOS 13.0 arm64e guest)"
	"$clang" "${guest_flags[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
		-I"$DTVDRM_DIR" \
		-I"$MESA_SRC/include/drm-uapi" \
		-c "$DTVDRM_DIR/dtvdrm.c" \
		-o "$dtvdrm_build/dtvdrm.o"
	"$ar" rcs "$dtvdrm_build/libdtvdrm.a" "$dtvdrm_build/dtvdrm.o"

	# 2. libdrm.pc pointing Mesa at tools/gpu/dtvdrm and libdtvdrm.a.
	cat >"$pkgconfig_dir/libdrm.pc" <<EOF
prefix=$ROOT
includedir=$DTVDRM_DIR
uapidir=$MESA_SRC/include/drm-uapi
libdir=$dtvdrm_build

Name: libdrm
Description: DarwinTV IOKit libdrm shim for Mesa v3d (macOS guest)
Version: 2.4.133
Libs: -L\${libdir} -ldtvdrm -framework IOKit -framework CoreFoundation
Cflags: -I\${includedir} -I\${uapidir}
EOF

	# 3. The --macos-guest cross file, with pkg-config pointed at libdrm.pc.
	cat >"$cross_file" <<EOF
[binaries]
c = '$clang'
cpp = '$clangxx'
objc = '$clang'
objcpp = '$clangxx'
ar = '$ar'
strip = '$strip'
pkg-config = '$PKG_CONFIG'
cmake = 'false'

[built-in options]
c_args = [$meson_flags]
cpp_args = [$meson_flags]
objc_args = [$meson_flags]
objcpp_args = [$meson_flags]
c_link_args = [$meson_flags]
cpp_link_args = [$meson_flags]
objc_link_args = [$meson_flags]
objcpp_link_args = [$meson_flags]

[properties]
pkg_config_libdir = '$pkgconfig_dir'

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
EOF

	local meson_opts=(
		--cross-file "$cross_file"
		"${MESA_COMMON_OPTS[@]}"
		-Dshader-cache=enabled
		-Dtools=[]
		"-Dgallium-drivers=v3d,softpipe"
	)

	echo "==> Configuring Mesa (macOS 13.0 arm64e guest v3d+softpipe) in $mesa_build"
	meson_configure "$mesa_build" "${meson_opts[@]}"

	echo "==> Building Mesa static libraries and libdtv-air.dylib (macOS 13.0 arm64e guest, v3d)"
	"$NINJA" -C "$mesa_build" "${v3d_libs[@]}" src/gallium/libdtv-air.dylib

	cp "$mesa_build/src/gallium/libdtv-air.dylib" "$air_dylib"
	install_name_tool -id "$install_name" "$air_dylib"

	# 4. dtv-v3d-clear for the guest.
	echo "==> Building $clear_bin (macOS 13.0 arm64e guest)"
	local clear_obj="$build_root/dtv_v3d_clear.o"
	"$clang" "${guest_flags[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
		-I"$DTVDRM_DIR" \
		-isystem "$MESA_SRC/include" \
		-isystem "$MESA_SRC/include/drm-uapi" \
		-isystem "$MESA_SRC/src" \
		-isystem "$MESA_SRC/src/gallium/include" \
		-isystem "$MESA_SRC/src/gallium/auxiliary" \
		-isystem "$MESA_SRC/src/gallium/drivers" \
		-isystem "$MESA_SRC/src/gallium/winsys/v3d/drm" \
		-isystem "$mesa_build/src" \
		-isystem "$mesa_build/src/util" \
		-isystem "$mesa_build/src/util/format" \
		-c "$CLEAR_SRC" \
		-o "$clear_obj"

	local mesa_libs=() lib
	for lib in "${v3d_libs[@]}"; do
		mesa_libs+=("$mesa_build/$lib")
	done
	"$clangxx" "${guest_flags[@]}" \
		-Wl,-dead_strip \
		"$clear_obj" \
		"${mesa_libs[@]}" \
		"$dtvdrm_build/libdtvdrm.a" \
		-lexpat \
		-lz \
		-framework IOKit \
		-framework CoreFoundation \
		-o "$clear_bin"

	codesign -f -s - "$air_dylib" "$clear_bin"

	echo "==> Produced (macOS guest, v3d):"
	echo "    $dtvdrm_build/libdtvdrm.a"
	echo "    $air_dylib (deployment target 13.0, install name $install_name)"
	echo "    $clear_bin"
}

build_tvos() {
	local build_root="$ROOT/build/mesa-tvos"
	local dtvdrm_build="$build_root/dtvdrm"
	local pkgconfig_dir="$build_root/pkgconfig"
	local stubs_dir="$build_root/stubs"
	local mesa_build="$build_root/mesa"
	local cross_file="$build_root/tvos-arm64.cross"
	local clear_bin="$GPU_OUT_DIR/dtv-v3d-clear"
	local air_dylib="$GPU_OUT_DIR/libdtv-air.dylib"

	local sdk clang clangxx ar strip
	sdk="$(xcrun --sdk appletvos --show-sdk-path)"
	clang="$(xcrun --sdk appletvos -f clang)"
	clangxx="$(xcrun --sdk appletvos -f clang++)"
	ar="$(xcrun --sdk appletvos -f ar)"
	strip="$(xcrun --sdk appletvos -f strip)"

	local tvos_cflags=(
		-isysroot "$sdk"
		-arch arm64
		-mtvos-version-min=16.0
		-Werror=unguarded-availability-new
	)

	mkdir -p "$dtvdrm_build" "$pkgconfig_dir" "$stubs_dir/IOKit.framework" "$GPU_OUT_DIR"

	# 1. Build libdtvdrm.a for tvOS arm64.
	echo "==> Building libdtvdrm.a (tvOS arm64)"
	"$clang" "${tvos_cflags[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
		-I"$DTVDRM_DIR" \
		-I"$MESA_SRC/include/drm-uapi" \
		-c "$DTVDRM_DIR/dtvdrm.c" \
		-o "$dtvdrm_build/dtvdrm.o"
	"$ar" rcs "$dtvdrm_build/libdtvdrm.a" "$dtvdrm_build/dtvdrm.o"

	# 2. Generate minimal AppleTVOS IOKit.tbd stub (AppleTVOS SDK omits IOKit.framework
	#    headers/tbd even though /System/Library/Frameworks/IOKit.framework/Versions/A/IOKit
	#    is present in the tvOS dyld shared cache).
	cat >"$stubs_dir/IOKit.framework/IOKit.tbd" <<'EOF'
--- !tapi-tbd
tbd-version:     4
targets:         [ arm64-tvos ]
install-name:    '/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit'
current-version: 275
exports:
  - targets:         [ arm64-tvos ]
    symbols:         [ _IOConnectCallMethod, _IOConnectMapMemory64,
                       _IOConnectUnmapMemory64, _IOObjectRelease,
                       _IOServiceClose, _IOServiceGetMatchingService,
                       _IOServiceMatching, _IOServiceOpen ]
...
EOF

	# 3. Generate libdrm.pc pointing Mesa at tools/gpu/dtvdrm and libdtvdrm.a.
	cat >"$pkgconfig_dir/libdrm.pc" <<EOF
prefix=$ROOT
includedir=$DTVDRM_DIR
uapidir=$MESA_SRC/include/drm-uapi
libdir=$dtvdrm_build

Name: libdrm
Description: DarwinTV IOKit libdrm shim for Mesa v3d
Version: 2.4.133
Libs: -L\${libdir} -ldtvdrm -F$stubs_dir -framework IOKit -framework CoreFoundation
Cflags: -I\${includedir} -I\${uapidir}
EOF

	# 4. Generate Meson cross file for tvOS arm64.
	cat >"$cross_file" <<EOF
[binaries]
c = '$clang'
cpp = '$clangxx'
objc = '$clang'
objcpp = '$clangxx'
ar = '$ar'
strip = '$strip'
pkg-config = '$PKG_CONFIG'
cmake = 'false'

[built-in options]
c_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0', '-Werror=unguarded-availability-new']
cpp_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0', '-Werror=unguarded-availability-new']
objc_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0', '-Werror=unguarded-availability-new']
objcpp_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0', '-Werror=unguarded-availability-new']
c_link_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0']
cpp_link_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0']
objc_link_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0']
objcpp_link_args = ['-isysroot', '$sdk', '-arch', 'arm64', '-mtvos-version-min=16.0']

[properties]
pkg_config_libdir = '$pkgconfig_dir'
needs_exe_wrapper = true

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
EOF

	local meson_opts=(
		--cross-file "$cross_file"
		"${MESA_COMMON_OPTS[@]}"
		-Dtools=[]
		"-Dgallium-drivers=v3d,softpipe"
	)

	echo "==> Configuring Mesa (tvOS arm64 v3d+softpipe) in $mesa_build"
	meson_configure "$mesa_build" "${meson_opts[@]}"

	echo "==> Building Mesa static libraries and libdtv-air.dylib (tvOS arm64)"
	"$NINJA" -C "$mesa_build" \
		src/gallium/winsys/v3d/drm/libv3dwinsys.a \
		src/gallium/drivers/v3d/libv3d.a \
		src/gallium/drivers/v3d/libv3d-v42.a \
		src/gallium/drivers/v3d/libv3d-v71.a \
		src/broadcom/libbroadcom_v3d.a \
		src/broadcom/libv3d_neon.a \
		src/broadcom/cle/libbroadcom_cle.a \
		src/broadcom/compiler/libbroadcom_compiler.a \
		src/broadcom/qpu/libbroadcom_qpu.a \
		src/broadcom/perfcntrs/libbroadcom_perfcntrs.a \
		src/broadcom/perfcntrs/libv3d-perfcntrs-v42.a \
		src/broadcom/perfcntrs/libv3d-perfcntrs-v71.a \
		src/gallium/auxiliary/libgallium.a \
		src/compiler/nir/libnir.a \
		src/compiler/libcompiler.a \
		src/util/libmesa_util.a \
		src/util/libmesa_util_simd.a \
		src/util/blake3/libblake3.a \
		src/util/libxmlconfig.a \
		src/c11/impl/libmesa_util_c11.a \
		src/gallium/libdtv-air.dylib

	cp "$mesa_build/src/gallium/libdtv-air.dylib" "$air_dylib"
	"$strip" -x "$air_dylib"
	install_name_tool -id /usr/local/lib/libdtv-air.dylib "$air_dylib"
	codesign -f -s - "$air_dylib"

	# 5. Compile and link dtv-v3d-clear for tvOS arm64.
	echo "==> Building $clear_bin (tvOS arm64)"
	local clear_obj="$build_root/dtv_v3d_clear.o"
	"$clang" "${tvos_cflags[@]}" -std=c11 -O2 -Wall -Wextra -Werror \
		-I"$DTVDRM_DIR" \
		-isystem "$MESA_SRC/include" \
		-isystem "$MESA_SRC/include/drm-uapi" \
		-isystem "$MESA_SRC/src" \
		-isystem "$MESA_SRC/src/gallium/include" \
		-isystem "$MESA_SRC/src/gallium/auxiliary" \
		-isystem "$MESA_SRC/src/gallium/drivers" \
		-isystem "$MESA_SRC/src/gallium/winsys/v3d/drm" \
		-isystem "$mesa_build/src" \
		-isystem "$mesa_build/src/util" \
		-isystem "$mesa_build/src/util/format" \
		-c "$CLEAR_SRC" \
		-o "$clear_obj"

	local mesa_libs=(
		"$mesa_build/src/gallium/winsys/v3d/drm/libv3dwinsys.a"
		"$mesa_build/src/gallium/drivers/v3d/libv3d.a"
		"$mesa_build/src/gallium/drivers/v3d/libv3d-v42.a"
		"$mesa_build/src/gallium/drivers/v3d/libv3d-v71.a"
		"$mesa_build/src/broadcom/libbroadcom_v3d.a"
		"$mesa_build/src/broadcom/libv3d_neon.a"
		"$mesa_build/src/broadcom/cle/libbroadcom_cle.a"
		"$mesa_build/src/broadcom/compiler/libbroadcom_compiler.a"
		"$mesa_build/src/broadcom/qpu/libbroadcom_qpu.a"
		"$mesa_build/src/broadcom/perfcntrs/libbroadcom_perfcntrs.a"
		"$mesa_build/src/broadcom/perfcntrs/libv3d-perfcntrs-v42.a"
		"$mesa_build/src/broadcom/perfcntrs/libv3d-perfcntrs-v71.a"
		"$mesa_build/src/gallium/auxiliary/libgallium.a"
		"$mesa_build/src/compiler/nir/libnir.a"
		"$mesa_build/src/compiler/libcompiler.a"
		"$mesa_build/src/util/libxmlconfig.a"
		"$mesa_build/src/util/libmesa_util.a"
		"$mesa_build/src/util/libmesa_util_simd.a"
		"$mesa_build/src/util/blake3/libblake3.a"
		"$mesa_build/src/c11/impl/libmesa_util_c11.a"
		"$dtvdrm_build/libdtvdrm.a"
	)

	"$clangxx" \
		-isysroot "$sdk" \
		-arch arm64 \
		-mtvos-version-min=16.0 \
		-Wl,-dead_strip \
		-F"$stubs_dir" \
		"$clear_obj" \
		"${mesa_libs[@]}" \
		-lexpat \
		-lz \
		-framework IOKit \
		-framework CoreFoundation \
		-o "$clear_bin"

	echo "==> Produced (tvOS):"
	echo "    $dtvdrm_build/libdtvdrm.a"
	echo "    $air_dylib"
	echo "    $clear_bin"
}

prepare_mesa_src

if [ "$BUILD_HOST" -eq 1 ]; then
	build_host
fi
if [ "$BUILD_HOST_V3D" -eq 1 ]; then
	build_host_v3d
fi
if [ "$BUILD_MACOS_GUEST" -eq 1 ]; then
	build_macos_guest
fi
if [ "$BUILD_MACOS_GUEST_V3D" -eq 1 ]; then
	build_macos_guest_v3d
fi
if [ "$BUILD_TVOS" -eq 1 ]; then
	build_tvos
fi
