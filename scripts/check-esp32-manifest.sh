#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# check-esp32-manifest.sh MANIFEST DIR: every ESP32 zip in DIR is listed in MANIFEST under
# its esp32-<board> key with the zip's own sha256 and a URL ending in its file name, the
# board's app and storage images beside it (helixscreen-esp32-<board>-{app,storage}-v<ver>.bin)
# are in DIR and listed inside that key as `app` and `storage` with their own sha256, size and
# file name, MANIFEST lists no esp32-* key without a zip in DIR, and a manifest with ESP32 entries
# fits what the board's recovery app reads. Local only: run before anything is
# uploaded, so a bad entry stops the release before a manifest goes live.

set -euo pipefail

[[ $# -eq 2 && -f "$1" && -d "$2" ]] || { echo "Usage: $0 MANIFEST DIR" >&2; exit 2; }
manifest="$1"
dir="$2"
bad=0

if command -v sha256sum &>/dev/null; then sha_cmd="sha256sum"; else sha_cmd="shasum -a 256"; fi

declare -A have=()
for f in "$dir"/helixscreen-esp32-*-v*.zip; do
    [[ -f "$f" ]] || continue
    base=$(basename "$f")
    [[ "$base" =~ ^helixscreen-(esp32-.+)-v([0-9][0-9A-Za-z.+-]*)\.zip$ ]] || continue
    key="${BASH_REMATCH[1]}"
    ver="${BASH_REMATCH[2]}"
    have["$key"]=1
    want=$($sha_cmd "$f" | awk '{print $1}')
    got=$(jq -r --arg k "$key" '.assets[$k].sha256 // empty' "$manifest")
    url=$(jq -r --arg k "$key" '.assets[$k].url // empty' "$manifest")
    if [[ -z "$url" ]]; then
        echo "::error::manifest has no $key entry for $base" >&2; bad=1
    elif [[ "$got" != "$want" ]]; then
        echo "::error::manifest $key sha256 '$got' does not match $base ($want)" >&2; bad=1
    elif [[ "${url##*/}" != "$base" ]]; then
        echo "::error::manifest $key url '$url' does not end in $base" >&2; bad=1
    fi
    # The over-the-air images: the board's recovery app installs main from this entry, and the
    # app fetches storage.
    for part in main storage; do
        image="$dir/helixscreen-${key}-${part}-v${ver}.bin"
        name=$(basename "$image")
        if [[ ! -f "$image" ]]; then
            echo "::error::the release built no $name beside $base" >&2; bad=1
            continue
        fi
        want=$($sha_cmd "$image" | awk '{print $1}')
        size=$(wc -c < "$image" | tr -d ' ')
        got=$(jq -r --arg k "$key" --arg p "$part" '.assets[$k][$p].sha256 // empty' "$manifest")
        got_size=$(jq -r --arg k "$key" --arg p "$part" '.assets[$k][$p].size // empty' "$manifest")
        url=$(jq -r --arg k "$key" --arg p "$part" '.assets[$k][$p].url // empty' "$manifest")
        if [[ -z "$url" ]]; then
            echo "::error::manifest has no $key.$part entry for $name" >&2; bad=1
        elif [[ "$got" != "$want" || "$got_size" != "$size" ]]; then
            echo "::error::manifest $key.$part does not match $name ($want, $size bytes)" >&2; bad=1
        elif [[ "${url##*/}" != "$name" ]]; then
            echo "::error::manifest $key.$part url '$url' does not end in $name" >&2; bad=1
        fi
    done
done

# The K-Touch's recovery app reads at most this much manifest (ota::kMaxRecoveryManifestBytes in
# include/system/ota_update.h): a longer one would leave every screen unable to update.
max_manifest=20480
if [[ ${#have[@]} -gt 0 ]]; then
    manifest_size=$(wc -c < "$manifest" | tr -d ' ')
    if [[ "$manifest_size" -gt "$max_manifest" ]]; then
        echo "::error::manifest is $manifest_size bytes; the ESP32 recovery app reads at most $max_manifest (shorten the release notes)" >&2; bad=1
    fi
fi

while IFS= read -r key; do
    [[ -n "$key" && -z "${have[$key]:-}" ]] || continue
    echo "::error::manifest lists $key but the release built no matching zip" >&2; bad=1
done < <(jq -r '.assets | keys[] | select(startswith("esp32-"))' "$manifest")

exit "$bad"
