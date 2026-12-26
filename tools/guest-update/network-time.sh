#!/bin/sh
# network-time.sh: macOS sets its clock by a public time server that is not Apple's.
# Runs in the guest, as root, by hand or from an update (dtvupdate=1); once is enough, and again does no harm.
#
# The Pi 5's clock has no battery on most boards: after a power cut the calendar starts at the day the boot payload was made
# (docs/facts.md, `dtvrtc=1`), and macOS corrects it by time.apple.com, which nothing here talks to (docs/web-access.md).  The
# clock then stays days behind: certificates "not yet valid", files of the wrong day, one-time codes that are refused.
# macOS's own `timed` asks the server of /etc/ntp.conf: with one that answers, it is right 3 s after the network is up.
#
# A server that somebody chose is kept, whatever it is, unless it is Apple's.  NTP_SERVER=name chooses another.
#
# SPDX-License-Identifier: MIT
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
CONF=${NTP_CONF:-/private/etc/ntp.conf}
SERVER=${NTP_SERVER:-pool.ntp.org}

now=$(awk '$1 == "server" { print $2; exit }' "$CONF" 2> /dev/null)
case $now in
'' | *.apple.com | *.apple.com.) ;;
*)
	if [ -z "${NTP_SERVER:-}" ] || [ "$now" = "$SERVER" ]; then
		echo "network-time: $now, kept"
		exit 0
	fi
	;;
esac
if ! { printf 'server %s\n' "$SERVER" > "$CONF.new" && chmod 644 "$CONF.new" && mv "$CONF.new" "$CONF"; }; then
	echo "network-time: $CONF cannot be written" >&2
	exit 1
fi
echo "network-time: ${now:-no server} -> $SERVER"
killall timed 2> /dev/null # launchd starts it again, and it reads the file
exit 0
