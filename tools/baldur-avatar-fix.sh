#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Work around Apple Account photo picker error 16632 on baldur.
# Use only the local stock pictures. Keep both sets for reversible switches.
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C
umask 022

library=/Library
template='/System/Library/Templates/Data/Library/User Pictures'
live="$library/User Pictures"
store="$library/.Y700-AvatarFix"
other="$store/Originals"
lock="$library/.Y700-AvatarFix.lock"
prep=

fail() { echo "$*" >&2; exit 1; }

# Generate the file list from the directory itself, never from a saved path.
# The stock set consists of category/name.heic (or .png after conversion).
manifest() (
    cd "$1" || exit 1
    local files=( */*."$2" )
    [[ -f "${files[0]}" ]] || exit 1
    [[ -z "$(find . ! -type d ! -type f -print -quit)" ]] || exit 1
    [[ $(find . -type f | wc -l) -eq ${#files[@]} ]] || exit 1
    shasum -a 256 "${files[@]}"
)

verify_pair() {
    [[ -d "$other" && ! -L "$other" ]] &&
        manifest "$1" heic | cmp -s - "$store/originals.sha256" &&
        manifest "$2" png | cmp -s - "$store/compatible.sha256"
}

prepare() {
    [[ -d "$template" ]] || fail "Stock User Pictures template missing."
    prep=$(mktemp -d "$library/.Y700-AvatarSetup.XXXXXX")
    manifest "$template" heic > "$prep/originals.sha256"
    manifest "$live" heic | cmp -s - "$prep/originals.sha256" ||
        fail "User Pictures differs from the system template. Keeping the current directory."

    local src name dest
    for src in "$template"/*/*.heic; do
        name=${src#"$template"/}
        dest="$prep/Originals/${name%.heic}.png"
        mkdir -p "${dest%/*}"
        sips -s format png "$src" --out "$dest" >/dev/null
        [[ -s "$dest" ]] && sips -g format "$dest" | grep -q 'format: png' ||
            fail "Conversion failed for $name"
        chmod 644 "$dest"
    done
    manifest "$prep/Originals" png > "$prep/compatible.sha256"
    [[ $(wc -l < "$prep/originals.sha256") -eq $(wc -l < "$prep/compatible.sha256") ]] ||
        fail "Incomplete PNG set."
    chmod 755 "$prep"
    mv "$prep" "$store"
    prep=
}

# Both directories are on the Data volume. RENAME_SWAP keeps the active path
# valid even if the process is interrupted during the switch.
swap_dirs() {
    osascript -l JavaScript - "$live" "$other" <<'JXA'
ObjC.import('Foundation');
ObjC.bindFunction('renamex_np', ['int', ['char *', 'char *', 'unsigned int']]);
function run(argv) {
    const RENAME_SWAP = 2;
    if ($.renamex_np(argv[0], argv[1], RENAME_SWAP) !== 0) throw Error('Directory swap failed');
}
JXA
}

cleanup() {
    if [[ -n "$prep" ]]; then rm -rf "$prep"; fi
    rm -f "$lock"
}

action=${1:-status}
case "$action" in
    status) ;;
    install|restore)
        [[ $EUID -eq 0 ]] || fail "Run $action with sudo."
        shlock -p "$$" -f "$lock" || fail "Another avatar update is in progress."
        trap cleanup EXIT
        ;;
    *) fail "Usage: $0 {status|install|restore}" ;;
esac
[[ -d "$live" && ! -L "$live" && ! -L "$store" ]] || fail "Unexpected User Pictures or backup path."
if [[ ! -e "$store" ]]; then
    if [[ "$action" != install ]]; then
        echo "No saved avatar sets. Nothing to restore."
        exit 0
    fi
    prepare
fi

if verify_pair "$live" "$other"; then
    active=HEIC
    next=PNG
    check=("$other" "$live")
elif verify_pair "$other" "$live"; then
    active=PNG
    next=HEIC
    check=("$live" "$other")
else
    fail "Avatar files or manifests changed. Check $live and $store before switching."
fi
if [[ "$action" == install && "$active" == HEIC || "$action" == restore && "$active" == PNG ]]; then
    swap_dirs
    if ! verify_pair "${check[@]}"; then
        swap_dirs
        fail "Verification failed. Reverted the switch."
    fi
    active=$next
fi
echo "Verified both avatar sets. Active: $active ($(awk 'END {print NR}' "$store/originals.sha256") pictures)."
