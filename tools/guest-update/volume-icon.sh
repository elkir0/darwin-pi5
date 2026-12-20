#!/bin/sh
# volume-icon.sh: give "Macintosh HD" its picture on the desktop. Runs in the guest, as root, from an update
# (dtvupdate=1) or by hand; running it again changes nothing.
#
# macOS 27 takes the picture of an internal disk from IOStorageFamily.kext, whose place it asks of kernelmanagerd by the
# kext's identifier. That daemon reads it in the kernel file Apple booted; ours is another, so there is no answer and the
# icon is drawn empty (Q180). macOS has a way of its own for a picture chosen by the user: /.VolumeIcon.icns, which on the
# sealed system volume is a link to the same name on the Data volume, and the "custom icon" bit (0x0400) of that volume's
# Finder flags. So the system's own picture, from where it already is on this disk, is put there. Nothing of the System
# volume is changed, and no file of Apple's leaves the machine.
#
# SPDX-License-Identifier: MIT
set -eu
DATA=/System/Volumes/Data
PICTURE=/System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/Internal.icns
FLAGS=0000000000000000040000000000000000000000000000000000000000000000

[ -f "$PICTURE" ] || { echo "volume-icon: no $PICTURE here" >&2; exit 1; }
if ! cmp -s "$PICTURE" "$DATA/.VolumeIcon.icns"; then
	cp "$PICTURE" "$DATA/.VolumeIcon.icns"
	chmod 644 "$DATA/.VolumeIcon.icns"
	echo "volume-icon: the picture is in place"
fi
# a folder whose Finder flags are already set keeps them: only a volume with none gets ours
if ! xattr -p com.apple.FinderInfo "$DATA" > /dev/null 2>&1; then
	xattr -wx com.apple.FinderInfo "$FLAGS" "$DATA"
	echo "volume-icon: the Data volume says it has a picture of its own"
fi
