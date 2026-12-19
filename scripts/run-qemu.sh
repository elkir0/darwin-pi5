#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if ! command -v qemu-system-aarch64 >/dev/null 2>&1; then
    echo "error: qemu-system-aarch64 not found" >&2
    echo "       Debian/Ubuntu: sudo apt-get install qemu-system-arm" >&2
    exit 1
fi

BOARD="${1:-qemu-raspi4b}"
# RAM of the guest: the default is what the loader and the kernel were brought
# up on; QEMU_MEMORY=4G gives the virt machine an upper bank to hand over.
MEMORY="${QEMU_MEMORY:-2G}"
make -C "$ROOT/bootloader" BOARD="$BOARD"

if [ "$BOARD" = "qemu-virt" ]; then
    # shellcheck disable=SC2086  # QEMU_EXTRA is a word list on purpose
    exec qemu-system-aarch64 \
        -M virt,gic-version=2 -cpu cortex-a76 -smp 4 -m "$MEMORY" \
        -kernel "$ROOT/bootloader/build/qemu-virt/loader.elf" \
        -serial stdio -display none -monitor none
fi

if [ "$BOARD" = "qemu-virt-dtb" ]; then
    # Like the Pi firmware: raw image at a fixed address, device tree in x0.
    # QEMU_EXTRA can add -initrd payload.bin to test the payload handoff.
    BUILD="$ROOT/bootloader/build/qemu-virt-dtb"
    qemu-system-aarch64 -M "virt,gic-version=2,dumpdtb=$BUILD/machine.dtb" \
        -cpu cortex-a76 -smp 4 -m "$MEMORY" -display none >/dev/null
    # shellcheck disable=SC2086  # QEMU_EXTRA is a word list on purpose
    exec qemu-system-aarch64 \
        -M virt,gic-version=2 -cpu cortex-a76 -smp 4 -m "$MEMORY" \
        -kernel "$BUILD/loader8.img" -dtb "$BUILD/machine.dtb" \
        ${QEMU_EXTRA:-} \
        -serial stdio -display none -monitor none
fi

exec qemu-system-aarch64 \
    -M raspi4b \
    -kernel "$ROOT/bootloader/build/qemu-raspi4b/loader8.img" \
    -serial stdio \
    -display none \
    -monitor none
