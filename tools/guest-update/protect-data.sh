#!/bin/sh
# protect-data.sh: give the files of the Data volume the protection marks a Mac's have. Runs in the guest, as root, with
# SIP off, from an update (dtvupdate=1), an offline pass or by hand; running it again changes nothing.
#
# Our Data volume was filled from the system's own template with pax, which carries neither the "restricted" flag nor
# extended attributes (docs/security-debt.md). System Integrity Protection reads both, and so does launchd: the socket
# of a job whose plist is not protected is made with the rights of the caller, which the Sandbox of usbmuxd refuses.
# The template is on the System volume of this disk: each mark is copied from there, and nothing else of the file.
#
# SPDX-License-Identifier: MIT
set -u
T=/System/Library/Templates/Data
D=${1:-/System/Volumes/Data}
say() { echo "protect-data: $*"; }
[ -d /usr/local/libexec/dtv ] || [ -d "$D/usr/local/libexec/dtv" ] || { say "not one of our guests: nothing done"; exit 1; }
cd "$T" || exit 1

# only what is there and has no flag yet: a second run finds nothing to do
marked=$(mktemp "${TMPDIR:-/private/var/tmp}/protect.XXXXXX") || exit 1
trap 'rm -f "$marked"' EXIT
n=0 bad=0
find . -xattrname com.apple.rootless -print | sort > "$marked"
while IFS= read -r p; do
	[ -e "$D/$p" ] || continue
	want=$(xattr -px com.apple.rootless "$p" | tr -d ' \n')
	have=$(xattr -px com.apple.rootless "$D/$p" 2> /dev/null | tr -d ' \n') && [ "$have" = "$want" ] && continue
	if xattr -wx com.apple.rootless "$want" "$D/$p"; then n=$((n + 1)); else bad=$((bad + 1)); fi
done < "$marked"
say "$n rootless marks written, $bad refused"

find . -flags +restricted -print0 | (
	cd "$D" && xargs -0 -n 200 sh -c 'for p; do if [ -e "$p" ] || [ -L "$p" ]; then printf "%s\0" "$p"; fi; done' sh |
		xargs -0 -n 200 chflags -h restricted
) || bad=$((bad + 1))
say "$(find "$D/Library/Apple" ! -flags +restricted 2> /dev/null | wc -l | tr -d ' ') files of /Library/Apple are not restricted"
sync
[ $bad -eq 0 ]
