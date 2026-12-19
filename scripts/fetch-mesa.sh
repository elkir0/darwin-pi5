#!/usr/bin/env bash
# fetch-mesa.sh: fetch upstream Mesa at the pinned commit into third_party/mesa/.
#
# Idempotent: if the commit is already present in third_party/mesa/.git, no
# network access is needed and HEAD is left detached at the pinned commit.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/third_party/mesa"
URL="https://gitlab.freedesktop.org/mesa/mesa.git"
COMMIT="bad94c396825362af6c77f537a6cb0be2fbf583b"

mkdir -p "$(dirname "$DEST")"

if [ ! -d "$DEST/.git" ]; then
	git init --quiet "$DEST"
	git -C "$DEST" remote add origin "$URL"
fi

if ! git -C "$DEST" cat-file -e "${COMMIT}^{commit}" 2>/dev/null; then
	git -C "$DEST" fetch --quiet --depth 1 origin "$COMMIT"
fi

if [ "$(git -C "$DEST" rev-parse HEAD 2>/dev/null || true)" != "$COMMIT" ]; then
	git -C "$DEST" checkout --quiet --detach "$COMMIT"
fi

echo "==> mesa at ${COMMIT:0:9}"
