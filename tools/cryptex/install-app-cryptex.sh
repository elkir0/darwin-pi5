#!/usr/bin/env bash
# install-app-cryptex.sh — install app.cpgz into /System/Volumes/Preboot/Cryptexes/App on the board.
#
# Run as root on the board, beside app.cpgz and app.count (or pass their directory as $1).
# Test-only overrides: CRYPTEX_DEST, CRYPTEX_NO_CHOWN=1.
set -euo pipefail

step() { printf 'install-app-cryptex: %s\n' "$*"; }
fail() { printf 'install-app-cryptex: %s\n' "$*" >&2; exit 1; }

[ $# -le 1 ] || fail "usage: $0 [SRC_DIR]"

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [ $# -eq 1 ]; then
	src_dir=$1
elif [ -f "$script_dir/app.cpgz" ]; then
	src_dir=$script_dir
else
	src_dir=$PWD
fi

archive="$src_dir/app.cpgz"
count_file="$src_dir/app.count"
sha_file="$src_dir/app.sha256"

dest=${CRYPTEX_DEST:-/System/Volumes/Preboot/Cryptexes/App}
dest=${dest%/}
[ -n "$dest" ] || fail "invalid destination path"
no_chown=${CRYPTEX_NO_CHOWN:-0}

if [ "$no_chown" != "1" ] && [ "$(id -u)" -ne 0 ]; then
	fail "must run as root"
fi

[ -f "$archive" ] || fail "missing $archive"
[ -f "$count_file" ] || fail "missing $count_file"

expected=$(tr -d '[:space:]' < "$count_file")
[[ "$expected" =~ ^[1-9][0-9]*$ ]] || fail "invalid entry count in $count_file: '$expected'"
step "source $src_dir ($expected expected entries)"

if [ -f "$sha_file" ]; then
	if ! (cd "$src_dir" && shasum -a 256 -c "$(basename "$sha_file")" >/dev/null 2>&1); then
		fail "sha256 mismatch for $archive"
	fi
	step "sha256 verified"
fi

old="${dest}.old"
if [ -e "$dest" ]; then
	rm -rf "$old"
	mv "$dest" "$old"
	step "moved existing $dest to $old"
fi

mkdir -p "$dest"
ditto_rc=0
ditto -x "$archive" "$dest" || ditto_rc=$?
got=$(find "$dest" | wc -l | tr -d ' ')
if [ "$got" -lt "$expected" ]; then
	fail "incomplete extract: got $got entries, expected $expected (ditto exit $ditto_rc)"
fi
step "extracted $got entries (expected $expected, ditto exit $ditto_rc)"

if [ "$no_chown" = "1" ]; then
	step "chown skipped (CRYPTEX_NO_CHOWN=1)"
else
	chown -R 0:0 "$dest" || fail "chown 0:0 failed on $dest"
	step "chown 0:0 on $dest"
fi

if [ -z "${CRYPTEX_DEST:-}" ]; then
	codesign --verify --strict /Applications/Safari.app || fail "codesign verification failed for /Applications/Safari.app"
	step "codesign valid (/Applications/Safari.app)"
else
	step "codesign skipped (CRYPTEX_DEST override)"
fi

echo "ok"
