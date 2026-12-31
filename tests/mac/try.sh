#!/bin/sh
# SPDX-License-Identifier: MIT
# Does your Mac lose a request for a thread? See docs/articles/a-pi-found-a-bug-in-macos.md.
#
#   sh tests/mac/try.sh
#
# It compiles two small programs in a temporary folder, runs them for about a minute, and removes them. It
# changes nothing on the Mac, sends nothing and asks for no password. It needs macOS 27 and Apple's command
# line tools (xcode-select --install).
set -eu

here=$(cd "$(dirname "$0")" && pwd)
version=$(sw_vers -productVersion 2>/dev/null || echo 0)
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ] || [ "${version%%.*}" -lt 27 ]; then
    echo "This test is for a Mac with Apple silicon and macOS 27." >&2
    exit 2
fi
if ! xcode-select -p >/dev/null 2>&1; then
    echo "Apple's command line tools are missing: xcode-select --install" >&2
    exit 2
fi

work=$(mktemp -d)
running=
trap '[ -z "$running" ] || kill "$running" 2>/dev/null; rm -rf "$work"' EXIT
trap 'exit 130' INT TERM
clang -O2 -arch arm64 -o "$work/direct" "$here/../guest/lost_request_guest.c"
clang -O2 -arch arm64 -o "$work/ordinary" "$here/queue_stop.c"

lost=0
for _ in 1 2 3; do
    code=0
    "$work/direct" >"$work/direct.txt" || code=$?
    case $code in
        0) ;;
        1) lost=$((lost + 1)) ;;
        *) cat "$work/direct.txt" >&2; exit 2 ;;
    esac
done

echo "One minute, please: the processor is busy meanwhile..."
code=0
nice -n 5 "$work/ordinary" 60 >"$work/ordinary.txt" 2>&1 &
running=$!
wait "$running" || code=$?
running=
if [ "$code" -gt 1 ]; then
    cat "$work/ordinary.txt" >&2
    exit 2
fi
stopped=$(sed -n 's/^queue_stop: \([0-9]*\) of 9 groups.*/\1/p' "$work/ordinary.txt")

echo
echo "Mac:                 $(sysctl -n machdep.cpu.brand_string), macOS $version ($(sw_vers -buildVersion))"
echo "The direct test:     the request was lost $lost times out of 3"
echo "An ordinary program: $stopped of 9 groups of queues stopped for ever"
