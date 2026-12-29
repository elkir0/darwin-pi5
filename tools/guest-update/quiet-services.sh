#!/bin/sh
# quiet-services.sh [--undo]: stop two system services that can only fail here, and that launchd starts again for ever.
# Runs in the guest, as root, by hand or from an update (dtvupdate=1); running it again changes nothing.
#
#   com.apple.fairplayd   the protection of bought music and films. It asks a kernel extension of Apple's that this
#                         machine does not have, and every client waits for its answer: Music never opened its window.
#   com.apple.lskdd       the keys of protected video, for want of the same extension.
#
# Without them a protected song or film does not play, which was so already; one's own files do. The state is launchd's
# own (`launchctl print-disabled system`), on the Data volume: nothing of the System volume is changed. A service that is
# waited for already keeps its clients waiting until the next start, so the change is complete after one.
# After Pectin 0bbd493 and Project Malum e007969 (the same services, seen on the same board).
#
# SPDX-License-Identifier: MIT
set -u
SERVICES="com.apple.fairplayd com.apple.lskdd"
verb=disable
[ "${1:-}" = --undo ] && verb=enable
# macOS takes /dev/console away when the login window comes: words that nobody hears are no failure
say() { { echo "quiet-services: $*"; } 2> /dev/null || :; }
[ "$(id -u)" = 0 ] || { say "to be run as root"; exit 1; }
bad=0
for s in $SERVICES; do
	was=$(launchctl print-disabled system 2> /dev/null | sed -n "s/^[[:space:]]*\"$s\" => //p")
	case "$verb $was" in
	"disable disabled" | "disable true" | "enable enabled" | "enable false" | "enable ") continue ;;
	esac
	if launchctl "$verb" "system/$s"; then say "$s: ${verb}d"; else say "$s: launchctl refused"; bad=1; fi
	[ $verb = disable ] && launchctl kill 9 "system/$s" 2> /dev/null
done
[ $bad = 0 ]
