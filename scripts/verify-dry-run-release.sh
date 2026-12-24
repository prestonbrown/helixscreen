#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# verify-dry-run-release.sh - Check what a release.yml dry run published.
#
# A dry run publishes twice: the would-be GitHub release assets as a workflow
# artifact, and the R2 upload under dry-run/<run_id>/. Given a local copy of
# each, this asserts they agree and that the manifests point only inside the
# dry-run prefix. Every failure is reported before exiting non-zero.

set -euo pipefail

usage() {
    cat <<EOF
Usage: verify-dry-run-release.sh --artifact DIR --r2 DIR --base-url URL
                                 --version VERSION --platforms "P..." --channels "C..."

  --artifact DIR     The downloaded dry-run-release-assets artifact
  --r2 DIR           A local copy of the R2 dry-run/<run_id>/ prefix
  --base-url URL     The public URL of that prefix (\${R2_PUBLIC_URL}/dry-run/<run_id>/)
  --version VERSION  The version the manifests must carry (no leading v)
  --platforms LIST   Platforms whose zip must be present
  --channels LIST    Channels whose manifest must be present
EOF
}

ARTIFACT="" R2="" BASE_URL="" VERSION="" PLATFORMS="" CHANNELS=""
while [ $# -gt 0 ]; do
    case "$1" in
        --artifact)  ARTIFACT="${2:-}"; shift 2 ;;
        --r2)        R2="${2:-}"; shift 2 ;;
        --base-url)  BASE_URL="${2:-}"; shift 2 ;;
        --version)   VERSION="${2:-}"; shift 2 ;;
        --platforms) PLATFORMS="${2:-}"; shift 2 ;;
        --channels)  CHANNELS="${2:-}"; shift 2 ;;
        -h|--help)   usage; exit 0 ;;
        *) echo "error: unknown argument '$1'" >&2; usage >&2; exit 2 ;;
    esac
done
for v in ARTIFACT R2 BASE_URL VERSION PLATFORMS CHANNELS; do
    [ -n "${!v}" ] || { echo "error: --$(echo "$v" | tr 'A-Z_' 'a-z-') is required" >&2; exit 2; }
done

FAILED=0
fail() { echo "FAIL: $*"; FAILED=1; }
ok() { echo "  ok: $*"; }
# expect_file PATH WHAT
expect_file() {
    if [ -f "$1" ]; then ok "$2"; else fail "$2 missing: $1"; fi
}

RELEASE_DIR="$R2/releases/v$VERSION"

# install.sh: every release uploads its own copy, and only one published to stable replaces
# the root copy the one-line installer pipes.
if [ ! -f "$ARTIFACT/install.sh" ]; then
    fail "install.sh missing from the release artifact"
else
    copies="releases/v$VERSION/install.sh"
    case " $CHANNELS " in
        *" stable "*) copies="$copies install.sh" ;;
        *) [ ! -e "$R2/install.sh" ] || fail "root install.sh uploaded by a release that is not published to stable" ;;
    esac
    for f in $copies; do
        if [ ! -f "$R2/$f" ]; then
            fail "$f missing from R2"
        elif ! cmp -s "$ARTIFACT/install.sh" "$R2/$f"; then
            fail "$f differs between the release artifact and R2"
        else
            ok "$f identical to the release artifact's"
        fi
    done
fi

# Per-platform assets, in both places. The one armv7 build ships under the names of
# its two printers.
for p in $PLATFORMS; do
    case "$p" in
        armv7) zips="ad5m cc1" ;;
        *) zips="$p" ;;
    esac
    for zip in $zips; do
        for dir in "$ARTIFACT" "$RELEASE_DIR"; do
            expect_file "$dir/helixscreen-$zip.zip" "$zip zip in $dir"
        done
    done
done

# Releases ship zips, plus the HelixPrint plugin tarball and nothing else.
for dir in "$ARTIFACT" "$RELEASE_DIR"; do
    for f in "$dir"/*.tar.gz; do
        [ "$(basename "$f")" = helix-print-plugin.tar.gz ] && continue
        [ -e "$f" ] && fail "a release ships no tarball: $f"
    done
done

# Manifests: every referenced file lies inside the prefix and hashes as stated
for ch in $CHANNELS; do
    manifest="$R2/$ch/manifest.json"
    if [ ! -f "$manifest" ]; then
        fail "$ch/manifest.json missing from R2"
        continue
    fi
    # Its signing keys are the run's own and gone with it; that the signatures
    # are there, beside their manifest, is what a dry run can check.
    [ -s "$manifest.minisig" ] || fail "$ch/manifest.json.minisig missing from R2"
    [ -s "$manifest.pqsig" ] || fail "$ch/manifest.json.pqsig missing from R2"
    served=$(jq -r '.version // empty' "$manifest")
    [ "$served" = "$VERSION" ] || fail "$ch manifest carries version '$served', expected '$VERSION'"
    # An ESP32 entry also nests its over-the-air images as app and storage.
    refs=$(jq -r '.assets[] | ([.url, .sha256], [.zip_url, .zip_sha256], [.app.url, .app.sha256], [.main.url, .main.sha256], [.storage.url, .storage.sha256]) | select(.[0] != null) | @tsv' "$manifest")
    [ -n "$refs" ] || fail "$ch manifest references no assets"
    while IFS=$'\t' read -r url sha; do
        [ -n "$url" ] || continue
        case "$url" in
            "$BASE_URL"*) ;;
            *) fail "$ch manifest points outside the dry-run prefix: $url"; continue ;;
        esac
        file="$R2/${url#"$BASE_URL"}"
        if [ ! -f "$file" ]; then
            fail "$ch manifest references $url, not present in R2"
        elif [ "$(sha256sum "$file" | cut -d' ' -f1)" != "$sha" ]; then
            fail "$ch manifest sha256 for $url does not match the uploaded file"
        else
            ok "$ch -> ${url#"$BASE_URL"}"
        fi
    done <<<"$refs"
done

if [ "$FAILED" -ne 0 ]; then
    echo "Dry-run verification FAILED"
    exit 1
fi
echo "Dry-run verification passed"
