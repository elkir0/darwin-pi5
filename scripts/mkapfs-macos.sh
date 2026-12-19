#!/usr/bin/env bash
# mkapfs-macos.sh: Apple's whole macOS system as a sparse APFS disk, by clone (P3 of ADR 0023).
#
#   scripts/mkapfs-macos.sh --os DMG --cryptex DMG --out FILE --size SIZE [--account CONF]
#        [--loginwindow-plist PLIST] [--json FILE] [--work DIR] [--min-free-gib N] [--print-privileged]
#
#     --os                 the decrypted OS image of the restore (141-12228-174.dmg): a raw image
#                          of an APFS container holding Apple's System volume; never modified
#     --cryptex            the decrypted OS (SystemOS) cryptex image (141-12293-176.dmg)
#     --out                the raw disk file to write; must not exist (the recipe never overwrites)
#     --size               the new image's size, hdiutil syntax (e.g. 64g); at least the OS image's size
#     --account            a tools.rootimage.account config (configs/macos-27/lab/account.conf):
#                          the local account seeded into Data -- the dslocal record, the home folder,
#                          /private/var/db/.AppleSetupDone, and with autologin=yes /private/etc/kcpassword
#                          plus a merged /Library/Preferences/com.apple.loginwindow.plist
#     --loginwindow-plist  the plist --account merges autologin into (required when autologin=yes;
#                          configs/macos-27/lab/loginwindow.plist for 27.2.1)
#     --json               where to write the UUID JSON (container, System, Data, Preboot, VM, volume group)
#     --work               scratch directory (default: OUT.work)
#     --min-free-gib       stop if the output's filesystem would go below this much free (default 15)
#     --print-privileged   print the exact privileged commands of a finished build (see below) and exit
#
# What it does, as the user who runs it (no sudo anywhere):
#   1. cp -c the OS image to --out: an APFS clone, checked with df before and after to cost no data
#      blocks; then truncate --out sparsely to --size and resize the APFS container to fill it;
#   2. hdiutil attach -nomount (with the image class hdiutil imageinfo reports) and add the missing
#      volumes with diskutil apfs addVolume: Data (role D) grouped with the System volume (-groupWith),
#      Preboot (role B) and VM (role V).  Apple's System volume is never mounted, no file is written there;
#   3. mount Preboot and ditto the OS cryptex's content into Preboot/Cryptexes/OS, from a read-only
#      attach of the cryptex image (ditto keeps the decmpfs compression and the extended attributes);
#      it also makes the preboot group directory Preboot/<GROUP> that libignition opens as
#      /System/Volumes/Preboot/<boot-uuid>/: the group UUID when grouped, else the Data volume's UUID;
#   4. mount Data and lay the account's files into it with ditto, from tools.rootimage.account run
#      into a staging directory (guest paths are Data volume paths);
#   5. write the UUID JSON (--json) and print the volume list with roles and UUIDs;
#   6. unmount and detach everything at the end, also on error (a trap).  The author's own read-only
#      attaches (/private/tmp/m27os, /private/tmp/m27cryptex) are never detached: the cryptex image is
#      only detached when this run attached it itself.
#
# Per boot (ADR 0023 P3): each boot gets its own clone of the base, deleted after the boot:
#   cp -c base-27.2.1.img boot-01.img    # an APFS clone: costs no data blocks (check with df)
#   ... hand boot-01.img to the loader (tools.qemuboot --disk) ...
#   rm boot-01.img
#
# The cryptex unpack uses ditto as the brief asks (it keeps the decmpfs compression and the extended
# attributes), but the cryptex's files carry SF_RESTRICTED, which only root can set: as a plain user
# ditto fails on those entries, so the recipe then falls back to cp -R (content and xattrs, no
# compression) and notes it.
#
# Privileged steps: everything above runs as the attaching user, but some things cannot be done
# without root, so the recipe never uses sudo itself -- scripts/mkapfs-macos.sh --print-privileged
# --out FILE prints the exact commands for the author to run:
#   - the owners of the account's files on Data (the dslocal record, kcpassword, the loginwindow
#     plist and .AppleSetupDone are 0:0, the home folder is UID:GID): the recipe writes them as the
#     user, the printed script chowns them from the account's owners manifest;
#   - the volume-group bind of System and Data: diskutil refuses -groupWith on the restore image's
#     unsealed System volume (error -69624, the wall Project Malum documents), so the group is bound
#     through AppleAPFSUserClient selector 41 (vgadd), which needs a tool built for it and root;
#   - optionally, the cryptex re-unpack with ditto as root, to keep the decmpfs compression.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [ -x "$ROOT/.venv/bin/python" ]; then
    PYTHON="$ROOT/.venv/bin/python"
else
    PYTHON=python3
fi
export PYTHONPATH="$ROOT${PYTHONPATH:+:$PYTHONPATH}"

usage() { sed -n '2,54p' "${BASH_SOURCE[0]}" >&2; exit 2; }

# ---- the argument plan, parsed and validated by the tested module ----
plan_out="$("$PYTHON" -m tools.rootimage.apfsdisk plan "$@")" || exit $?
eval "$plan_out"

if [ "$PRINT_PRIVILEGED" = 1 ]; then
    if [ ! -f "$OUT.privileged.sh" ]; then
        echo "error: $OUT.privileged.sh: no such file; run the build first" >&2
        exit 1
    fi
    cat "$OUT.privileged.sh"
    exit 0
fi

# ---- the tools ----
for tool in hdiutil diskutil ditto truncate df awk; do
    command -v "$tool" >/dev/null 2>&1 || { echo "error: $tool: not found" >&2; exit 1; }
done

mkdir -p "$(dirname "$OUT")" "$WORK"
if [ -n "$JSON" ]; then
    mkdir -p "$(dirname "$JSON")"
fi

# ---- free-space guard: stop before a step would take the filesystem below --min-free-gib ----
free_check() {
    local label="$1" used avail
    read -r used avail < <("$PYTHON" -m tools.rootimage.apfsdisk df --path "$(dirname "$OUT")")
    if [ "$avail" -lt $((MIN_FREE_GIB * 1024 * 1024 * 1024)) ]; then
        echo "error: $label: only $((avail / 1024 / 1024 / 1024)) GiB free on $(dirname "$OUT");" \
            "the recipe keeps at least $MIN_FREE_GIB GiB free; stop" >&2
        exit 1
    fi
    echo "df: $((used / 1024 / 1024 / 1024)) GiB used, $((avail / 1024 / 1024 / 1024)) GiB free ($label)"
}

# ---- cleanup: unmount and detach what this run mounted and attached, also on error ----
MOUNTED_VOLUMES=""
CRYPT_OWNED=0
cryptex_fallback=0
cleanup() {
    local dev
    for dev in $MOUNTED_VOLUMES; do
        diskutil unmount force "$dev" >/dev/null 2>&1 || true
    done
    if [ -n "${WHOLE:-}" ]; then
        hdiutil detach "$WHOLE" >/dev/null 2>&1 || true
    fi
    if [ "${CRYPT_OWNED:-0}" = 1 ] && [ -n "${CRYPT_WHOLE:-}" ]; then
        hdiutil detach "$CRYPT_WHOLE" >/dev/null 2>&1 || true
    fi
}

# The variables the evals below assign (shellcheck cannot see an eval):
WHOLE="" CONTAINER="" VOLUMES=""
CRYPT_WHOLE="" CRYPT_VOLUMES=""
snap_container="" snap_container_uuid="" snap_volumes="" grouped=0 group_uuid=""
sys_dev="" sys_index=-1 data_dev="" data_index=-1 preboot_dev="" vm_dev=""

# ---- the image classes, as hdiutil imageinfo reports them (raw decrypted images: CRawDiskImage) ----
OS_CLASS="$("$PYTHON" -m tools.rootimage.apfsdisk image-class "$OS")"
CRYPT_CLASS="$("$PYTHON" -m tools.rootimage.apfsdisk image-class "$CRYPTEX")"
echo "image classes: --os $OS: $OS_CLASS; --cryptex $CRYPTEX: $CRYPT_CLASS"

# ---- 1. the clone: cp -c costs no data blocks (checked with df), then the sparse grow ----
free_check "before the clone"
read -r used_before avail_before < <("$PYTHON" -m tools.rootimage.apfsdisk df --path "$(dirname "$OUT")")
echo "== clone: cp -c $OS -> $OUT"
cp -c "$OS" "$OUT"
read -r used_after avail_after < <("$PYTHON" -m tools.rootimage.apfsdisk df --path "$(dirname "$OUT")")
growth=$((used_after - used_before))
echo "df used: $used_before -> $used_after bytes, free $avail_before -> $avail_after (the clone allocated $growth bytes)"
if [ "$growth" -gt 1073741824 ]; then
    echo "error: the clone allocated $growth bytes; cp -c did not clone (not APFS?) -- stop" >&2
    exit 1
fi
free_check "after the clone"
echo "== grow: truncate -s $SIZE_BYTES ($SIZE) $OUT, then resize the container to fill it"
truncate -s "$SIZE_BYTES" "$OUT"

# ---- 2. attach without mounting, and resize the container ----
hdiutil attach -nomount -imagekey "diskimage-class=$OS_CLASS" -plist "$OUT" >"$WORK/attach.plist"
attach_out="$("$PYTHON" -m tools.rootimage.apfsdisk attach-info "$WORK/attach.plist")" || exit $?
eval "$attach_out"
trap cleanup EXIT
echo "== attached: whole disk $WHOLE, container $CONTAINER, volumes: $VOLUMES"
diskutil apfs resizeContainer "$CONTAINER" 0

snap_out="$("$PYTHON" -m tools.rootimage.apfsdisk apfs-snapshot --container "$CONTAINER" --json "$WORK/snapshot.json")" || exit $?
eval "$snap_out"
echo "== container $snap_container uuid $snap_container_uuid; volumes: $snap_volumes"

# ---- the volumes: Data grouped with the System volume, Preboot and VM if the container lacks them ----
if [ -z "$data_dev" ]; then
    echo "== add Data (role D), grouped with the System volume $sys_dev (-groupWith)"
    if ! diskutil apfs addVolume "$CONTAINER" APFS "Macintosh HD - Data" -role D -groupWith "$sys_dev" -nomount; then
        echo "note: diskutil refused -groupWith (the restore System volume is not sealed, error -69624);" \
            "adding Data without a group -- bind it later with --print-privileged" >&2
        diskutil apfs addVolume "$CONTAINER" APFS "Macintosh HD - Data" -role D -nomount
    fi
fi
if [ -z "$preboot_dev" ]; then
    echo "== add Preboot (role B)"
    diskutil apfs addVolume "$CONTAINER" APFS Preboot -role B -nomount
fi
if [ -z "$vm_dev" ]; then
    echo "== add VM (role V)"
    diskutil apfs addVolume "$CONTAINER" APFS VM -role V -nomount
fi
[ -n "$sys_dev" ] || { echo "error: no System volume in $CONTAINER" >&2; exit 1; }
snap_out="$("$PYTHON" -m tools.rootimage.apfsdisk apfs-snapshot --container "$CONTAINER" --json "$WORK/snapshot-final.json")" || exit $?
eval "$snap_out"
[ -n "$data_dev" ] && [ -n "$preboot_dev" ] && [ -n "$vm_dev" ] || {
    echo "error: the container lacks Data, Preboot or VM after addVolume" >&2
    exit 1
}
echo "== volumes now: $snap_volumes (system $sys_dev, data $data_dev, preboot $preboot_dev, vm $vm_dev, grouped=$grouped group=${group_uuid:-none})"

# ---- 3. the cryptex into Preboot/Cryptexes/OS, from a read-only attach of the cryptex image ----
hdiutil attach -readonly -nomount -imagekey "diskimage-class=$CRYPT_CLASS" -plist "$CRYPTEX" >"$WORK/cryptex.plist"
crypt_out="$("$PYTHON" -m tools.rootimage.apfsdisk attach-info --prefix CRYPT_ "$WORK/cryptex.plist")" || exit $?
eval "$crypt_out"
crypt_vol="${CRYPT_VOLUMES%% *}"   # the first volume of the cryptex image
crypt_vol="${crypt_vol#/dev/}"      # bare identifier, for diskutil and the MOUNT_<device> variable
crypt_mount_var="CRYPT_MOUNT_${crypt_vol}"
crypt_mount="${!crypt_mount_var:-}"
if [ -z "$crypt_mount" ]; then
    # this run attached the cryptex itself: mount its volume read-only, and detach it at the end
    diskutil mount -readonly "$crypt_vol" || diskutil mount "$crypt_vol"
    crypt_mount="$("$PYTHON" -m tools.rootimage.apfsdisk mount-point "$crypt_vol")"
    CRYPT_OWNED=1
fi
[ -n "$crypt_mount" ] || { echo "error: the cryptex volume $crypt_vol has no mount point" >&2; exit 1; }
echo "== cryptex: $CRYPTEX attached read-only, volume $crypt_vol at $crypt_mount"

diskutil mount "$preboot_dev"
preboot_mount="$("$PYTHON" -m tools.rootimage.apfsdisk mount-point "$preboot_dev")"
MOUNTED_VOLUMES="$MOUNTED_VOLUMES $preboot_dev"
[ -n "$preboot_mount" ] || { echo "error: $preboot_dev did not mount" >&2; exit 1; }
crypt_dir="$preboot_mount/Cryptexes/OS"
fresh_crypt=0
if [ ! -e "$crypt_dir" ]; then
    mkdir -p "$crypt_dir"
    fresh_crypt=1
fi
free_check "before the cryptex copy"
echo "== unpack the cryptex: ditto $crypt_mount -> $crypt_dir"
cryptex_fallback=0
if ditto "$crypt_mount" "$crypt_dir"; then
    echo "ditto kept the decmpfs compression and the extended attributes"
else
    # as a plain user ditto cannot set the cryptex's SF_RESTRICTED flags (root-only), so it fails
    # on those entries; fall back to cp -R, which copies content and xattrs but not the compression
    echo "note: ditto failed as this user (the cryptex's files carry SF_RESTRICTED, settable only" >&2
    echo "      by root); falling back to cp -R: content and xattrs, no decmpfs compression" >&2
    if [ "$fresh_crypt" != 1 ]; then
        echo "error: $crypt_dir already existed; not wiping it -- redo the unpack with ditto as" >&2
        echo "      root (scripts/mkapfs-macos.sh --print-privileged --out $OUT)" >&2
        exit 1
    fi
    rm -rf "$crypt_dir"
    mkdir -p "$crypt_dir"
    cp -R "$crypt_mount/." "$crypt_dir/"
    cryptex_fallback=1
    free_check "after the cryptex copy"
fi
if [ "$CRYPT_OWNED" = 1 ]; then
    diskutil unmount "$crypt_vol" >/dev/null 2>&1 || true
fi

# the preboot group directory: libignition (run by dyld in launchd) opens
# /System/Volumes/Preboot/<boot-uuid>/ with the boot-uuid the loader passes; on a Mac that
# directory is named by the volume group UUID, and while System and Data are not yet bound into a
# group, by the Data volume's UUID -- the UUID a group created from that Data volume takes
if [ "$grouped" = 1 ]; then
    preboot_group="$group_uuid"
else
    preboot_group="$("$PYTHON" -m tools.rootimage.apfsdisk volume-uuid "$data_dev")" || exit $?
fi
[ -n "$preboot_group" ] || {
    echo "error: no preboot group UUID: no volume group and no Data volume in $CONTAINER" >&2
    exit 1
}
mkdir -p "$preboot_mount/$preboot_group"
echo "== preboot group directory: $preboot_group"

# ---- 4. the account into Data ----
if [ -n "$ACCOUNT" ]; then
    diskutil mount "$data_dev"
    data_mount="$("$PYTHON" -m tools.rootimage.apfsdisk mount-point "$data_dev")"
    MOUNTED_VOLUMES="$MOUNTED_VOLUMES $data_dev"
    [ -n "$data_mount" ] || { echo "error: $data_dev did not mount" >&2; exit 1; }
    staging="$(mktemp -d "$WORK/account.XXXXXXXX")"
    loginwindow_args=()
    if [ -n "$LOGINWINDOW_PLIST" ]; then
        loginwindow_args=(--loginwindow-plist "$LOGINWINDOW_PLIST")
    fi
    echo "== account: tools.rootimage.account --config $ACCOUNT into the Data volume $data_mount"
    "$PYTHON" -m tools.rootimage.account --config "$ACCOUNT" --out "$staging" \
        --manifest-out "$OUT.account-manifest.tsv" --paths-out "$WORK/account-paths.txt" \
        ${loginwindow_args[@]+"${loginwindow_args[@]}"}
    # the account's guest paths are Data volume paths: lay each top-level component in with ditto
    tops="$(awk -F/ '{print $2}' "$WORK/account-paths.txt" | LC_ALL=C sort -u)"
    for top in $tops; do
        ditto "$staging/$top" "$data_mount/$top"
    done
    # the owners need root: write the exact commands for the author
    vgadd_args=()
    if [ "$grouped" = 1 ]; then
        vgadd_args=(--no-vgadd)
    fi
    cryptex_args=()
    if [ "$cryptex_fallback" = 1 ]; then
        cryptex_args=(--cryptex-copy "$crypt_mount" "Cryptexes/OS")
    fi
    "$PYTHON" -m tools.rootimage.apfsdisk print-privileged \
        --manifest "$OUT.account-manifest.tsv" --system-index "$sys_index" --data-index "$data_index" \
        ${vgadd_args[@]+"${vgadd_args[@]}"} ${cryptex_args[@]+"${cryptex_args[@]}"} >"$OUT.privileged.sh"
    echo "note: the account's files on Data are owned by $(id -un); their owners (0:0, UID:GID) need root:" \
        "scripts/mkapfs-macos.sh --print-privileged --out $OUT" >&2
fi

# ---- 5. the UUID JSON and the printed summary ----
uuid_args=()
if [ -n "$JSON" ]; then
    uuid_args=(--json "$JSON")
fi
echo "== UUIDs:"
"$PYTHON" -m tools.rootimage.apfsdisk uuids --snapshot "$WORK/snapshot-final.json" --image "$OUT" \
    --size-bytes "$SIZE_BYTES" --os "$OS" --cryptex "$CRYPTEX" ${uuid_args[@]+"${uuid_args[@]}"}
if [ -n "$JSON" ]; then
    echo "== wrote $JSON"
fi
free_check "at the end"
echo "== done: $OUT ($(stat -f %z "$OUT") bytes logical)"
