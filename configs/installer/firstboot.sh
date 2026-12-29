#!/bin/sh
# firstboot.sh: what the installer leaves for macOS's own tools to do, once, at the first start on the Pi.
#
# The network services, the names of the computer and the time zone are written by macOS in files whose form is its
# own: its commands do it here, as root, from the job org.darwin-pi5.firstboot. The choices are in firstboot.conf
# beside this file, NAME=VALUE, checked by the installer. When all is done the job takes itself away.
#
# The way (networksetup, scutil and systemsetup at the first start) is Project Malum's (build_nvme_image.py, MIT,
# Copyright (c) 2026 cam396).
#
# SPDX-License-Identifier: MIT
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
HERE=/usr/local/libexec/dtv
JOB=/Library/LaunchDaemons/org.darwin-pi5.firstboot.plist
[ -f "$HERE/firstboot.conf" ] || exit 0 # done, or not one of our disks

# macOS takes /dev/console away when the login window comes: words that nobody hears are no failure
say() { { echo "first boot: $*"; } 2> /dev/null || :; }
value() { sed -n "s/^$1=//p" "$HERE/firstboot.conf" | head -1; }

bad=0
networksetup -detectnewhardware || bad=1
name=$(value hostname)
if [ -n "$name" ]; then
	for key in ComputerName LocalHostName HostName; do
		scutil --set "$key" "$name" || bad=1
	done
fi
zone=$(value timezone)
if [ -n "$zone" ]; then
	systemsetup -settimezone "$zone" > /dev/null || bad=1
fi
# services that can only fail on this machine, then those that can do nothing here: no Apple account, no Neural Engine,
# no Apple server. The file .asked says that it was done: `rest-services.sh off` then wakes them for good.
sh "$HERE/quiet-services.sh" || bad=1
if [ ! -e "$HERE/rest-services.asked" ]; then
	if sh "$HERE/rest-services.sh" on; then touch "$HERE/rest-services.asked"; else bad=1; fi
fi
# the clock by a public server: Apple's is never asked, and the board forgets the time without power
sh "$HERE/network-time.sh" || bad=1

if [ "$bad" -ne 0 ]; then
	say "something was refused: tried again at the next start"
	exit 1
fi
rm -f "$HERE/firstboot.conf" "$JOB"
say "done"
