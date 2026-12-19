#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
XNU="$ROOT/third_party/xnu"

if [ ! -d "$XNU/.git" ]; then
    echo "error: $XNU is missing; run scripts/fetch-xnu.sh first" >&2
    exit 1
fi

# The commit a patch was exported from, the first line of its file as git
# format-patch writes it, or nothing.
patch_commit() {
    sed -n '1s/^From \([0-9a-f]\{40\}\) Mon .*/\1/p' "$1"
}

# Whether that commit is in the history of the clone.
commit_in_head() {
    git -C "$XNU" cat-file -e "$1^{commit}" 2>/dev/null &&
        git -C "$XNU" merge-base --is-ancestor "$1" HEAD 2>/dev/null
}

shopt -s nullglob
patches=("$ROOT"/patches/*.patch)

if [ "${#patches[@]}" -eq 0 ]; then
    echo "==> no patches in patches/ yet"
    exit 0
fi

# The series is applied in order, so a patch that is applied proves that
# every patch before it is applied too.  That is what tells an applied patch
# from a conflicting one when a later patch has changed the lines of its
# hunks (0042 in 0014): its own reverse check fails then, as does its
# forward check.  A patch is applied when the clone holds its commit, or
# when it can be reversed; the series is searched from its end, since no
# later patch has changed the last one.
through=-1
for ((i = ${#patches[@]} - 1; i >= 0; i--)); do
    sha="$(patch_commit "${patches[$i]}")"
    if { [ -n "$sha" ] && commit_in_head "$sha"; } ||
        git -C "$XNU" apply --reverse --check "${patches[$i]}" >/dev/null 2>&1; then
        through=$i
        break
    fi
done

for ((i = 0; i < ${#patches[@]}; i++)); do
    patch="${patches[$i]}"
    echo "==> $(basename "$patch")"
    if ((i < through)); then
        echo "    applied before $(basename "${patches[$through]}"); skipping"
        continue
    fi
    if ((i == through)); then
        echo "    already applied; skipping"
        continue
    fi
    git -C "$XNU" apply --check "$patch"
    git -C "$XNU" apply "$patch"
done

echo "==> all patches applied"
