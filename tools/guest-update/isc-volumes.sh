#!/bin/sh
# isc-volumes.sh [DIR]: give the small APFS container (Apple_APFS_ISC) the two volumes a Mac has there, "iSCPreboot"
# and "Hardware". Runs in the guest, as root, with SIP off, from an update (dtvupdate=1) or by hand; running it again
# changes nothing. DIR holds isc-maxfs.pl and umount-xart (default: this script's directory).
#
# At each boot macOS's apfs_boot_util looks for them and waits 30 s for each one that is missing, before anything else
# starts: a minute of every boot. The container has to be free while isc-maxfs.pl raises its number of volumes, so xART
# (/System/Volumes/xarts), which nothing here writes to without a Secure Enclave, is unmounted and mounted again.
#
# SPDX-License-Identifier: MIT
set -u
DIR=${1:-$(dirname "$0")}
say() { echo "isc-volumes: $*"; }
[ -d /usr/local/libexec/dtv ] || { say "not one of our guests: nothing done"; exit 1; }  # never on a real Mac

line=$(diskutil list | grep 'Apple_APFS_ISC' | head -1)
[ -n "$line" ] || { say "no Apple_APFS_ISC partition here"; exit 1; }
store=$(echo "$line" | awk '{print $NF}')
box=$(echo "$line" | sed -n 's/.*Container \(disk[0-9][0-9]*\).*/\1/p')
[ -n "$box" ] || { say "$store has no APFS container"; exit 1; }
roles=$(diskutil apfs list "$box" | grep 'Volume Disk (Role)')
case $roles in *'(Preboot)'*'(Hardware)'* | *'(Hardware)'*'(Preboot)'*) say "$box has both volumes already"; exit 0 ;; esac

xart=$(mount | awk -v d="/dev/${box}s" 'index($1, d) == 1 {print $1 " " $3}')
if [ -n "$xart" ]; then
	"$DIR/umount-xart" || { say "$xart cannot be unmounted"; exit 1; }
fi
bad=0
perl "$DIR/isc-maxfs.pl" "/dev/r$store" 3 write || bad=1
if [ $bad -eq 0 ]; then
	case $roles in *'(Preboot)'*) ;; *) newfs_apfs -A -v iSCPreboot -R b "$box" || bad=1 ;; esac
	case $roles in *'(Hardware)'*) ;; *) newfs_apfs -A -v Hardware -R h "$box" || bad=1 ;; esac
fi
if [ -n "$xart" ]; then mount -t apfs -o nobrowse "${xart% *}" "${xart#* }" || say "xART is mounted again at the next boot"; fi
sync
diskutil apfs list "$box" | grep 'Volume Disk (Role)' | sed 's/^[^A]*/isc-volumes: /'
[ $bad -eq 0 ] && say "$box has both volumes: they are mounted at the next boot"
exit $bad
