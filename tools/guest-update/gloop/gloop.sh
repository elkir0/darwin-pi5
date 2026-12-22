#!/bin/sh
# gloop.sh: runs as root, one by one, the scripts that the bench publishes by TFTP (gcmd.n, a number, and gcmd.tgz: n, limit,
# run.sh and its files), as their number changes.  A launchd job of its own (com.darwintv.gloop): it outlives the update's job.
#
# It is the only way to command the machine, so it has to live through the death of WindowServer.  At the login window macOS
# holds back curl's local network traffic until somebody answers a dialog, and nobody can: after 3 failed rounds the other
# transport takes over (gtftp.pl, which no such policy sees), and so on each way.  Every command that could wait has a limit.
#
# It also sets the clock, which starts at the date of the boot payload: gcmd.t is the date (date -u +%s) of a publication.
# So no duration here is measured with date.
#
# The way out: when a script of the bench has made gloop.deadman, 15 minutes without a transfer while the Ethernet link is up
# halt the machine cleanly.  The file counts for the boot it was made in only: the loop removes it at the next one.
W=/private/var/tmp
HOST=192.168.77.1
D=$W/gcmd

say() { echo "gloop: $*"; }
lim() { perl "$W/limit.pl" "$@"; }
mono() { perl -MTime::HiRes=clock_gettime,CLOCK_MONOTONIC -e 'printf "%d", clock_gettime(CLOCK_MONOTONIC)'; }

# get SECONDS FILE OUT, by the transport in use
get() {
	if [ "$via" = curl ]; then
		lim $(($1 + 5)) curl -s --max-time "$1" -o "$3" "tftp://$HOST/$2"
	else
		lim "$1" perl "$W/gtftp.pl" "$HOST" "$2" "$3"
	fi > /dev/null 2>&1
}

# The clock, from gcmd.t; anything wrong with it changes nothing.  A publication may be old when it is read (made before the
# boot, during a script or an outage): it always shows a clock that is late, but one that is early only when it is fresh.
clock() {
	rm -f "$W/gcmd.t"
	get 5 gcmd.t "$W/gcmd.t" || return
	t=$(head -c 12 "$W/gcmd.t")
	case $t in *[!0-9]*) return ;; ??????????) ;; *) return ;; esac
	[ "$t" -gt 1797800000 ] || return # 2026-12-20
	off=$((t - $(date -u +%s)))
	if [ "$off" -gt 5 ] || { [ "$off" -lt -5 ] && [ -n "$1" ]; }; then
		date -u "$(date -u -r "$t" +%m%d%H%M%Y.%S)" > /dev/null 2>&1 && say "clock: set by $off s"
	fi
}

# One poll, and the script when its number is new.  Fails when a transfer did: the next round tries again.
round() {
	got='' at=number
	rm -f "$W/gcmd.n"
	get 10 gcmd.n "$W/gcmd.n" || return 1
	k=$(head -c 8 "$W/gcmd.n" | tr -cd 0-9)
	[ -n "$k" ] || return 1
	got=1
	if [ "$k" = "$last" ]; then
		fresh=1
		return 0
	fi
	clock "$fresh"
	fresh=''
	rm -rf "$D"
	mkdir -p "$D"
	at=archive
	get 120 gcmd.tgz "$D/c.tgz" || return 1
	at=tar
	why=$(lim 60 tar -xzf "$D/c.tgz" -C "$D" 2>&1) || return 1
	at='the number inside'
	[ "$(cat "$D/n" 2> /dev/null)" = "$k" ] || return 1
	last=$k
	runs=$((runs + 1))
	echo "$boot $last $user" > "$W/gloop.state" # before the script: one that kills the loop is not run twice
	l=$(cat "$D/limit" 2> /dev/null | tr -cd 0-9)
	# The outer limit is for what a script leaves behind with its output open: sed would wait for it.
	# shellcheck disable=SC2016
	lim $((${l:-300} + 15)) sh -c 'cd "$1" && { perl "$2/limit.pl" "$3" sh ./run.sh 2>&1 || echo "left with $?"; } |
		sed -l "s/^/g$4: /"' sh "$D" "$W" "${l:-300}" "$k"
	echo "g$k: end of script"
}

user=$(stat -f %Su /dev/console)
boot=$(sysctl -n kern.bootsessionuuid)
last=0
if read -r b n u 2> /dev/null < "$W/gloop.state" && [ "$b" = "$boot" ]; then
	last=$n user=$u # launchd started the loop again
else
	rm -f "$W/gloop.deadman"
fi
export user
eth=$(lim 10 route -n get "$HOST" 2> /dev/null | awk '/interface:/ {print $2}')
via=curl at='' why='' fails=0 told='' fresh='' polls=0 runs=0
start=$(mono)
heard=$start beat=$start # the last transfer, the last heartbeat
say "ready for scripts (loop pid $$)"
while :; do
	polls=$((polls + 1))
	if round; then
		[ -z "$told" ] || say "transfers work again, by $via"
		fails=0 told=''
	else
		fresh=''
		fails=$((fails + 1))
		if [ $((fails % 3)) -eq 0 ]; then
			old=$via
			if [ "$old" = curl ]; then via=gtftp; else via=curl; fi
			[ -n "$told" ] || say "$fails rounds in a row failed by $old: trying $via, then each in turn ($at) $(echo "$why" | head -c 120)"
			told=1
		fi
	fi
	now=$(mono)
	[ -z "$got" ] || heard=$now
	if [ $((now - heard)) -ge 900 ] && [ -e "$W/gloop.deadman" ] &&
		lim 10 ifconfig "${eth:-en0}" 2> /dev/null | grep -q 'status: active'; then
		say "no transfer for $(((now - heard) / 60)) min with the link up, and the deadman is armed: halting"
		rm -f "$W/gloop.deadman"
		shutdown -h now &
	fi
	if [ $((now - beat)) -ge 600 ]; then
		beat=$now
		say "alive: $(((now - start) / 60)) min, $polls polls, $runs scripts, by $via"
	fi
	sleep 2
done
