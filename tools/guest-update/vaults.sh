#!/bin/sh
# vaults.sh [DATA_MOUNT]: set aside the protected folders ("data vaults") that macOS made while our stand-in answered for
# Apple's Sandbox. Runs in the guest, as root, with Apple's Sandbox on (dtvapplesec=0x10) and SIP off, from an update
# (dtvupdate=1) or by hand; running it again changes nothing. With SIP on every folder is refused and stays.
#
# macOS makes such a folder in two steps: the Sandbox writes who may read it (the attribute com.apple.rootless, its
# "storage class"), then the folder gets the flag "datavault". The stand-in said yes to the first and wrote nothing, so
# the flag alone was left. Apple's Sandbox reads it as a folder that nobody may open: nsurlsessiond ends at each start,
# contextstored and lsd lose their files. Its owner cannot repair it, and makes a good one when there is none, so each is
# renamed NAME.before-sandbox, without the flag. They hold caches and small databases that macOS makes again.
#
# The folder of an account's caches and temporary files, /private/var/folders/xx/..., has such a label too, "folders", and
# no flag. One that was made under the stand-in has none, and with SIP on every vault below it is then refused to its owner
# (error 5): dmd, ScreenTimeAgent and UsageTrackingAgent end at each start (m27-ssd-14, -16). Nobody may write that label by
# hand, so the folder is set aside whole, and macOS makes a good one at the next start: restart at once, for the programs of
# an open session have lost their temporary files.
#
# SPDX-License-Identifier: MIT
set -u
D=${1:-/System/Volumes/Data}
# macOS takes /dev/console away when the login window comes: words that nobody hears are no failure
say() { { echo "vaults: $*"; } 2> /dev/null || :; }
[ -d /usr/local/libexec/dtv ] || { say "not one of our guests: nothing done"; exit 1; }  # never on a real Mac
mask=$(sysctl -n kern.bootargs | tr ' ' '\n' | sed -n 's/^dtvapplesec=//p' | tail -1)
[ $((${mask:-0} & 16)) -ne 0 ] || { say "Apple's Sandbox is off: the new folders would be wrong too, nothing done"; exit 1; }

labelled() { xattr -p com.apple.rootless "$1" > /dev/null 2>&1; }
n=0 good=0 bad=0 restart=
for p in "$D"/private/var/folders/*/*; do
	[ -d "$p" ] || continue
	labelled "$p" && continue
	labelled "${p%/*}" || p=${p%/*}  # the folder of two letters above it was made then too
	[ -d "$p" ] || continue
	to=$D/private/var/folders-${p##*/}.before-sandbox
	[ ! -e "$to" ] || to=$to.$$
	if chflags -R nodatavault "$p" && mv "$p" "$to"; then
		n=$((n + 1)) restart=1; say "set aside: ${p#"$D"}"
	else
		bad=$((bad + 1)); say "refused: ${p#"$D"}"
	fi
done

list=$(mktemp "${TMPDIR:-/private/var/tmp}/vaults.XXXXXX") || exit 1
trap 'rm -f "$list"' EXIT
find -x "$D" -flags +datavault -prune -print > "$list" 2> /dev/null
while IFS= read -r p; do
	if labelled "$p"; then good=$((good + 1)); continue; fi
	to=$p.before-sandbox
	[ ! -e "$to" ] || to=$to.$$
	if chflags -R nodatavault "$p" && mv "$p" "$to"; then
		n=$((n + 1)); say "set aside: ${p#"$D"}"
	else
		bad=$((bad + 1)); say "refused: ${p#"$D"}"
	fi
done < "$list"
sync
[ -z "$restart" ] || say "restart now: the temporary files of an account were set aside"
say "$n set aside, $good good, $bad refused"
[ $bad -eq 0 ]
