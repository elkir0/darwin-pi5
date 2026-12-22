/*
 * umount-xart: unmount /System/Volumes/xarts, for isc-volumes.sh. APFS mounts xART "until system shutdown", so the
 * kernel answers EBUSY to umount(8), forced or not, unless the caller has the entitlement below.
 *
 * Build for the guest, entitlement in the signature:
 *   xcrun clang -arch arm64e -Os -Wall -Wextra -o umount-xart umount-xart.c
 *   codesign -s - --entitlements umount-xart.entitlements umount-xart
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <sys/mount.h>
#include <sys/param.h>

int
main(void)
{
	if (unmount("/System/Volumes/xarts", 0) != 0) {
		perror("umount-xart: /System/Volumes/xarts");
		return 1;
	}
	return 0;
}
