#!/usr/bin/env bash
# harvest-boot.sh: the guest's root read back out of QEMU's RAM file after a card boot, and the
# guest's unified log as the host's `log show` prints it.
#
#   scripts/harvest-boot.sh --ram RAM_FILE --meta META --out DIR [options]
#
#     --ram         the RAM file of a card boot, kept after it (tools.qemuboot card ... --keep-ram:
#                   NAME.ram.img); it is only read
#     --meta        the boot's provenance file (NAME.meta.txt, mode card): the card's size
#     --out         the directory to write; must not exist
#     --paths       the guest paths to copy out, one absolute path per line ('#' comments and blank
#                   lines skipped); default: /private/var/db/diagnostics /private/var/db/uuidtext
#                   /private/var/log /Library/Logs /private/var/tmp
#     --predicate   a predicate for `log show --predicate`
#     --keep-image  keep DIR/root.img and DIR/root.shadow (deleted otherwise)
#     --uuidtext S  a format-string store made by tools.uuidtext for the guest's files (its per-image
#                   directories and dsc/), merged into DIR/boot.logarchive before log show, so that the
#                   messages are composed (the guest's own uuidtext is empty while logd_helper is not reached)
#
# The steps:
#   1. tools.qemuboot harvest: partition 2 of the card (the HFS+ root) carved out of the RAM file
#      into DIR/root.img, sparse;
#   2. hdiutil attach with a shadow file at DIR/mnt, out of Finder's sight: macOS replays the
#      volume's journal into DIR/root.shadow, DIR/root.img is never written;
#   3. each guest path copied to DIR/files<path> with ditto; a missing one is reported
#      (harvest: missing <path>), a failed copy too, and neither stops the harvest;
#   4. hdiutil detach DIR/mnt, always, even when a step after the attach fails;
#   5. when the guest has /private/var/db/diagnostics: tools.qemuboot logarchive lays
#      DIR/boot.logarchive out of it, and /usr/bin/log show --archive writes its text to
#      DIR/log.txt; a failure of log show is reported (harvest: log show exited N), not fatal;
#   6. DIR/root.img and DIR/root.shadow deleted unless --keep-image (kept when a step fails);
#   7. a summary line: the paths copied and the lines of DIR/log.txt, or "no log store".
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

usage() { sed -n '/^set -euo pipefail$/q; 2,$p' "${BASH_SOURCE[0]}"; }

# An absolute path, so the arguments still name the same files once the script is in $ROOT.
absolute() { case "$1" in /*) printf '%s\n' "$1" ;; *) printf '%s/%s\n' "$PWD" "$1" ;; esac; }

ram=""
meta=""
out=""
paths=""
predicate=""
uuidtext=""
keep_image=0

while [ $# -gt 0 ]; do
    case "$1" in
    --ram) ram=${2:?}; shift 2 ;;
    --meta) meta=${2:?}; shift 2 ;;
    --out) out=${2:?}; shift 2 ;;
    --paths) paths=${2:?}; shift 2 ;;
    --predicate) predicate=${2:?}; shift 2 ;;
    --keep-image) keep_image=1; shift ;;
    --uuidtext) uuidtext=${2:?}; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "error: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

[ -n "$ram" ] && [ -n "$meta" ] && [ -n "$out" ] || { usage >&2; exit 2; }
[ -f "$ram" ] || { echo "error: $ram: no such RAM file" >&2; exit 1; }
[ -f "$meta" ] || { echo "error: $meta: no such meta file" >&2; exit 1; }
[ ! -e "$out" ] || { echo "error: $out: exists already; the harvest never writes into a directory" >&2; exit 1; }

guest_paths=()
if [ -n "$paths" ]; then
    [ -f "$paths" ] || { echo "error: $paths: no such file" >&2; exit 1; }
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line#"${line%%[![:space:]]*}"}"
        line="${line%"${line##*[![:space:]]}"}"
        case "$line" in
        ''|'#'*) ;;
        */../*|*/..) echo "error: $paths: guest path with '..': $line" >&2; exit 1 ;;
        /*) guest_paths+=("$line") ;;
        *) echo "error: $paths: not an absolute guest path: $line" >&2; exit 1 ;;
        esac
    done <"$paths"
    [ "${#guest_paths[@]}" -gt 0 ] || { echo "error: $paths: no guest path in it" >&2; exit 1; }
else
    guest_paths=(
        /private/var/db/diagnostics
        /private/var/db/uuidtext
        /private/var/log
        /Library/Logs
        /private/var/tmp
    )
fi

ram="$(absolute "$ram")"
meta="$(absolute "$meta")"
out="$(absolute "$out")"
if [ -n "$uuidtext" ]; then
    [ -d "$uuidtext" ] || { echo "error: $uuidtext: no such directory" >&2; exit 1; }
    uuidtext="$(absolute "$uuidtext")"
fi
img="$out/root.img"
shadow="$out/root.shadow"
mnt="$out/mnt"
files="$out/files"

cd "$ROOT"
export PYTHONPATH="$ROOT"

mkdir -p "$out"
python3 -m tools.qemuboot harvest --ram "$ram" --meta "$meta" --out "$img"

attached=0
detach() {
    [ "$attached" = 1 ] || return 0
    if ! hdiutil detach "$mnt" >/dev/null; then
        echo "harvest: hdiutil detach $mnt failed; forcing it" >&2
        hdiutil detach -force "$mnt" >/dev/null || { echo "error: $mnt is still attached" >&2; return 1; }
    fi
    attached=0
    rmdir "$mnt" 2>/dev/null || true
}
trap detach EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir "$mnt"
hdiutil attach -nobrowse -noverify -noautoopen -shadow "$shadow" -mountpoint "$mnt" "$img" >/dev/null
attached=1
echo "harvest: $img attached at $mnt (shadow $shadow)"

copied=0
for path in "${guest_paths[@]}"; do
    src="$mnt$path"
    if [ ! -e "$src" ] && [ ! -L "$src" ]; then
        echo "harvest: missing $path"
        continue
    fi
    mkdir -p "$(dirname "$files$path")"
    status=0
    ditto "$src" "$files$path" || status=$?
    if [ "$status" = 0 ]; then
        copied=$((copied + 1))
    else
        echo "harvest: ditto of $path exited $status"
    fi
done

detach
trap - EXIT

summary="no log store"
if [ -d "$files/private/var/db/diagnostics" ]; then
    archive="$out/boot.logarchive"
    python3 -m tools.qemuboot logarchive --root "$files" --out "$archive"
    if [ -n "$uuidtext" ]; then
        # the store's entries sit at the archive's top level, beside the guest's own
        ditto "$uuidtext" "$archive"
        echo "harvest: format strings of $uuidtext merged into $archive"
    fi
    show=(/usr/bin/log show --archive "$archive" --style compact --info --debug)
    [ -z "$predicate" ] || show+=(--predicate "$predicate")
    status=0
    "${show[@]}" >"$out/log.txt" 2>&1 || status=$?
    [ "$status" = 0 ] || echo "harvest: log show exited $status"
    summary="$(wc -l <"$out/log.txt" | tr -d ' ') lines in $out/log.txt"
fi

if [ "$keep_image" = 0 ]; then
    rm -f "$img" "$shadow"
fi

echo "harvest: $copied of ${#guest_paths[@]} paths copied to $files; $summary"
