#!/bin/sh
# guard-cryptex.sh: guard the cryptexes' files with System Integrity Protection (SF_RESTRICTED).
#
# Run it as root in the guest, from a boot where the file protection is lifted (lp-sip0 2).
# On a Mac the cryptexes OS (WebKit's programs) and App (Safari) are sealed images, grafted on
# the Preboot volume: nothing can write into them. Our disk has a copy of their files in the same
# folders. With this flag no program can change them while the protection is on, and the kernel
# tells Apple's AMFI that a program there is in a cryptex only when it has the flag (patch 0222).
set -eu
C=/System/Volumes/Preboot/Cryptexes
[ $# -gt 0 ] || set -- $C/OS $C/App
bad=0
for d in "$@"; do
	[ -d "$d" ] || { echo "guard-cryptex: no folder $d" >&2; exit 1; }
	find -x "$d" ! -flags +restricted -exec chflags -h restricted {} + 2> /dev/null || true
	left=$(find -x "$d" ! -flags +restricted | wc -l | tr -d ' ')
	echo "guard-cryptex: $d: $(find -x "$d" -flags +restricted | wc -l | tr -d ' ') guarded, $left not"
	bad=$((bad + left))
done
sync
[ "$bad" -eq 0 ]
