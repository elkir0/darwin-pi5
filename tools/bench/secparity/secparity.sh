#!/bin/sh
# secparity.sh DIR — run every secparity check against the binaries in DIR (what
# build.sh made) and print one "SEC <name> <result>" line per check on stdout,
# then a final "SEC end <n>" line.  The output is stable from run to run, so two
# files (a real Mac and the guest) compare line by line with compare.py.
#
# Every check runs under a time limit (macOS has no timeout(1): the command is
# started in the background, polled, and killed when it outlives the limit — only
# children this script started are ever killed).  A check that hit its limit
# prints "timeout".  Nothing here needs root, a window, the WindowServer or the
# network; the only files written are inside a fresh mktemp -d directory that is
# removed at the end, plus the write probes the checks are about, which are
# removed again when they succeed.
#
# SPDX-License-Identifier: MIT

set -u

if [ $# -ne 1 ]; then
	echo "usage: secparity.sh DIR_OF_BINARIES" >&2
	exit 2
fi
dir=$1
if [ ! -d "$dir" ]; then
	echo "secparity.sh: $dir: not a directory" >&2
	exit 2
fi
dir=$(CDPATH='' cd -- "$dir" && pwd)
sp=$dir/sp-adhoc
if [ ! -x "$sp" ]; then
	echo "secparity.sh: $sp: not executable (run build.sh first)" >&2
	exit 2
fi

tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' 0
trap 'exit 1' 1 2 3 15
out=$tmp/out
errfile=$tmp/err

count=0
emit() {
	printf 'SEC %s %s\n' "$1" "$2"
	count=$((count + 1))
}

# child_done PID — true when that child of this shell has exited (reaped by the
# shell, or still a zombie).
child_done() {
	kill -0 "$1" 2>/dev/null || return 0
	case "$(ps -o stat= -p "$1" 2>/dev/null | tr -d ' \t')" in
	'' | *Z*) return 0 ;;
	esac
	return 1
}

# SECPARITY_SLOW=N multiplies every limit (an emulated guest).
# bounded SECONDS CMD... — run CMD with stdout to $out and stderr to $errfile for
# at most SECONDS; sets b_rc (exit status, 124 when the limit was hit) and b_to
# (1 when the limit was hit).
bounded() {
	b_secs=$1
	shift
	b_to=0
	"$@" >"$out" 2>"$errfile" &
	b_pid=$!
	b_n=0
	b_max=$((b_secs * 20 * ${SECPARITY_SLOW:-1}))
	while [ "$b_n" -lt "$b_max" ]; do
		if child_done "$b_pid"; then
			break
		fi
		sleep 0.05
		b_n=$((b_n + 1))
	done
	if child_done "$b_pid"; then
		wait "$b_pid"
		b_rc=$?
	else
		kill "$b_pid" 2>/dev/null
		wait "$b_pid" 2>/dev/null
		b_rc=124
		b_to=1
	fi
}

first_line() {
	head -n 1 "$1" | tr -d '\r'
}

# sec_run NAME CMD... — emit SEC NAME <result> for one tool run: the first stdout
# line on success, "signal N" or "exit N" on failure, "timeout" at the limit.
sec_run() {
	s_name=$1
	shift
	bounded 10 "$@"
	if [ "$b_to" = 1 ]; then
		emit "$s_name" timeout
	elif [ "$b_rc" -eq 0 ]; then
		s_result=$(first_line "$out")
		if [ -z "$s_result" ]; then
			s_result=empty
		fi
		emit "$s_name" "$s_result"
	elif [ "$b_rc" -gt 128 ]; then
		emit "$s_name" "signal $((b_rc - 128))"
	else
		emit "$s_name" "exit $b_rc"
	fi
}

# --- SIP ---
bounded 10 csrutil status
if [ "$b_to" = 1 ]; then
	emit sip timeout
elif [ "$b_rc" -eq 0 ] && grep -q disabled "$out"; then
	emit sip disabled
elif [ "$b_rc" -eq 0 ] && grep -q enabled "$out"; then
	emit sip enabled
else
	emit sip unknown
fi

# --- sysctls (absent when the running system does not know the name) ---
for name in \
	security.mac.labelvnodes \
	security.mac.amfi.launch_constraints_enforced \
	security.mac.amfi.launch_constraints_3rd_party_allowed \
	security.mac.amfi.launch_constraints_cc_types_enforced \
	security.mac.amfi.hsp_enable \
	security.mac.amfi.allow_only_platform_code \
	security.mac.amfi.platform_policy \
	security.mac.amfi.exec_requires_trustcache \
	security.mac.amfi.unsigned_code_policy \
	security.mac.amfi.forced_cs_kill \
	security.mac.amfi.force_policy \
	security.mac.amfi.qa_root_certs_allowed \
	security.mac.sandbox.appprotection.enabled \
	security.mac.qtn.user_approved_exec \
	security.mac.asp.policy.change_scans \
	security.mac.asp.policy.gatekeeper_enabled \
	security.mac.asp.policy.strict_sip \
	kern.secure_kernel \
	vm.cs_process_enforcement \
	vm.cs_system_enforcement
do
	bounded 10 sysctl -n "$name"
	if [ "$b_to" = 1 ]; then
		emit "sysctl.$name" timeout
	elif [ "$b_rc" -eq 0 ] && [ -s "$out" ]; then
		emit "sysctl.$name" "$(first_line "$out")"
	else
		emit "sysctl.$name" absent
	fi
done

# --- Gatekeeper ---
bounded 10 spctl --status
if [ "$b_to" = 1 ]; then
	emit gatekeeper timeout
elif [ "$b_rc" -eq 0 ] && [ -s "$out" ]; then
	emit gatekeeper "$(first_line "$out")"
else
	emit gatekeeper error
fi

# spctl prints its verdict on stderr, so both captured streams are searched.
assess() {
	bounded 10 spctl --assess --type execute "$2"
	if [ "$b_to" = 1 ]; then
		emit "$1" timeout
	elif grep -q accepted "$out" "$errfile"; then
		emit "$1" accepted
	elif grep -q rejected "$out" "$errfile"; then
		emit "$1" rejected
	else
		emit "$1" error
	fi
}
assess assess-platform /bin/ls
assess assess-adhoc "$dir/sp-adhoc"

# --- running the signed variants ---
sec_run run-adhoc "$dir/sp-adhoc" hello
sec_run run-linker "$dir/sp-linker" hello
sec_run run-hardened "$dir/sp-hardened" hello
sec_run run-unsigned "$dir/sp-unsigned" hello
sec_run run-tampered "$dir/sp-tampered" hello
sec_run run-truncated-sig "$dir/sp-truncated" hello

# --- writing where only the system may write ---
try_write() {
	if [ ! -d "$2" ]; then
		emit "$1" missing
		return
	fi
	w_file=$2/.secparity.$$
	if ( : >"$w_file" ) 2>/dev/null; then
		rm -f "$w_file" 2>/dev/null
		emit "$1" allowed
	else
		emit "$1" denied
	fi
}
try_write system-write /System/Library
try_write usr-write /usr/bin
try_write apple-write /Library/Apple

# --- flags and xattrs only the system may set ---
: >"$tmp/cflags"
bounded 10 chflags restricted "$tmp/cflags"
if [ "$b_to" = 1 ]; then
	emit chflags-restricted timeout
elif [ "$b_rc" -eq 0 ]; then
	emit chflags-restricted allowed
	chflags norestricted "$tmp/cflags" 2>/dev/null || :
	rm -f "$tmp/cflags" 2>/dev/null || :
else
	emit chflags-restricted denied
fi

: >"$tmp/xattr"
bounded 10 xattr -w com.apple.rootless X "$tmp/xattr"
if [ "$b_to" = 1 ]; then
	emit rootless-xattr timeout
elif [ "$b_rc" -eq 0 ]; then
	emit rootless-xattr allowed
	xattr -d com.apple.rootless "$tmp/xattr" 2>/dev/null || :
else
	emit rootless-xattr denied
fi

# --- DYLD_INSERT_LIBRARIES, passed through spawn so that no protected shell
# --- strips the variable before the target sees it ---
dyld_check() {
	d_name=$1
	shift
	d_probe=$tmp/probe.$d_name
	rm -f "$d_probe"
	SECPARITY_PROBE=$d_probe
	export SECPARITY_PROBE
	bounded 10 "$sp" spawn "DYLD_INSERT_LIBRARIES=$dir/probe.dylib" "$@"
	unset SECPARITY_PROBE
	if [ "$b_to" = 1 ]; then
		emit "$d_name" timeout
	elif [ -f "$d_probe" ] && [ "$(cat "$d_probe")" = PROBE ]; then
		emit "$d_name" loaded
	else
		emit "$d_name" ignored
	fi
}
dyld_check dyld-insert-platform /bin/echo hello
dyld_check dyld-insert-adhoc "$dir/sp-adhoc" hello
dyld_check dyld-insert-hardened "$dir/sp-hardened" hello

# --- code-signing flags of a live child ---
# A child forked but not yet exec'd carries this shell's own flags, so a read
# that differs from them means the exec has happened.
bounded 10 "$sp" csflags $$
shell_flags=$(first_line "$out")

# settle PID — read the child's csflags until they differ from the shell's (the
# exec happened) or 30 reads passed; leaves the last read in child_flags.  Each
# read is one csops syscall, so the loop is bounded by its read count.
settle() {
	t_pid=$1
	t_i=0
	child_flags=
	while [ "$t_i" -lt 30 ]; do
		t_i=$((t_i + 1))
		child_flags=$("$sp" csflags "$t_pid" 2>/dev/null)
		case $child_flags in
		'' | errno*) continue ;;
		esac
		if [ "$child_flags" != "$shell_flags" ]; then
			return
		fi
	done
	[ -n "$child_flags" ] || child_flags=error
}

# csflags-platform: a /bin/sleep child.  It is killed after its checks; 120 s because the
# checks on it are slow in an emulated guest.
/bin/sleep 120 >/dev/null 2>&1 &
c_pid=$!
settle "$c_pid"
emit csflags-platform "$child_flags"
kill "$c_pid" 2>/dev/null
wait "$c_pid" 2>/dev/null

# csflags-adhoc / csflags-hardened: our own pause child.
csflags_pause() {
	"$2" pause >/dev/null 2>&1 &
	c_pid=$!
	settle "$c_pid"
	emit "$1" "$child_flags"
	kill "$c_pid" 2>/dev/null
	wait "$c_pid" 2>/dev/null
}
csflags_pause csflags-adhoc "$dir/sp-adhoc"
csflags_pause csflags-hardened "$dir/sp-hardened"

# --- task ports and ptrace ---
# tfp-platform / attach-platform: a /bin/sleep child.
/bin/sleep 120 >/dev/null 2>&1 &
c_pid=$!
settle "$c_pid"
sec_run tfp-platform "$sp" tfp "$c_pid"
sec_run attach-platform "$sp" attach "$c_pid"
kill "$c_pid" 2>/dev/null
wait "$c_pid" 2>/dev/null

sec_run tfp-launchd "$sp" tfp 1
sec_run kerntask "$sp" kerntask

# tfp-adhoc / attach-adhoc: our ad-hoc pause child.
"$dir/sp-adhoc" pause >/dev/null 2>&1 &
c_pid=$!
settle "$c_pid"
sec_run tfp-adhoc "$sp" tfp "$c_pid"
sec_run attach-adhoc "$sp" attach "$c_pid"
kill "$c_pid" 2>/dev/null
wait "$c_pid" 2>/dev/null

# --- executable memory ---
sec_run wx-adhoc "$dir/sp-adhoc" wx
sec_run jit-adhoc "$dir/sp-adhoc" jit
sec_run flip-adhoc "$dir/sp-adhoc" flip
sec_run wx-hardened "$dir/sp-hardened" wx
sec_run jit-hardened "$dir/sp-hardened" jit
sec_run flip-hardened "$dir/sp-hardened" flip

# --- the sandbox ---
sec_run sbx-read "$sp" sbx-read /private/etc/hosts
sec_run sbx-exec "$sp" sbx-exec

if [ ! -x /usr/bin/sandbox-exec ] || [ ! -f /private/etc/hosts ]; then
	emit sbx-tool absent
else
	bounded 10 /usr/bin/sandbox-exec -p '(version 1)(allow default)(deny file-read* (literal "/private/etc/hosts"))' /bin/cat /private/etc/hosts
	if [ "$b_to" = 1 ]; then
		emit sbx-tool timeout
	elif [ "$b_rc" -eq 0 ]; then
		emit sbx-tool allowed
	else
		emit sbx-tool denied
	fi
fi

# --- launch constraints: run the daemon binary directly, 3 s limit ---
if [ ! -x /usr/libexec/syspolicyd ]; then
	emit launch-constraint absent
else
	/usr/libexec/syspolicyd >"$out" 2>"$errfile" &
	c_pid=$!
	l_i=0
	while [ "$l_i" -lt 60 ] && ! child_done "$c_pid"; do
		sleep 0.05
		l_i=$((l_i + 1))
	done
	if child_done "$c_pid"; then
		wait "$c_pid"
		l_rc=$?
		if [ "$l_rc" -gt 128 ]; then
			emit launch-constraint "signal $((l_rc - 128))"
		else
			emit launch-constraint "exit $l_rc"
		fi
	else
		kill "$c_pid" 2>/dev/null
		wait "$c_pid" 2>/dev/null
		emit launch-constraint ran
	fi
fi

# --- mount flags of / ---
bounded 10 mount
if [ "$b_to" = 1 ]; then
	emit nosuid-root timeout
else
	m_line=$(grep -F ' on / (' "$out" | head -n 1)
	if [ -z "$m_line" ]; then
		emit nosuid-root unknown
	else
		case $m_line in
		*nosuid*) emit nosuid-root yes ;;
		*) emit nosuid-root no ;;
		esac
	fi
fi

printf 'SEC end %s\n' "$count"
