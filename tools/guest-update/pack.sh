#!/usr/bin/env bash
# pack.sh OUT.tgz [--run SCRIPT] [--file HOST_PATH:GUEST_PATH:MODE[:restricted]]...
#
# Makes the update that tools/guest-update/dtv-update.sh installs in the guest: root:wheel files of the Data volume.
# Carry it with `tools.payload pack --blob update=OUT.tgz` and the boot argument dtvupdate=1.
set -euo pipefail
[ $# -ge 2 ] || { sed -n '2,5p' "$0" >&2; exit 2; }
out=$1
shift
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
: > "$tmp/owners.tsv"
mkdir "$tmp/files"
while [ $# -gt 0 ]; do
	case $1 in
	--run) cp "$2" "$tmp/run.sh" ;;
	--file)
		IFS=: read -r host guest mode flag <<< "$2"
		case $guest in
		/Library/* | /usr/local/* | /private/var/* | /Users/*) ;;
		*) echo "pack.sh: not a path of the Data volume: $guest" >&2; exit 1 ;;
		esac
		case $mode in [0-7][0-7][0-7] | 0[0-7][0-7][0-7]) ;; *) echo "pack.sh: bad mode in $2" >&2; exit 1 ;; esac
		mkdir -p "$tmp/files$(dirname "$guest")"
		cp "$host" "$tmp/files$guest"
		printf '%s\t0\t0\t%s\t%s\n' "$guest" "$mode" "${flag:--}" >> "$tmp/owners.tsv"
		;;
	*) echo "pack.sh: unknown argument $1" >&2; exit 2 ;;
	esac
	shift 2
done
# no owner names: with one, the guest's tar asks opendirectoryd for it, which can take minutes at the first login
COPYFILE_DISABLE=1 tar -czf "$out" --uid 0 --gid 0 --uname '' --gname '' -C "$tmp" .
# the registry hands a property out in a form whose lengths have 24 bits
size=$(wc -c < "$out" | tr -d ' ')
[ "$size" -lt 16777216 ] || { echo "pack.sh: $size bytes: the registry gives 16 MiB at most" >&2; exit 1; }
echo "$out: $(wc -l < "$tmp/owners.tsv" | tr -d ' ') files, $size bytes"
