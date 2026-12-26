#!/bin/sh
# dtv-update.sh: installs, in the running guest, the update that the boot payload carries.
#
# The Pi 5's disk is a USB SSD that a person has to carry to a Mac to write. The kernel comes over the network, and
# its payload can hold a file (tools.payload pack --blob update=FILE): this script takes that file out of the device
# tree (/chosen, dtv,blob-update) and installs it. Run by launchd at boot as root
# (com.darwintv.update.plist). It does nothing without the boot argument dtvupdate=1 and the blob, and it writes to the
# Data volume only.
#
# The file is a gzipped tar made by tools/guest-update/pack.sh:
#     owners.tsv   one line a file: path, uid, gid, mode, "restricted" or "-"
#     files/PATH   the files
#     run.sh       optional: run after the files are in place, at EVERY boot that carries it, 20 minutes at most
# The files are installed once (the stamp below is the update's SHA-256). A program that is already running keeps the old
# one: what WindowServer loads is seen at the next boot.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
STAMP=/usr/local/libexec/dtv/update.applied

say() { echo "dtv update: $*"; }

case " $(sysctl -n kern.bootargs) " in
*" dtvupdate=1 "*) ;;
*) exit 0 ;;
esac

TEMP=/private/var/tmp/dtv-update
rm -rf "$TEMP".?????? # what a start left when the machine was shut down before its run.sh was over
T=$(mktemp -d "$TEMP.XXXXXX") || { say "no temporary directory"; exit 1; }
trap 'rm -rf "$T"' EXIT
ioreg -a -r -d 1 -p IODeviceTree -n chosen > "$T/chosen.plist"
plutil -extract '0.dtv,blob-update' raw -o "$T/update.b64" "$T/chosen.plist" > /dev/null 2>&1 ||
    { say "no update in this payload"; exit 0; }
base64 -D -i "$T/update.b64" -o "$T/update.tgz" && tar -xzf "$T/update.tgz" -C "$T" ||
    { say "the update cannot be read"; exit 1; }
rm -f "$T/chosen.plist" "$T/update.b64"
SUM=$(shasum -a 256 "$T/update.tgz" | cut -d' ' -f1)

if [ "$(cat "$STAMP" 2> /dev/null)" = "$SUM" ]; then
    say "$SUM is installed already"
else
    n=0 bad=0
    TAB=$(printf '\t')
    while IFS="$TAB" read -r path uid gid mode flag; do
        [ -n "$path" ] || continue
        case "$path" in
        /Library/* | /usr/local/* | /private/var/* | /Users/*) ;;
        *) say "refused, not a path of the Data volume: $path"; bad=$((bad + 1)); continue ;;
        esac
        case "$path" in *..*) say "refused: $path"; bad=$((bad + 1)); continue ;; esac
        dir=$(dirname "$path")
        [ -d "$dir" ] || { mkdir -p "$dir" && chown 0:0 "$dir" && chmod 755 "$dir"; }
        # a new file moved over the old one: a program that has the old one mapped keeps it
        if [ -e "$path" ]; then chflags norestricted "$path" 2> /dev/null; fi
        chflags norestricted "$dir" 2> /dev/null
        if cp "$T/files$path" "$path.dtv-new" && chown "$uid:$gid" "$path.dtv-new" &&
            chmod "$mode" "$path.dtv-new" && mv -f "$path.dtv-new" "$path"; then
            n=$((n + 1))
            if [ "$flag" = restricted ]; then chflags restricted "$path" "$dir" || say "no flag on $path"; fi
        else
            say "not installed: $path"
            bad=$((bad + 1))
        fi
    done < "$T/owners.tsv"
    say "$n files installed, $bad refused or failed ($SUM)"
    if [ "$bad" -eq 0 ]; then
        mkdir -p "$(dirname "$STAMP")" && echo "$SUM" > "$STAMP"
    fi
    sync
fi

if [ -f "$T/run.sh" ]; then
    say "run.sh begins"
    /bin/sh "$T/run.sh" < /dev/null 2>&1 &
    job=$! n=0
    while kill -0 "$job" 2> /dev/null && [ $n -lt 1200 ]; do
        n=$((n + 1))
        sleep 1
    done
    kill "$job" 2> /dev/null
    wait "$job"
    say "run.sh ended with $? after $n s"
fi
exit 0
