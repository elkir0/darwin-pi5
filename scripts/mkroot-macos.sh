#!/usr/bin/env bash
# mkroot-macos.sh: a larger root of macOS, from a base root and Apple's OS tree, nothing of Apple
# in the repository.
#
#   scripts/mkroot-macos.sh --base IMAGE --os DIR --cryptex DIR --paths FILE --out IMAGE [options]
#
#     --base      the HFS+ root to start from (tools.rootimage.build's); it is not modified
#     --os        Apple's OS volume, mounted read-only with owners on (hdiutil attach -owners on; the restore image's system volume)
#     --cryptex   Apple's SystemOS cryptex, mounted read-only (it holds the dyld shared cache)
#     --paths     guest paths to add, one per line (programs and bundles of the launchd plists)
#     --out       the root image to write; must not exist
#     --extra     a directory of files of ours laid into the root, searched before Apple's trees
#                 (repeatable; configs/macos-root holds the LaunchDaemon that reports on the console)
#     --dirs      guest directories to create, one per line: what a data volume holds before
#                 anything runs (/private/var/db/timezone, ...)
#     --size      the new volume's size, hdiutil syntax (default 5g)
#     --work      scratch directory for the rewritten cache (default: next to --out)
#     --neutralise-endpointsecurity
#                 ADR 0015: flip RequireSuccess of launchd's EndpointSecurity boot task in the
#                 image and say so in it; without the flag the image is Apple's table as shipped
#     --restrict-system
#                 ADR 0017: set SF_RESTRICTED (SIP's flag, what `chflags restricted` sets) on Apple's
#                 system tree in the image (/System /bin /sbin /usr but not /usr/local, and the
#                 libexec and share trees under them), by editing the catalog of the unmounted
#                 image (tools.rootimage.restrict), and say so in it (/private/etc/dtv-rootless-sf-restricted).
#                 The kernel variant of ADR 0017 answers macOS's rootless check from that flag alone.
#                 Without the flag the image is as before
#     --account   a tools.rootimage.account config file (KEY=VALUE; configs/macos-account.conf):
#                 a local user of the image as files of ours -- the dslocal record, the home
#                 folder, and with autologin=yes /private/etc/kcpassword and a merged
#                 /Library/Preferences/com.apple.loginwindow.plist -- laid in as the first
#                 source of the overlay, so its loginwindow plist wins over the extras'
#     --loginwindow-plist FILE
#                 the plist --account merges its automatic login into when autologin=yes (default:
#                 configs/macos-root/Library/Preferences/com.apple.loginwindow.plist, the macOS 13.5 one).
#                 It carries the version stamps loginwindow compares with the running system, so the image
#                 of another macOS takes that OS's own (configs/macos-27/lab/loginwindow.plist for 27.2.1)
#     --plist-edit FILE
#                 edits of Apple's plists and of the image's paths, from a tools.rootimage.plistedit
#                 file (delete/set of a key of one of Apple's plists, drop of a path; repeatable):
#                 the edited plists are a source searched before every other, so they win over
#                 Apple's own copies, and the image carries /private/etc/dtv-plist-edits, which
#                 names every applied edit.  Without the option the image is Apple's files as shipped
#     --owners    owners and modes of ours, a tools.rootimage.owners manifest (PATH<TAB>UID<TAB>GID<TAB>MODE,
#                 octal; repeatable), applied after Apple's and the account's, so they win on a shared path:
#                 for the directories --dirs creates that Apple's volume does not hold
#     --apple-signed FILE
#                 guest paths (a file, or a tree by a trailing /) to copy as Apple signed them, neither
#                 rewritten nor signed: a program another one vouches for with an `anchor apple` code
#                 requirement (macOS 27's authd and its SecurityAgent) is refused once re-signed ad hoc
#     --code-edits FILE
#                 code edits of ours, a tools.rootimage.codeedit file (a guest path, an offset in the
#                 arm64e slice and two words per line; repeatable): written after the rewrite and
#                 before the ad hoc signature, only where every word is as the file says (Q157)
#
# The steps, in the order the guest needs them:
#   1. the dyld shared cache of the cryptex, rewritten for a core without pointer authentication
#      (tools.pacstrip.cache --ldraa: the loads an LDUR reaches are rewritten, the rest is
#      emulated by the kernel, patches 0084 and 0099), into --work;
#   2. Apple's corecrypto code put back over the rewritten copy (tools.rootimage.corecrypto): the
#      fips boot task hashes it, and a rewritten library has another MAC (exit 230);
#   3. tools.pacstrip.codesign: the code signature of each cache file gets the hashes of the
#      rewritten pages back, so the kernel keeps processes valid (no cs_invalid_page, Q120);
#   4. tools.rootimage.overlay: a new volume holding the base root's files, the cache of step 3,
#      the listed paths copied from the OS tree, every Mach-O among them rewritten and signed ad hoc,
#      but for the paths of --apple-signed, kept as Apple signed them;
#   5. tools.rootimage.owners: Apple's owners and modes written into the image, from a manifest read off
#      the mounted OS volume (the image is written by a plain user; patch 0046 would report every file
#      as root's, to everyone, and daemons could not write their own directories; Q121).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

usage() { sed -n '2,50p' "${BASH_SOURCE[0]}" >&2; exit 2; }

base=""
os=""
cryptex=""
paths=""
out=""
dirs=""
extra=()
size="5g"
work=""
account=""
loginwindow_plist=""
plist_edits=()
owners_files=()
code_edits_files=()
neutralise=()
restrict=0
apple_signed=""

while [ $# -gt 0 ]; do
    case "$1" in
    --base) base=${2:?}; shift 2 ;;
    --os) os=${2:?}; shift 2 ;;
    --cryptex) cryptex=${2:?}; shift 2 ;;
    --paths) paths=${2:?}; shift 2 ;;
    --out) out=${2:?}; shift 2 ;;
    --extra) extra+=(--source "${2:?}"); shift 2 ;;
    --dirs) dirs=${2:?}; shift 2 ;;
    --size) size=${2:?}; shift 2 ;;
    --work) work=${2:?}; shift 2 ;;
    --account) account=${2:?}; shift 2 ;;
    --loginwindow-plist) loginwindow_plist=${2:?}; shift 2 ;;
    --plist-edit) plist_edits+=("${2:?}"); shift 2 ;;
    --owners) owners_files+=("${2:?}"); shift 2 ;;
    --code-edits) code_edits_files+=("${2:?}"); shift 2 ;;
    --apple-signed) apple_signed=${2:?}; shift 2 ;;
    --neutralise-endpointsecurity) neutralise=(--neutralise-endpointsecurity); shift ;;
    --restrict-system) restrict=1; shift ;;
    -h|--help) usage ;;
    *) echo "error: unknown argument: $1" >&2; usage ;;
    esac
done

[ -n "$base" ] && [ -n "$os" ] && [ -n "$cryptex" ] && [ -n "$paths" ] && [ -n "$out" ] || usage
[ -f "$base" ] || { echo "error: $base: no such root image" >&2; exit 1; }
[ -f "$paths" ] || { echo "error: $paths: no such file" >&2; exit 1; }
[ -z "$account" ] || [ -f "$account" ] || { echo "error: $account: no such file" >&2; exit 1; }
[ -z "$loginwindow_plist" ] || [ -f "$loginwindow_plist" ] || { echo "error: $loginwindow_plist: no such file" >&2; exit 1; }
for edit_file in ${plist_edits[@]+"${plist_edits[@]}"}; do
    [ -f "$edit_file" ] || { echo "error: $edit_file: no such edit file" >&2; exit 1; }
done
for owners_file in ${owners_files[@]+"${owners_files[@]}"}; do
    [ -f "$owners_file" ] || { echo "error: $owners_file: no such owners file" >&2; exit 1; }
done
for edit_file in ${code_edits_files[@]+"${code_edits_files[@]}"}; do
    [ -f "$edit_file" ] || { echo "error: $edit_file: no such code edit file" >&2; exit 1; }
done
[ -z "$apple_signed" ] || [ -f "$apple_signed" ] || { echo "error: $apple_signed: no such file" >&2; exit 1; }
[ ! -e "$out" ] || { echo "error: $out: exists already; this recipe never overwrites an image" >&2; exit 1; }
# tools.rootimage.owners reads Apple's owners off the OS volume, so it must be mounted with owners on.
[ "$(stat -f %u "$os")" = 0 ] || { echo "error: $os must be mounted with owners on (hdiutil attach -owners on)" >&2; exit 1; }
pristine="$cryptex/System/Library/dyld"
[ -d "$pristine" ] || { echo "error: $pristine: no dyld directory in the cryptex" >&2; exit 1; }
[ -n "$work" ] || work="$(dirname "$out")/$(basename "$out" .img)-cache"
dyld="$work/System/Library/dyld"

# One main cache and its sub caches: the tools refuse a directory with two architectures.
mkdir -p "$dyld" "$work/pristine"
for file in "$pristine"/dyld_shared_cache_arm64e "$pristine"/dyld_shared_cache_arm64e.[0-9]*; do
    [ -f "$file" ] || continue
    cp "$file" "$dyld/"
    ln -sf "$file" "$work/pristine/$(basename "$file")"
done
ln -sf "$pristine/dyld_shared_cache_arm64e.map" "$work/pristine/" 2>/dev/null || true

cd "$ROOT"
export PYTHONPATH="$ROOT"
python3 -m tools.pacstrip.cache "$dyld" --jobs 8 --ldraa
python3 -m tools.rootimage.corecrypto --pristine "$work/pristine" --target "$dyld"
# the rewritten pages get their code-slot hashes back so the kernel keeps processes valid (Q120)
python3 -m tools.pacstrip.codesign "$dyld" --jobs 8

# The cache is a source of its own, searched first; its files are listed with the other paths.
list="$work/paths.txt"
{
    cat "$paths"
    for file in "$dyld"/dyld_shared_cache_arm64e*; do
        echo "/System/Library/dyld/$(basename "$file")"
    done
} | sort -u >"$list"

# ADR 0017: the marker the fingerprint and the note read; a file of ours, searched first.
if [ "$restrict" = 1 ]; then
    mkdir -p "$work/marker/private/etc"
    printf 'SF_RESTRICTED set on the system tree by tools.rootimage.restrict (ADR 0017)\n' \
        >"$work/marker/private/etc/dtv-rootless-sf-restricted"
    extra+=(--source "$work/marker")
    echo "/private/etc/dtv-rootless-sf-restricted" >>"$list"
fi

mkdirs=()
if [ -n "$dirs" ]; then
    [ -f "$dirs" ] || { echo "error: $dirs: no such file" >&2; exit 1; }
    # by a file, like the paths: one --mkdir per directory made the command line longer than the
    # host's ARG_MAX (7,763 directories, m27-b66's root)
    mkdirs=(--mkdir-file "$dirs")
fi

# The paths kept as Apple signed them, by a file like the paths (trees of hundreds of files).
kept=()
if [ -n "$apple_signed" ]; then
    kept=(--apple-signed "$apple_signed")
fi
code_edits=()
for edit_file in ${code_edits_files[@]+"${code_edits_files[@]}"}; do
    code_edits+=(--code-edits "$edit_file")
done

# A local account of the image, as files of ours (tools.rootimage.account): the dslocal record,
# the home folder and, with autologin=yes, kcpassword plus a merged com.apple.loginwindow.plist.
# The account is the first source of the overlay, so its loginwindow plist wins over the extras'.
account_source=()
if [ -n "$account" ]; then
    # the plist to merge: the option's, else the macOS 13.5 one
    [ -n "$loginwindow_plist" ] || loginwindow_plist="$ROOT/configs/macos-root/Library/Preferences/com.apple.loginwindow.plist"
    [ -f "$loginwindow_plist" ] || { echo "error: $loginwindow_plist: no such file" >&2; exit 1; }
    # the work directory survives a failed run, and the tool refuses a directory that is not empty
    rm -rf "$work/account"
    python3 -m tools.rootimage.account --config "$account" --out "$work/account" \
        --manifest-out "$work/account-owners.tsv" --paths-out "$work/account-paths.txt" \
        --loginwindow-plist "$loginwindow_plist"
    account_source=(--source "$work/account")
    cat "$work/account-paths.txt" >>"$list"
    # Open Directory refuses every authentication when the AccountPolicy framework's
    # com.apple.AccountPolicyHelper XPC service is missing ("Policy evaluation unavailable,
    # denying by default"), so the framework's whole tree comes from the OS volume.
    framework="System/Library/PrivateFrameworks/AccountPolicy.framework"
    [ -d "$os/$framework" ] || { echo "error: $os/$framework: no such directory" >&2; exit 1; }
    while IFS= read -r entry; do
        printf '/%s\n' "${entry#"$os"/}"
    done < <(find "$os/$framework" | LC_ALL=C sort) >>"$list"
fi

# Edits of Apple's plists and of the image's paths (tools.rootimage.plistedit): it applies every
# edit file to Apple's own copies before it writes anything, so a stale edit file stops the recipe
# here.  Its directory is the overlay's first source -- an edited plist wins over Apple's copy, and
# the image carries the marker /private/etc/dtv-plist-edits naming every applied edit -- and the
# paths list loses the dropped paths.
edited=()
paths_file="$list"
if [ "${#plist_edits[@]}" -gt 0 ]; then
    edits=()
    for edit_file in "${plist_edits[@]}"; do edits+=(--edits "$edit_file"); done
    rm -rf "$work/plistedit"   # as the account's: a directory of the former run, which the tool refuses
    python3 -m tools.rootimage.plistedit "${edits[@]}" ${account_source[@]+"${account_source[@]}"} \
        ${extra[@]+"${extra[@]}"} --source "$os" --source "$os/System/Library/Templates/Data" \
        --source "$cryptex" --out "$work/plistedit" --paths-in "$list" \
        --paths-out "$work/paths-edited.txt"
    edited=(--source "$work/plistedit")
    paths_file="$work/paths-edited.txt"
fi

# Apple's Data template is a source after the OS volume: the files macOS keeps on its Data volume
# (/private/etc/pam.d, which the login's PAM authentication reads) are found there.
python3 -m tools.rootimage.overlay --image "$base" --out "$out" \
    ${edited[@]+"${edited[@]}"} ${account_source[@]+"${account_source[@]}"} ${extra[@]+"${extra[@]}"} \
    --source "$work" --source "$os" --source "$os/System/Library/Templates/Data" --source "$cryptex" \
    --paths-file "$paths_file" --skip-missing --jobs 6 --size "$size" ${neutralise[@]+"${neutralise[@]}"} ${mkdirs[@]+"${mkdirs[@]}"} ${kept[@]+"${kept[@]}"} ${code_edits[@]+"${code_edits[@]}"} || {
        # a file rewritten but not signed carries an invalid signature: the overlay says which and keeps no image
        echo "error: tools.rootimage.overlay failed: $out is not kept (see the failed: lines above)" >&2
        exit 1
    }

if [ "$restrict" = 1 ]; then
    python3 -m tools.rootimage.restrict "$out" --include /System --include /bin --include /sbin \
        --include /usr --exclude /usr/local
fi

# Apple's owners and modes into the image: it is written by a plain user, patch 0046 would report every
# file as root's to everyone, and daemons could not write their own directories (Q121).
python3 -m tools.rootimage.owners manifest "$os" --out "$work/owners.tsv"
if [ -n "$account" ]; then
    # the account's owners and modes (the record, kcpassword, the loginwindow plist 0:0, the
    # home folder UID:GID) go in after Apple's, so they win on a shared path
    cat "$work/account-owners.tsv" >>"$work/owners.tsv"
fi
# owners and modes of ours (--owners) go in last, so they win over Apple's and the account's
for owners_file in ${owners_files[@]+"${owners_files[@]}"}; do
    cat "$owners_file" >>"$work/owners.tsv"
done
python3 -m tools.rootimage.owners "$out" --manifest "$work/owners.tsv"
