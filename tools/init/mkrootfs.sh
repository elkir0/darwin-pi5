#!/usr/bin/env bash
# mkrootfs.sh: a FAT image of a directory tree, the RAM-disk root of a DarwinTV kernel.
#
#   tools/init/mkrootfs.sh [-s SIZE] -o IMAGE TREE
#
# The kernel mounts the memory device of rd=md0 with msdosfs when it holds a FAT
# volume (it tries that file system before mockfs, which takes any device), so
# /sbin/launchd of the image is exec'd and can exec other programs of the
# image.  FAT keeps no permission bits: msdosfs gives every file of the volume
# the mode 0755.
#
# macOS only.  The volume is made, filled and read back with the system's own
# tools, so it is one that macOS mounts as well.  The file is the raw volume:
# its first sector is the boot sector, with no partition map and no trailer.
#
#   make -C tools/init rootfs.img   makes one from the programs of that directory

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

# The volume, then its first use: mounted where the tree is copied.
hdiutil create -quiet -size "$size" -layout NONE -fs "MS-DOS FAT16" -volname DTVROOT \
	-o "$work/root"
dev=$(diskutil image attach --noMount "$work/root.dmg" | awk '/^\/dev\// { print $1; exit }')
[ -n "$dev" ] || {
	echo "$0: hdiutil attached no device" >&2
	exit 1
}
mnt=$work/mnt
mkdir "$mnt"
diskutil mount -mountPoint "$mnt" "$dev" >/dev/null

# -X: the files carry no extended attribute, so none becomes an AppleDouble
# file ("._name"), the way a FAT volume keeps them.
cp -R -X "$tree"/. "$mnt"/

# What macOS leaves on a volume it mounts has no place in the root of a
# kernel that boots without it.
rm -rf "$mnt/.fseventsd" "$mnt/.Trashes" "$mnt/.Spotlight-V100"
find "$mnt" -name '._*' -delete

sync
diskutil unmount "$dev" >/dev/null
hdiutil detach "$dev" -quiet
dev=

# Read the volume back: the image is what was copied, or this fails.
dev=$(diskutil image attach --readOnly --noMount "$work/root.dmg" | awk '/^\/dev\// { print $1; exit }')
[ -n "$dev" ] || {
	echo "$0: hdiutil attached no device for the check" >&2
	exit 1
}
mnt=$work/check
mkdir "$mnt"
diskutil mount -readOnly -mountPoint "$mnt" "$dev" >/dev/null
leftover=$(cd "$mnt" && find . -name '._*' -o -name .fseventsd -o -name .Trashes -o -name .Spotlight-V100)
if [ -n "$leftover" ]; then
	echo "$0: macOS left these in the volume:" >&2
	echo "$leftover" >&2
	exit 1
fi
cd "$mnt"
echo "FAT volume $size, volume DTVROOT:"
find . -type f | sort | while read -r f; do
	printf '  %8d  %s\n' "$(stat -f %z "$f")" "${f#./}"
done
cd /
diskutil unmount "$dev" >/dev/null
hdiutil detach "$dev" -quiet
dev=

mv "$work/root.dmg" "$out"
echo "$out: $(stat -f %z "$out") bytes"
