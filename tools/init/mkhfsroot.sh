#!/usr/bin/env bash
# mkhfsroot.sh: a case-sensitive HFS+ volume holding a directory tree, the raw image of a
# RAM-disk root for a kernel prelinked with Apple's HFS+.
#
#   tools/init/mkhfsroot.sh [-s SIZE] -o IMAGE TREE
#
# The kernel mounts the memory device of rd=md0 with the first file system of vfsconf
# that answers 0: msdosfs for a FAT volume, then the file systems that came as kexts,
# and mockfs last, for a device that holds a Mach-O (docs/patches.md, patch 0043).  With
# Apple's HFS+ prelinked into the kernel, a device that holds an HFS+ volume is mounted
# by it (2026-12-06, under QEMU: "hfs: mounted DTVROOT on device b(1, 0)").
#
# macOS only, and as a plain user: the volume is made with hdiutil, the tree is copied
# into the mount, and the image is the raw volume as hdiutil wrote it (no partition map,
# since the layout is NONE; hdiutil's trailer of 512 bytes follows it and no reader of
# the volume goes there).  The volume is journaled; the kernel mounts the root read-only.
#
#   make -C tools/init root-hfs.img   makes one from the programs of that directory

set -euo pipefail

usage() {
	echo "usage: $0 [-s SIZE] -o IMAGE TREE" >&2
	echo "  SIZE   the volume size, as hdiutil takes it (16m)" >&2
	exit 2
}

size=16m
out=
while getopts "s:o:h" opt; do
	case "$opt" in
	s) size=$OPTARG ;;
	o) out=$OPTARG ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] && [ -n "$out" ] || usage
tree=$1
[ -d "$tree" ] || {
	echo "$0: $tree: not a directory" >&2
	exit 1
}
# Both are used from other directories below.
tree=$(cd "$tree" && pwd)
out=$(cd "$(dirname "$out")" && pwd)/$(basename "$out")

work=$(mktemp -d)
dev=
cleanup() {
	if [ -n "$dev" ]; then
		hdiutil detach "$dev" -quiet >/dev/null 2>&1 || true
	fi
	rm -rf "$work"
}
trap cleanup EXIT

# The volume.  --noMount: attached, it mounts by itself under /Volumes, and a second
# mount of it would leave the copy where the unmount below does not look.
hdiutil create -quiet -size "$size" -layout NONE -fs "Case-sensitive Journaled HFS+" \
	-volname DTVROOT -o "$work/root.dmg"
dev=$(diskutil image attach --noMount "$work/root.dmg" | awk '/^\/dev\// { print $1; exit }')
[ -n "$dev" ] || {
	echo "$0: hdiutil attached no device" >&2
	exit 1
}
mnt=$work/mnt
mkdir "$mnt"
diskutil mount -mountPoint "$mnt" "$dev" >/dev/null

# -X: the files carry no extended attribute, so none becomes an AppleDouble
# file ("._name").
cp -R -X "$tree"/. "$mnt"/

# What macOS leaves on a volume it mounts has no place in the root of a
# kernel that boots without it.
rm -rf "$mnt/.fseventsd" "$mnt/.Trashes" "$mnt/.Spotlight-V100"
find "$mnt" -name '._*' -delete

sync
echo "HFS+ volume $size, volume DTVROOT:"
(cd "$mnt" && find . -type f | sort | while read -r f; do
	printf '  %8d  %s\n' "$(stat -f %z "$f")" "${f#./}"
done)
diskutil unmount "$dev" >/dev/null
hdiutil detach "$dev" -quiet
dev=

mv "$work/root.dmg" "$out"
echo "$out: $(stat -f %z "$out") bytes"
