#!/bin/bash
# soak-start.sh — install the soak kit on the guest and bootstrap com.darwintv.soak (guest side,
# run as root from the directory the bench sent, the way gfast.sh/gloop.sh deliver a script).
#
#   soak-start.sh [KEY=VALUE ...]   copy the kit to /private/var/tmp/soak/kit, write the launchd
#                                   job com.darwintv.soak (one shot, RunAtLoad, not KeepAlive,
#                                   root, AbandonProcessGroup, environment from the KEY=VALUE
#                                   arguments, SOAK_GUEST=1 added), bootstrap it and return at
#                                   once, so the bench's script loop stays free.
#   soak-start.sh stop              bootout the job and kill soak.sh, its step children and
#                                   srv.pl (TERM, then KILL after a moment).
#   soak-start.sh status            whether the job is loaded, and the last 5 lines of the
#                                   newest log.
#
# The kit is this directory: soak.sh, soak-start.sh, srv.pl, limit.pl, dtv-move.js, the pages
# (*.html), dmode (compiled on the host from dmode.c, ad-hoc signed), sites.txt and the sound
# file (*.wav/*.aiff/*.mp3/*.m4a). bash 3.2 only; no set -e (optional files may be absent).
#
# Safety rail: like soak.sh, this refuses to run anywhere but the guest unless SOAK_TEST=1.

SOAK_TMP=${SOAK_TMP:-/private/var/tmp}
KIT=${KIT:-$SOAK_TMP/soak/kit}
LOG_DIR=${LOG_DIR:-$SOAK_TMP/soak}
GUEST_MARKER=${GUEST_MARKER:-$SOAK_TMP/dtv-wins.js}
LABEL=com.darwintv.soak
PLIST=$LOG_DIR/$LABEL.plist
SRC=$(cd "$(dirname "$0")" && pwd)

if [ "${SOAK_TEST:-0}" != 1 ]; then
	soak_guest_ok=0
	case $(uname -m 2>/dev/null) in arm64 | "Raspberry Pi"*) soak_arm=1 ;; *) soak_arm=0 ;; esac # the Pi gives its model name
	if [ "$soak_arm" = 1 ]; then
		if [ "${SOAK_GUEST:-0}" = 1 ] || [ -e "$GUEST_MARKER" ]; then
			soak_guest_ok=1
		fi
	fi
	if [ "$soak_guest_ok" != 1 ]; then
		printf 'soak-start: not the guest (uname -m=%s, SOAK_GUEST=%s, marker %s): refusing\n' \
			"$(uname -m 2>/dev/null)" "${SOAK_GUEST:-0}" "$GUEST_MARKER" >&2
		printf 'soak-start: run on the Pi, or SOAK_TEST=1 for the host test\n' >&2
		exit 1
	fi
fi

xml_escape() { # xml_escape STRING: escape & < > for the plist
	printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'
}

stop() {
	launchctl bootout "system/$LABEL" 2>/dev/null
	pkill -f "$KIT/soak.sh" 2>/dev/null
	pkill -f "$KIT/srv.pl" 2>/dev/null
	sleep 2
	pkill -9 -f "$KIT/soak.sh" 2>/dev/null
	pkill -9 -f "$KIT/srv.pl" 2>/dev/null
	if pgrep -f "$KIT/" > /dev/null 2>&1; then
		printf 'soak-start: still running: %s\n' "$(pgrep -f "$KIT/" | tr '\n' ' ')"
	else
		printf 'soak-start: stopped\n'
	fi
}

status() {
	if launchctl print "system/$LABEL" > /dev/null 2>&1; then
		printf 'soak-start: job %s loaded\n' "$LABEL"
	else
		printf 'soak-start: job %s not loaded\n' "$LABEL"
	fi
	# shellcheck disable=SC2012 # ls -t is exactly "newest first"; the names are ours (soak-TIMESTAMP.log)
	latest=$(ls -t "$LOG_DIR"/soak-*.log 2>/dev/null | head -1)
	if [ -n "$latest" ]; then
		tail -5 "$latest"
	else
		printf 'soak-start: no log in %s yet\n' "$LOG_DIR"
	fi
}

start() {
	mkdir -p "$KIT"
	cp "$SRC/soak.sh" "$SRC/soak-start.sh" "$SRC/srv.pl" "$SRC/limit.pl" "$SRC/dtv-move.js" "$KIT/" || exit 1
	cp "$SRC"/*.html "$KIT/" 2>/dev/null
	[ -f "$SRC/dmode" ] && cp "$SRC/dmode" "$KIT/" && chmod +x "$KIT/dmode"
	[ -f "$SRC/sites.txt" ] && cp "$SRC/sites.txt" "$KIT/"
	sound=""
	for f in "$SRC"/*.wav "$SRC"/*.aiff "$SRC"/*.mp3 "$SRC"/*.m4a; do
		if [ -f "$f" ]; then
			cp "$f" "$KIT/"
			[ -z "$sound" ] && sound=$KIT/$(basename "$f")
		fi
	done
	chmod -R a+rX "$KIT"

	{
		printf '<?xml version="1.0" encoding="UTF-8"?>\n'
		printf '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
		printf '<plist version="1.0">\n<dict>\n'
		printf '\t<key>Label</key>\n\t<string>%s</string>\n' "$LABEL"
		printf '\t<key>ProgramArguments</key>\n\t<array>\n'
		printf '\t\t<string>/bin/bash</string>\n\t\t<string>%s/soak.sh</string>\n' "$KIT"
		printf '\t</array>\n'
		printf '\t<key>EnvironmentVariables</key>\n\t<dict>\n'
		printf '\t\t<key>SOAK_GUEST</key>\n\t\t<string>1</string>\n'
		sound_given=0
		for kv in "$@"; do
			case "$kv" in
			[A-Za-z_]*=*) ;;
			*)
				printf 'soak-start: bad argument %s (want KEY=VALUE)\n' "$kv" >&2
				exit 2
				;;
			esac
			key=${kv%%=*}
			val=${kv#*=}
			case "$key" in
			*[!A-Z0-9_]*)
				printf 'soak-start: bad key %s (want A-Z, 0-9, _)\n' "$key" >&2
				exit 2
				;;
			esac
			[ "$key" = SOUND_FILE ] && sound_given=1
			printf '\t\t<key>%s</key>\n\t\t<string>%s</string>\n' "$key" "$(xml_escape "$val")"
		done
		if [ -n "$sound" ] && [ "$sound_given" = 0 ]; then
			printf '\t\t<key>SOUND_FILE</key>\n\t\t<string>%s</string>\n' "$(xml_escape "$sound")"
		fi
		printf '\t</dict>\n'
		printf '\t<key>RunAtLoad</key>\n\t<true/>\n'
		printf '\t<key>KeepAlive</key>\n\t<false/>\n'
		printf '\t<key>AbandonProcessGroup</key>\n\t<true/>\n'
		printf '\t<key>StandardOutPath</key>\n\t<string>/dev/console</string>\n'
		printf '\t<key>StandardErrorPath</key>\n\t<string>/dev/console</string>\n'
		printf '</dict>\n</plist>\n'
	} > "$PLIST" || exit 1

	launchctl bootout "system/$LABEL" 2>/dev/null
	if launchctl bootstrap system "$PLIST"; then
		printf 'soak-start: bootstrapped %s (kit %s, plist %s); log in %s\n' "$LABEL" "$KIT" "$PLIST" "$LOG_DIR"
	else
		printf 'soak-start: bootstrap of %s failed\n' "$LABEL" >&2
		exit 1
	fi
}

case "${1:-}" in
stop)
	stop
	;;
status)
	status
	;;
*)
	start "$@"
	;;
esac
