#!/usr/bin/env bash
# Dependencies of the XNU build that Xcode does not ship and the KDK normally provides,
# replaced by Apple's open sources and by Xcode's own toolchain. This branch's pins are those of
# xnu-12377.121.6 (macOS 26.5).
#
#   scripts/xnu/deps.sh DEPS_DIR stage1 [MAKE_VAR=VALUE ...]
#       fetch the pinned sources and build the SDK overlay; no kernel tree needed
#   scripts/xnu/deps.sh DEPS_DIR stage2 [MAKE_VAR=VALUE ...]
#       build the kernel's static libraries against the exported headers of the kernel
#       tree in third_party/xnu (needs `make exporthdrs` to have run)
#
# Environment (build-xnu.sh sets both):
#   XNU_PLATFORM=MacOSX    MacOSX or iPhoneOS: the platform XNU is built for, and so the Xcode SDK
#                          the overlay is made from (sdk/<platform>.xnu.sdk)
#   XNU_ARCH, XNU_MACHINE_FLAGS   the architecture and board define of the libraries of stage2
#
# What ends up under DEPS_DIR (never committed):
#   src/<name>/     one shallow clone per dependency, at the commit pinned below
#   sdk/            SDKROOT for the build: links to an Xcode SDK, and a real usr/local
#   lib/kernel/     the archives the kernel links
#   kdk/            KDKROOT for the build: stand-ins for the KDK's own files (headers: stage1;
#                   the binary support library: stage2)
#   build/          objects, logs; kernel_private/, the Kernel framework's private headers
set -euo pipefail

usage() {
    sed -n '2,23p' "${BASH_SOURCE[0]}" >&2
    exit 2
}

[ $# -ge 2 ] || usage
DEPS="$(cd "$1" && pwd)" || exit 1
STAGE="$2"
shift 2

XNU="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/third_party/xnu"
SRC="$DEPS/src"
PLATFORM="${XNU_PLATFORM:-MacOSX}"
case "$PLATFORM" in
MacOSX) SDK_NAME=macosx VERSION_MIN=-mmacosx-version-min ;;
iPhoneOS) SDK_NAME=iphoneos VERSION_MIN=-miphoneos-version-min ;;
*) echo "deps: XNU_PLATFORM must be MacOSX or iPhoneOS, not $PLATFORM" >&2; exit 2 ;;
esac
OVERLAY="$DEPS/sdk/$PLATFORM.xnu.sdk"
LOCAL="$OVERLAY/usr/local"
KLIBS="$DEPS/lib/kernel"
KDK="$DEPS/kdk"
BUILD="$DEPS/build"

log() { echo "deps: $*"; }
die() { echo "deps: $*" >&2; exit 1; }

# --- pinned sources ------------------------------------------------------------------------
# Apple open source, published by apple-oss-distributions. Licences:
#   AvailabilityVersions  no licence file in the repository (GitHub detects none)
#   libdispatch           Apache-2.0 (LICENSE, and the header of every source file)
#   libpthread            Apple Public Source License 2.0 (the header of kern/kern_support.c,
#                         kern_synch.c, kern_internal.h, kern_trace.h and synch_internal.h; the
#                         repository carries no licence file, GitHub detects none)
# The tags are those macOS 26.5 was published with, beside xnu-12377.121.6: release.json of
# apple-oss-distributions/distribution-macOS, tag macos-265.
AVAILABILITYVERSIONS_URL=https://github.com/apple-oss-distributions/AvailabilityVersions.git
# AvailabilityVersions-157.2: macOS 26.5's; knows the 26.x versions make_symbol_aliasing.sh lists
# (availability.pl is now a shell front for the Python script `availability` and its DSL)
AVAILABILITYVERSIONS_COMMIT=149b1777f3e8c2133042d8e188f72e3adf6a7110
LIBDISPATCH_URL=https://github.com/apple-oss-distributions/libdispatch.git
# libdispatch-1542.100.32: macOS 26.5's; its firehose buffer matches xnu-12377's libkern/firehose
LIBDISPATCH_COMMIT=701f4d1a24ae9c6863901bbbb22624b7d1b87321
LIBPTHREAD_URL=https://github.com/apple-oss-distributions/libpthread.git
# libpthread-539.100.4: macOS 26.5's; the kext half that matches xnu-12377's pthread shims
LIBPTHREAD_COMMIT=1f4f5265b319111142f1bf3a27d4484ef5a98314
XNU_8796_URL=https://github.com/apple-oss-distributions/xnu.git
# xnu-8796.141.3 (macOS 13.5): only its EXTERNAL_HEADERS/TrustCache, libTrustCache's API, which
# xnu-12377 includes (osfmk/vm/pmap_cs.h, bsd/sys/trust_caches.h, libkern/libkern/amfi/amfi.h)
# but no longer carries: since xnu-10002 it comes with the KDK. The last published copy; APSL-2.0
# as the rest of xnu (the five headers carry no notice of their own)
XNU_8796_COMMIT=1b191cb58250d0705d8a51287127505aa4bc0789

# fetch NAME URL COMMIT: one commit, without history; kept if it is already at that commit
fetch() {
    local dir="$SRC/$1"
    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD)" = "$3" ]; then
        return 0
    fi
    log "fetching $1 at $3"
    rm -rf "${dir:?}"
    mkdir -p "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$2"
    git -C "$dir" fetch -q --depth 1 origin "$3"
    git -C "$dir" -c advice.detachedHead=false checkout -q FETCH_HEAD
}

# fetch_paths NAME URL COMMIT PATH...: only PATHs of one commit (a partial, shallow clone)
fetch_paths() {
    local name="$1" url="$2" commit="$3" dir="$SRC/$1"
    shift 3
    if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
        return 0
    fi
    log "fetching $* of $name at $commit"
    rm -rf "${dir:?}"
    mkdir -p "$dir"
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
    git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$commit"
    git -C "$dir" update-ref HEAD FETCH_HEAD
    git -C "$dir" checkout -q FETCH_HEAD -- "$@"
}

# link TARGET LINKNAME: a symlink, rewritten only when it points elsewhere
link() {
    mkdir -p "$(dirname "$2")"
    if [ "$(readlink "$2" 2>/dev/null || true)" != "$1" ]; then
        ln -sfn "$1" "$2"
    fi
}

# update FILE: replace it with stdin only when the content differs (keeps make's time stamps)
update() {
    cat > "$1.new"
    if cmp -s "$1.new" "$1" 2>/dev/null; then
        rm -f "$1.new"
    else
        mv -f "$1.new" "$1"
    fi
}

# overlay_from_sdk SDK [FRAMEWORKS_SDK]: the overlay as links to SDK, all but usr/local, which
# is a real directory with what only the internal SDK carries. With FRAMEWORKS_SDK, the
# Kernel and DriverKit frameworks are links to that SDK's (the iPhoneOS SDK has neither, and
# iig needs both to read the .iig files; Apple's internal SDK has them).
overlay_from_sdk() {
    local sdk="$1" frameworks_sdk="${2:-}" entry name

    rm -rf "${OVERLAY:?}"
    mkdir -p "$OVERLAY/usr"
    for entry in "$sdk"/*; do
        name="$(basename "$entry")"
        case "$name" in
        usr) ;;
        System) [ -n "$frameworks_sdk" ] || link "$entry" "$OVERLAY/System" ;;
        *) link "$entry" "$OVERLAY/$name" ;;
        esac
    done
    if [ -n "$frameworks_sdk" ]; then
        mkdir -p "$OVERLAY/System/Library/Frameworks"
        for entry in "$sdk"/System/*; do
            [ "$(basename "$entry")" = Library ] || link "$entry" "$OVERLAY/System/$(basename "$entry")"
        done
        for entry in "$sdk"/System/Library/*; do
            [ "$(basename "$entry")" = Frameworks ] ||
                link "$entry" "$OVERLAY/System/Library/$(basename "$entry")"
        done
        for entry in "$sdk"/System/Library/Frameworks/* \
            "$frameworks_sdk/System/Library/Frameworks/Kernel.framework" \
            "$frameworks_sdk/System/Library/Frameworks/DriverKit.framework"; do
            link "$entry" "$OVERLAY/System/Library/Frameworks/$(basename "$entry")"
        done
    fi
    for entry in "$sdk"/usr/*; do
        [ "$(basename "$entry")" = local ] || link "$entry" "$OVERLAY/usr/$(basename "$entry")"
    done
}

# kernel_support_headers: the headers of the KDK's System/Library/KernelSupport that xnu-12377
# includes and Apple publishes nowhere else (makedefs/MakeInc.def puts that directory on the
# path when KDKROOT is set). Only what the published tree needs to compile, nothing of the
# libraries behind them; each was met in the build (2026-12-13):
#   TrustCache/        Apple's last published copy (xnu-8796.141.3, above): an older API than
#                      the one xnu-12377 was built against; it compiles
#   CoreEntitlements/V2/API.h, Kernel.h
#                      ours: xnu-12377 uses two of its types, through pointers only
#                      (libkern/libkern/amfi/amfi.h:74,318,348, libkern/amfi/amfi.c:6,18)
#   CodeSignature/Entitlements.h
#                      ours: four entitlement names (bsd/kern/kern_exec.c:1790-1793,
#                      bsd/net/necp_client.c:12241). The header is not published; the names
#                      are BrowserEngineKit's documented entitlements (host, rendering for the
#                      GPU process, networking, webcontent), so the kernel still applies its
#                      hardened-browser restrictions to the processes that hold them. Which
#                      constant maps to which name is our reading, not Apple's header (Q131)
kernel_support_headers() {
    local ks="$KDK/System/Library/KernelSupport" f

    mkdir -p "$ks/TrustCache" "$ks/CoreEntitlements/V2" "$ks/CodeSignature"
    for f in API.h RawTypes.h Return.h Types.h TypesConfig.h; do
        update "$ks/TrustCache/$f" <"$SRC/xnu-8796/EXTERNAL_HEADERS/TrustCache/$f"
    done
    # DarwinTV (ADR 0023): the macOS kext ABI variant (DTV_KEXT_ABI_MACOSX=1) builds against the
    # TrustCache layout macOS 27.2.1's AppleMobileFileIntegrity uses, not xnu-8796's (Q173), so
    # Types.h carries both under #if defined(DARWIN_TV_KEXT_ABI_MACOSX).  update() above restores
    # the pristine copy on every run, so the patch is re-applied after it, once per run.
    if ! grep -q 'DARWIN_TV_KEXT_ABI_MACOSX' "$ks/TrustCache/Types.h"; then
        patch -p1 -d "$ks/TrustCache" \
            <"$(dirname "${BASH_SOURCE[0]}")/patches/trustcache-types-macos27.patch" \
            || die "scripts/xnu/patches/trustcache-types-macos27.patch does not apply to $ks/TrustCache/Types.h"
    fi
    update "$ks/CoreEntitlements/V2/API.h" <<'EOF'
/* darwin-pi5 stand-in (scripts/xnu/deps.sh) for the KDK's CoreEntitlements V2 API: empty. */
EOF
    update "$ks/CoreEntitlements/V2/Kernel.h" <<'EOF'
/*
 * darwin-pi5 stand-in (scripts/xnu/deps.sh) for the KDK's CoreEntitlements V2 kernel header:
 * the two types xnu-12377 names, opaque. The kernel only stores and passes pointers to them.
 */
#ifndef DARWIN_PI5_STANDIN_CE_V2_KERNEL_H
#define DARWIN_PI5_STANDIN_CE_V2_KERNEL_H
typedef struct _CEKernelAPI CEKernelAPI_t;
typedef struct _CEContext CEContext_t;
#endif
EOF
    update "$ks/CodeSignature/Entitlements.h" <<'EOF'
/*
 * darwin-pi5 stand-in (scripts/xnu/deps.sh) for the KDK's CodeSignature/Entitlements.h: the
 * four entitlement names xnu-12377 checks. The header is not published: the names are the
 * entitlements BrowserEngineKit documents, the GPU constant mapped to the rendering one (our
 * reading, darwin-pi5 Q131), so a process that holds one is still taken for a browser engine.
 */
#ifndef DARWIN_PI5_STANDIN_CODESIGNATURE_ENTITLEMENTS_H
#define DARWIN_PI5_STANDIN_CODESIGNATURE_ENTITLEMENTS_H
#define kCSWebBrowserHostEntitlement        "com.apple.developer.web-browser-engine.host"
#define kCSWebBrowserGPUEntitlement         "com.apple.developer.web-browser-engine.rendering"
#define kCSWebBrowserNetworkEntitlement     "com.apple.developer.web-browser-engine.networking"
#define kCSWebBrowserWebContentEntitlement  "com.apple.developer.web-browser-engine.webcontent"
#endif
EOF
}

stage1() {
    local sdk mac_sdk cc_kext base f

    for tool in git xcrun perl python3 unifdef; do
        command -v "$tool" >/dev/null 2>&1 || die "not installed: $tool"
    done
    sdk="$(xcrun -sdk "$SDK_NAME" -show-sdk-path)"
    mac_sdk="$(SDKROOT=macosx xcrun -sdk macosx -show-sdk-path)"
    [ -d "$sdk/usr/include" ] || die "no $PLATFORM SDK headers in $sdk"
    [ -d "$mac_sdk/usr/include" ] || die "no macOS SDK headers in $mac_sdk"
    cc_kext="$(xcrun clang -print-runtime-dir)/libclang_rt.cc_kext.a"
    [ -f "$cc_kext" ] || die "Xcode does not ship $cc_kext"

    # The SDK the kernel is built against: Xcode's SDK of the platform (build-xnu.sh), as
    # links, plus usr/local. The macOS SDK carries Kernel.framework and DriverKit.framework
    # itself; for the iPhoneOS SDK, the macOS SDK's stand in.
    base="$OVERLAY.base"
    if [ ! -d "$OVERLAY/usr/include" ] || [ "$(cat "$base" 2>/dev/null || true)" != "$sdk $mac_sdk" ]; then
        log "building the SDK overlay $PLATFORM.xnu.sdk from $sdk"
        if [ "$PLATFORM" = MacOSX ]; then
            overlay_from_sdk "$sdk"
        else
            overlay_from_sdk "$sdk" "$mac_sdk"
        fi
        echo "$sdk $mac_sdk" >"$base"
    fi

    fetch AvailabilityVersions "$AVAILABILITYVERSIONS_URL" "$AVAILABILITYVERSIONS_COMMIT"
    fetch libdispatch "$LIBDISPATCH_URL" "$LIBDISPATCH_COMMIT"
    fetch libpthread "$LIBPTHREAD_URL" "$LIBPTHREAD_COMMIT"
    fetch_paths xnu-8796 "$XNU_8796_URL" "$XNU_8796_COMMIT" EXTERNAL_HEADERS/TrustCache

    # usr/local/libexec/availability.pl: bsd/sys/make_symbol_aliasing.sh runs it. It runs
    # `availability` from its own directory, which reads availability.dsl beside itself.
    mkdir -p "$LOCAL/libexec" "$LOCAL/include/kernel/os" "$LOCAL/include/os" "$KLIBS"
    for f in availability.pl availability availability.dsl; do
        update "$LOCAL/libexec/$f" <"$SRC/AvailabilityVersions/$f"
    done
    chmod +x "$LOCAL/libexec/availability.pl" "$LOCAL/libexec/availability"

    # The kernel's half of libdispatch's firehose buffer header: the same unifdef flags as
    # libdispatch's own xcodeconfig/libfirehose_kernel.xcconfig (COPY_HEADERS_UNIFDEF_FLAGS;
    # unifdef exits 1 when it removed lines), and the firehose types it is compiled with.
    {
        unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 \
            -UOS_VOUCHER_ACTIVITY_SPI "$SRC/libdispatch/os/firehose_buffer_private.h" || [ $? -eq 1 ]
    } | update "$LOCAL/include/kernel/os/firehose_buffer_private.h"
    update "$LOCAL/include/os/firehose_types.defs" \
        <"$SRC/libdispatch/src/firehose/firehose_types.defs"

    # -lcc_kext: Xcode's own compiler-rt built for kernel code
    link "$cc_kext" "$KLIBS/libcc_kext.a"
    link "$KLIBS" "$LOCAL/lib/kernel"

    # The kernel's private platform headers, which the KDK has and Xcode has not: an empty
    # directory, so that the -I the makefiles derive from KPINCDIR names one that exists
    # (-Wmissing-include-dirs is an error). The same for the platform libraries XNU adds a -L
    # for (LDFLAGS_KERNEL_SDK), and, new in xnu-12377 (INCFLAGS_SDK), for iBoot's headers and
    # AppleFeatures.
    mkdir -p "$LOCAL/include/kernel/platform" "$KLIBS/platform" "$LOCAL/include/iBoot" \
        "$LOCAL/include/kernel/AppleFeatures"

    # KDKROOT (build-xnu.sh): xnu-12377 links the KDK's binary support library of the machine
    # configuration, System/Library/KernelSupport/lib<machine>.os.<kernel config>.a
    # (makedefs/MakeInc.def, -force_load), which is under KDKROOT or, with none, under the host's
    # /System. A KDKROOT of empty directories, where the makefiles add a -I or a -L under it;
    # stage2 puts a stand-in for the library in it.
    mkdir -p "$KDK/System/Library/KernelSupport" "$KDK/usr/local/include/kernel/platform" \
        "$KDK/usr/local/lib/kernel/platform" \
        "$KDK/System/Library/Frameworks/Kernel.framework/Versions/A/Headers/platform"
    kernel_support_headers

    log "stage1 done: SDK overlay $OVERLAY"
}

# --- the kernel half of libpthread ----------------------------------------------------------
# The components of the exported headers that make up the Kernel framework, in the order the
# kernel's own compile lines name them (makedefs/MakeInc.def, INCFLAGS_IMPORT).
FRAME_COMPONENTS=(osfmk bsd libkern iokit pexpert libsa security san)

# KPINCFRAME_UNIFDEF of makedefs/MakeInc.def for the platform: the flags installhdrs gives
# unifdef for the private headers of Kernel.framework, the ones the KDK hands a kernel extension.
# PLATFORM_UNIFDEF first: -D for the platform, -U for every other of SUPPORTED_PLATFORMS
# (makedefs/MakeInc.cmd); then XNU_PRIVATE_UNIFDEF, the rest of KPINCFRAME_UNIFDEF and
# TEST_ONLY_GUARDS_UNIFDEF (SCHED_TEST_HARNESS, new in xnu-12377).
FRAME_UNIFDEF=()
for p in MacOSX DriverKit ExclaveKit ExclaveCore iPhoneSimulator iPhoneNanoSimulator tvSimulator \
    AppleTVSimulator WatchSimulator XRSimulator iPhoneOS iPhoneOSNano tvOS AppleTVOS WatchOS XROS \
    BridgeOS; do
    if [ "$p" = "$PLATFORM" ]; then FRAME_UNIFDEF+=("-DXNU_PLATFORM_$p"); else FRAME_UNIFDEF+=("-UXNU_PLATFORM_$p"); fi
done
FRAME_UNIFDEF+=(
    -UMACH_KERNEL_PRIVATE -UBSD_KERNEL_PRIVATE -UIOKIT_KERNEL_PRIVATE -ULIBKERN_KERNEL_PRIVATE
    -ULIBSA_KERNEL_PRIVATE -UPEXPERT_KERNEL_PRIVATE -UXNU_KERNEL_PRIVATE
    -UMODULES_SUPPORTED -DKERNEL_PRIVATE -DKERNEL -DPRIVATE -UDRIVERKIT -UXNU_LIBCXX_SDKROOT
    -UEXCLAVEKIT -UEXCLAVECORE -U_OPEN_SOURCE_ -U__OPEN_SOURCE__ -USCHED_TEST_HARNESS
)

# kernel_private_frame HDRS: build/kernel_private, the private headers of the Kernel framework
# made from the exported headers HDRS; made again when one of them, or the flags, changes
kernel_private_frame() {
    local hdrs="$1" dst="$BUILD/kernel_private" stamp="$BUILD/kernel_private.stamp"
    local d f

    if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "${FRAME_UNIFDEF[*]}" ] &&
        [ -z "$(find "$hdrs" -type f -newer "$stamp" -print -quit)" ]; then
        return 0
    fi
    log "making the Kernel framework's private headers from $hdrs"
    rm -rf "$dst"
    mkdir -p "$dst"
    for d in "${FRAME_COMPONENTS[@]}"; do
        cp -R "$hdrs/$d" "$dst/$d"
    done
    while IFS= read -r -d '' f; do
        # unifdef exits 1 when it removed lines and 2 when it could not parse the file
        if unifdef "${FRAME_UNIFDEF[@]}" "$f" >"$f.unifdef"; then
            rm -f "$f.unifdef"
        elif [ $? -eq 1 ]; then
            mv -f "$f.unifdef" "$f"
        else
            die "unifdef failed on ${f#"$dst/"}"
        fi
    done < <(find "$dst" -type f -name '*.h' -print0)
    echo "${FRAME_UNIFDEF[*]}" >"$stamp"
}

# pthread_kernel ARCH: lib/kernel/libpthread_kern.a, the kernel half of libpthread.  Apple
# ships it as pthread.kext; a kernel that loads no kext carries it in its image instead
# (our patches add bsd/pthread/pthread_static.c; Apple's tree does not link it).  The three
# sources are those of the kext target of libpthread.xcodeproj, unchanged.
#
# Apple's own settings for them are libpthread's xcodescripts/kext.xcconfig: -Os, gnu11 and the
# six macros below, and what Xcode compiles a kernel extension with: -mkernel, -nostdinc,
# -fno-builtin, KERNEL, KERNEL_PRIVATE and PRIVATE (-nostdlibinc, not -nostdinc: xnu-12377's
# EXTERNAL_HEADERS take stdbool.h and stdatomic.h from the compiler under XNU_KERNEL_PRIVATE,
# which kext.xcconfig defines, and refuse -nostdinc).  The headers are the Kernel framework's
# private ones (kernel_private_frame), not those the kernel's own files are compiled with: the
# kernel's view declares struct ksyn_waitq_element opaque (bsd/sys/pthread_internal.h) where
# libpthread defines it.
#   -Wno-int-conversion, -Wno-sign-conversion, -Wno-implicit-int-conversion
#                          warnings of today's clang in sources that predate them; the first
#                          is an error since clang 16
#   -isysroot, -m<platform>-version-min
#                          the platform of the kernel (build-xnu.sh), and no warning about a
#                          sysroot.  TargetConditionals.h, which libpthread includes for
#                          TARGET_OS_OSX, reads the deployment target; the SDK's usr/include is
#                          on the path for that header
#   -g                     its debug information ends in the kernel's dSYM
pthread_kernel() {
    local arch="$1" lp="$SRC/libpthread"
    local frame="$BUILD/kernel_private" obj="$BUILD/pthread"
    local sdk sdk_version component f
    local -a cflags objects=()

    sdk="$(xcrun -sdk "$SDK_NAME" -show-sdk-path)"
    sdk_version="$(xcrun -sdk "$SDK_NAME" -show-sdk-version)"
    kernel_private_frame "$XNU/BUILD/obj/EXPORT_HDRS"
    mkdir -p "$obj"
    cflags=(
        -arch "$arch" -c -Os -g -mkernel -nostdlibinc -fno-builtin -fno-common -std=gnu11
        -isysroot "$sdk" "$VERSION_MIN=$sdk_version"
        -Wno-int-conversion -Wno-sign-conversion -Wno-implicit-int-conversion -Wno-packed
        -DKERNEL=1 -DKERNEL_PRIVATE=1 -DPRIVATE=1
        -DXNU_KERNEL_PRIVATE=1 -DMACH_KERNEL_PRIVATE=1 -DABSOLUTETIME_SCALAR_TYPE
        -DNEEDS_SCHED_CALL_T -D__PTHREAD_EXPOSE_INTERNALS__
        "-I$lp" "-I$lp/private" "-I$lp/include"
    )
    for component in "${FRAME_COMPONENTS[@]}"; do
        cflags+=("-I$frame/$component")
    done
    cflags+=("-I$XNU/EXTERNAL_HEADERS" "-isystem$sdk/usr/include")
    log "building libpthread_kern.a ($arch)"
    for f in kern_init kern_support kern_synch; do
        xcrun clang "${cflags[@]}" -o "$obj/$f.o" "$lp/kern/$f.c"
        objects+=("$obj/$f.o")
    done
    # The symbols of a kext are its own; in a static link they would be the kernel's.  pthread_kern
    # and current_uthread() are defined on both sides (bsd/pthread/pthread_shims.c,
    # bsd/kern/kern_proc.c), each pair with a meaning of its own: pthread_kext_register() hands
    # the callbacks to libpthread's pthread_kern.  Linked into one object that exports nothing
    # but the start function, the component keeps its own: the rest becomes private to it.
    printf '_pthread_start\n' >"$obj/exported_symbols"
    xcrun ld -r -arch "$arch" -o "$obj/libpthread_kern.o" "${objects[@]}" \
        -exported_symbols_list "$obj/exported_symbols"
    xcrun libtool -static -o "$KLIBS/libpthread_kern.a" "$obj/libpthread_kern.o"
}

# support_library ARCH: a stand-in for the KDK's binary support library of each machine and
# kernel configuration built (KERNEL_CONFIGS, MACHINE_CONFIGS, from build-xnu.sh): an archive
# of one object that defines nothing. The KDK's holds code Apple does not publish; what the
# kernel needs from it is what the link reports undefined.
support_library() {
    local arch="$1" obj="$BUILD/support" config machine
    mkdir -p "$obj"
    xcrun clang -arch "$arch" -c -x c /dev/null -o "$obj/empty.o"
    for config in ${KERNEL_CONFIGS:-RELEASE}; do
        for machine in ${MACHINE_CONFIGS:-VMAPPLE}; do
            xcrun libtool -static -no_warning_for_no_symbols \
                -o "$KDK/System/Library/KernelSupport/lib$machine.os.$config.a" "$obj/empty.o"
        done
    done
}

stage2() {
    local hdrs="$XNU/BUILD/obj/EXPORT_HDRS" obj="$BUILD/firehose"
    local arch="${XNU_ARCH:-arm64e}"
    local machine="${XNU_MACHINE_FLAGS:--DARM64_BOARD_CONFIG_VMAPPLE}"
    local -a cflags

    [ -d "$hdrs/osfmk" ] || die "no exported headers in $hdrs (run: make exporthdrs)"
    [ -d "$LOCAL/lib/kernel" ] || die "stage1 has not been done"
    mkdir -p "$obj"

    # Apple's own settings for this object are xcodeconfig/libfirehose_kernel.xcconfig:
    # -mkernel -nostdinc, KERNEL=1 DISPATCH_USE_DTRACE=0 and the two OS_ATOMIC_CONFIG_*
    # defines. The Kernel.framework headers it names are the kernel tree's exported ones
    # here (the SDK's are newer than the sources); KERNEL_PRIVATE and XNU_KERNEL_PRIVATE
    # open their private parts, as the kernel build defines them. -nostdlibinc rather than
    # -nostdinc, as the kernel's own files (makedefs/MakeInc.def, CFLAGS_GEN): under
    # XNU_KERNEL_PRIVATE, xnu-12377's EXTERNAL_HEADERS/stdatomic.h takes the compiler's own
    # header with #include_next.
    # shellcheck disable=SC2206  # XNU_MACHINE_FLAGS: one word per flag, on purpose
    cflags=(
        -arch "$arch" -c -Os -mkernel -nostdlibinc -fno-builtin -Wno-packed
        -DKERNEL=1 -DKERNEL_PRIVATE=1 -DXNU_KERNEL_PRIVATE -DPRIVATE=1
        -D__DARWIN_64_BIT_INO_T=1 -DDISPATCH_USE_DTRACE=0 -DOS_FIREHOSE_SPI=1
        -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0
        $machine
        "-I$SRC/libdispatch" "-I$SRC/libdispatch/src" "-I$SRC/libdispatch/src/firehose"
        "-I$hdrs/osfmk" "-I$hdrs/bsd" "-I$hdrs/libkern" "-I$hdrs/libkern/os" "-I$hdrs/pexpert"
        "-I$hdrs/iokit" "-I$hdrs/security"
        "-I$XNU/libkern/firehose" "-I$XNU/EXTERNAL_HEADERS" "-I$LOCAL/include/kernel"
    )
    log "building libfirehose_kernel.a ($arch)"
    xcrun clang "${cflags[@]}" -o "$obj/firehose_buffer.o" \
        "$SRC/libdispatch/src/firehose/firehose_buffer.c"
    xcrun libtool -static -o "$KLIBS/libfirehose_kernel.a" "$obj/firehose_buffer.o"
    pthread_kernel "$arch"
    support_library "$arch"
    log "stage2 done: $KLIBS/libfirehose_kernel.a, $KLIBS/libpthread_kern.a"
}

case "$STAGE" in
stage1) stage1 "$@" ;;
stage2) stage2 "$@" ;;
*) usage ;;
esac
