#!/usr/bin/env bash
# installer-words.sh UI OUT/words.js: words.js, the words of every language of UI/words in one
# file that a page of file:// or of a virtual host can read (it cannot fetch a file). JSON is part
# of JavaScript: the files are put side by side, nothing is read or written otherwise.
#
#     scripts/installer-words.sh tools/window/ui "$DEST/words.js"
#
# The two builds of the window run it: scripts/build-installer-app.sh (the Mac) and
# scripts/build-installer-exe.sh (Windows), so that words.js is the same file in both.
# SPDX-License-Identifier: MIT
set -euo pipefail

[[ $# -eq 2 ]] || {
	echo "usage: $0 UI OUT/words.js" >&2
	exit 2
}
ui=$1
out=$2

{
	echo -n "window.WORDS = {"
	first=1
	for file in "$ui"/words/*.json; do
		[[ $first -eq 0 ]] && echo -n ","
		first=0
		echo -n "\"$(basename "$file" .json)\":"
		cat "$file"
	done
	echo "};"
} >"$out"
