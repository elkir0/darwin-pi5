#!/usr/bin/env bash
# mkcard-macos.sh: the image of a macOS card, as a file, with nothing of Apple in the repository.
#
#   scripts/mkcard-macos.sh --root IMAGE --kernel KERNEL.macho --out IMAGE [options]
#
#     --root      the HFS+ root of macOS, made by tools.rootimage.build (an input)
#     --kernel    the kernel of the tree prelinked with Apple's HFS+, for the board
#     --out       the card image to write; must not exist
#     --size      the image's size in bytes (default: the root, rounded up to 1 GiB)
#     --cmdline   the kernel's command line (default: the line of the bench, below)
#     --boot-size the FAT volume's size (default 1 GiB)
#     --machine-identifier
#                 carry our own machine identity in the payload's ADT
#                 (`/chosen/unique-chip-id` and `chip-id`, as
#                 `tools.payload pack --machine-identifier`): the kernel derives
#                 `IOPlatformUUID` from it, and `opendirectoryd` stops waiting in
#                 `gethostuuid` (Q113).  Off by default; a relaxation of
#                 ADR 0019, said in the image's README and in the boot's
#                 provenance tag `security=PERMISSIVE-ADR0019`.
#     --sleep-disabled
#                 carry /defaults/sleep-disabled in the payload's ADT
#                 (`tools.payload pack --sleep-disabled`): XNU refuses system
#                 sleep, which panics on boards without IOCPU.  Off by default.
#     --host-time
#                 carry /chosen/dtv-boot-utc in the payload's ADT, the host's
#                 time when the card is made (`tools.payload pack --utc-time
#                 now`): the board has no RTC, and the kernel's calendar starts
#                 there, not at 1970.  Off by default.
#     --boot-uuid carry /chosen/boot-uuid in the payload's ADT, a UUID made
#                 when the card is (`tools.payload pack --boot-uuid`): the boot
#                 loader of a Mac writes one at each boot, XNU serves it as
#                 `sysctl kern.bootuuid`, and AppSSODaemon of macOS 27 aborts
#                 without it.  Off by default.
#
# The card is a master boot record with two primary entries: p1, FAT32 "BOOT",
# what the firmware loads (the loader linked for 0x80000, the firmware's device
# tree, config.txt, the payload); p2, HFS+, the root, which the kernel reads
# through its own driver (`rd=disk0s2`).  The arguments of the default line:
#
#   debug=0xc      the kernel's own diagnostics, as every boot of the bench
#   serial=3       output *and input* on the PL011: bit 0 output, bit 1 input
#                  (osfmk/console/serial_general.c, serial_keyboard_init);
#                  with 1 the guest has no console to type into (Q106)
#   cpus=1         one core, as every boot since M1
#   keepsyms=1     symbol names in a panic, without which a `pc` is a number
#   -noprogress    no progress bar on the framebuffer
#   rd=disk0s2     the root is the second primary entry of the card's MBR
#                  (bsd/dev/dtv_disk.c); "disk0" is the medium, not a slice
#   dtv_cow=1      writes are kept in memory: the card is never written
#   dtv_root_rw=1  the root is mounted read-write over that layer
#   allow_static_exec  the programs of `tools/init` carry no dyld; without this the
#                  kernel refuses to exec a static image and the shell only says
#                  `Killed: 9` (EXEC_EXIT_REASON_BAD_MACHO), which is what the
#                  card of 2026-12-11 did to `dtv-sysctl` until the flag was added
#   -s             single-user: launchd runs /bin/sh on the console, no boot task
#
# The payload's ADT is the board's: `--upper-bank` gives the kernel the whole 4 GB
# in one window, above the hole the loader declares (patch 0039), which is what
# the boots of the board have used since 2026-12-06 12:50 (docs/facts.md).
#
# The payload is packed for the Pi 5 (its ADT, its memory, its timer), the way
# the tvOS payload on the bench card is: `tools.payload pack --board pi5`.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOADER="$ROOT/bootloader/build/pi5-0x80000/loader8.img"
DTB="$ROOT/build/bcm2712-rpi-5-b.dtb"
CONFIG="$ROOT/configs/pi5/config-sdcard.txt"
CMDLINE_FILE="$ROOT/configs/pi5/cmdline.txt"
DEFAULT_CMDLINE='debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress rd=disk0s2 dtv_cow=1 dtv_root_rw=1 allow_static_exec -s'

usage() { sed -n '2,59p' "${BASH_SOURCE[0]}" >&2; exit 2; }

root_image=""
kernel=""
out=""
size=""
cmdline="$DEFAULT_CMDLINE"
boot_size=""
machine_identifier=""
sleep_disabled=""
host_time=""
boot_uuid=""

while [ $# -gt 0 ]; do
    case "$1" in
    --root) root_image=${2:?}; shift 2 ;;
    --kernel) kernel=${2:?}; shift 2 ;;
    --out) out=${2:?}; shift 2 ;;
    --size) size=${2:?}; shift 2 ;;
    --cmdline) cmdline=${2:?}; shift 2 ;;
    --boot-size) boot_size=${2:?}; shift 2 ;;
    --machine-identifier) machine_identifier=1; shift ;;
    --sleep-disabled) sleep_disabled=1; shift ;;
    --host-time) host_time=1; shift ;;
    --boot-uuid) boot_uuid=1; shift ;;
    -h|--help) usage ;;
    *) echo "error: unknown argument: $1" >&2; usage ;;
    esac
done

[ -n "$root_image" ] && [ -n "$kernel" ] && [ -n "$out" ] || usage
[ -f "$root_image" ] || { echo "error: $root_image: no such root image" >&2; exit 1; }
[ -f "$kernel" ] || { echo "error: $kernel: no such kernel" >&2; exit 1; }
for need in "$LOADER" "$DTB" "$CONFIG" "$CMDLINE_FILE"; do
    [ -f "$need" ] || { echo "error: $need: build it first (make loader BOARD=pi5 LOAD_ADDR=0x80000)" >&2; exit 1; }
done

work="$(mktemp -d "${TMPDIR:-/tmp}/dtv-card-macos.XXXXXX")"
trap 'rm -rf "$work"' EXIT
boot="$work/boot"
mkdir -p "$boot"

cp "$LOADER" "$boot/kernel8.img"
cp "$DTB" "$boot/bcm2712-rpi-5-b.dtb"
cp "$CONFIG" "$boot/config.txt"
cp "$CMDLINE_FILE" "$boot/cmdline.txt"

payload_args=(pack --kernel "$kernel" --out "$boot/payload.bin" --board pi5 --upper-bank --cmdline "$cmdline")
[ -n "$machine_identifier" ] && payload_args+=(--machine-identifier)
[ -n "$sleep_disabled" ] && payload_args+=(--sleep-disabled)
[ -n "$host_time" ] && payload_args+=(--utc-time now)
[ -n "$boot_uuid" ] && payload_args+=(--boot-uuid)
PYTHONPATH="$ROOT" python3 -m tools.payload "${payload_args[@]}"

cat >"$boot/README.txt" <<EOF
DarwinTV — the macOS card of the HIL bench (Raspberry Pi 5)
Made by scripts/mkcard-macos.sh from the darwintv repository; the root is
tools.rootimage.build's, the kernel the tree's prelinked with Apple's HFS+.
No Apple byte is stored in the repository: the card image goes outside it.

Layout (MBR)
  p1  FAT32  BOOT   this volume: what the firmware loads
  p2  HFS+   DTVROOT a root of macOS 13.5, read by the kernel's own driver

BOOT
  kernel8.img           the loader of the tree, linked for 0x80000
  payload.bin           the kernel, prelinked, and its boot arguments
  bcm2712-rpi-5-b.dtb   the firmware's device tree
  config.txt            configs/pi5/config-sdcard.txt
  cmdline.txt           for a Linux kernel only; unused here

The kernel's command line, in payload.bin:
  $cmdline

The payload's ADT:
  machine identity of ours in /chosen (unique-chip-id, chip-id): $([ -n "$machine_identifier" ] && echo "yes — security=PERMISSIVE-ADR0019, Q113" || echo "no")
  /defaults/sleep-disabled (system sleep refused, no IOCPU on this board): $([ -n "$sleep_disabled" ] && echo "yes" || echo "no")
  /chosen/dtv-boot-utc (the calendar starts at the host's time of packing, no RTC on this board): $([ -n "$host_time" ] && echo "yes" || echo "no")
  /chosen/boot-uuid (kern.bootuuid, which AppSSODaemon of macOS 27 asks first): $([ -n "$boot_uuid" ] && echo "yes, made when the card was" || echo "no")

Never run rpi-eeprom-update on the board of this bench.
EOF

args=(--root "$root_image" --boot "$boot" --out "$out" --label BOOT)
[ -n "$size" ] && args+=(--size "$size")
[ -n "$boot_size" ] && args+=(--boot-size "$boot_size")

PYTHONPATH="$ROOT" python3 -m tools.cardimage "${args[@]}"
