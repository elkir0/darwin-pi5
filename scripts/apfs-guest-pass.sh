#!/usr/bin/env bash
# apfs-guest-pass.sh: stage files into a clone of a macOS APFS base, hand the guest the single-user
# pass that only root inside the guest can do, and check the result on the host (M1 of ADR 0023).
#
#   scripts/apfs-guest-pass.sh --base BASE --out OUT [--stage SPEC]... [--owners FILE] [--pass FILE]
#        [--name BOOT] [--kernel MACHO] [--line-append EXTRA] [--marker TEXT] [--seconds N]
#        [--qemu-work DIR]
#        [--group-uuid UUID] [--data-uuid UUID] [--preboot-uuid UUID] [--root-volume-uuid UUID]
#        [--json FILE] [--boot-sh FILE] [--work DIR] [--dry-run] [--resume]
#   scripts/apfs-guest-pass.sh --check --image IMAGE --out DIR [--manifest FILE]
#   scripts/apfs-guest-pass.sh --commit --image IMAGE [--data-uuid UUID]
#
# A SPEC of --stage is SRC:VOLUME:PATH[:UID:GID[:MODE]]: SRC is a host file, VOLUME is "preboot"
# or "data", PATH is relative to Preboot/<GROUP>/dtv/ for preboot (the pass's own directory: the
# file the guest runs as Preboot/<GROUP>/dtv/PATH) and to the Data volume's root for data (the
# guest sees it under /System/Volumes/Data), and UID:GID[:MODE] defaults to 0:0:0644.
#
# Why a pass in the guest.  scripts/mkapfs-macos.sh runs as a plain user and cannot:
#   - bind System and Data into one volume group: diskutil refuses -groupWith on the restore image's
#     unsealed System volume (error -69624), and the group is bound through AppleAPFSUserClient
#     selector 41 (tools/apfsvg/dtv-apfsvg.c), which needs root;
#   - give the account's files on Data their owners (0:0, UID:GID).
# The single-user shell is root, so one boot does both: that is this pass.
#
# What it does, as the user who runs it (no sudo anywhere):
#   1. cp -c the base to --out: an APFS clone, so the base costs no data blocks and is never
#      written; --out must not exist (this script never overwrites an image).  --resume stages into
#      an --out that already exists, for the second pass on an image a boot has written;
#   2. attach --out, find Data and Preboot by their UUIDs (never by disk number), mount both and lay
#      each --stage file where its SPEC says, with its mode; the pass gives it its real owners;
#   3. write the owners manifest (PATH<tab>UID<tab>GID<tab>MODE, the format of mkapfs-macos.sh's
#      account manifest) to Preboot/<GROUP>/dtv/owners.tsv, plus --owners when given;
#   4. generate the guest pass (--pass overrides it): the roles of volumes 0 and 1, the volume-group
#      bind, the owners, then the marker that stops the boot;
#   5. print the exact single-user boot command with its --type lines and its --until marker, and
#      write it to --boot-sh when asked (the state's "next command" runs it as is);
#   6. unmount and detach everything at the end, also on error (a trap).
#
# The GROUP directory of Preboot: the volume group's UUID once System and Data are bound, and the
# Data volume's UUID while they are not (a group created from a Data volume takes its UUID -- what
# the OnePlus port found, and what scripts/mkapfs-macos.sh assumes).  --group-uuid overrides it;
# after the first pass, --check reports the real one, and the next pass uses it.
#
# --commit attaches the image read-write and mounts Data (and Preboot) once, so that APFS applies
# the journal the boot left behind into the image itself, and detaches: what a plain boot does at
# its next mount.  A guest's chowns are journalled, and a read-only attach with a shadow (--check)
# replays them into the shadow only, so --commit comes between the boot and the proof.
#
# --check is the host-side proof, run after the boot: it attaches the clone read-only with a shadow
# file (APFS replays its journal into the shadow, never into the image), prints diskutil's view of
# the container, looks for an "APFS Volume Group", mounts Data read-only and reads ls -ln of every
# manifest path.  It exits 1 unless the group is there.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
PYTHON="${PYTHON:-$REPO/.venv/bin/python}"
[ -x "$PYTHON" ] || PYTHON=python3

# the base's volumes (work/apfs/base-27.2.1.json); defaults only, --check trusts diskutil
DEFAULT_ROOT_UUID=368C57E1-2C56-4EE3-8238-AA5CA2E8187D
DEFAULT_DATA_UUID=2729E29D-DF02-4E4B-89CF-6E5159EA36B6
DEFAULT_PREBOOT_UUID=36B21AB1-145C-410F-8D8C-3A834AC510E6
DEFAULT_KERNEL="$HOME/dev/darwintv-apple/macos27/work/prelink/g1-e.macho"
DEFAULT_LOADER="$HOME/dev/darwintv-apple/m5/loader8-qemu-virt-dtb-payload128M.img"

usage() { sed -n '2,44p' "${BASH_SOURCE[0]}" >&2; exit 2; }
die() { echo "error: $*" >&2; exit 1; }
note() { echo "note: $*" >&2; }

BASE=""; OUT=""; IMAGE=""; CHECK=0; DRY_RUN=0; RESUME=0; COMMIT=0
NAME=""; KERNEL="$DEFAULT_KERNEL"; LOADER="${LOADER:-$DEFAULT_LOADER}"
LINE_APPEND="dtvcrash=1 dtvsha3=1 dtvtrap=1 dtv_permissive=1 ipc_control_port_options=0 rootauth=0"
MARKER="DTV-VG-2-DONE"; BUDGET=420; MEM=6
ROOT_UUID="$DEFAULT_ROOT_UUID"; DATA_UUID="$DEFAULT_DATA_UUID"; PREBOOT_UUID="$DEFAULT_PREBOOT_UUID"
GROUP_UUID=""; PASS_FILE=""; OWNERS_LIST=(); JSON=""; BOOT_SH=""; CHECK_MANIFEST=""; WORK=""; QEMU_WORK=""
# The variables the evals below assign (shellcheck cannot see an eval):
WHOLE="" CONTAINER="" grouped=0 group_uuid=""
data_dev="" preboot_dev="" MOUNTED=""
SPECS=(); STAGED=()          # STAGED: SRC|VOLUME|PATH|UID|GID|MODE
MANIFEST_LINES=()

while [ $# -gt 0 ]; do
    case "$1" in
        --base) BASE="${2:?}"; shift 2 ;;
        --out) OUT="${2:?}"; shift 2 ;;
        --image) IMAGE="${2:?}"; shift 2 ;;
        --check) CHECK=1; shift ;;
        --commit) COMMIT=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --resume) RESUME=1; shift ;;
        --root-volume-uuid) ROOT_UUID="${2:?}"; shift 2 ;;
        --data-uuid) DATA_UUID="${2:?}"; shift 2 ;;
        --preboot-uuid) PREBOOT_UUID="${2:?}"; shift 2 ;;
        --group-uuid) GROUP_UUID="${2:?}"; shift 2 ;;
        --stage) SPECS+=("${2:?}"); shift 2 ;;
        --pass) PASS_FILE="${2:?}"; shift 2 ;;
        --owners) OWNERS_LIST+=("${2:?}"); shift 2 ;;
        --manifest) CHECK_MANIFEST="${2:?}"; shift 2 ;;
        --name) NAME="${2:?}"; shift 2 ;;
        --kernel) KERNEL="${2:?}"; shift 2 ;;
        --loader) LOADER="${2:?}"; shift 2 ;;
        --line-append) LINE_APPEND="${2?}"; shift 2 ;;
        --marker) MARKER="${2:?}"; shift 2 ;;
        --seconds) BUDGET="${2:?}"; shift 2 ;;
        --mem) MEM="${2:?}"; shift 2 ;;
        --qemu-work) QEMU_WORK="${2:?}"; shift 2 ;;
        --json) JSON="${2:?}"; shift 2 ;;
        --boot-sh) BOOT_SH="${2:?}"; shift 2 ;;
        --work) WORK="${2:?}"; shift 2 ;;
        -h|--help) usage ;;
        *) die "unknown option $1 (--help)" ;;
    esac
done

if [ "$CHECK" = 0 ] && [ "$COMMIT" = 0 ]; then
    [ -n "$OUT" ] || die "--out is required"
    if [ "$RESUME" = 1 ]; then
        [ -f "$OUT" ] || die "--resume needs an existing --out (got $OUT)"
    else
        [ -n "$BASE" ] || die "--base is required"
        [ -f "$BASE" ] || die "no base image at $BASE"
        if [ "$DRY_RUN" = 0 ]; then
            [ ! -e "$OUT" ] || die "$OUT exists: this script never overwrites an image (--resume stages into it)"
        fi
    fi
fi
[ -n "$IMAGE" ] || IMAGE="$OUT"
[ -n "$GROUP_UUID" ] || GROUP_UUID="$DATA_UUID"
if [ -z "$WORK" ]; then
    if [ -n "$OUT" ]; then WORK="$(dirname "$OUT")/.$(basename "$OUT" .img).pass"; else WORK="${TMPDIR:-/tmp}/dtv-apfs-pass"; fi
fi
[ -n "$NAME" ] || NAME="$(basename "$OUT" .img)"

# ---- the staged files: parse every SPEC now, so a typo fails before anything is copied ----
parse_spec() {   # SPEC -> sets SRC VOL VOLPATH OWNER_UID OWNER_GID OWNER_MODE
    local spec="$1" uid="0" gid="0" mode="0644"
    SRC="${spec%%:*}"; local rest="${spec#*:}"
    [ "$rest" != "$spec" ] || die "--stage needs SRC:VOLUME:PATH (got $spec)"
    VOL="${rest%%:*}"; rest="${rest#*:}"
    [ "$rest" != "$VOL" ] || die "--stage needs SRC:VOLUME:PATH (got $spec)"
    case "$VOL" in preboot|data) ;; *) die "--stage VOLUME must be preboot or data (got $VOL)" ;; esac
    VOLPATH="${rest%%:*}"
    case "$rest" in *:*) rest="${rest#*:}" ;; *) rest="" ;; esac   # no owner given: the defaults
    [ -n "$VOLPATH" ] || die "--stage PATH is empty (got $spec)"
    case "$VOLPATH" in /*) die "--stage PATH $VOLPATH is absolute: it is a path inside $VOL" ;; esac
    if [ -n "$rest" ]; then
        uid="${rest%%:*}"; rest="${rest#*:}"
        gid="${rest%%:*}"; rest="${rest#*:}"
        [ -n "$gid" ] || die "--stage needs UID:GID together (got $spec)"
        [ -z "$rest" ] || mode="$rest"
    fi
    case "$uid" in ''|*[!0-9]*) die "--stage UID must be a number (got $uid)" ;; esac
    case "$gid" in ''|*[!0-9]*) die "--stage GID must be a number (got $gid)" ;; esac
    case "$mode" in ''|*[!0-7]*) die "--stage MODE must be octal (got $mode)" ;; esac
    OWNER_UID="$uid"; OWNER_GID="$gid"; OWNER_MODE="$mode"
}

for spec in ${SPECS[@]+"${SPECS[@]}"}; do
    parse_spec "$spec"
    [ -f "$SRC" ] || die "no such file $SRC (from --stage $spec)"
    STAGED+=("$SRC|$VOL|$VOLPATH|$OWNER_UID|$OWNER_GID|$OWNER_MODE")
    if [ "$VOL" = data ]; then
        # the owners manifest the pass applies: Data paths, as the account manifest writes them
        MANIFEST_LINES+=("$(printf '/%s\t%s\t%s\t%s' "$VOLPATH" "$OWNER_UID" "$OWNER_GID" "$OWNER_MODE")")
    fi
done

boot_command() {   # $1 = the Preboot group UUID
    cat <<BOOT
python -m tools.qemuboot disk $NAME --kernel "$KERNEL" --disk "$OUT" \\
  --root-volume-uuid $ROOT_UUID --preboot-volume-uuid $PREBOOT_UUID --volume-group-uuid $1 \\
  --apfs-route --mem $MEM --seconds $BUDGET --until 'CPU halted' \\
  --line-append "$LINE_APPEND" \\
  --machine-identifier --sleep-disabled --host-time --no-hash-image \\
  --loader "$LOADER" \\
  --type '45:ioreg -r -c IOMedia -w0 -l | grep -E "(BSD Name|UUID)" | head -30\n' \\
  --type '80:sh /System/Volumes/Preboot/$1/dtv/pass.sh\n' \\
  --tag pass=APFS-GUEST-PASS --tag disk=$(basename "$OUT" .img) --tag group=$1 \\
  --work "${QEMU_WORK:-$(dirname "$OUT")}"
BOOT
}

cleanup_attach() {
    local dev
    for dev in ${MOUNTED:-}; do
        diskutil unmount "$dev" >/dev/null 2>&1 || true
    done
    MOUNTED=""
    if [ -n "${WHOLE:-}" ]; then
        hdiutil detach "$WHOLE" >/dev/null 2>&1 || true
        WHOLE=""
    fi
    return 0
}

write_pass() {   # $1 = where to write the guest pass
    cat >"$1" <<PASS
#!/bin/sh
# Generated by scripts/apfs-guest-pass.sh for $NAME ($(date -u +%Y-%m-%dT%H:%M:%SZ)).
# Run it in the single-user shell:  sh /System/Volumes/Preboot/$GROUP_UUID/dtv/pass.sh
# It binds System and Data into one APFS volume group (AppleAPFSUserClient selector 41, which
# diskutil refuses on the unsealed restore System volume) and gives the files on Data the owners
# the recipe could not set as a plain user.
set -ex
PATH=/usr/bin:/bin:/usr/sbin:/sbin
DTV_DIR=/System/Volumes/Preboot/$GROUP_UUID/dtv
DATA_UUID=$DATA_UUID

# the device of a volume, by UUID: never assume a disk number
dev_for_uuid() {
    ioreg -r -c IOMedia -w0 -l | awk -v want="\$1" '
        /"UUID" = /    { u = \$0; sub(/.*"UUID" = "/, "", u); sub(/".*/, "", u);
                         if (b != "") { print u " " b; b = "" } else { p = u } ; next }
        /"BSD Name" = / { n = \$0; sub(/.*"BSD Name" = "/, "", n); sub(/".*/, "", n);
                         if (p != "") { print p " " n; p = "" } else { b = n } ; next }
    ' | awk -v want="\$1" '\$1 == want { print "/dev/" \$2; exit }'
}

DATA_DEV=\$(dev_for_uuid "\$DATA_UUID")
[ -n "\$DATA_DEV" ] || { echo "DTV: no volume carries UUID \$DATA_UUID"; exit 1; }
echo "DTV: the Data volume is \$DATA_DEV"

# 1. the roles: 1 for the System volume, 64 for Data (what Project Malum's group_system_data checks)
"\$DTV_DIR/dtv-apfsvg" getrole "\$DATA_DEV" 0
"\$DTV_DIR/dtv-apfsvg" getrole "\$DATA_DEV" 1

# 2. bind them into one volume group; the tool prints the group's UUID.  A second pass on an image
# that is already grouped asks again and the container refuses: the pass says so and goes on, the
# host-side --check being the one that proves the group
set +e
"\$DTV_DIR/dtv-apfsvg" vgadd "\$DATA_DEV" 0 1
echo "DTV: vgadd exit \$?"
set -e

# 3. Data mounted, the owners the recipe could not set as a plain user.  Not at /System/Volumes/Data:
#    the kernel refuses to unmount that one ("a system mount", EBUSY), and without a clean unmount
#    APFS leaves the chowns in its open transaction instead of committing them -- the boot's QEMU is
#    then stopped and the chowns are gone (m27-vg-05).  Not at /Volumes either: it is a firmlink
#    source, and looking a path up under it sends the kernel round the firmlink into itself
#    (/Volumes/usr/local "missing", m27-vg-06).  /usr/libexec is neither.
DTV_MOUNT=/usr/libexec
mkdir -p "\$DTV_MOUNT"
mount -t apfs "\$DATA_DEV" "\$DTV_MOUNT"
IFS_TAB=\$(printf '\t')
while IFS="\$IFS_TAB" read -r path uid gid mode; do
    [ -n "\$path" ] || continue
    target="\$DTV_MOUNT\$path"
    if [ -e "\$target" ]; then
        chown "\$uid:\$gid" "\$target"
        chmod "\$mode" "\$target"
    else
        echo "DTV: missing \$target"
    fi
done < "\$DTV_DIR/owners.tsv"

# A clean unmount is what makes APFS commit the transaction, and a mounted Data volume is a "system
# mount" the kernel refuses to unmount (MNTK_SYSTEM and no SYSTEM_VOLUME_UNMOUNT entitlement,
# bsd/vfs/vfs_syscalls.c:2985): the mount at DTV_MOUNT above stays, and the shutdown does the rest.
# The kernel's halt path unmounts every volume (vfs_unmountall(system), m27-halt-01), which commits
# the chowns; the boot is therefore stopped on the shutdown line, not on the marker.
sync
echo $MARKER
halt
PASS
}

stage_now() {
    local class attach_out preboot_mount data_mount="" entry src vol path uid gid mode dest
    class="$("$PYTHON" -m tools.rootimage.apfsdisk image-class "$OUT")" || die "no image class for $OUT"
    attach_out="$(hdiutil attach -nomount -imagekey "diskimage-class=$class" -plist "$OUT")" \
        || die "hdiutil attach failed on $OUT"
    eval "$("$PYTHON" -m tools.rootimage.apfsdisk attach-info /dev/stdin <<<"$attach_out")" \
        || die "could not parse the attach of $OUT"
    trap 'cleanup_attach' EXIT
    [ -n "$CONTAINER" ] || die "no APFS container in $OUT"
    eval "$("$PYTHON" -m tools.rootimage.apfsdisk apfs-snapshot --container "$CONTAINER")" \
        || die "diskutil apfs list failed on $CONTAINER"
    [ -n "$preboot_dev" ] || die "no Preboot volume in $OUT"
    [ -n "$data_dev" ] || die "no Data volume in $OUT"
    diskutil mount "$preboot_dev" >/dev/null || die "Preboot $preboot_dev did not mount"
    MOUNTED="$preboot_dev"
    preboot_mount="$("$PYTHON" -m tools.rootimage.apfsdisk mount-point "$preboot_dev")"
    [ -n "$preboot_mount" ] || die "Preboot did not mount"
    local group_dir="$preboot_mount/$GROUP_UUID/dtv"
    mkdir -p "$group_dir"

    for entry in ${STAGED[@]+"${STAGED[@]}"}; do
        IFS='|' read -r src vol path uid gid mode <<<"$entry"
        if [ "$vol" = preboot ]; then
            dest="$group_dir/$path"
        else
            if [ -z "$data_mount" ]; then
                diskutil mount "$data_dev" >/dev/null || die "Data $data_dev did not mount"
                MOUNTED="$MOUNTED $data_dev"
                data_mount="$("$PYTHON" -m tools.rootimage.apfsdisk mount-point "$data_dev")"
                [ -n "$data_mount" ] || die "Data did not mount"
            fi
            dest="$data_mount/$path"
        fi
        mkdir -p "$(dirname "$dest")"
        cp -p "$src" "$dest" || die "could not copy $src to $dest"
        chmod "$mode" "$dest"
        echo "== staged $src -> $vol:$path (mode $mode; owners $uid:$gid by the pass)"
    done

    : >"$group_dir/owners.tsv"
    local owners
    for owners in ${OWNERS_LIST[@]+"${OWNERS_LIST[@]}"}; do
        [ -f "$owners" ] || die "no owners manifest at $owners"
        cat "$owners" >>"$group_dir/owners.tsv"
    done
    local line
    for line in ${MANIFEST_LINES[@]+"${MANIFEST_LINES[@]}"}; do
        printf '%s\n' "$line" >>"$group_dir/owners.tsv"
    done
    cp -p "$group_dir/owners.tsv" "$WORK/manifest.tsv"
    echo "== owners manifest: Preboot/$GROUP_UUID/dtv/owners.tsv, $(wc -l <"$group_dir/owners.tsv" | tr -d ' ') entries (copy in $WORK/manifest.tsv)"

    if [ -n "$PASS_FILE" ]; then
        [ -f "$PASS_FILE" ] || die "no pass script at $PASS_FILE"
        cp -p "$PASS_FILE" "$group_dir/pass.sh"
        echo "== guest pass: $PASS_FILE copied to Preboot/$GROUP_UUID/dtv/pass.sh"
    else
        write_pass "$group_dir/pass.sh"
        echo "== guest pass: generated at Preboot/$GROUP_UUID/dtv/pass.sh"
    fi
    chmod 0755 "$group_dir/pass.sh"

    if [ -n "$JSON" ]; then
        json_write "$group_dir/owners.tsv"
    fi
    cleanup_attach
}

json_write() {   # $1 = the owners manifest
    local entry src vol path uid gid mode first=1
    {
        printf '{\n  "base": "%s",\n  "out": "%s",\n' "$BASE" "$OUT"
        printf '  "root_uuid": "%s",\n  "data_uuid": "%s",\n  "preboot_uuid": "%s",\n' \
            "$ROOT_UUID" "$DATA_UUID" "$PREBOOT_UUID"
        printf '  "group_uuid": "%s",\n  "group_dir": "Preboot/%s/dtv",\n' "$GROUP_UUID" "$GROUP_UUID"
        printf '  "marker": "%s",\n  "manifest_entries": %s,\n  "staged": [' \
            "$MARKER" "$(wc -l <"$1" | tr -d ' ')"
        for entry in ${STAGED[@]+"${STAGED[@]}"}; do
            IFS='|' read -r src vol path uid gid mode <<<"$entry"
            [ "$first" = 1 ] || printf ','
            first=0
            printf '\n    {"src": "%s", "volume": "%s", "path": "%s", "uid": %s, "gid": %s, "mode": "%s"}' \
                "$src" "$vol" "$path" "$uid" "$gid" "$mode"
        done
        printf '\n  ]\n}\n'
    } >"$JSON"
    echo "== json: $JSON"
}

check_after() {
    local dir="$OUT" class attach_out snapshot dev data_mount="" ok=1
    local path want_uid want_gid want_mode line
    mkdir -p "$dir" "$WORK"
    class="$("$PYTHON" -m tools.rootimage.apfsdisk image-class "$IMAGE")" || die "no image class for $IMAGE"
    echo "== $IMAGE (image class $class): attaching read-only, with a shadow file"
    trap 'cleanup_attach' EXIT
    attach_out="$(hdiutil attach -readonly -shadow "$WORK/check.shadow" -nomount \
        -imagekey "diskimage-class=$class" -plist "$IMAGE")" || die "hdiutil attach failed on $IMAGE"
    eval "$("$PYTHON" -m tools.rootimage.apfsdisk attach-info /dev/stdin <<<"$attach_out")" \
        || die "could not parse the attach of $IMAGE"
    [ -n "$CONTAINER" ] || die "no APFS container in $IMAGE"
    snapshot="$WORK/snapshot.json"
    eval "$("$PYTHON" -m tools.rootimage.apfsdisk apfs-snapshot --container "$CONTAINER" \
        --json "$snapshot")" || die "diskutil apfs list failed on $CONTAINER"
    diskutil apfs list "$CONTAINER" >"$dir/apfs-list.txt" 2>&1 || true
    echo "== volumes of $CONTAINER:"
    "$PYTHON" - "$snapshot" <<'PY'
import json, sys
snapshot = json.load(open(sys.argv[1]))
for volume in snapshot["volumes"]:
    print(f"   index {volume['index']:>2}  role {volume['role']:<2}  {volume['uuid']}  "
          f"{volume['device']:<8} {volume['name']}")
PY
    echo "== grouped=$grouped group_uuid=${group_uuid:-none}"
    [ "$grouped" = 1 ] || ok=0
    local owners_bad=0 have
    if [ -n "$CHECK_MANIFEST" ]; then
        echo "== owners: Data mounted read-only with owners, ls -lnd of every manifest path"
        # -mountOptions owners: without it macOS mounts the volume "noowners" and reports every
        # owner as the mounting user, which hides the guest's chowns entirely (m27-vg-08)
        diskutil mount readOnly -mountOptions owners "$data_dev" >/dev/null 2>&1 \
            || note "$data_dev did not mount read-only with owners"
        data_mount="$("$PYTHON" -m tools.rootimage.apfsdisk mount-point "$data_dev" || true)"
        if [ -n "$data_mount" ]; then
            { mount | grep -F " on $data_mount " || true; } >>"$dir/owners-ls.txt"
            : >"$dir/owners-ls.txt"
            while IFS="$(printf '\t')" read -r path want_uid want_gid want_mode; do
                [ -n "$path" ] || continue
                # ls -lnd is the tool that prints one entry's numeric owners: the point of this
                # check (a directory must show itself, not its contents)
                # shellcheck disable=SC2012
                line="$(ls -lnd "$data_mount$path" 2>/dev/null | head -1 || true)"
                # an owner or a mode that is not the manifest's fails the check: launchd, for one,
                # ignores a job that is not root's without a word (m27-gpu24-01)
                have="$(stat -f '%u:%g %Lp' "$data_mount$path" 2>/dev/null || true)"
                if [ "$have" != "$want_uid:$want_gid ${want_mode#0}" ]; then
                    owners_bad=$((owners_bad + 1))
                    line="WRONG $line"
                fi
                printf '%s\twant %s:%s %s\t%s\n' "$path" "$want_uid" "$want_gid" "$want_mode" "$line" \
                    >>"$dir/owners-ls.txt"
            done <"$CHECK_MANIFEST"
            cat "$dir/owners-ls.txt"
        else
            owners_bad=1
        fi
        diskutil unmount "$data_dev" >/dev/null 2>&1 || true
    fi
    {
        printf 'image=%s\n' "$IMAGE"
        printf 'grouped=%s\n' "$grouped"
        printf 'group_uuid=%s\n' "${group_uuid:-}"
        printf 'container=%s\n' "$CONTAINER"
    } >"$dir/check.txt"
    cleanup_attach
    if [ "$owners_bad" -ne 0 ]; then
        echo "== owners NOT as the manifest says: $owners_bad path(s)" >&2
        return 1
    fi
    if [ "$ok" = 1 ]; then
        echo "== M1 PROVED: the container lists an APFS Volume Group, ${group_uuid:-}"
        echo "   next passes use --group-uuid ${group_uuid:-} (Preboot/${group_uuid:-}/dtv)"
        return 0
    fi
    echo "== M1 NOT proved: no APFS Volume Group in $dir/apfs-list.txt" >&2
    return 1
}

commit_journal() {
    local class attach_out mount_point
    [ -f "$IMAGE" ] || die "no image at $IMAGE"
    class="$("$PYTHON" -m tools.rootimage.apfsdisk image-class "$IMAGE")" || die "no image class"
    echo "== $IMAGE: attaching read-write to let APFS apply the boot's journal"
    attach_out="$(hdiutil attach -nomount -imagekey "diskimage-class=$class" -plist "$IMAGE")" \
        || die "hdiutil attach failed on $IMAGE"
    eval "$("$PYTHON" -m tools.rootimage.apfsdisk attach-info /dev/stdin <<<"$attach_out")" \
        || die "could not parse the attach of $IMAGE"
    trap 'cleanup_attach' EXIT
    [ -n "$CONTAINER" ] || die "no APFS container in $IMAGE"
    eval "$("$PYTHON" -m tools.rootimage.apfsdisk apfs-snapshot --container "$CONTAINER")" \
        || die "diskutil apfs list failed on $CONTAINER"
    for mount_point in ${preboot_dev:-} ${data_dev:-}; do
        [ -n "$mount_point" ] || continue
        diskutil mount "$mount_point" >/dev/null || die "$mount_point did not mount"
        diskutil unmount "$mount_point" >/dev/null || note "$mount_point did not unmount"
        echo "== $mount_point mounted read-write and unmounted: its journal is in the image"
    done
    cleanup_attach
    echo "== done: now run --check on $IMAGE"
}

if [ "$COMMIT" = 1 ]; then
    [ -n "$IMAGE" ] || IMAGE="$OUT"
    commit_journal
    exit 0
fi

if [ "$CHECK" = 1 ]; then
    [ -n "$IMAGE" ] || IMAGE="$OUT"
    check_after
    exit $?
fi

if [ "$DRY_RUN" = 1 ]; then
    if [ "$RESUME" = 1 ]; then echo "== would stage into the existing $OUT"; else echo "== would clone $BASE -> $OUT (cp -c)"; fi
    for entry in ${STAGED[@]+"${STAGED[@]}"}; do
        IFS='|' read -r src vol path uid gid mode <<<"$entry"
        echo "== would stage $src -> $vol:$path (mode $mode; owners $uid:$gid by the pass)"
    done
    echo "== would write Preboot/$GROUP_UUID/dtv/{pass.sh,owners.tsv} and the manifest"
    boot_command "$GROUP_UUID"
    exit 0
fi

mkdir -p "$WORK"
if [ "$RESUME" = 1 ]; then
    echo "== resume: staging into the existing $OUT, no clone"
else
    echo "== clone: cp -c $BASE $OUT (an APFS clone: no data blocks)"
    cp -c "$BASE" "$OUT" || die "cp -c failed"
fi
df -g "$OUT" | tail -1
stage_now

if [ -n "$BOOT_SH" ]; then
    {
        printf '#!/usr/bin/env bash\nset -euo pipefail\ncd %q\n' "$REPO"
        boot_command "$GROUP_UUID"
    } >"$BOOT_SH"
    chmod +x "$BOOT_SH"
    echo "== boot command written to $BOOT_SH"
fi
boot_command "$GROUP_UUID"
echo "== done: run that boot, then"
echo "   scripts/apfs-guest-pass.sh --check --image $OUT --out $WORK/check --manifest $WORK/manifest.tsv"
