#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# sign-release-manifest.sh --mode publish|dryrun [--pubkey FILE] [--pq-pubkey FILE] MANIFEST...
#
# Signs each channel manifest with minisign (prehashed) into MANIFEST.minisig, and with ML-DSA-87
# and SLH-DSA-SHAKE-128f into MANIFEST.pqsig (scripts/lib/pq_sign.sh), and checks every signature
# before anything is uploaded. Clients that check them refuse a manifest unless all three verify
# against the keys compiled into them.
#
#   publish  Signs with the release keys from the environment: HELIX_RELEASE_MINISIGN_KEY (the
#            text of the minisign .key file; its password, if it has one, in
#            HELIX_RELEASE_MINISIGN_PASSWORD), HELIX_RELEASE_MLDSA_KEY and
#            HELIX_RELEASE_SLHDSA_KEY (the PEM text of the post-quantum private keys). It
#            verifies against FILE and the --pq-pubkey file (default .github/release-pq.pub),
#            the public keys the clients compile in. A missing secret, a placeholder public key
#            file or a secret that is not its pair fails: a release never publishes an
#            unsigned manifest.
#   dryrun   Never reads the release keys. Signs with keys generated for this run and verifies
#            against them, so the whole signing path runs without the secrets, and nothing a
#            dry run leaves in R2 verifies against the keys clients trust.
#
# Setup of the key and the secrets: docs/devel/RELEASE_PROCESS.md § "Signed channel manifests".

set -euo pipefail

usage() { echo "Usage: $0 --mode publish|dryrun [--pubkey FILE] [--pq-pubkey FILE] MANIFEST..." >&2; exit 2; }

MODE=""
PUBKEY="$(dirname "$0")/../.github/release-minisign.pub"
PQ_PUBKEY="$(dirname "$0")/../.github/release-pq.pub"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode) MODE="${2:-}"; shift 2 ;;
        --pubkey) PUBKEY="${2:-}"; shift 2 ;;
        --pq-pubkey) PQ_PUBKEY="${2:-}"; shift 2 ;;
        --) shift; break ;;
        -*) usage ;;
        *) break ;;
    esac
done
[[ "$MODE" == publish || "$MODE" == dryrun ]] || usage
[[ $# -ge 1 ]] || usage
for m in "$@"; do [[ -f "$m" ]] || { echo "::error::no manifest at $m" >&2; exit 2; }; done

# The key line of a minisign .pub file: RW plus 54 base64 characters.
is_pubkey_file() {
    [[ -f "$1" ]] && sed -n 2p "$1" | grep -Eq '^RW[A-Za-z0-9+/]{54}$'
}

if [[ "$MODE" == publish ]]; then
    if [[ -z "${HELIX_RELEASE_MINISIGN_KEY:-}" ]]; then
        echo "::error::HELIX_RELEASE_MINISIGN_KEY is not set. A release must publish signed manifests; see docs/devel/RELEASE_PROCESS.md (Signed channel manifests)." >&2
        exit 1
    fi
    if ! is_pubkey_file "$PUBKEY"; then
        echo "::error::$PUBKEY does not hold a minisign public key (still the placeholder?). Paste the release key's .pub file there; see docs/devel/RELEASE_PROCESS.md (Signed channel manifests)." >&2
        exit 1
    fi
    for var in HELIX_RELEASE_MLDSA_KEY HELIX_RELEASE_SLHDSA_KEY; do
        if [[ -z "${!var:-}" ]]; then
            echo "::error::$var is not set. A release must publish post-quantum signatures; see docs/devel/RELEASE_SIGNING.md." >&2
            exit 1
        fi
    done
    if [[ ! -f "$PQ_PUBKEY" ]] || grep -q '^untrusted comment: placeholder' "$PQ_PUBKEY"; then
        echo "::error::$PQ_PUBKEY does not hold the post-quantum public keys (still the placeholder?). Commit the output of scripts/gen-pq-release-keys.sh from main; see docs/devel/RELEASE_SIGNING.md." >&2
        exit 1
    fi
fi

command -v minisign >/dev/null || { echo "::error::minisign is not installed" >&2; exit 1; }
# shellcheck source=lib/pq_sign.sh
source "$(dirname "$0")/lib/pq_sign.sh"
pq_require_openssl || exit 1

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
chmod 700 "$work"

password=""
if [[ "$MODE" == publish ]]; then
    seckey="$work/release.key"
    (umask 077; printf '%s\n' "$HELIX_RELEASE_MINISIGN_KEY" > "$seckey")
    password="${HELIX_RELEASE_MINISIGN_PASSWORD:-}"
    verify_with="$PUBKEY"
    mldsa="$work/mldsa.pem"
    slhdsa="$work/slhdsa.pem"
    (umask 077; printf '%s\n' "$HELIX_RELEASE_MLDSA_KEY" > "$mldsa"; printf '%s\n' "$HELIX_RELEASE_SLHDSA_KEY" > "$slhdsa")
    if ! pq_keys_hold "$PQ_PUBKEY" "$mldsa" "$slhdsa"; then
        echo "::error::HELIX_RELEASE_MLDSA_KEY and HELIX_RELEASE_SLHDSA_KEY are not the pairs of the keys in $PQ_PUBKEY, which clients trust" >&2
        exit 1
    fi
else
    echo "::notice::Dry run: manifests are signed with keys generated for this run; the release keys are never read."
    seckey="$work/dryrun.key"
    verify_with="$work/dryrun.pub"
    minisign -G -W -p "$verify_with" -s "$seckey" >/dev/null
    mldsa="$work/mldsa.pem"
    slhdsa="$work/slhdsa.pem"
    pq_generate M8 "$mldsa" && pq_generate S1 "$slhdsa" ||
        { echo "::error::could not generate the dry run's post-quantum keys" >&2; exit 1; }
fi

for m in "$@"; do
    rm -f "$m.minisig" "$m.pqsig"
    # The signed comment names the file as published (<channel>/manifest.json), not the
    # local manifest-<channel>.json it is signed from.
    channel=$(basename "$m" .json)
    trusted="file:manifest.json channel:${channel#manifest-}"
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
    # pq_sign verifies each signature it writes against the key that made it, and in publish
    # mode the keys were checked against the --pq-pubkey file above.
    if ! pq_sign "$m" "$trusted" "$mldsa" "$slhdsa" "$m.pqsig"; then
        rm -f "$m.minisig" "$m.pqsig"
        exit 1
    fi
    echo "Signed $m -> $m.minisig, $m.pqsig"
done
