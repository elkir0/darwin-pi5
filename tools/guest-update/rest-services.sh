#!/bin/sh
# rest-services.sh on|off|show [GROUP]: puts to rest the services of macOS that can do nothing on
# this machine, or wakes them again.  Runs in the guest, as root, by hand or from an update
# (dtvupdate=1); it takes effect at the next start.
# Next to quiet-services.sh, which stops two services that fail for ever: these ones work, for
# nothing.
#
# darwin-pi5 has no Apple account, no Neural Engine and never talks to Apple's servers.  Some
# services do nothing without one of the three, and cost dearly in the minutes after a login:
# 100 s of processor in the first 18 minutes on the Pi 5, for the first few alone (m27-hw-231,
# 2026-12-23).  launchd is told not to start them (`launchctl disable`): nothing of Apple's is
# changed, and `off` gives launchd back what `on` took.  A service that was disabled already is
# left out of the account.
#
# The list comes from services.tsv beside this script (kind "rest" only; REST_LIST overrides).
#
# SPDX-License-Identifier: MIT
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
LIST=${REST_LIST:-$SCRIPT_DIR/services.tsv}
STATE=${REST_STATE:-/usr/local/libexec/dtv/rest-services.taken}
USER_ID=${REST_UID:-501}

# macOS takes /dev/console away when the login window comes: words that nobody hears are no failure
say() { { echo "rest-services: $*"; } 2> /dev/null || :; }
usage() { echo "usage: $0 on|off|show [GROUP]" >&2; }

ACTION=${1:-}
GROUP=${2:-}
if [ $# -gt 2 ]; then
	usage
	exit 2
fi

case "$ACTION" in
on | off | show) ;;
*)
	usage
	exit 2
	;;
esac

if [ ! -r "$LIST" ]; then
	say "missing services list: $LIST" >&2
	exit 1
fi

has_group() {
	awk -F '	' -v g="$1" '
		/^[[:space:]]*(#|$)/ { next }
		$2 == "rest" && $1 == g { found = 1; exit }
		END { exit(found ? 0 : 1) }
	' "$LIST"
}

if [ -n "$GROUP" ] && ! has_group "$GROUP"; then
	say "unknown group: $GROUP" >&2
	exit 2
fi

entries() {
	awk -F '	' -v uid="$USER_ID" -v g="$GROUP" '
		/^[[:space:]]*(#|$)/ { next }
		$2 != "rest" { next }
		g != "" && $1 != g { next }
		$3 == "system" { print "system " $4 }
		$3 == "user" { print "user/" uid " " $4 }
	' "$LIST"
}

# DOMAIN LABEL: whether launchd's own list says that it is disabled
is_off() {
	launchctl print-disabled "$1" 2> /dev/null | awk -v label="$2" '
		index($0, "\"" label "\" => disabled") || index($0, "\"" label "\" => true") {
			found = 1
			exit
		}
		END { exit(found ? 0 : 1) }
	'
}

rest() {
	is_off "$1" "$2" && return
	launchctl disable "$1/$2" && echo "$1 $2" >> "$STATE"
}

show_entry() {
	if is_off "$1" "$2"; then
		echo "rests  $1 $2"
	else
		echo "runs   $1 $2"
	fi
}

case "$ACTION" in
on)
	mkdir -p "$(dirname "$STATE")" && touch "$STATE" || exit 1
	entries | while read -r domain label; do
		rest "$domain" "$label"
	done
	say "$(wc -l < "$STATE" | tr -d ' ') services rest from the next start on"
	;;
off)
	[ -f "$STATE" ] || {
		say "nothing was put to rest"
		exit 0
	}
	if [ -z "$GROUP" ]; then
		while read -r domain label; do
			[ -n "$domain" ] && launchctl enable "$domain/$label"
		done < "$STATE"
		say "$(wc -l < "$STATE" | tr -d ' ') services run again from the next start on"
		rm -f "$STATE"
	else
		group_lines=$(entries)
		tmp="${STATE}.new.$$"
		: > "$tmp" || exit 1
		count=0
		while read -r domain label; do
			[ -n "$domain" ] || continue
			if printf '%s\n' "$group_lines" | grep -Fxq -- "$domain $label"; then
				launchctl enable "$domain/$label"
				count=$((count + 1))
			else
				printf '%s %s\n' "$domain" "$label" >> "$tmp"
			fi
		done < "$STATE"
		if [ -s "$tmp" ]; then
			mv "$tmp" "$STATE"
		else
			rm -f "$STATE" "$tmp"
		fi
		say "$count services run again from the next start on"
	fi
	;;
show)
	entries | while read -r domain label; do
		show_entry "$domain" "$label"
	done
	;;
esac
