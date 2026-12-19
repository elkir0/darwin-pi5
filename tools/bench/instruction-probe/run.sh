#!/usr/bin/env bash
# run.sh: what this core executes, measured instead of read from a feature register.
#
#   tools/bench/instruction-probe/run.sh            both CPUs, one line each
#   tools/bench/instruction-probe/run.sh cortex-a76 one
#
# The probe (probe.S) prints a capital letter before each instruction and a lowercase
# one after it; an 'X' between them comes from the synchronous exception handler, which
# also skips the instruction, so "BXb" means "ldapur trapped".  FP/SIMD is opened in
# CPACR_EL1 first, so an 'X' below never means a disabled unit.
#
# The sequence is: ldapr, ldapur, stlur, fjcvtzs, sha512h, eor3, fcmla, paciasp+autiasp,
# aese, sha256h, ldraa (negative), mrs/msr S3_3_c4_c2_5, mrs S3_3_c4_c2_6,
# mrs S3_3_c4_c2_7, retab -- A B C D E F G H I J K T U V W R.  The two files
# out-cortex-a76.txt and out-max.txt are what the bench Mac answered on 2026-12-10.
#
# Needs clang (Xcode's), an lld for the bare-metal target (Homebrew's lld, as
# ld.lld: DTV_LLD overrides the path) and qemu-system-aarch64.  Nothing is installed.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

lld=${DTV_LLD:-}
if [ -z "$lld" ]; then
	for candidate in "$(command -v ld.lld || true)" \
		/opt/homebrew/opt/lld@22/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld; do
		if [ -n "$candidate" ] && [ -x "$candidate" ]; then
			lld=$candidate
			break
		fi
	done
fi
[ -n "$lld" ] || {
	echo "$0: no lld found; set DTV_LLD (brew install lld)" >&2
	exit 1
}

xcrun clang -target aarch64-none-elf -nostdlib -fuse-ld="$lld" \
	-o "$work/probe.elf" "$here/probe.S"

run() {
	local cpu=$1
	echo "== $cpu"
	# -semihosting: the probe ends with the semihosted SYS_EXIT of probe.S (hlt #0xf000),
	# so QEMU leaves on its own.  No `timeout`: macOS has none, and without the early
	# exit of the probe this script would wait for QEMU -- which is what to interrupt.
	qemu-system-aarch64 -M virt -cpu "$cpu" -m 1G -smp 1 -display none \
		-monitor none -nic none -semihosting -kernel "$work/probe.elf" -serial stdio \
		2>/dev/null | tr -d '\r' | tail -1
}

if [ $# -eq 0 ]; then
	set -- cortex-a76 max
fi
for cpu in "$@"; do
	run "$cpu"
done

echo "== the recorded runs are $here/out-cortex-a76.txt and $here/out-max.txt"
