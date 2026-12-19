#!/usr/bin/env bash
# harvest-apfs.sh: the guest's Data volume, and its unified log, read back out of a clone of a
# booted APFS image on the host -- the image is never written.
#
#   scripts/harvest-apfs.sh --disk IMAGE --out DIR [options]
#
#     --disk         the clone of a booted APFS image (work/apfs/NAME.img); it is only read: a
#                    shadow file takes every write APFS's journal replay makes
#     --out          the directory to write; must not exist
#     --data-uuid    the APFS volume UUID of the boot's Data volume (default
#                    2729E29D-DF02-4E4B-89CF-6E5159EA36B6)
#     --paths        the guest paths to copy out of Data, one absolute path per line ('#' comments
#                    and blank lines skipped); default: the list --list-paths prints
#     --list-paths   print the default guest paths, one per line, and exit
#     --predicate    a predicate for `log show --predicate`
#     --keep-shadow  keep DIR/boot.shadow and DIR/attach.plist (they are deleted otherwise, and
#                    kept when a step fails); --keep is an alias
#     --uuidtext S   a format-string store made by tools.uuidtext for the guest's files (its per-image
#                    directories and dsc/), merged into DIR/boot.logarchive before log show, so that
#                    the messages are composed (default work/uuidtext-27.2.1, when that directory
#                    exists; an explicit one must exist)
#
# The steps:
#   1. hdiutil attach -readonly -shadow DIR/boot.shadow, the image as the class hdiutil reports
#      (CRawDiskImage for a raw clone) and -nomount: the container's journal replay writes into
#      DIR/boot.shadow, and the image itself is never written;
#   2. the Data volume found by its APFS volume UUID among the volumes of that attach -- never by a
#      "disk1s2" number -- and mounted read-only at DIR/mnt (diskutil mount readOnly);
#   3. each guest path copied to DIR/files<path> with ditto; a missing one is reported
#      (harvest: missing <path>), a failed copy too, and neither stops the harvest;
#   4. diskutil unmount DIR/mnt and hdiutil detach of the whole disk, always, even when a step
#      after the attach fails;
#   5. when Data has /private/var/db/diagnostics: tools.qemuboot logarchive lays DIR/boot.logarchive
#      out of it, the entries of --uuidtext are merged in beside the guest's own (that tool takes no
#      --uuidtext, and harvest-boot.sh merges the same way), and /usr/bin/log show --archive writes
#      its text to DIR/log.txt; a failure of log show is reported (harvest: log show exited N), not
#      fatal;
#   6. DIR/boot.shadow and DIR/attach.plist deleted unless --keep-shadow (kept when a step fails);
#   7. a summary line: the paths copied and the lines of DIR/log.txt, or "no log store".
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# The Python of the repository's venv when it exists: tools.qemuboot and tools.rootimage live here.
if [ -x "$ROOT/.venv/bin/python" ]; then
    PYTHON="$ROOT/.venv/bin/python"
else
    PYTHON=python3
fi
export PYTHONPATH="$ROOT${PYTHONPATH:+:$PYTHONPATH}"

usage() { sed -n '/^set -euo pipefail$/q; 2,$p' "${BASH_SOURCE[0]}"; }

# An absolute path, so the arguments still name the same files once the script is in $ROOT.
absolute() { case "$1" in /*) printf '%s\n' "$1" ;; *) printf '%s/%s\n' "$PWD" "$1" ;; esac; }

# A UUID as one case, for the comparison of the Data UUID with each volume's.
bare_uuid() { printf '%s' "$1" | tr -d '-' | tr '[:lower:]' '[:upper:]'; }

# The guest paths a boot's log lives in, on the Data volume; --list-paths prints this list.
default_paths=(
    /private/var/db/diagnostics
    /private/var/db/uuidtext
    /private/var/log
    /Library/Logs
    /private/var/tmp
)
default_data_uuid="2729E29D-DF02-4E4B-89CF-6E5159EA36B6"
default_uuidtext="work/uuidtext-27.2.1"

disk=""
out=""
paths=""
predicate=""
uuidtext=""
uuidtext_given=0
data_uuid="$default_data_uuid"
keep_shadow=0

while [ $# -gt 0 ]; do
    case "$1" in
    --disk) disk=${2:?}; shift 2 ;;
    --out) out=${2:?}; shift 2 ;;
    --data-uuid) data_uuid=${2:?}; shift 2 ;;
    --paths) paths=${2:?}; shift 2 ;;
    --predicate) predicate=${2:?}; shift 2 ;;
    --uuidtext) uuidtext=${2:?}; uuidtext_given=1; shift 2 ;;
    --keep-shadow|--keep) keep_shadow=1; shift ;;
    --list-paths) printf '%s\n' "${default_paths[@]}"; exit 0 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "error: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

[ -n "$disk" ] || { echo "error: --disk IMAGE is required" >&2; usage >&2; exit 2; }
[ -n "$out" ] || { echo "error: --out DIR is required" >&2; usage >&2; exit 2; }
[ -f "$disk" ] || { echo "error: $disk: no such disk image" >&2; exit 1; }
[ ! -e "$out" ] || { echo "error: $out: exists already; the harvest never writes into a directory" >&2; exit 1; }

# The Data UUID, dashed or not, as the 32 upper-case hex digits the comparison holds.
data_uuid_given="$data_uuid"
data_uuid="$(bare_uuid "$data_uuid")"
case "$data_uuid" in
*[!0-9A-F]*) echo "error: --data-uuid: not a UUID: $data_uuid_given" >&2; exit 2 ;;
esac
[ "${#data_uuid}" -eq 32 ] || { echo "error: --data-uuid: not a UUID: $data_uuid_given" >&2; exit 2; }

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
    guest_paths=("${default_paths[@]}")
fi

disk="$(absolute "$disk")"
out="$(absolute "$out")"
if [ "$uuidtext_given" = 1 ]; then
    [ -d "$uuidtext" ] || { echo "error: $uuidtext: no such directory" >&2; exit 1; }
    uuidtext="$(absolute "$uuidtext")"
elif [ -d "$default_uuidtext" ]; then
    uuidtext="$(absolute "$default_uuidtext")"
else
    uuidtext=""
    echo "harvest: no format strings at $default_uuidtext; the messages will not be composed"
fi

shadow="$out/boot.shadow"
attach_plist="$out/attach.plist"
mnt="$out/mnt"
files="$out/files"

mkdir -p "$out"

# hdiutil's own image class: CRawDiskImage for the raw clone of the APFS recipe.
image_class="$("$PYTHON" -m tools.rootimage.apfsdisk image-class "$disk")"

attached=""
mounted=0
cleanup() {
    if [ "$mounted" = 1 ]; then
        if ! diskutil unmount "$mnt" >/dev/null; then
            echo "harvest: diskutil unmount $mnt failed; forcing it" >&2
            diskutil unmount force "$mnt" >/dev/null || { echo "error: $mnt is still mounted" >&2; }
        fi
        mounted=0
    fi
    if [ -n "$attached" ]; then
        if ! hdiutil detach "$attached" >/dev/null; then
            echo "harvest: hdiutil detach $attached failed; forcing it" >&2
            hdiutil detach -force "$attached" >/dev/null || { echo "error: $attached is still attached" >&2; }
        fi
        attached=""
    fi
    rmdir "$mnt" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir "$mnt"
hdiutil attach -plist -nomount -nobrowse -noverify -noautoopen -readonly \
    -imagekey "diskimage-class=$image_class" -shadow "$shadow" "$disk" >"$attach_plist"
# WHOLE (what hdiutil detach takes), CONTAINER and the VOLUMES of this attach, from that plist.
attach_vars="$("$PYTHON" -m tools.rootimage.apfsdisk attach-info "$attach_plist")"
eval "$attach_vars"
attached="$WHOLE"
[ -n "$attached" ] || { echo "error: $attach_plist: no whole disk for $disk" >&2; exit 1; }
echo "harvest: $disk attached as $attached (container $CONTAINER, shadow $shadow)"

# The Data volume by UUID: a "disk1s2" number means nothing across attaches.
data_dev=""
for candidate in $VOLUMES; do
    volume_uuid="$("$PYTHON" -m tools.rootimage.apfsdisk volume-uuid "${candidate#/dev/}" 2>/dev/null)" || continue
    if [ "$(bare_uuid "$volume_uuid")" = "$data_uuid" ]; then
        data_dev="$candidate"
        break
    fi
done
[ -n "$data_dev" ] || {
    echo "error: no APFS volume with UUID $data_uuid_given in $CONTAINER ($VOLUMES)" >&2
    exit 1
}

diskutil mount readOnly -mountPoint "$mnt" "${data_dev#/dev/}" >/dev/null
mounted=1
echo "harvest: Data volume $data_dev (UUID $data_uuid_given) mounted read-only at $mnt"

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

cleanup
trap - EXIT
trap - INT
trap - TERM

summary="no log store"
if [ -d "$files/private/var/db/diagnostics" ]; then
    archive="$out/boot.logarchive"
    "$PYTHON" -m tools.qemuboot logarchive --root "$files" --out "$archive"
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

if [ "$keep_shadow" = 0 ]; then
    rm -f "$shadow" "$attach_plist"
fi

echo "harvest: $copied of ${#guest_paths[@]} paths copied to $files; $summary"
