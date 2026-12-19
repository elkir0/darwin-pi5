#!/usr/bin/env bash
set -euo pipefail

# Builds build/test-payload-<board>.bin: a tiny program that prints the state
# the bootloader handed control in, packed exactly like an XNU kernel.
#   make testpayload                # QEMU virt, then:
#   make qemu BOARD=qemu-virt-dtb \
#       QEMU_EXTRA="-initrd build/test-payload-qemu-virt-dtb.bin"
#   make testpayload BOARD=pi5      # the Pi 5: serve it as payload.bin
#
# The argument `probe` (make testpayload VARIANT=probe) adds the read-only
# probe of bootloader/test/probe.c to the stub and writes
# build/test-payload-<board>-probe.bin.
#
# For BOARD=pi5 only, `gpu` (make testpayload BOARD=pi5 VARIANT=gpu) adds the
# read-only GPU probe of bootloader/test/gpuprobe.c (-DPROBE_GPU ->
# build/test-payload-pi5-gpu.bin), and `gpu-power` adds the same probe with the
# power/clock/SMS bring-up sequence (-DPROBE_GPU -DPROBE_GPU_POWER ->
# build/test-payload-pi5-gpu-power.bin). Both are refused for qemu-virt-dtb.
# Without a variant nothing changes.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}"
BOARD="${BOARD:-qemu-virt-dtb}"
VARIANT="${1:-}"
case "$VARIANT" in
"")
	SUFFIX=""
	PROBE_FLAGS=()
	;;
probe)
	SUFFIX="-probe"
	PROBE_FLAGS=(-DPROBE)
	;;
gpu)
	SUFFIX="-gpu"
	PROBE_FLAGS=(-DPROBE_GPU)
	;;
gpu-power)
	SUFFIX="-gpu-power"
	PROBE_FLAGS=(-DPROBE_GPU -DPROBE_GPU_POWER)
	;;
*)
	echo "error: unknown VARIANT '$VARIANT' (probe, gpu, gpu-power, or nothing)" >&2
	exit 1
	;;
esac
# Payload virt_base (tools/payload/payload.py): the stub is linked there and
# the bootloader runs it from phys_base + 16 KiB with the MMU off. XNU's own
# link address (ARM64_LINK_ADDR), so that the test keeps XNU's layout: the
# base XNU is given is the 32 MiB aligned page below it.
VIRT_BASE=0xfffffff007004000
case "$BOARD" in
qemu-virt-dtb)
	# The QEMU virt machine has its RAM at 0x40000000: the kernel window
	# starts 32 MiB above it, like the Pi 5 layout (loader below, kernel above).
	# XNU maps its image in 32 MiB blocks whose index comes from the virtual
	# address: the physical base must sit in its block the way the link base
	# (0xfffffff007000000) does, 16 MiB in.
	BOARD_FLAGS=(-DBOARD_QEMU_VIRT_DTB)
	PHYS_BASE=0x43000000
	;;
pi5)
	# board.h takes the Pi 5 as its default board; the build names it as
	# bootloader/Makefile does, which probe.c tests.
	BOARD_FLAGS=(-DBOARD_RASPBERRY_PI_5)
	PHYS_BASE=0x03000000
	;;
*)
	echo "error: unknown BOARD '$BOARD' (qemu-virt-dtb or pi5)" >&2
	exit 1
	;;
esac
if [ "$VARIANT" = "gpu" ] || [ "$VARIANT" = "gpu-power" ]; then
	if [ "$BOARD" != "pi5" ]; then
		echo "error: VARIANT '$VARIANT' is only supported for BOARD=pi5 (QEMU virt has no V3D)" >&2
		exit 1
	fi
fi
OUT="$ROOT/build/testpayload/$BOARD$SUFFIX"
PAYLOAD="$ROOT/build/test-payload-$BOARD$SUFFIX.bin"

CFLAGS=(-std=c11 -O2 -g -Wall -Wextra -Werror -ffreestanding -fno-stack-protector
	-fno-pic -fno-pie -mgeneral-regs-only -mstrict-align -DLINK_BASE="$VIRT_BASE"
	${BOARD_FLAGS[@]+"${BOARD_FLAGS[@]}"} ${PROBE_FLAGS[@]+"${PROBE_FLAGS[@]}"}
	-I"$ROOT/bootloader/include")

OBJS=("$OUT/stub_start.o" "$OUT/stub_main.o" "$OUT/adt.o" "$OUT/pl011.o")

mkdir -p "$OUT"
"${CROSS_COMPILE}gcc" "${CFLAGS[@]}" -c "$ROOT/bootloader/test/stub.S" -o "$OUT/stub_start.o"
"${CROSS_COMPILE}gcc" "${CFLAGS[@]}" -c "$ROOT/bootloader/test/stub.c" -o "$OUT/stub_main.o"
"${CROSS_COMPILE}gcc" "${CFLAGS[@]}" -c "$ROOT/bootloader/src/adt.c" -o "$OUT/adt.o"
"${CROSS_COMPILE}gcc" "${CFLAGS[@]}" -c "$ROOT/bootloader/src/pl011.c" -o "$OUT/pl011.o"
if [ "$VARIANT" = "probe" ]; then
	"${CROSS_COMPILE}gcc" "${CFLAGS[@]}" -c "$ROOT/bootloader/test/probe.c" -o "$OUT/probe.o"
	OBJS+=("$OUT/probe.o")
elif [ "$VARIANT" = "gpu" ] || [ "$VARIANT" = "gpu-power" ]; then
	"${CROSS_COMPILE}gcc" "${CFLAGS[@]}" -c "$ROOT/bootloader/test/gpuprobe.c" -o "$OUT/gpuprobe.o"
	OBJS+=("$OUT/gpuprobe.o")
fi
"${CROSS_COMPILE}gcc" -T "$ROOT/bootloader/test/linker.ld" -nostdlib -nostartfiles \
	-Wl,--build-id=none -Wl,--defsym=VIRT_BASE="$VIRT_BASE" "${OBJS[@]}" -o "$OUT/stub.elf"
"${CROSS_COMPILE}objcopy" -O binary "$OUT/stub.elf" "$OUT/stub.bin"

cd "$ROOT"
PYTHONPATH="$ROOT" python3 - "$OUT" "$VIRT_BASE" <<'PY'
import pathlib
import sys

from tools.payload.macho import wrap_flat

out, virt_base = pathlib.Path(sys.argv[1]), int(sys.argv[2], 16)
flat = (out / "stub.bin").read_bytes()
(out / "stub.macho").write_bytes(wrap_flat(flat, vmaddr=virt_base, entry=virt_base))
print(f"stub.bin {len(flat)} bytes at 0x{virt_base:x}")
PY
PYTHONPATH="$ROOT" python3 -m tools.payload pack --kernel "$OUT/stub.macho" \
	--phys-base "$PHYS_BASE" --out "$PAYLOAD"
