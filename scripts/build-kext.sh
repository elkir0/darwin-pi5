#!/usr/bin/env bash
# Build kexts/DtvGraphics and place it in a prelinked kernel, the way ADR 0020 decides:
# the kext is compiled here, linked by Apple's linker at the final addresses tools/prelink
# plans for it, and placed after the closure by tools/prelink.
#
#   scripts/build-kext.sh --kernel K --kernel-symbols K_UNSTRIPPED --collection KC \
#       --output OUT.macho [--report R.json] -- <the tools.prelink arguments of the closure>
#   scripts/build-kext.sh ... --check-only ...     steps 1 to 5 only: compile, link, check the
#       vtables; a driver that calls a kernel function K does not export yet passes them
#
# Steps, all outputs under build/kexts/:
#   1. tools/kexthdr generate writes the C++ declarations of Apple's IOMobileFramebufferLegacy,
#      IOAccelerator, IOEthernetController, IO80211Controller, IO80211InfraProtocol (the Wi-Fi
#      card as macOS's own), IONetworkInterface/IOEthernetInterface,
#      IOBlockStorageDevice, IOHIDDevice, IOHIDEventDriver, IOPCIHostBridge,
#      IOSerialStreamSync/IORS232SerialStreamSync (the port of Bluetooth) and
#      IONVRAMController (the NVRAM kept on the disk: a class of the kernel, whose slot its
#      kernel entry does not export is named from our kernel)
#      into build/kexts/gen/ (read from the collection at build time, never committed);
#      IOEthernetController's pure slot 362,
#      getHardwareAddress(IOEthernetAddress*), which no Apple subclass of the collection
#      implements, is named with --pure-name, and IOBlockStorageDevice's 14 pure slots are named
#      from AppleVirtIOBlockStorageDevice, which implements them all;
#   2. the sources of kexts/DtvGraphics compile with Xcode's clang, -target
#      arm64-apple-macos13.0 -mkernel -fapple-kext, against the variant's exported headers
#      (XNU_EXPORT_HDRS, default third_party/xnu/BUILD/obj/EXPORT_HDRS);
#   3. tools.prelink --external-plan writes build/kexts/plan.json: one address per kext
#      segment, the 16 KiB-aligned end of its family, and the ld -kext -segaddr flags;
#   4. ld -kext links the kext at those addresses: build/kexts/DtvGraphics (no -lkmod, the
#      SDK's libkmod.a has no arm64 slice; the kernel runs the static constructors itself);
#   5. tools/kexthdr check compares our classes' vtables with Apple's, slot by slot;
#   6. tools.prelink --external-kext places the kext after the closure and writes OUT.macho
#      and the JSON report.
#
# The arguments after -- are the tools.prelink arguments of the closure (--root ..., --anchor ...,
# --drop-personality ..., --probe-score ..., --rewrite-pac, ...): passed through unchanged to both
# tools.prelink runs below.  The kext's OSBundleLibraries join the roots.
#
# Environment:
#   XNU_EXPORT_HDRS   the variant's exported headers (default
#                      third_party/xnu/BUILD/obj/EXPORT_HDRS)
#
# Run from the repository with the virtualenv active (python3 -m tools....), like
# make check.  Needs Xcode (xcrun clang/clang++/ld) and a demangler for tools/kexthdr.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
export PYTHONPATH="$ROOT${PYTHONPATH:+:$PYTHONPATH}"

KERNEL=""
KERNEL_SYMBOLS=""
COLLECTION=""
OUTPUT=""
REPORT=""
CLOSURE_ARGS=()
CHECK_ONLY=0

usage() {
    cat >&2 <<'EOF'
usage: scripts/build-kext.sh --kernel K --kernel-symbols K_UNSTRIPPED --collection KC \
    (--output OUT.macho [--report R.json] | --check-only) -- <the tools.prelink arguments of the closure>

Builds kexts/DtvGraphics (ADR 0020) and prelinks it into a kernel: the kext is linked by
ld -kext at the addresses build/kexts/plan.json gives its segments and tools/prelink places it
after the closure, writing OUT.macho and the report.  Everything lands under build/kexts/.
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --kernel) KERNEL="${2:?--kernel needs the kernel image}"; shift 2 ;;
        --kernel-symbols) KERNEL_SYMBOLS="${2:?--kernel-symbols needs the unstripped image}"; shift 2 ;;
        --collection) COLLECTION="${2:?--collection needs the MH_FILESET collection}"; shift 2 ;;
        --output) OUTPUT="${2:?--output needs the prelinked image to write}"; shift 2 ;;
        --report) REPORT="${2:?--report needs the JSON report to write}"; shift 2 ;;
        --check-only) CHECK_ONLY=1; shift ;;
        --) shift; CLOSURE_ARGS=("$@"); break ;;
        -h|--help) usage; exit 0 ;;
        *) echo "error: unknown argument: $1" >&2; usage; exit 2 ;;
    esac
done

required_args=(KERNEL KERNEL_SYMBOLS COLLECTION)
[ "$CHECK_ONLY" -eq 1 ] || required_args+=(OUTPUT)
for required in "${required_args[@]}"; do
    if [ -z "${!required}" ]; then
        echo "error: --$required is required (run from the repository, see --help)" >&2
        usage
        exit 2
    fi
done
if [ "${#CLOSURE_ARGS[@]}" -eq 0 ]; then
    echo "error: no tools.prelink arguments after -- (at least one --root)" >&2
    usage
    exit 2
fi

BUILD="$ROOT/build/kexts"
GEN="$BUILD/gen"
OBJ="$BUILD/obj"
SDK="$BUILD/sdk"
KEXT="$BUILD/DtvGraphics"
PLAN="$BUILD/plan.json"
PLIST="$ROOT/kexts/DtvGraphics/Info.plist"
mkdir -p "$GEN" "$OBJ" "$SDK"

XNU_EXPORT_HDRS="${XNU_EXPORT_HDRS:-$ROOT/third_party/xnu/BUILD/obj/EXPORT_HDRS}"
if [ ! -d "$XNU_EXPORT_HDRS/iokit" ]; then
    echo "error: the exported headers are not at $XNU_EXPORT_HDRS (build XNU first, or set XNU_EXPORT_HDRS)" >&2
    exit 1
fi

# 1. The declarations of Apple's classes, generated from the collection into build/ only.
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOMobileFramebuffer:IOMobileFramebufferLegacy \
    --pure-names-from AppleParavirtDisplay \
    --output "$GEN/IOMobileFramebufferLegacy.h" --report "$GEN/IOMobileFramebufferLegacy.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOAccelerator \
    --output "$GEN/IOAccelerator.h" --report "$GEN/IOAccelerator.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IONetworkController:IOEthernetController \
    --pure-name 362=__ZN20IOEthernetController18getHardwareAddressEP17IOEthernetAddress \
    --output "$GEN/IOEthernetController.h" --report "$GEN/IOEthernetController.json"
# macOS's own Wi-Fi, which DtvAirController and DtvAirStation subclass (dtvwifi=2): the pure slots
# are named from Apple's driver of the same chips, which implements them (all but the station's 483,
# setMacAddress, implemented below it).
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IONetworkController:IOEthernetController:IO80211Controller \
    --pure-names-from AppleBCMWLANCore \
    --output "$GEN/IO80211Controller.h" --report "$GEN/IO80211Controller.json"
WIFI_STATION=IOService:IOSkywalkInterface:IOSkywalkNetworkInterface:IOSkywalkEthernetInterface
WIFI_STATION+=:IO80211SkywalkInterface:IO80211InfraInterface:IO80211InfraProtocol
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain "$WIFI_STATION" \
    --pure-names-from AppleBCMWLANInfraProtocol \
    --output "$GEN/IO80211InfraProtocol.h" --report "$GEN/IO80211InfraProtocol.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IONetworkInterface:IOEthernetInterface \
    --output "$GEN/IOEthernetInterface.h" --report "$GEN/IOEthernetInterface.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOBlockStorageDevice \
    --pure-names-from AppleVirtIOBlockStorageDevice \
    --output "$GEN/IOBlockStorageDevice.h" --report "$GEN/IOBlockStorageDevice.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOHIDDevice \
    --output "$GEN/IOHIDDevice.h" --report "$GEN/IOHIDDevice.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOHIDEventService:IOHIDEventDriver \
    --output "$GEN/IOHIDEventDriver.h" --report "$GEN/IOHIDEventDriver.json"
# The serial family DtvBluetooth subclasses (its library is a root of the closure, below): the
# twelve functions of the port's protocol are slots 272 to 283 there, none pure.
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOSerialStreamSync:IORS232SerialStreamSync \
    --output "$GEN/IORS232SerialStreamSync.h" --report "$GEN/IORS232SerialStreamSync.json"
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IOPCIBridge:IOPCIHostBridge \
    --pure-names-from AppleVirtualPlatformPCIE \
    --output "$GEN/IOPCIHostBridge.h" --report "$GEN/IOPCIHostBridge.json"
# The parent of DtvNvram, the NVRAM of macOS on the disk (kexts/DtvGraphics/DtvNvram.cpp): a
# class of the kernel, 277 slots, read in the collection and in our kernel both.  Its slots
# 272 to 274 (sync, select, eraseBank) are placeholders; its 275 and 276 (read, write) are pure.
python3 -m tools.kexthdr generate --collection "$COLLECTION" --kernel "$KERNEL_SYMBOLS" \
    --chain IOService:IONVRAMController \
    --output "$GEN/IONVRAMController.h" --report "$GEN/IONVRAMController.json"

# 2. Compile.  -nostdinc needs the SDK's TargetConditionals.h (copied into build/kexts/sdk)
#    and third_party/xnu/EXTERNAL_HEADERS for stdint.h.  -Wno-c99-designator: the kernel's own
#    headers (osfmk/kern/cs_blobs.h, osfmk/kern/kalloc.h) use C99 array designators.  The C
#    source drops -fapple-kext (the driver rejects it for C) and adds -Wno-visibility
#    (osfmk/mach/host_info.h declares a struct that stays local to a prototype).
CXX="$(xcrun --find clang++)"
CC="$(xcrun --find clang)"
# -DPRIVATE as XNU's own build passes it: xnu-12377's exported kern/task.h names task_suspend_stats_t,
# which mach/task_info.h declares only under PRIVATE.
# -mcpu: without it clang builds for an Apple M1, whose SHA3, FCMA and FP16FML the Cortex-A76 has not.  It
# puts eor3 in a plain loop of XORs, and there is nobody to emulate it in the kernel: a panic (m27-ssd-24).
COMMON_FLAGS=(-target arm64-apple-macos13.0 -mcpu=cortex-a76 -mkernel -fno-rtti -fno-exceptions -fno-builtin
    -fno-common -nostdinc -O2 -DKERNEL -DKERNEL_PRIVATE -DPRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
    -DDARWIN_TV_KEXT_ABI_MACOSX -Wall -Werror -Wno-c99-designator
    -I"$GEN" -I"$SDK" -I"$ROOT/third_party/xnu/EXTERNAL_HEADERS")
for dir in osfmk bsd iokit libkern libsa pexpert security; do
    COMMON_FLAGS+=(-I"$XNU_EXPORT_HDRS/$dir")
done
cp "$(xcrun --sdk macosx --show-sdk-path)/usr/include/TargetConditionals.h" "$SDK/TargetConditionals.h"
# DtvNvram calls an IOMedia of Apple's: the SDK's own headers of the two classes, whose slots are those of the
# collection (open 272, read 273, write 274, synchronize 284, getPreferredBlockSize 295, getSize 296: docs/facts.md).
mkdir -p "$SDK/IOKit/storage"
for header in IOMedia.h IOStorage.h; do
    cp "$(xcrun --sdk macosx --show-sdk-path)/System/Library/Frameworks/Kernel.framework/Headers/IOKit/storage/$header" \
        "$SDK/IOKit/storage/$header"
done

# Every source of the kext's directory: a driver is a file (or a .cpp over a .c core that its host
# tests compile too), nothing to add here but its line in the vtable checks of step 5.
OBJECTS=("$OBJ/kmod_info.o")
"$CC" "${COMMON_FLAGS[@]}" -std=gnu17 -Wno-visibility \
    -c kexts/DtvGraphics/kmod_info.c -o "$OBJ/kmod_info.o"
for source in kexts/DtvGraphics/*.cpp; do
    object="$OBJ/$(basename "${source%.cpp}").o"
    "$CXX" "${COMMON_FLAGS[@]}" -fapple-kext -std=gnu++17 -c "$source" -o "$object"
    OBJECTS+=("$object")
done
for source in kexts/DtvGraphics/*.c; do
    [ "$source" = kexts/DtvGraphics/kmod_info.c ] && continue
    object="$OBJ/$(basename "${source%.c}").core.o"
    "$CC" "${COMMON_FLAGS[@]}" -std=gnu17 -Wno-visibility -c "$source" -o "$object"
    OBJECTS+=("$object")
done

# 3. The plan: one address per kext segment, and the ld flags that link it there.
python3 -m tools.prelink --kernel "$KERNEL" --collection "$COLLECTION" \
    "${CLOSURE_ARGS[@]}" --external-plist "$PLIST" --external-plan "$PLAN"

# 4. Link at the planned addresses (ADR 0020: ld -kext -segaddr makes every local pointer and
#    PC-relative pair final, so the placer handles 64-bit pointers only).
SEGADDR=()
while IFS= read -r flag; do
    SEGADDR+=(-Xlinker "$flag")
done < <(python3 -c 'import json, sys
for flag in json.load(open(sys.argv[1]))["ld_flags"]:
    print(flag)' "$PLAN")
"$CXX" -target arm64-apple-macos13.0 -nostdlib -Xlinker -kext "${SEGADDR[@]}" \
    "${OBJECTS[@]}" -o "$KEXT"

# 5. Our classes' vtables against Apple's, slot by slot: "our class:Apple's class".
for pair in \
    DtvMobileFramebuffer:IOMobileFramebufferLegacy \
    DtvScreenFramebuffer:IOMobileFramebufferLegacy \
    DtvMetalAccelerator:IOAccelerator \
    DtvNVMe:IOBlockStorageDevice \
    DtvNullEthernet:IOEthernetController \
    DtvEthernet:IOEthernetController \
    DtvWiFiInterface:IOEthernetController \
    DtvAirController:IO80211Controller \
    DtvAirStation:IO80211InfraProtocol \
    DtvVirtioBlock:IOBlockStorageDevice \
    DtvUSBBlock:IOBlockStorageDevice \
    DtvPanicLog:IOBlockStorageDevice \
    DtvUSBHIDDevice:IOHIDDevice \
    DtvPowerButton:IOHIDDevice \
    DtvUSBHIDPointer:IOHIDEventDriver \
    DtvBluetooth:IORS232SerialStreamSync \
    DtvPCIBridge:IOPCIHostBridge \
    DtvFan:IOService \
    DtvHardwareReset:IOService \
    DtvNvram:IONVRAMController \
    DtvHevc:IOService \
    DtvHevcUserClient:IOUserClient \
    DtvClock:IOService \
    DtvSysInfo:IOService \
    DtvEdid:IOService \
    DtvHdmiAudio:IOService \
    DtvHdmiAudioUserClient:IOUserClient \
    AppleSMC:IOService \
    DtvWiFi:IOService \
    DtvHvs:IOService \
    DtvScreen:IOService; do
    python3 -m tools.kexthdr check --collection "$COLLECTION" --class "${pair#*:}" \
        --kext "$KEXT" --kext-class "${pair%%:*}"
done

if [ "$CHECK_ONLY" -eq 1 ]; then
    echo "checked, not placed: $KEXT"
    exit 0
fi

# 6. Place the kext after the closure and write the image and its report.
PLACE_ARGS=(python3 -m tools.prelink --kernel "$KERNEL" --kernel-symbols "$KERNEL_SYMBOLS"
    --collection "$COLLECTION" "${CLOSURE_ARGS[@]}" --external-plist "$PLIST"
    --external-kext "$KEXT" --output "$OUTPUT")
if [ -n "$REPORT" ]; then
    PLACE_ARGS+=(--report "$REPORT")
fi
"${PLACE_ARGS[@]}"
