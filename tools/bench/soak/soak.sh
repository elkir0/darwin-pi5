#!/bin/bash
# soak.sh — the endurance round of the night (n3-soak), guest side. Runs as root on the Pi,
# bootstrapped by soak-start.sh as com.darwintv.soak, or directly with SOAK_GUEST=1.
#
# One round: the six applications of the old soak.sh (opened, APPS_WAIT s, counted), Grapher on
# a rotating example document (GRAPHER_WAIT s, then quit), webgl.html and $PAGE2 in Safari
# through srv.pl, two rotating URLs of $SITES (SITE_WAIT s each; a page counts as shown when a
# Safari window has a title other than empty/"Untitled"/"Start Page"; a failure is logged
# site-fail and is NOT a fault of macOS), afplay of $SOUND_FILE when SOUND=1, every 4th round a
# display-mode round-trip with dmode when MODES=1, a window move (dtv-move.js) between the
# marker lines "soak: move begins"/"soak: move ends", then everything closed as the old script
# did (Safari's saved tabs deleted), REST s of rest, and the measures.
#
# Every step runs under limit.pl in a process group of its own: a step that hangs is killed,
# logged "soak: step-timeout NAME", and the round goes on. One "soak: m " line and one
# "soak: p " line per round go to stdout, to $CONSOLE_DEV when CONSOLE=1, and are appended to
# $LOG_DIR/soak-YYYYmmdd-HHMMSS.log with a sync once a round, so a power cut loses at most a
# round. Every new .ips is named once ("soak: report NAME").
#
# No set -e on purpose: a soak must survive every failing command and keep measuring.
# bash 3.2 only (the guest's bash). Every sleep goes through $SOAK_SLEEP and every absolute
# path is a variable, so the host-side test can run this script with stub commands.
#
# Safety rail: this script drives the guest's WindowServer. It refuses to run anywhere but the
# guest (arm64 with SOAK_GUEST=1 or the guest marker file) unless SOAK_TEST=1 lifts the check
# for the host-side test, which also replaces every guest command through PATH.

# --- Configuration (every value overridable from the environment) -------------------------------

DUR=${DUR:-30600}               # seconds to run (8 h 30); the loop stops between rounds
ROUNDS=${ROUNDS:-0}             # 0 = no bound on the number of rounds
SITES=${SITES:-}                # file of URLs, one per line ('#' comments); empty = no site step
MODES=${MODES:-0}               # 1 = every 4th round switches the display mode and back
SOUND=${SOUND:-0}               # 1 = afplay $SOUND_FILE each round
SOUND_FILE=${SOUND_FILE:-}      # default: the first audio file of the kit, else $KIT/tone.wav
HALT=${HALT:-1}                 # 1 = end with sync; shutdown -h now (the test runs use 0)
CONSOLE=${CONSOLE:-0}           # 1 = also write every line to $CONSOLE_DEV
ZONE=${ZONE:-0}                 # 1 = also measure zone_mb with zprint (off: not cheap everywhere)

SOAK_TMP=${SOAK_TMP:-/private/var/tmp}
KIT=${KIT:-$SOAK_TMP/soak/kit}
LOG_DIR=${LOG_DIR:-$SOAK_TMP/soak}
WEB_DIR=${WEB_DIR:-$SOAK_TMP/soak/web}
CONSOLE_DEV=${CONSOLE_DEV:-/dev/console}
GUEST_MARKER=${GUEST_MARKER:-$SOAK_TMP/dtv-wins.js}
PERL=${PERL:-perl}
BASH_BIN=${BASH_BIN:-/bin/bash}
LIMIT_PL=${LIMIT_PL:-$SOAK_TMP/limit.pl}
SRV_PL=${SRV_PL:-$KIT/srv.pl}
SRV_PORT=${SRV_PORT:-8765}
PROXY_PORT=${PROXY_PORT:-8118}    # the bench relay (tools/guest-update/webproxy)
PAGE2=${PAGE2:-benchr.html}     # the second Safari page (cssbench.html also ships)
DMODE=${DMODE:-$KIT/dmode}
MOVE_JS=${MOVE_JS:-$SOAK_TMP/dtv-move.js}
GRAPHER_DIR=${GRAPHER_DIR:-/Library/Application Support/Apple/Grapher/Examples}
SAFARI_LIB=${SAFARI_LIB:-}      # default below, once $user is known
IPS_DIR1=${IPS_DIR1:-/Library/Logs/DiagnosticReports}
IPS_DIR2=${IPS_DIR2:-}          # default below, once $user is known
SOAK_SLEEP=${SOAK_SLEEP:-sleep}

# waits inside the steps, seconds
APPS_WAIT=${APPS_WAIT:-40}
GRAPHER_WAIT=${GRAPHER_WAIT:-12}
WEBGL_LIMIT=${WEBGL_LIMIT:-75}
PAGE2_LIMIT=${PAGE2_LIMIT:-150}
SITE_WAIT=${SITE_WAIT:-25}
MODE_WAIT=${MODE_WAIT:-8}
MOVE_WAIT=${MOVE_WAIT:-8}
REST=${REST:-20}

# step bounds for limit.pl, seconds (the wait plus margin for the launchctl/sudo wrapper)
STEP_APPS=${STEP_APPS:-100}
STEP_GRAPHER=${STEP_GRAPHER:-40}
STEP_WEBGL=${STEP_WEBGL:-95}
STEP_PAGE2=${STEP_PAGE2:-170}
STEP_SITES=${STEP_SITES:-70}
STEP_SOUND=${STEP_SOUND:-25}     # SOUND_SECS of afplay plus margin for the launchctl/sudo wrapper
STEP_MODES=${STEP_MODES:-40}
STEP_MOVE=${STEP_MOVE:-20}
STEP_CLOSE=${STEP_CLOSE:-45}
FP_LIMIT=${FP_LIMIT:-8}         # bound on one footprint call
TOP_LIMIT=${TOP_LIMIT:-8}       # bound on one top call
IOREG_LIMIT=${IOREG_LIMIT:-5}   # bound on one ioreg call

PAGE_SIZE=${PAGE_SIZE:-16384}

case "$DUR" in ''|*[!0-9]*) DUR=30600 ;; esac
case "$ROUNDS" in ''|*[!0-9]*) ROUNDS=0 ;; esac

# the six applications of the old soak.sh, name:process
APPS=("Calculator:Calculator" "TextEdit:TextEdit" "System Settings:System Settings" \
	"Activity Monitor:Activity Monitor" "Photos:Photos" "Chess:Chess")

# --- Derived paths and the console user ----------------------------------------------------------

user=${SOAK_USER:-${user:-$(stat -f %Su /dev/console 2>/dev/null)}}
[ -n "$user" ] || user=501
SAFARI_LIB=${SAFARI_LIB:-/Users/$user/Library}
IPS_DIR2=${IPS_DIR2:-/Users/$user/Library/Logs/DiagnosticReports}
[ -f "$LIMIT_PL" ] || LIMIT_PL=$KIT/limit.pl
[ -f "$MOVE_JS" ] || MOVE_JS=$KIT/dtv-move.js
if [ -z "$SITES" ] && [ -f "$KIT/sites.txt" ]; then
	SITES=$KIT/sites.txt # the kit carries the site list
fi
if [ -z "$SOUND_FILE" ]; then
	SOUND_FILE=$KIT/tone.wav
	for f in "$KIT"/*.wav "$KIT"/*.aiff "$KIT"/*.mp3 "$KIT"/*.m4a; do
		[ -f "$f" ] && { SOUND_FILE=$f; break; }
	done
fi
LOG=${LOG:-$LOG_DIR/soak-$(date +%Y%m%d-%H%M%S).log}
STATE_UP=${STATE_UP:-$LOG_DIR/.state-up}
SELF=$0
case "$SELF" in /*) ;; *) SELF=$PWD/$SELF ;; esac

# everything a step child needs, re-derived identically or inherited
export DUR ROUNDS SITES MODES SOUND SOUND_FILE HALT CONSOLE CONSOLE_DEV ZONE \
	SOAK_TMP KIT LOG_DIR WEB_DIR GUEST_MARKER PERL BASH_BIN LIMIT_PL SRV_PL SRV_PORT \
	PAGE2 DMODE MOVE_JS GRAPHER_DIR SAFARI_LIB IPS_DIR1 IPS_DIR2 SOAK_SLEEP \
	APPS_WAIT GRAPHER_WAIT WEBGL_LIMIT PAGE2_LIMIT SITE_WAIT MODE_WAIT MOVE_WAIT REST \
	STEP_APPS STEP_GRAPHER STEP_WEBGL STEP_PAGE2 STEP_SITES STEP_SOUND STEP_MODES \
	STEP_MOVE STEP_CLOSE FP_LIMIT TOP_LIMIT IOREG_LIMIT PAGE_SIZE PROXY_PORT \
	user LOG STATE_UP SELF SOAK_TEST SOAK_GUEST SOAK_USER

# --- Helpers -------------------------------------------------------------------------------------

log() { # log LINE...: to stdout, to $CONSOLE_DEV when CONSOLE=1, and appended to $LOG
	printf '%s\n' "$*"
	if [ "$CONSOLE" = 1 ]; then
		# In a subshell: a session leader that opens the console makes it its own terminal, and at
		# its end macOS takes the console from everybody, the bench's loop with them (m27-hw-227).
		(printf '%s\n' "$*" > "$CONSOLE_DEV") 2>/dev/null
	fi
	printf '%s\n' "$*" >> "$LOG"
	return 0
}

nap() { "$SOAK_SLEEP" "$1"; } # every sleep of the script goes through here

uid=$(id -u "$user" 2>/dev/null)
as() { launchctl asuser "${uid:-501}" sudo -u "$user" "$@"; } # in the console user's session

lim() { # lim SECONDS cmd...: cmd in a process group of its own under limit.pl; a bad bound is 30 s, never unbounded
	local t=$1
	shift
	case "$t" in ''|*[!0-9]*|0) t=30 ;; esac
	"$PERL" "$LIMIT_PL" "$t" "$@"
}

step() { # step NAME SECONDS [ARG...]: run step NAME under the bound; a hang is logged, the round goes on
	local name=$1 t=$2 rc
	shift 2
	lim "$t" "$BASH_BIN" "$SELF" --step "$name" "$@"
	rc=$?
	if [ "$rc" -eq 137 ]; then # limit.pl killed the group: the alarm fired
		log "soak: step-timeout $name"
	elif [ "$rc" -ne 0 ]; then
		log "soak: step-rc $name=$rc"
	fi
	return 0
}

num() { # num VALUE: an ioreg number (decimal or 0x hex) as decimal, else na
	case "$1" in
	0[xX][0-9a-fA-F]*) printf '%d\n' "$1" 2>/dev/null || printf 'na\n' ;;
	''|*[!0-9]*) printf 'na\n' ;;
	*) printf '%s\n' "$1" ;;
	esac
}

to_mb() { # to_mb "512M" | "7680K" | "1.5G" | plain bytes -> integer MB, else na
	case "$1" in
	*[Gg]) awk -v x="${1%[Gg]}" 'BEGIN{ printf "%d", x * 1024 }' ;;
	*[Mm]) awk -v x="${1%[Mm]}" 'BEGIN{ printf "%d", x }' ;;
	*[Kk]) awk -v x="${1%[Kk]}" 'BEGIN{ printf "%d", x / 1024 }' ;;
	*[Tt]) awk -v x="${1%[Tt]}" 'BEGIN{ printf "%d", x * 1048576 }' ;;
	''|*[!0-9.]*) printf 'na\n' ;;
	*) awk -v x="$1" 'BEGIN{ printf "%d", x / 1048576 }' ;;
	esac
}

bytes_mb() { # bytes_mb VALUE: bytes -> integer MB, else na
	case "$1" in
	''|*[!0-9]*) printf 'na\n' ;;
	*) printf '%d\n' "$(( $1 / 1048576 ))" ;;
	esac
}

rss_mb() { # rss_mb PID: resident MB from ps (cheap), else na
	local v
	v=$(ps -o rss= -p "$1" 2>/dev/null | tr -d ' \t')
	case "$v" in
	''|*[!0-9]*) printf 'na\n' ;;
	*) printf '%d\n' "$(( v / 1024 ))" ;;
	esac
}

fp_mb() { # fp_mb PID: footprint-style MB — footprint's printed total (bounded), else top's MEM (bounded), else na
	local pid=$1 v
	v=$(lim "$FP_LIMIT" footprint --pid "$pid" 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+)?[KMGT]' | tail -1)
	if [ -n "$v" ]; then
		to_mb "$v"
		return
	fi
	v=$(lim "$TOP_LIMIT" top -l 1 -pid "$pid" -stats pid,command,mem 2>/dev/null | tail -1 | awk '{ print $NF }')
	if [ -n "$v" ]; then
		to_mb "$v"
		return
	fi
	printf 'na\n'
}

vs_pages() { # vs_pages "Pages free:": the page count of that vm_stat line, else empty
	vm_stat 2>/dev/null | awk -v k="$1" 'index($0, k) == 1 { gsub(/\./, "", $NF); print $NF; exit }'
}

pages_mb() { # pages_mb PAGES: pages -> MB at $PAGE_SIZE, else na
	case "$1" in
	''|*[!0-9]*) printf 'na\n' ;;
	*) awk -v p="$1" -v s="$PAGE_SIZE" 'BEGIN{ printf "%d", p * s / 1048576 }' ;;
	esac
}

vm_mb() { # vm_mb "Pages wired down:": that vm_stat counter in MB, else na
	pages_mb "$(vs_pages "$1")"
}

GPU_REG="" # the ioreg -r -c DtvV3D output, set in measures

gpu_prop() { # gpu_prop KEY: the raw value of "KEY" = value in $GPU_REG, else empty
	printf '%s\n' "$GPU_REG" | grep -m1 "\"$1\" = " | sed "s/.*\"$1\" = //"
}

gpu_num() { # gpu_num KEY: the integer property as decimal, else na
	num "$(gpu_prop "$1")"
}

ips_now() { # ips_now: count of .ips reports now; every new one is logged once ("soak: report NAME")
	local cur new f n
	cur=$LOG_DIR/.ips-cur
	lim 15 find "$IPS_DIR1" "$IPS_DIR2" -name '*.ips' 2>/dev/null | grep '\.ips$' | sort > "$cur"
	new=$(comm -13 "$LOG_DIR/.ips-seen" "$cur")
	if [ -n "$new" ]; then
		# this function's stdout is its result: the lines go to the log and the console only
		while IFS= read -r f; do
			log "soak: report ${f##*/}" > /dev/null
		done <<< "$new"
		sort -u -o "$LOG_DIR/.ips-seen" "$LOG_DIR/.ips-seen" "$cur" # comm needs it sorted
	fi
	n=$(wc -l < "$cur" | tr -d ' ')
	printf '%s\n' "${n:-0}"
}

# --- The steps (each runs as a child: bash $SELF --step NAME ARGS, under limit.pl) ----------------

s_apps() { # s_apps R: open the six applications, wait APPS_WAIT, count them, record the count
	local r=$1 x name proc up=0
	for x in "${APPS[@]}"; do
		name=${x%%:*}
		as open -a "$name" --args -ApplePersistenceIgnoreState YES >/dev/null 2>&1
	done
	nap "$APPS_WAIT"
	for x in "${APPS[@]}"; do
		proc=${x##*:}
		if pgrep -x "$proc" >/dev/null 2>&1; then
			up=$((up + 1))
		else
			log "soak: r$r app-down $proc"
		fi
	done
	printf '%s\n' "$up" > "$STATE_UP"
	return 0
}

s_grapher() { # s_grapher R DOC: open DOC in Grapher, GRAPHER_WAIT s, then quit it
	local r=$1 doc=$2
	as open -a Grapher "$doc" >/dev/null 2>&1
	nap "$GRAPHER_WAIT"
	if pgrep -x Grapher >/dev/null 2>&1; then
		log "soak: r$r grapher: up"
	else
		log "soak: r$r grapher: GONE"
	fi
	pkill -x Grapher 2>/dev/null
	return 0
}

s_page() { # s_page R PAGE QUERY LIMIT: open PAGE?QUERY in Safari through srv.pl, wait done=yes up to LIMIT s
	local r=$1 page=$2 query=$3 limit=$4 n0 e now last
	n0=$(grep -c '^R:' "$WEB_DIR/srv.log" 2>/dev/null || true)
	n0=${n0:-0}
	as open -a Safari "http://127.0.0.1:$SRV_PORT/$page?$query" >/dev/null 2>&1
	now=$(date +%s)
	e=$((now + limit))
	while [ "$(date +%s)" -lt "$e" ]; do
		nap 2
		if grep '^R:' "$WEB_DIR/srv.log" 2>/dev/null | tail -n "+$((n0 + 1))" | grep -q 'done=yes'; then
			break
		fi
	done
	last=$(grep '^R:' "$WEB_DIR/srv.log" 2>/dev/null | tail -n "+$((n0 + 1))" | tail -1 | cut -c1-330)
	log "soak: r$r $page: ${last:-no report}"
	return 0
}

s_sites() { # s_sites R URL...: open each URL in Safari and watch the connections of its network process to the
	# proxy (relay) for SITE_WAIT s; shown = some were made and Safari's web processes then went quiet.
	# Window titles need the screen recording right, which a script does not have. site-fail is not a
	# fault of macOS: the bench network may be gone.
	local r=$1 url e n most c quiet
	shift
	for url in "$@"; do
		as open -a Safari "$url" >/dev/null 2>&1
		e=$(( $(date +%s) + SITE_WAIT ))
		most=0
		quiet=0
		while [ "$(date +%s)" -lt "$e" ] && [ "$quiet" -lt 3 ]; do
			nap 1
			n=$(netstat -an -p tcp 2>/dev/null | grep -c "\.$PROXY_PORT .*ESTABLISHED")
			[ "${n:-0}" -gt "$most" ] && most=$n
			c=$(ps -axo %cpu,comm 2>/dev/null | awk '/WebKit.WebContent|WebKit.GPU|WebKit.Networking/ {s+=$1} END {print int(s)}')
			if [ "$most" -gt 0 ] && [ "${c:-99}" -lt 12 ]; then quiet=$((quiet + 1)); else quiet=0; fi
		done
		if [ "$most" -gt 0 ]; then
			log "soak: r$r site-ok $url connections=$most quiet=$quiet"
		else
			log "soak: r$r site-fail $url"
		fi
	done
	return 0
}

s_sound() { # s_sound R: SOUND_SECS seconds of afplay $SOUND_FILE (bounded by STEP_SOUND), log status and duration
	local r=$1 a rc
	if [ ! -f "$SOUND_FILE" ]; then
		log "soak: r$r sound: no file $SOUND_FILE"
		return 0
	fi
	a=$(date +%s)
	as afplay -t "${SOUND_SECS:-12}" "$SOUND_FILE" >/dev/null 2>&1
	rc=$?
	log "soak: r$r sound: rc=$rc after $(( $(date +%s) - a )) s"
	return 0
}

s_modes() { # s_modes R: switch to another display mode with dmode, MODE_WAIT s, and back; verify
	local r=$1 out line curw curh curp pick pw ph now
	if [ ! -x "$DMODE" ]; then
		log "soak: r$r mode: no dmode at $DMODE"
		return 0
	fi
	out=$(as "$DMODE" 2>/dev/null)
	line=$(printf '%s\n' "$out" | grep -m1 '^now ')
	curw=$(printf '%s\n' "$line" | sed -n 's/^now \([0-9][0-9]*\)x\([0-9][0-9]*\) pixels .*/\1/p')
	curh=$(printf '%s\n' "$line" | sed -n 's/^now \([0-9][0-9]*\)x\([0-9][0-9]*\) pixels .*/\2/p')
	curp=$(printf '%s\n' "$line" | sed -n 's/^now [0-9][0-9]*x[0-9][0-9]* pixels \([0-9][0-9]*x[0-9][0-9]*\).*/\1/p')
	if [ -z "$curw" ] || [ "$curp" != "${curw}x${curh}" ]; then
		# a scaled mode: dmode picks only unscaled modes and could not restore this one
		log "soak: r$r mode: now ${curw:-?}x${curh:-?} (pixels ${curp:-?}), scaled: skipped"
		return 0
	fi
	pick=$(printf '%s\n' "$out" | awk -v cw="$curw" -v ch="$curh" '
		/^ mode / && $(NF - 1) == "usable" && $NF == "1" {
			split($2, l, "x"); split($4, p, "x")
			if (l[1] == p[1] && l[2] == p[2] && (p[1] != cw || p[2] != ch)) {
				print p[1], p[2]; exit
			}
		}')
	if [ -z "$pick" ]; then
		log "soak: r$r mode: no other usable unscaled mode"
		return 0
	fi
	log "soak: r$r mode: ${curw}x${curh} -> $pick"
	read -r pw ph <<< "$pick"
	as "$DMODE" "$pw" "$ph" >/dev/null 2>&1
	nap "$MODE_WAIT"
	as "$DMODE" "$curw" "$curh" >/dev/null 2>&1
	nap 2
	now=$(as "$DMODE" 2>/dev/null | sed -n 's/^now [0-9][0-9]*x[0-9][0-9]* pixels \([0-9][0-9]*x[0-9][0-9]*\).*/\1/p' | head -1)
	if [ "$now" = "$curp" ]; then
		log "soak: r$r mode-back=yes"
	else
		log "soak: r$r mode-back=no (now ${now:-?})"
	fi
	return 0
}

s_move() { # s_move R: move one window MOVE_WAIT s with dtv-move.js (the parent logs the markers)
	local r=$1 out
	if [ ! -f "$MOVE_JS" ]; then
		log "soak: r$r move: no $MOVE_JS"
		return 0
	fi
	out=$(as osascript -l JavaScript "$MOVE_JS" "$MOVE_WAIT" 2>/dev/null | cut -c1-200)
	log "soak: r$r move: ${out:-no output}"
	return 0
}

s_close() { # s_close R: close everything as the old soak.sh did, delete Safari's saved tabs, rest
	local r=$1 x proc
	for x in "${APPS[@]}"; do
		proc=${x##*:}
		pkill -x "$proc" 2>/dev/null
	done
	pkill -x Safari 2>/dev/null
	pkill -x Grapher 2>/dev/null
	nap 3
	find "$SAFARI_LIB" -name 'SafariTabs.db*' -delete 2>/dev/null
	nap "$REST"
	return 0
}

# --- Safety rail -----------------------------------------------------------------------------------

if [ "${SOAK_TEST:-0}" != 1 ]; then
	soak_guest_ok=0
	case $(uname -m 2>/dev/null) in arm64 | "Raspberry Pi"*) soak_arm=1 ;; *) soak_arm=0 ;; esac # the Pi gives its model name
	if [ "$soak_arm" = 1 ]; then
		if [ "${SOAK_GUEST:-0}" = 1 ] || [ -e "$GUEST_MARKER" ]; then
			soak_guest_ok=1
		fi
	fi
	if [ "$soak_guest_ok" != 1 ]; then
		printf 'soak: not the guest (uname -m=%s, SOAK_GUEST=%s, marker %s): refusing\n' \
			"$(uname -m 2>/dev/null)" "${SOAK_GUEST:-0}" "$GUEST_MARKER" >&2
		printf 'soak: run on the Pi (SOAK_GUEST=1 or the marker file), or SOAK_TEST=1 for the host test\n' >&2
		exit 1
	fi
fi

# --- Step dispatch (the child half of step()) -------------------------------------------------------

if [ "${1:-}" = "--step" ]; then
	shift
	step_name=$1
	shift
	case "$step_name" in
	apps) s_apps "$@" ;;
	grapher) s_grapher "$@" ;;
	webgl) s_page "$1" webgl.html "v=2&anim=30&r=$1" "$WEBGL_LIMIT" ;;
	page2) s_page "$1" "$PAGE2" "r=$1" "$PAGE2_LIMIT" ;;
	sites) s_sites "$@" ;;
	sound) s_sound "$@" ;;
	modes) s_modes "$@" ;;
	move) s_move "$@" ;;
	close) s_close "$@" ;;
	*)
		printf 'soak: unknown step %s\n' "$step_name" >&2
		exit 2
		;;
	esac
	exit $?
fi

# --- Main (the parent half) --------------------------------------------------------------------------

mkdir -p "$LOG_DIR" "$WEB_DIR"
cp "$KIT"/*.html "$WEB_DIR/" 2>/dev/null
chmod -R a+rX "$WEB_DIR" 2>/dev/null
pkill -f srv.pl 2>/dev/null # a stale server of a previous run
"$PERL" "$SRV_PL" "$WEB_DIR" "$SRV_PORT" > "$WEB_DIR/srv.log" 2>&1 &
SRV_PID=$!
nap 1
log "soak: srv: $(head -1 "$WEB_DIR/srv.log" 2>/dev/null)"

ws0=$(pgrep -x WindowServer 2>/dev/null | head -1)
find "$IPS_DIR1" "$IPS_DIR2" -name '*.ips' 2>/dev/null | grep '\.ips$' | sort > "$LOG_DIR/.ips-seen"
ips0=$(wc -l < "$LOG_DIR/.ips-seen" | tr -d ' ')
ips0=${ips0:-0}
t0=$(date +%s)
r=0
UP=na
PAGE_SIZE=$(sysctl -n hw.pagesize 2>/dev/null || printf '%s' "$PAGE_SIZE")
case "$PAGE_SIZE" in ''|*[!0-9]*) PAGE_SIZE=16384 ;; esac
log "soak: begins, WindowServer ${ws0:-?}, reports $ips0, for $DUR s, rounds $ROUNDS"

measures() { # measures: the "soak: m " and "soak: p " lines of this round, then a sync
	local t ws ws_mb ws_fp wk wk_mb kern_mb zone_mb free_mb comp_mb swap_mb load temp ips procs n
	local gpu_h gpu_mb gpu_jobs gpu_timeouts gpu_vios gpu_resets gpu_refused ws_h clients c top5
	local tline tval
	t=$(( $(date +%s) - t0 ))

	ws=$(pgrep -x WindowServer 2>/dev/null | head -1)
	ws=${ws:-na}
	ws_mb=na
	ws_fp=na
	if [ "$ws" != na ]; then
		ws_mb=$(rss_mb "$ws")
		ws_fp=$(fp_mb "$ws")
	fi

	wk=$(pgrep -f 'com.apple.WebKit.GPU' 2>/dev/null | head -1)
	if [ -n "$wk" ]; then
		wk_mb=$(rss_mb "$wk")
	else
		wk_mb=0
	fi

	kern_mb=$(vm_mb 'Pages wired down:')
	free_mb=$(vm_mb 'Pages free:')
	comp_mb=$(vm_mb 'Pages occupied by compressor:')
	zone_mb=na
	if [ "$ZONE" = 1 ]; then
		zone_mb=$(lim 10 zprint 2>/dev/null | awk '
			NR > 3 && NF >= 3 {
				v = $3
				if (v ~ /K$/) s += substr(v, 1, length(v) - 1) * 1024
				else if (v ~ /M$/) s += substr(v, 1, length(v) - 1) * 1048576
				else if (v ~ /G$/) s += substr(v, 1, length(v) - 1) * 1073741824
				else s += v
			}
			END { if (s > 0) printf "%d", s / 1048576; else print "na" }')
	fi

	swap_mb=$(sysctl -n vm.swapusage 2>/dev/null | sed -n 's/.*used = \([^ ]*\).*/\1/p' | head -1)
	swap_mb=$(to_mb "$swap_mb")
	load=$(sysctl -n vm.loadavg 2>/dev/null | awk '{ gsub(/[{}]/, ""); print $1 }')
	[ -n "$load" ] || load=na

	temp=na
	tline=$(lim "$IOREG_LIMIT" ioreg -r -c DtvFan -d 1 -w 0 2>/dev/null | grep -m1 'temperature-millicelsius')
	tval=$(printf '%s\n' "$tline" | sed 's/.*= //')
	case "$tval" in
	''|*[!0-9]*) ;;
	*)
		if [ "$tval" -gt 0 ] 2>/dev/null; then
			temp=$(awk -v x="$tval" 'BEGIN{ printf "%.1f", x / 1000 }')
		fi
		;;
	esac

	GPU_REG=$(lim "$IOREG_LIMIT" ioreg -r -c DtvV3D -d 1 -w 0 2>/dev/null)
	gpu_h=$(gpu_num DtvGpuHandles)
	gpu_mb=$(bytes_mb "$(gpu_num DtvGpuBytes)")
	gpu_jobs=$(gpu_num DtvGpuJobs)
	gpu_timeouts=$(gpu_num DtvGpuTimeouts)
	gpu_vios=$(gpu_num DtvGpuViolations)
	gpu_resets=$(gpu_num DtvGpuResets)
	gpu_refused=$(gpu_num DtvGpuRefused)
	ws_h=na
	clients=$(gpu_prop DtvGpuClients)
	clients=${clients#\"}
	clients=${clients%\"}
	if [ -n "$clients" ]; then
		while IFS= read -r c; do
			case "$c" in
			WindowServer:*) ws_h=$(printf '%s' "$c" | cut -d: -f3) ;;
			esac
		done <<< "$(printf '%s' "$clients" | tr ',' '\n')"
		ws_h=$(num "$ws_h")
	fi

	n=$(ips_now)
	ips=$(( n - ips0 ))
	[ "$ips" -lt 0 ] 2>/dev/null && ips=0
	procs=$(ps -axo pid= 2>/dev/null | wc -l | tr -d ' ')
	[ -n "$procs" ] || procs=na

	top5=$(ps -axo rss=,ucomm= 2>/dev/null | sort -rn | head -5 | awk \
		'{ n = $2; for (i = 3; i <= NF; i++) n = n "_" $i; printf "%s=%d ", n, $1 / 1024 }')

	log "soak: m r=$r t=$t up=$UP ws=$ws ws_mb=$ws_mb ws_fp=$ws_fp wk_mb=$wk_mb kern_mb=$kern_mb zone_mb=$zone_mb free_mb=$free_mb comp_mb=$comp_mb swap_mb=$swap_mb load=$load temp=$temp ips=$ips procs=$procs gpu_h=$gpu_h gpu_mb=$gpu_mb gpu_jobs=$gpu_jobs gpu_timeouts=$gpu_timeouts gpu_vios=$gpu_vios gpu_resets=$gpu_resets gpu_refused=$gpu_refused ws_h=$ws_h"
	log "soak: p $top5"
	lim 15 sync > /dev/null 2>&1
	return 0
}

round() { # round: the eight steps of one round, then the measures
	local doc docs n want line i1 i2
	local -a urls
	rm -f "$STATE_UP"
	step apps "$STEP_APPS" "$r"
	UP=$(cat "$STATE_UP" 2>/dev/null)
	case "$UP" in ''|*[!0-9]*) UP=na ;; esac

	docs=$(find "$GRAPHER_DIR" -maxdepth 2 -name '*.gcx' 2>/dev/null | sort)
	n=$(printf '%s\n' "$docs" | grep -c .)
	doc=""
	if [ "$n" -gt 0 ] 2>/dev/null; then
		want=$(( (r - 1) % n + 1 ))
		doc=$(printf '%s\n' "$docs" | sed -n "${want}p")
	fi
	if [ -n "$doc" ]; then
		step grapher "$STEP_GRAPHER" "$r" "$doc"
	else
		log "soak: r$r grapher: no examples in $GRAPHER_DIR"
	fi

	step webgl "$STEP_WEBGL" "$r"
	step page2 "$STEP_PAGE2" "$r"

	urls=()
	if [ -n "$SITES" ] && [ -f "$SITES" ]; then
		while IFS= read -r line; do
			case "$line" in ''|\#*) continue ;; esac
			urls+=("$line")
		done < "$SITES"
	fi
	if [ "${#urls[@]}" -gt 0 ]; then
		n=${#urls[@]}
		i1=$(( (2 * (r - 1)) % n ))
		i2=$(( (2 * (r - 1) + 1) % n ))
		step sites "$STEP_SITES" "$r" "${urls[$i1]}" "${urls[$i2]}"
	fi

	if [ "$SOUND" = 1 ]; then
		step sound "$STEP_SOUND" "$r"
	fi

	if [ "$MODES" = 1 ] && [ $(( r % 4 )) -eq 0 ]; then
		step modes "$STEP_MODES" "$r"
	fi

	log "soak: move begins"
	step move "$STEP_MOVE" "$r"
	log "soak: move ends"

	step close "$STEP_CLOSE" "$r"
	measures
	return 0
}

while :; do
	if [ "$ROUNDS" -gt 0 ] && [ "$r" -ge "$ROUNDS" ]; then
		break
	fi
	if [ $(( $(date +%s) - t0 )) -ge "$DUR" ]; then
		break
	fi
	r=$((r + 1))
	round
done

kill "$SRV_PID" 2>/dev/null
n=$(ips_now)
log "soak: ends after $r rounds, $(( $(date +%s) - t0 )) s, new reports: $(( n - ips0 ))"
if [ "$HALT" = 1 ]; then
	sync
	shutdown -h now
fi
