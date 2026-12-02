#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# sign-release-manifest.sh --mode publish|dryrun [--key main|dev] [--pubkey FILE]
#                          [--release-tag TAG --release-channels "CHANNEL..."] MANIFEST...
#
# Signs each channel manifest with minisign (prehashed) into MANIFEST.minisig and checks the
# signature before anything is uploaded. The easy installer refuses a release list whose
# signature does not verify against the release key compiled into it.
#
# A manifest named manifest-<channel>.json is signed for that channel
# (`file:manifest.json channel:<channel>`). One named release-manifest.json is the release's
# own manifest, published on its GitHub release, and is signed for the tag and the channels
# the release belongs to (`file:release-manifest.json tag:<TAG> channels:<a>,<b>`), so a client
# refuses it on another release or another channel; it needs --release-tag and
# --release-channels.
#
#   publish  Signs with the secret key from the environment and verifies against FILE, the
#            public key the clients compile in. A missing secret, a placeholder FILE or a
#            secret that is not FILE's pair fails: a release never publishes an unsigned
#            manifest.
#   dryrun   Never reads a secret key. Signs with a key generated for this run and verifies
#            against it, so the whole signing path runs without the secret, and nothing a dry
#            run leaves in R2 verifies against the key clients trust.
#
#   --key main  (default) The release key: HELIX_RELEASE_MINISIGN_KEY (the text of the
#               minisign .key file) and HELIX_RELEASE_MINISIGN_PASSWORD (its password, if any);
#               FILE defaults to .github/release-minisign.pub.
#   --key dev   The dev-channel key: HELIX_DEV_MINISIGN_KEY and HELIX_DEV_MINISIGN_PASSWORD;
#               FILE defaults to .github/release-minisign-dev.pub. Clients trust it on the dev
#               channel only, so it refuses, in either mode, any manifest but manifest-dev.json
#               and a release-manifest.json whose --release-channels is exactly `dev`.
#
# Setup of the keys and the secrets: docs/devel/RELEASE_SIGNING.md.

set -euo pipefail

usage() {
    echo "Usage: $0 --mode publish|dryrun [--key main|dev] [--pubkey FILE] [--release-tag TAG --release-channels \"CHANNEL...\"] MANIFEST..." >&2
    exit 2
}

MODE=""
KEY=main
PUBKEY=""
RELEASE_TAG=""
RELEASE_CHANNELS=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode) MODE="${2:-}"; shift 2 ;;
        --key) KEY="${2:-}"; shift 2 ;;
        --pubkey) PUBKEY="${2:-}"; shift 2 ;;
        --release-tag) RELEASE_TAG="${2:-}"; shift 2 ;;
        --release-channels) RELEASE_CHANNELS="${2:-}"; shift 2 ;;
        --) shift; break ;;
        -*) usage ;;
        *) break ;;
    esac
done
[[ "$MODE" == publish || "$MODE" == dryrun ]] || usage
[[ $# -ge 1 ]] || usage
for m in "$@"; do [[ -f "$m" ]] || { echo "::error::no manifest at $m" >&2; exit 2; }; done

# The trusted comment each manifest is signed with, refused before anything is signed.
trusted_comment() {
    local base
    base=$(basename "$1")
    case "$base" in
        manifest-stable.json|manifest-beta.json|manifest-dev.json)
            base=${base#manifest-}
            echo "file:manifest.json channel:${base%.json}"
            ;;
        release-manifest.json)
            local list="" ch
            for ch in $RELEASE_CHANNELS; do
                case "$ch" in
                    stable|beta|dev) list="${list:+$list,}$ch" ;;
                    *) echo "::error::--release-channels names '$ch', not stable, beta or dev" >&2; return 1 ;;
                esac
            done
            if [[ ! "$RELEASE_TAG" =~ ^v[0-9][0-9A-Za-z.-]*$ || -z "$list" ]]; then
                echo "::error::$1 is a release's own manifest: --release-tag vX.Y.Z and --release-channels are required" >&2
                return 1
            fi
            echo "file:release-manifest.json tag:${RELEASE_TAG} channels:${list}"
            ;;
        *)
            echo "::error::$1 is neither manifest-<channel>.json nor release-manifest.json" >&2
            return 1
            ;;
    esac
}
for m in "$@"; do trusted_comment "$m" >/dev/null || exit 2; done

case "$KEY" in
    main)
        SECRET_VAR=HELIX_RELEASE_MINISIGN_KEY
        PASSWORD_VAR=HELIX_RELEASE_MINISIGN_PASSWORD
        PUBKEY="${PUBKEY:-$(dirname "$0")/../.github/release-minisign.pub}"
        ;;
    dev)
        SECRET_VAR=HELIX_DEV_MINISIGN_KEY
        PASSWORD_VAR=HELIX_DEV_MINISIGN_PASSWORD
        PUBKEY="${PUBKEY:-$(dirname "$0")/../.github/release-minisign-dev.pub}"
        for m in "$@"; do
            read -ra release_channels <<< "$RELEASE_CHANNELS"
            if [[ "$(basename "$m")" == release-manifest.json && ${#release_channels[@]} -eq 1 &&
                  "${release_channels[0]}" == dev ]]; then
                continue
            fi
            if [[ "$(basename "$m")" != manifest-dev.json ]]; then
                echo "::error::the dev key signs the dev channel's manifest only, not $m; a release publishing to any other channel signs with the release key" >&2
                exit 1
            fi
        done
        ;;
    *) usage ;;
esac

# The key line of a minisign .pub file: RW plus 54 base64 characters.
is_pubkey_file() {
    [[ -f "$1" ]] && sed -n 2p "$1" | grep -Eq '^RW[A-Za-z0-9+/]{54}$'
}

if [[ "$MODE" == publish ]]; then
    if [[ -z "${!SECRET_VAR:-}" ]]; then
        echo "::error::$SECRET_VAR is not set. A release must publish signed manifests; see docs/devel/RELEASE_SIGNING.md." >&2
        exit 1
    fi
    if ! is_pubkey_file "$PUBKEY"; then
        echo "::error::$PUBKEY does not hold a minisign public key (still the placeholder?). Paste the $KEY key's .pub file there; see docs/devel/RELEASE_SIGNING.md." >&2
        exit 1
    fi
fi

command -v minisign >/dev/null || { echo "::error::minisign is not installed" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
chmod 700 "$work"

password=""
if [[ "$MODE" == publish ]]; then
    seckey="$work/release.key"
    (umask 077; printf '%s\n' "${!SECRET_VAR}" > "$seckey")
    password="${!PASSWORD_VAR:-}"
    verify_with="$PUBKEY"
else
    echo "::notice::Dry run ($KEY key): manifests are signed with a key generated for this run; the release key is never read."
    seckey="$work/dryrun.key"
    verify_with="$work/dryrun.pub"
    minisign -G -W -p "$verify_with" -s "$seckey" >/dev/null
fi

for m in "$@"; do
    rm -f "$m.minisig"
    # The signed comment names the file as published (<channel>/manifest.json), not the
    # local manifest-<channel>.json it is signed from.
    trusted=$(trusted_comment "$m")
    if [[ -n "$password" ]]; then
        printf '%s\n' "$password" | minisign -S -s "$seckey" -m "$m" -x "$m.minisig" -t "$trusted" >/dev/null
    else
        minisign -S -s "$seckey" -m "$m" -x "$m.minisig" -t "$trusted" </dev/null >/dev/null
    fi
    # -H refuses a legacy (not prehashed) signature, as the installer does.
    if ! minisign -V -H -q -p "$verify_with" -m "$m" -x "$m.minisig"; then
        echo "::error::the signature of $m does not verify against $verify_with; the signing key is not the pair of the public key clients trust" >&2
        rm -f "$m.minisig"
        exit 1
    fi
    echo "Signed $m -> $m.minisig"
done
