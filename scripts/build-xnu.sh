#!/usr/bin/env bash
# Build the XNU kernel from the pristine third_party/xnu checkout plus patches/, with Xcode
# alone: no KDK. What the KDK normally ships is supplied by scripts/xnu/deps.sh (an SDK
# overlay and the static libraries the kernel links). On this branch the tree is
# xnu-12377.121.6 (macOS 26.5), the kernel of the macOS 27 route.
#
#   scripts/build-xnu.sh [-j JOBS] [-k] [--deps-only] [--no-patches] [MAKE_VARIABLE=VALUE ...]
#
#   -j JOBS        parallel compiles (default: the logical CPUs)
#   -k             keep going after an error, to collect several (make -k)
#   --deps-only    fetch and build the dependencies, do not touch the kernel tree
#   --no-patches   do not run scripts/apply-patches.sh first: Apple's tree as published
#   MAKE_VARIABLE=VALUE   passed to XNU's make as is, after the ones set here; one of the
#                    settings below, given this way, is set here too
#
# Environment:
#   XNU_TREE         the kernel tree to build (default: third_party/xnu); a git worktree of it
#                    for a second line of work, built one at a time (the dependencies are shared)
#   KERNEL_CONFIGS=RELEASE   ARCH_CONFIGS=ARM64      the kernel configurations to build
#   MACHINE_CONFIGS=VMAPPLE  a machine configuration, as named in makedefs/MakeInc.def:
#                    Apple's (VMAPPLE, the arm64 virtual machine, XNU's own default; T8101,
#                    T6000, ...) or one our patches add (BCM2712)
#   XNU_PLATFORM     MacOSX or iPhoneOS: XNU's PLATFORM, and the Xcode SDK (macosx or
#                    iphoneos) the overlay is made from. Default: from the first machine
#                    configuration, MacOSX for Apple's (VMAPPLE, T*), iPhoneOS for ours
#                    (BCM*, embedded like Apple's own phone boards); give it to build one of
#                    ours for macOS (XNU_PLATFORM=MacOSX MACHINE_CONFIGS=BCM2712)
#   XNU_ARCH         the Mach-O architecture the kernel is compiled for. Default: arm64e for
#                    Apple's machine configurations (XNU's own fallback without a device map),
#                    plain arm64 for ours: the Raspberry Pi CPUs have no pointer
#                    authentication
#   XNU_TARGET=build  XNU make target. `build` links the kernel and nothing else; `all`
#                    (XNU's default) also builds the kext symbol sets of config/.
#   XNU_MACHINE_FLAGS   defines for the library the scripts compile themselves (deps.sh);
#                    defaults to the board define of the first machine configuration
#   RC_DARWIN_KERNEL_VERSION=25.5.0   the kernel's version (XNU reads it from System.kext in
#                    the SDK or KDK; Xcode's SDKs carry none). macOS 26.5 is Darwin 25.5.0
#
# Output: third_party/xnu/BUILD/obj/<KERNEL>_<ARCH>_<MACHINE>/kernel.<kernel>.<machine>: the
# name XNU gives the kernel on macOS, and on the embedded platform a link to
# mach.<kernel>.<machine>, the name it gives it there; the logs in
# third_party/xnu-deps-12377/logs/. Runs from any directory, needs nothing but Xcode, git, perl
# and python3; nothing is installed and nothing outside the repository is written.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
XNU="${XNU_TREE:-$ROOT/third_party/xnu}"
# The xnu-8796 dependencies of the frozen 13.5 route stay in third_party/xnu-deps
DEPS="$ROOT/third_party/xnu-deps-12377"
LOGS="$DEPS/logs"
XNU_TAG=xnu-12377.121.6

KERNEL_CONFIGS="${KERNEL_CONFIGS:-RELEASE}"
ARCH_CONFIGS="${ARCH_CONFIGS:-ARM64}"
MACHINE_CONFIGS="${MACHINE_CONFIGS:-VMAPPLE}"
XNU_PLATFORM="${XNU_PLATFORM:-}"
XNU_ARCH="${XNU_ARCH:-}"
XNU_TARGET="${XNU_TARGET:-build}"
XNU_MACHINE_FLAGS="${XNU_MACHINE_FLAGS:-}"
RC_DARWIN_KERNEL_VERSION="${RC_DARWIN_KERNEL_VERSION:-25.5.0}"

log() { echo "==> $*"; }
die() { echo "error: $*" >&2; exit 1; }

usage() { sed -n '2,41p' "${BASH_SOURCE[0]}" >&2; exit 2; }

# --- arguments ------------------------------------------------------------------------------
JOBS="$(sysctl -n hw.logicalcpu)"
DEPS_ONLY=0
APPLY_PATCHES=1
KEEP_GOING=
EXTRA=()

# set_setting NAME=VALUE: a make variable that names one of the settings above sets it here
# too, because the summary and the kernel.* link follow these variables, not make's
set_setting() {
    case "$1" in
    KERNEL_CONFIGS=*) KERNEL_CONFIGS="${1#*=}" ;;
    ARCH_CONFIGS=*) ARCH_CONFIGS="${1#*=}" ;;
    MACHINE_CONFIGS=*) MACHINE_CONFIGS="${1#*=}" ;;
    XNU_PLATFORM=*) XNU_PLATFORM="${1#*=}" ;;
    XNU_ARCH=*) XNU_ARCH="${1#*=}" ;;
    XNU_TARGET=*) XNU_TARGET="${1#*=}" ;;
    XNU_MACHINE_FLAGS=*) XNU_MACHINE_FLAGS="${1#*=}" ;;
    RC_DARWIN_KERNEL_VERSION=*) RC_DARWIN_KERNEL_VERSION="${1#*=}" ;;
    *) return 1 ;;
    esac
}

while [ $# -gt 0 ]; do
    case "$1" in
    -j | --jobs)
        [ $# -ge 2 ] || usage
        JOBS="$2"
        shift 2
        ;;
    -j*)
        JOBS="${1#-j}"
        shift
        ;;
    -k | --keep-going)
        KEEP_GOING=-k
        shift
        ;;
    --deps-only)
        DEPS_ONLY=1
        shift
        ;;
    --no-patches)
        APPLY_PATCHES=0
        shift
        ;;
    -h | --help)
        usage
        ;;
    -*)
        die "unknown option $1"
        ;;
    *=*)
        set_setting "$1" || true
        EXTRA+=("$1")
        shift
        ;;
    *)
        die "unexpected argument $1 (make variables are written NAME=VALUE)"
        ;;
    esac
done

# The board define of the library the scripts compile themselves (deps.sh, stage2). make
# takes the full flags of every configuration from makedefs/MakeInc.def
# (MACHINE_FLAGS_ARM64_<configuration>); this one follows the first configuration named.
if [ -z "$XNU_MACHINE_FLAGS" ]; then
    XNU_MACHINE_FLAGS="-DARM64_BOARD_CONFIG_${MACHINE_CONFIGS%% *}"
fi

# The platform and the architecture follow the first machine configuration unless given:
# Apple's are Macs and its virtual machine (makedefs/MakeInc.def, SUPPORTED_ARM64_MACHINE_CONFIGS),
# ours are boards without pointer authentication, built for the embedded platform so far.
case "${MACHINE_CONFIGS%% *}" in
VMAPPLE | T[0-9]*) apple_machine=1 ;;
*) apple_machine=0 ;;
esac
if [ -z "$XNU_PLATFORM" ]; then
    if [ "$apple_machine" -eq 1 ]; then XNU_PLATFORM=MacOSX; else XNU_PLATFORM=iPhoneOS; fi
fi
if [ -z "$XNU_ARCH" ]; then
    if [ "$apple_machine" -eq 1 ]; then XNU_ARCH=arm64e; else XNU_ARCH=arm64; fi
fi
case "$XNU_PLATFORM" in
MacOSX) SDK_NAME=macosx ;;
iPhoneOS) SDK_NAME=iphoneos ;;
*) die "XNU_PLATFORM must be MacOSX or iPhoneOS, not $XNU_PLATFORM" ;;
esac
OVERLAY="$DEPS/sdk/$XNU_PLATFORM.xnu.sdk"
export XNU_PLATFORM XNU_ARCH XNU_MACHINE_FLAGS

# --- what the machine needs -----------------------------------------------------------------
for tool in xcrun git perl /usr/bin/make; do
    command -v "$tool" >/dev/null 2>&1 || die "$tool is not installed"
done
SDKVERSION="$(xcrun -sdk "$SDK_NAME" -show-sdk-version 2>/dev/null)" ||
    die "xcrun does not find the $XNU_PLATFORM SDK (xcode-select -p says: $(xcode-select -p 2>/dev/null || true))"
[ -e "$XNU/.git" ] || die "$XNU is missing; run scripts/fetch-xnu.sh first"
git -C "$XNU" merge-base --is-ancestor "$XNU_TAG" HEAD 2>/dev/null ||
    die "$XNU does not contain $XNU_TAG (HEAD: $(git -C "$XNU" describe --tags --always 2>/dev/null || echo '?')); the patches are made for that tag"
mkdir -p "$LOGS"

# --- dependencies: sources, SDK overlay -----------------------------------------------------
log "dependencies (scripts/xnu/deps.sh, $XNU_PLATFORM)"
"$ROOT/scripts/xnu/deps.sh" "$DEPS" stage1
[ "$DEPS_ONLY" -eq 0 ] || exit 0

# --- patches --------------------------------------------------------------------------------
if [ "$APPLY_PATCHES" -eq 1 ]; then
    "$ROOT/scripts/apply-patches.sh"
fi

# --- the kernel's make ----------------------------------------------------------------------
# SDKVERSION and PLATFORM are given because xcrun cannot read them from the overlay
# (it answers -show-sdk-path and -find for a directory, nothing else). KPINCDIR points at
# the overlay's empty stand-in for the KDK's Kernel framework private platform headers, and
# KDKROOT at deps.sh's stand-in for the rest of the KDK (the binary support library).
# RC_DARWIN_KERNEL_VERSION: XNU reads it from the SDK's or the KDK's System.kext otherwise.
# DO_CTFMERGE: the DTrace tools (ctfconvert, ctfmerge) do not ship with Xcode, so the kernel
# carries no CTF.
# CFLAGS_EXTRA, XNU's hook at the end of CFLAGS (makedefs/MakeInc.def; C and C++): the
# warnings Xcode 27.2's clang (Apple clang 21) raises in xnu-12377's published sources, which
# -Weverything and -Werror make errors. Each was met in the build of VMAPPLE (2026-12-13, the
# errors counted with `make -k`); all but the first stay warnings, counted in the log:
#   -Wno-reserved-identifier   off: every `__`-prefixed name the exported headers declare
#                              (san/memintrinsics.h, osfmk/string.h, ...), 127,817 errors
#                              before the build was stopped
#   -Wno-error=unused-but-set-variable     322 (OSKext.cpp, fsw_dp.c, vm_compressor.c, ...)
#   -Wno-error=pointer-to-int-cast          37 (necp.c, arm/unix_signal.c, ...)
#   -Wno-error=implicit-int-float-conversion  19 (classq_fq_codel.c, tcp_prague.c, pe_serial.c)
#   -Wno-error=gnu-folding-constant         15 (kern_sig.c, in_arp.c, mach_kernelrpc.c, ...)
#   -Wno-error=void-pointer-to-int-cast     11 (kern_mib.c, kern_sysctl.c, systrace.c, ...)
#   -Wno-error=void-pointer-to-enum-cast     3 (thread_call.c, kperfbsd.c)
CFLAGS_EXTRA_WARNINGS=(
    -Wno-reserved-identifier
    -Wno-error=unused-but-set-variable
    -Wno-error=pointer-to-int-cast
    -Wno-error=implicit-int-float-conversion
    -Wno-error=gnu-folding-constant
    -Wno-error=void-pointer-to-int-cast
    -Wno-error=void-pointer-to-enum-cast
)
# SDKROOT in the environment as well: make keeps a command-line variable out of the
# commands' environment, and the clang driver takes the platform (which -platform_version
# it hands the linker) from the SDKROOT it finds there whenever a command carries no
# -m<os>-version-min flag. XNU's LTO pre-link is such a command (makedefs/MakeInc.kernel).
# The deployment target too, for the same command: without it the driver hands the linker
# 27.0 on this Mac, and ld warns once per object built for the SDK's version.
export SDKROOT="$OVERLAY"
case "$XNU_PLATFORM" in
MacOSX) export MACOSX_DEPLOYMENT_TARGET="$SDKVERSION" ;;
iPhoneOS) export IPHONEOS_DEPLOYMENT_TARGET="$SDKVERSION" ;;
esac

MAKE=(
    "SDKROOT=$OVERLAY"
    "KERNEL_CONFIGS=$KERNEL_CONFIGS"
    "ARCH_CONFIGS=$ARCH_CONFIGS"
    "MACHINE_CONFIGS=$MACHINE_CONFIGS"
    "ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=$XNU_ARCH"
    "SDKVERSION=$SDKVERSION"
    "PLATFORM=$XNU_PLATFORM"
    "KPINCDIR=usr/local/include/kernel"
    "DO_CTFMERGE=0"
    "RC_DARWIN_KERNEL_VERSION=$RC_DARWIN_KERNEL_VERSION"
    "KDKROOT=$DEPS/kdk"
    "CFLAGS_EXTRA=${CFLAGS_EXTRA_WARNINGS[*]}"
    ${EXTRA[@]+"${EXTRA[@]}"}
)

# Objects of two architectures would share BUILD/obj: start over when the architecture changes
ARCHFILE="$XNU/BUILD/obj/.build-xnu-arch"
if [ -f "$ARCHFILE" ] && [ "$(cat "$ARCHFILE")" != "$XNU_ARCH" ]; then
    log "architecture changed ($(cat "$ARCHFILE") -> $XNU_ARCH): discarding BUILD/obj"
    rm -rf "${XNU}/BUILD/obj"
fi

# Every component's exported headers are on every include path, and -Werror makes a missing
# directory an error; libsa exports none.
mkdir -p "$XNU/BUILD/obj/EXPORT_HDRS/libsa"

# xnumake TARGET: make, logged and quiet. /usr/bin/make: XNU's makefiles want Apple's GNU make 3.81.
xnumake() {
    local target="$1" logfile
    logfile="$LOGS/$target.log"
    mkdir -p "$XNU/BUILD/obj"
    echo "$XNU_ARCH" >"$ARCHFILE"
    /usr/bin/make -C "$XNU" -j"$JOBS" ${KEEP_GOING:+"$KEEP_GOING"} "${MAKE[@]}" "$target" >"$logfile" 2>&1
}

# report_error LOG: the first error and what follows it, not the whole log
report_error() {
    local logfile="$1"
    echo "failed: $(count_errors "$logfile") error lines in ${logfile#"$ROOT/"}; the first:" >&2
    grep -E -m1 -A6 "$ERROR_PATTERN" "$logfile" >&2 || tail -15 "$logfile" >&2
}

# shellcheck disable=SC2016  # the back-reference is for grep -E
ERROR_PATTERN=': error:|fatal error:|Undefined symbols|Error [0-9]+$|No such file or directory|Unable to locate|No rule to make target|Can.t locate|command not found|unknown option|unknown argument'
count_errors() { grep -cE "$ERROR_PATTERN" "$1" || true; }

log "exporting the kernel headers"
xnumake exporthdrs || { report_error "$LOGS/exporthdrs.log"; exit 1; }

# The firehose library is compiled against those headers: rebuilt on every run (one file)
log "kernel static libraries (scripts/xnu/deps.sh)"
KERNEL_CONFIGS="$KERNEL_CONFIGS" MACHINE_CONFIGS="$MACHINE_CONFIGS" "$ROOT/scripts/xnu/deps.sh" "$DEPS" stage2

log "building XNU ($KERNEL_CONFIGS $ARCH_CONFIGS $MACHINE_CONFIGS, $XNU_PLATFORM, $XNU_ARCH, -j$JOBS)"
xnumake "$XNU_TARGET" || { report_error "$LOGS/$XNU_TARGET.log"; exit 1; }

# --- what was built -------------------------------------------------------------------------
# summarize KERNEL: size, segments, entry point, undefined symbols; fails if one is undefined
summarize() {
    local kernel="$1" undefined
    echo "kernel: $kernel ($(stat -L -f %z "$kernel") bytes)"
    otool -l "$kernel" | awk '
        /cmd LC_SEGMENT_64/     { in_segment = 1; in_thread = 0; next }
        /cmd LC_UNIXTHREAD/     { in_thread = 1; in_segment = 0; next }
        in_segment && /segname/   { name = $2 }
        in_segment && /vmaddr/    { vmaddr = $2 }
        in_segment && /vmsize/    { vmsize = $2 }
        in_segment && /fileoff/   { fileoff = $2 }
        in_segment && /filesize/  { printf "  segment %-16s vmaddr %-18s vmsize %-18s fileoff %-12s filesize %s\n", name, vmaddr, vmsize, fileoff, $2 }
        in_thread && /[[:space:]]pc[[:space:]]/ { printf "  entry pc %s (LC_UNIXTHREAD)\n", $NF }
    '
    undefined="$(nm -u "$kernel" | wc -l | tr -d ' ')"
    echo "  undefined symbols: $undefined"
    [ "$undefined" -eq 0 ]
}

status=0
for config in $KERNEL_CONFIGS; do
    for arch in $ARCH_CONFIGS; do
        for machine in $MACHINE_CONFIGS; do
            dir="$XNU/BUILD/obj/${config}_${arch}_${machine}"
            name="$(printf '%s' "$config" | tr '[:upper:]' '[:lower:]').$(printf '%s' "$machine" | tr '[:upper:]' '[:lower:]')"
            kernel="$dir/kernel.$name"
            # XNU names the kernel `mach.<kernel>.<machine>` on the embedded platform and
            # `kernel.<kernel>.<machine>` on macOS (makedefs/MakeInc.def, KERNEL_FILE_NAME):
            # kernel.* is a link to the one XNU built, so that both names lead to it
            if [ -f "$dir/mach.$name" ] && [ "$(readlink "$kernel" 2>/dev/null || true)" != "mach.$name" ]; then
                ln -sfn "mach.$name" "$kernel"
            fi
            if [ -f "$kernel" ]; then
                summarize "$kernel" || status=1
            else
                echo "no kernel at ${kernel#"$ROOT/"}" >&2
                status=1
            fi
        done
    done
done
exit "$status"
