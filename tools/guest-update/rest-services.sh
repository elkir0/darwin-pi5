#!/bin/sh
# rest-services.sh on|off|show: puts to rest the services of macOS that can do nothing on this machine, or wakes them again.
# Runs in the guest, as root, by hand or from an update (dtvupdate=1); it takes effect at the next start.
# Next to quiet-services.sh, which stops two services that fail for ever: these ones work, for nothing.
#
# darwin-pi5 has no Apple account, no Neural Engine and never talks to Apple's servers.  Some services do nothing without
# one of the three, and cost dearly in the minutes after a login: 100 s of processor in the first 18 minutes on the Pi 5, for
# the first few alone (m27-hw-231, 2026-12-23).  launchd is told not to start them (`launchctl disable`): nothing of Apple's is
# changed, and `off` gives launchd back what `on` took.  A service that was disabled already is left out of the account.
#
# What stops with them: Siri and Apple Intelligence, the suggestions, the recognition of faces and scenes in Photos,
# iMessage, FaceTime and calls from an iPhone, Find My, Wallet, Game Center, Apple's advertising and trials.
# com.apple.campo ("Siri AI") is left alone although it is the dearest: macOS 27 has put Spotlight's window and its
# magnifying glass of the menu bar in it (seen on the board, m27-hw-234).
#
# What stays: Spotlight's own search, Photos, Music, Maps, Safari, iCloud's daemons that Finder and System Settings ask.
#
# SPDX-License-Identifier: MIT
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
STATE=${REST_STATE:-/usr/local/libexec/dtv/rest-services.taken}
USER_ID=${REST_UID:-501}

SYSTEM="
com.apple.apsd
com.apple.cloudtelemetryd
com.apple.icloud.searchpartyd
com.apple.modelcatalogd
com.apple.modelmanagerd
com.apple.triald.system
"
AGENTS="
com.apple.spotlightknowledged.updater
com.apple.mediaanalysisd
com.apple.photoanalysisd
com.apple.duetexpertd
com.apple.suggestd
com.apple.ModelCatalogAgent
com.apple.amsengagementd
com.apple.ap.adprivacyd
com.apple.ap.promotedcontentd
com.apple.assistantd
com.apple.financed
com.apple.findmy.findmylocateagent
com.apple.gamed
com.apple.generativeexperiencesd
com.apple.homeenergyd
com.apple.hybridsearchd
com.apple.icloud.findmydeviced.findmydevice-user-agent
com.apple.icloud.searchpartyuseragent
com.apple.identityservicesd
com.apple.imagent
com.apple.intelligenceflowd
com.apple.intelligenceplatformd
com.apple.knowledge-agent
com.apple.mlhostd
com.apple.parsecd
com.apple.passd
com.apple.rapportd
com.apple.siri.context.service
com.apple.siriinferenced
com.apple.sirittsd
com.apple.studentd
com.apple.telephonyutilities.callservicesd
com.apple.triald
com.apple.visualintelligenced
"

say() { echo "rest-services: $*"; }

# DOMAIN LABEL: whether launchd's own list says that it is disabled
is_off() { launchctl print-disabled "$1" 2> /dev/null | grep -Eq "\"$2\" => (disabled|true)"; }

all() { # COMMAND: run it with each "domain label"
	for l in $SYSTEM; do "$1" system "$l"; done
	for l in $AGENTS; do "$1" "user/$USER_ID" "$l"; done
}
rest() {
	is_off "$1" "$2" && return
	launchctl disable "$1/$2" && echo "$1 $2" >> "$STATE"
}
show() { if is_off "$1" "$2"; then echo "rests  $1 $2"; else echo "runs   $1 $2"; fi; }

case "${1:-}" in
on)
	mkdir -p "$(dirname "$STATE")" && touch "$STATE" || exit 1
	all rest
	say "$(wc -l < "$STATE" | tr -d ' ') services rest from the next start on"
	;;
off)
	[ -f "$STATE" ] || { say "nothing was put to rest"; exit 0; }
	while read -r domain label; do launchctl enable "$domain/$label"; done < "$STATE"
	say "$(wc -l < "$STATE" | tr -d ' ') services run again from the next start on"
	rm -f "$STATE"
	;;
show) all show ;;
*) echo "usage: $0 on|off|show" >&2; exit 2 ;;
esac
