#!/bin/sh
# containers.sh [HOME...]: correct the owner that macOS wrote on the containers it made while our stand-in answered for
# Apple's AMFI. Runs in the guest, as root, with Apple's Sandbox off (without dtvapplesec=0x10), from an update
# (dtvupdate=1) or by hand; running it again changes nothing.
#
# secinitd writes in each application's container who owns it: the identifier of the program and who signed it, as the
# kernel says (csops, "validation category"). The stand-in never said, so Apple's own programs were written down as
# "invalid". Under Apple's AMFI they are "platform": secinitd then takes each one for another program of the same name
# and asks the user ("X differs from previously opened versions"), some thirty times at login, and the program waits.
# Patch 0220 gives the right answer; this script corrects what was written before it, for the identifiers of Apple only
# (com.apple.*). Any other program is left to the question, which is the right answer for it.
#
# SPDX-License-Identifier: MIT
set -u
# macOS takes /dev/console away when the login window comes: words that nobody hears are no failure
say() { { echo "containers: $*"; } 2> /dev/null || :; }
if [ -z "${CONTAINERS_TEST:-}" ]; then
	[ -d /usr/local/libexec/dtv ] || { say "not one of our guests: nothing done"; exit 1; } # never on a real Mac
	mask=$(sysctl -n kern.bootargs | tr ' ' '\n' | sed -n 's/^dtvapplesec=//p' | tail -1)
	[ $((${mask:-0} & 16)) -eq 0 ] || { say "Apple's Sandbox is on and protects these files: nothing done"; exit 1; }
fi
# the homes of the users, and of the services that have one (com.apple.geod runs as _locationd)
[ $# -gt 0 ] || set -- /Users/* /private/var/* /private/var/db/*
tmp=$(mktemp "${TMPDIR:-/private/var/tmp}/containers.XXXXXX") || exit 1
trap 'rm -f "$tmp"' EXIT
n=0 done=0 bad=0
for home in "$@"; do
	for f in "$home"/Library/Containers/*/.com.apple.containermanagerd.metadata.plist; do
		[ -f "$f" ] || continue
		n=$((n + 1))
		old=$(plutil -extract MCMMetadataInfo.Owners raw -o - "$f" 2> /dev/null) || continue
		# the two fields come in either order
		new=$(printf '%s' "$old" | sed \
			-e 's/"validationCategory":"invalid","signingIdentifier":"com\.apple\./"validationCategory":"platform","signingIdentifier":"com.apple./g' \
			-e 's/\("signingIdentifier":"com\.apple\.[^"]*","validationCategory":\)"invalid"/\1"platform"/g')
		[ "$new" != "$old" ] || continue
		# written into the same file: it keeps its owner, its mode and its attributes
		if plutil -replace MCMMetadataInfo.Owners -string "$new" -o "$tmp" "$f" && plutil -lint -s "$tmp" && cat "$tmp" > "$f"; then
			done=$((done + 1))
		else
			bad=$((bad + 1))
			say "not corrected: $f"
		fi
	done
done
sync
say "$n containers, $done corrected, $bad failed"
[ $bad -eq 0 ]
