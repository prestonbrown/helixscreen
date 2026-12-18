#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# install.sh's manifest-signature check (scripts/lib/installer/signature.sh): which verdict each
# situation reaches and what the installer does with it. A present, failing signature refuses
# and tries nothing else. A bundle that pins a verifier also refuses a missing signature, a
# missing manifest or a verifier it cannot find, unless HELIX_ALLOW_UNSIGNED=1; a verifier that
# will not run only warns, as everything but a failing signature does without pins. The
# verifier here is a stub script pinned by its own hash; the last cases run the real
# helix-verify, compiled from the app's sources, against the signing fixtures.

RELEASE_SH="scripts/lib/installer/release.sh"
FIXTURES="tests/fixtures/release_signing"

setup_file() {
    # The real helix-verify for the end-to-end cases, compiled straight from its sources (no
    # make: no test runs make in the tree under test).
    export E2E_VERIFY="$BATS_FILE_TMPDIR/helix-verify"
    local cxx=${CXX:-c++} cc=${CC:-cc} o="$BATS_FILE_TMPDIR"
    command -v "$cxx" >/dev/null 2>&1 && command -v "$cc" >/dev/null 2>&1 || return 0
    "$cc" -O1 -isystem lib/monocypher -c lib/monocypher/monocypher.c -o "$o/m.o" &&
        "$cc" -O1 -isystem lib/monocypher -c lib/monocypher/monocypher-ed25519.c -o "$o/me.o" &&
        "$cxx" -std=c++17 -O1 -Iinclude -isystem lib/monocypher \
            src/helix_verify_main.cpp src/update/helix_verify.cpp \
            src/update/release_signature.cpp src/core/version.cpp \
            "$o/m.o" "$o/me.o" -o "$E2E_VERIFY" ||
        rm -f "$E2E_VERIFY"
}

setup() {
    load helpers
    skip_line_tracking
    export GITHUB_REPO="prestonbrown/helixscreen"
    unset HELIX_RELEASE_PUBKEY HELIX_ALLOW_UNSIGNED
    source "$RELEASE_SH"
    log_info() { echo "INFO: $1" >&2; }
    log_warn() { echo "WARN: $1" >&2; }
    log_error() { echo "ERROR: $1" >&2; }

    TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    INSTALL_DIR="$BATS_TEST_TMPDIR/install"
    R2_BASE_URL="https://r2.test"
    HTTP_BASE_URL="http://dl.test"
    R2_CHANNEL="stable"
    download_platform="pi"
    update_mode=false
    _VERSION_IS_LATEST=false
    CALLS="$BATS_TEST_TMPDIR/calls.log"
    SERVER="$BATS_TEST_TMPDIR/server"
    RAN="$BATS_TEST_TMPDIR/verifier-ran"
    mkdir -p "$SERVER" "$INSTALL_DIR/bin"
    : > "$CALLS"

    # What the server serves: a manifest and a signature on every channel.
    MANIFEST='{"version": "1.0.0", "assets": {"pi": {"url": "u", "sha256": "aaaa"}}}'
    printf '%s\n' "$MANIFEST" > "$SERVER/manifest.json"
    printf 'untrusted comment: x\nRW==\ntrusted comment: y\nRW==\n' > "$SERVER/manifest.json.minisig"

    # The verifier the server hands out, and the pin this installer carries for it. STUB_RC is
    # what it exits with; it leaves $RAN behind when it runs.
    make_stub_verifier "$SERVER/helix-verify"
    PIN=$(_sha256_file "$SERVER/helix-verify")
    _helix_verify_pin() { [ "$1" = pi ] && echo "$PIN"; return 0; }
    export STUB_RC=0 STUB_PREFLIGHT_RC=0 RAN

    check_https_capability() { return 1; }
    fetch_url() { echo "FETCH https $1" >> "$CALLS"; serve "$1"; }
    fetch_url_http() { echo "FETCH http $1" >> "$CALLS"; serve "$1"; }
    download_file() { echo "DOWNLOAD https $1" >> "$CALLS"; serve_file "$1" "$2"; }
    download_file_http() { echo "DOWNLOAD http $1" >> "$CALLS"; serve_file "$1" "$2"; }
    download_file_any_tool() { echo "DOWNLOAD ${1%%://*} $1" >> "$CALLS"; serve_file "$1" "$2"; }
}

make_stub_verifier() {
    # version-compare is the preflight, exiting STUB_PREFLIGHT_RC; a manifest run leaves $RAN.
    printf '#!/bin/sh\nif [ "$1" = version-compare ]; then [ "$STUB_PREFLIGHT_RC" = 0 ] || exit "$STUB_PREFLIGHT_RC"; echo 0; exit 0; fi\n: > "$RAN"\n[ "$STUB_RC" = 1 ] && echo "the signature does not match the manifest" >&2\nexit "$STUB_RC"\n%s\n' \
        "${2:-# stub}" > "$1"
    chmod 755 "$1"
}

serve() {
    case "$1" in
        https://*/manifest.json) [ -f "$SERVER/https-manifest.json" ] && cat "$SERVER/https-manifest.json" && return 0
            [ -f "$SERVER/manifest.json" ] && cat "$SERVER/manifest.json" ;;
        */manifest.json) [ -f "$SERVER/manifest.json" ] && cat "$SERVER/manifest.json" ;;
        */manifest.json.minisig) [ -f "$SERVER/manifest.json.minisig" ] && cat "$SERVER/manifest.json.minisig" ;;
        *) return 1 ;;
    esac
}

serve_file() {
    case "$1" in
        */verify/pi/"$PIN"/helix-verify) [ -f "$SERVER/helix-verify" ] && cp "$SERVER/helix-verify" "$2" ;;
        */manifest.json.minisig) [ -f "$SERVER/manifest.json.minisig" ] && cp "$SERVER/manifest.json.minisig" "$2" ;;
        *) return 1 ;;
    esac
}

@test "a verified signature over plain HTTP is used and said so" {
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    [ -f "$RAN" ]
    _fetch_channel_manifest stable 2>/dev/null
    [ "$_R2_MANIFEST_SIGNATURE" = verified ]
    [ "$_R2_MANIFEST_TRANSPORT" = http ]
    grep -q "DOWNLOAD http http://dl.test/stable/manifest.json.minisig" "$CALLS"
    grep -q "DOWNLOAD http http://dl.test/verify/pi/$PIN/helix-verify" "$CALLS"
}

@test "a head with no -c still reads a served signature, as on the CC1's BusyBox (#2312)" {
    head() {
        case "$1" in -c*)
            echo "head: invalid option -- 'c'" >&2
            return 1
            ;;
        esac
        command head "$@"
    }
    _fetch_channel_manifest stable 2>/dev/null
    [ "$_R2_MANIFEST_SIGNATURE" = verified ]
}

@test "a verified manifest's plain-HTTP hashes are no longer called integrity-only" {
    _try_download_candidate() { : > "$2"; return 0; }
    run download_release v1.0.0 pi
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    lacks "cannot prove the release is genuine" "$output"
}

@test "a refused signature stops the install and tries no other channel" {
    STUB_RC=1
    run _ensure_manifest v9.9.9
    [ "$status" -eq 1 ]
    contains "signature was REFUSED: the signature does not match the manifest" "$output"
    grep -c "manifest.json$" "$CALLS" | grep -qx 1
    run grep -E "/(beta|dev)/" "$CALLS"
    [ "$status" -ne 0 ]
}

@test "a refused signature stops download_release before any archive is fetched" {
    STUB_RC=1
    _try_download_candidate() { echo "CANDIDATE $1" >> "$CALLS"; return 1; }
    run download_release v1.0.0 pi
    [ "$status" -eq 1 ]
    contains "REFUSED" "$output"
    run grep CANDIDATE "$CALLS"
    [ "$status" -ne 0 ]
}

@test "a pinned bundle refuses a channel with no signature, on HTTPS and HTTP" {
    rm "$SERVER/manifest.json.minisig"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "ERROR: Cannot verify the release: could not fetch the stable channel's manifest.json.minisig" "$output"
    [ ! -f "$RAN" ]

    check_https_capability() { return 0; }
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "manifest.json.minisig (not served, or the request failed)" "$output"
}

@test "HELIX_ALLOW_UNSIGNED=1 lets a pinned bundle go on without a signature, warning" {
    rm "$SERVER/manifest.json.minisig"
    HELIX_ALLOW_UNSIGNED=1
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "WARN: Release signature not checked: could not fetch the stable channel's manifest.json.minisig" "$output"
    contains "HELIX_ALLOW_UNSIGNED=1" "$output"
}

@test "a bundle without a pin for this platform only warns about a missing signature" {
    rm "$SERVER/manifest.json.minisig"
    download_platform="x86"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "WARN: Release signature not checked: could not fetch the stable channel's manifest.json.minisig" "$output"
}

@test "an error page in place of the signature reads as missing, never as a tampered signature" {
    # The real download_file_any_tool over a curl that answers 404 with a body, as R2 and the
    # mirror do, and a wget that fails on it; no python, so nothing reaches the network.
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    log_warn() { echo "WARN: $1" >&2; }
    log_error() { echo "ERROR: $1" >&2; }
    fetch_url() { serve "$1"; }
    _has_python() { return 1; }
    # The verifier is found first; the install's own copy needs no download.
    cp "$SERVER/helix-verify" "$INSTALL_DIR/bin/helix-verify"
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/curl" <<'SH'
#!/bin/sh
[ "$1" = --version ] && { echo "curl 8.5.0"; exit 0; }
out="" fail=no
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out=$2; shift ;;
        -f*) fail=yes ;;
    esac
    shift
done
[ "$fail" = yes ] && exit 22
echo '<html><body>404 Not Found</body></html>' > "$out"
SH
    printf '#!/bin/sh\nexit 8\n' > "$BATS_TEST_TMPDIR/bin/wget"
    chmod 755 "$BATS_TEST_TMPDIR/bin/curl" "$BATS_TEST_TMPDIR/bin/wget"
    PATH="$BATS_TEST_TMPDIR/bin:$PATH"
    _REAL_CURL=""
    check_https_capability() { return 0; }
    HELIX_ALLOW_UNSIGNED=1
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "manifest.json.minisig (not served, or the request failed)" "$output"
    lacks "REFUSED" "$output"
    [ ! -f "$RAN" ]
}

@test "a signature HTTPS cannot fetch comes from the plain-HTTP mirror (#2312)" {
    # The manifest came over HTTPS, but nothing here can download a file over HTTPS.
    check_https_capability() { return 0; }
    download_file_any_tool() {
        echo "DOWNLOAD ${1%%://*} $1" >> "$CALLS"
        case "$1" in https://*) return 1 ;; esac
        serve_file "$1" "$2"
    }
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    lacks "Cannot verify the release" "$output"
    grep -q "DOWNLOAD http http://dl.test/stable/manifest.json.minisig" "$CALLS"
}

@test "a bad signature from the plain-HTTP mirror is refused, never missing or verified (#2312)" {
    # HTTPS fetches nothing; the mirror serves a signature that does not verify.
    check_https_capability() { return 0; }
    download_file_any_tool() {
        echo "DOWNLOAD ${1%%://*} $1" >> "$CALLS"
        case "$1" in https://*) return 1 ;; esac
        serve_file "$1" "$2"
    }
    STUB_RC=1
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "signature was REFUSED: the signature does not match the manifest" "$output"
    lacks "Cannot verify the release" "$output"
    lacks "Release signature verified" "$output"
    [ -f "$RAN" ]
    grep -q "DOWNLOAD http http://dl.test/stable/manifest.json.minisig" "$CALLS"
}

@test "a signature curl cannot fetch over HTTPS comes through wget (#2312)" {
    # curl fails every HTTPS request (a TLS failure, exit 60) and the plain-HTTP mirror is
    # unreachable, while wget reaches HTTPS: the manifest's own fetch already falls through
    # to wget, so the signature's must too.
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    log_info() { echo "INFO: $1" >&2; }
    log_warn() { echo "WARN: $1" >&2; }
    log_error() { echo "ERROR: $1" >&2; }
    fetch_url() { serve "$1"; }
    fetch_url_http() { return 1; }
    check_https_capability() { return 0; }
    _has_python() { return 1; }
    mkdir -p "$BATS_TEST_TMPDIR/bin"
    cat > "$BATS_TEST_TMPDIR/bin/curl" <<'SH'
#!/bin/sh
[ "$1" = --version ] && { echo "curl 8.5.0"; exit 0; }
echo "curl $*" >> "$CALLS"
exit 60
SH
    cat > "$BATS_TEST_TMPDIR/bin/wget" <<'SH'
#!/bin/sh
out=""
while [ $# -gt 0 ]; do
    case "$1" in -O) out=$2; shift ;; esac
    url=$1
    shift
done
echo "wget $url" >> "$CALLS"
case "$url" in
    https://*/manifest.json.minisig) cp "$SERVER/manifest.json.minisig" "$out" ;;
    https://*/helix-verify) cp "$SERVER/helix-verify" "$out" ;;
    *) exit 4 ;;
esac
SH
    chmod 755 "$BATS_TEST_TMPDIR/bin/curl" "$BATS_TEST_TMPDIR/bin/wget"
    PATH="$BATS_TEST_TMPDIR/bin:$PATH"
    export CALLS SERVER
    _REAL_CURL=""
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    lacks "Cannot verify the release" "$output"
    grep -q "wget https://r2.test/stable/manifest.json.minisig" "$CALLS"
}

@test "no pin for this platform warns and runs nothing" {
    download_platform="x86"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "WARN: Release signature not checked: this installer pins no signature verifier for 'x86'" "$output"
    [ ! -f "$RAN" ]
}

@test "an empty pin table (a bundle made without pins) behaves as unverifiable" {
    unset -f _helix_verify_pin
    unset _HELIX_SIGNATURE_SOURCED
    source scripts/lib/installer/signature.sh
    log_warn() { echo "WARN: $1" >&2; }
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "pins no signature verifier for 'pi'" "$output"
}

@test "a downloaded verifier that fails its pin is never executed, and the install stops" {
    make_stub_verifier "$SERVER/helix-verify" "# a different build"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "Discarded a downloaded helix-verify" "$output"
    contains "ERROR: Cannot verify the release: no helix-verify matching this installer's pin could be found" "$output"
    [ ! -f "$RAN" ]
    [ ! -e "$TMP_DIR/helix-verify" ]
}

@test "no verifier to download stops a pinned install; HELIX_ALLOW_UNSIGNED=1 warns instead" {
    rm "$SERVER/helix-verify"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "no helix-verify matching this installer's pin could be found" "$output"

    HELIX_ALLOW_UNSIGNED=1
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "WARN: Release signature not checked: no helix-verify matching" "$output"
}

@test "a verifier that will not run (noexec temp dir) warns" {
    STUB_PREFLIGHT_RC=126
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "WARN: Release signature not checked: helix-verify at $TMP_DIR/helix-verify could not run (exit 126)" "$output"
    [ ! -f "$RAN" ]
}

@test "once the preflight passes, a verifier that crashes on the manifest refuses it" {
    STUB_RC=139
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "REFUSED: helix-verify failed on this release list (exit 139)" "$output"
    STUB_RC=2
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "REFUSED: helix-verify failed on this release list (exit 2)" "$output"
}

@test "a release list over 4 MiB is refused before it is written or checked" {
    head -c 4194400 /dev/zero | tr '\0' ' ' > "$SERVER/pad"
    printf '{"version": "1.0.0", "pad": "%s"}\n' "$(cat "$SERVER/pad")" > "$SERVER/manifest.json"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "REFUSED: the release list is larger than 4194304 bytes" "$output"
    [ ! -f "$RAN" ]
}

@test "a release list that cannot be written to TMP_DIR is refused, not waved through" {
    mkdir -p "$TMP_DIR/manifest-stable.json"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "REFUSED: the release list could not be written" "$output"
    [ ! -f "$RAN" ]
}

@test "an error page in place of the manifest falls through to the next transport" {
    check_https_capability() { return 0; }
    printf '<html>503 Service Unavailable</html>\n' > "$SERVER/https-manifest.json"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    _fetch_channel_manifest stable 2>/dev/null
    [ "$_R2_MANIFEST_TRANSPORT" = http ]
}

@test "--version tries the next channel past one that serves no manifest" {
    serve() {
        case "$1" in
            */stable/manifest.json) echo '<html>404</html>' ;;
            */beta/manifest.json) cat "$SERVER/manifest.json" ;;
            */manifest.json.minisig) cat "$SERVER/manifest.json.minisig" ;;
            *) return 1 ;;
        esac
    }
    serve_file() {
        case "$1" in
            */verify/pi/"$PIN"/helix-verify) cp "$SERVER/helix-verify" "$2" ;;
            */manifest.json.minisig) cp "$SERVER/manifest.json.minisig" "$2" ;;
            *) return 1 ;;
        esac
    }
    run _ensure_manifest v1.0.0
    [ "$status" -eq 0 ]
    contains "Release signature verified (beta release list)" "$output"
}

@test "a pinned bundle refuses an unhashed plain-HTTP archive; only HELIX_ALLOW_UNSIGNED lifts it" {
    printf 'x' > "$BATS_TEST_TMPDIR/a.zip"
    HELIX_ALLOW_UNVERIFIED_HTTP=1
    run _verify_archive_hash "$BATS_TEST_TMPDIR/a.zip" "" http
    [ "$status" -eq 1 ]
    HELIX_ALLOW_UNSIGNED=1
    run _verify_archive_hash "$BATS_TEST_TMPDIR/a.zip" "" http
    [ "$status" -eq 0 ]
    unset HELIX_ALLOW_UNSIGNED
    run _verify_archive_hash "$BATS_TEST_TMPDIR/a.zip" "" https
    [ "$status" -eq 0 ]
    contains "No signed hash for a.zip" "$output"

    download_platform="x86"
    run _verify_archive_hash "$BATS_TEST_TMPDIR/a.zip" "" http
    [ "$status" -eq 0 ]
}

@test "the release is judged after the confirm point and before anything changes the printer" {
    STUB_RC=1
    run verify_release_before_changes v1.0.0 pi
    [ "$status" -eq 1 ]
    contains "REFUSED" "$output"

    local_tarball="$BATS_TEST_TMPDIR/x.zip"
    run verify_release_before_changes v1.0.0 pi
    [ "$status" -eq 0 ]
    unset local_tarball

    # apply_install calls it before its first change to the machine.
    run awk '/^apply_install\(\)/,/^}/' scripts/lib/installer/main.sh
    v=$(printf '%s\n' "$output" | grep -n 'verify_release_before_changes' | cut -d: -f1)
    for step in cleanup_ad5m_gcodes_root record_payload_root_if_payload install_libraries_step \
        download_step apply_desktop_install; do
        s=$(printf '%s\n' "$output" | grep -n "^ *$step" | head -1 | cut -d: -f1)
        [ -n "$v" ] && [ -n "$s" ] && [ "$v" -lt "$s" ] || fail "$step runs before verify_release_before_changes"
    done
}

@test "download_release reuses the list judged before the changes, fetching it once" {
    STUB_RC=0
    verify_release_before_changes v1.0.0 pi 2>/dev/null
    _try_download_candidate() { : > "$2"; return 0; }
    download_release v1.0.0 pi 2>/dev/null
    [ "$(grep -c 'stable/manifest.json$' "$CALLS")" -eq 1 ]
}

@test "latest with no manifest at all stops a pinned install, and --version does not" {
    rm "$SERVER/manifest.json" "$SERVER/manifest.json.minisig"
    _VERSION_IS_LATEST=true
    run _release_candidates v1.0.0 pi
    [ "$status" -eq 1 ]
    contains "ERROR: Cannot verify the release: no signed release list covers v1.0.0" "$output"

    _VERSION_IS_LATEST=false
    run _release_candidates v1.0.0 pi
    [ "$status" -eq 0 ]
}

@test "latest that the verified manifest does not list (a GitHub-fallback version) is refused" {
    _VERSION_IS_LATEST=true
    run _release_candidates v1.0.1 pi
    [ "$status" -eq 1 ]
    contains "no signed release list covers v1.0.1" "$output"
    contains "Release signature verified" "$output"

    run _release_candidates v1.0.0 pi
    [ "$status" -eq 0 ]
}

@test "a bundle without pins keeps installing latest from no manifest, as before" {
    rm "$SERVER/manifest.json" "$SERVER/manifest.json.minisig"
    download_platform="x86"
    _VERSION_IS_LATEST=true
    run _release_candidates v1.0.0 x86
    [ "$status" -eq 0 ]
}

@test "the install's own helix-verify is used when it matches its pin" {
    cp "$SERVER/helix-verify" "$INSTALL_DIR/bin/helix-verify"
    rm "$SERVER/helix-verify"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    run grep "DOWNLOAD.*/helix-verify" "$CALLS"
    [ "$status" -ne 0 ]
}

@test "the install's own helix-verify is ignored, unrun, when it does not match" {
    make_stub_verifier "$INSTALL_DIR/bin/helix-verify" "# tampered"
    sed -i 's|: > "\$RAN"|: > "$RAN.local"|' "$INSTALL_DIR/bin/helix-verify"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Ignoring $INSTALL_DIR/bin/helix-verify" "$output"
    contains "Release signature verified" "$output"
    [ ! -f "$RAN.local" ]
    grep -q "DOWNLOAD http .*/verify/pi/.*/helix-verify" "$CALLS"
}

@test "over HTTPS the signature and verifier come from R2 first" {
    check_https_capability() { return 0; }
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    grep -q "DOWNLOAD https https://r2.test/stable/manifest.json.minisig" "$CALLS"
    grep -q "DOWNLOAD https https://r2.test/verify/pi/$PIN/helix-verify" "$CALLS"
}

@test "boards that share a release build share its pin" {
    _helix_verify_pin() { echo "pin-for-$1"; }
    for p in k1 ad5x; do download_platform=$p; [ "$(_helix_verify_platform)" = mips ]; done
    for p in ad5m cc1; do download_platform=$p; [ "$(_helix_verify_platform)" = armv7 ]; done
    download_platform=pi32
    [ "$(_helix_verify_platform)" = pi32 ]
}

# --- the real helix-verify, against manifests signed with a throwaway key ---

use_real_verifier() {
    [ -x "$E2E_VERIFY" ] || skip "no host C/C++ compiler to build helix-verify"
    cp "$E2E_VERIFY" "$SERVER/helix-verify"
    PIN=$(_sha256_file "$SERVER/helix-verify")
    cp "$FIXTURES/manifest.json" "$SERVER/manifest.json"
    cp "$FIXTURES/good.minisig" "$SERVER/manifest.json.minisig"
    HELIX_RELEASE_PUBKEY=$(sed -n 2p "$FIXTURES/test.pub")
    export HELIX_RELEASE_PUBKEY
}

@test "end to end: the real helix-verify accepts a good signature through HELIX_RELEASE_PUBKEY" {
    use_real_verifier
    run _fetch_channel_manifest dev
    [ "$status" -eq 0 ]
    contains "Release signature verified (dev release list)" "$output"
    contains "WARN: HELIX_RELEASE_PUBKEY is set: trusting that key instead of the release keys" "$output"
}

@test "end to end: an --update to latest stops, successfully, when the installed release is newer" {
    use_real_verifier
    R2_CHANNEL=dev
    update_mode=true
    _VERSION_IS_LATEST=true
    printf '{"version": "v100.0.0"}\n' > "$INSTALL_DIR/release_info.json"
    run _release_candidates v99.0.0 pi
    [ "$status" -eq 0 ]
    contains "HelixScreen v100.0.0 is already newer than the dev channel's latest (99.0.0); nothing to do." "$output"

    printf '{"version": "v98.5.0-beta.1"}\n' > "$INSTALL_DIR/release_info.json"
    run _release_candidates v99.0.0 pi
    [ "$status" -eq 0 ]

    # Going back on purpose: --version names the release.
    printf '{"version": "v100.0.0"}\n' > "$INSTALL_DIR/release_info.json"
    _VERSION_IS_LATEST=false
    run _release_candidates v99.0.0 pi
    [ "$status" -eq 0 ]
}

@test "end to end: one changed byte in the manifest is refused" {
    use_real_verifier
    sed -i 's/"tag"/"tAg"/' "$SERVER/manifest.json"
    ! cmp -s "$SERVER/manifest.json" "$FIXTURES/manifest.json"
    run _fetch_channel_manifest dev
    [ "$status" -eq 1 ]
    contains "REFUSED: the signature does not match the manifest" "$output"
}

@test "end to end: the compiled-in keys refuse a throwaway key's signature" {
    use_real_verifier
    unset HELIX_RELEASE_PUBKEY
    run _fetch_channel_manifest dev
    [ "$status" -eq 1 ]
    contains "REFUSED: signed with a key this channel does not trust" "$output"
}

@test "probe_release writes nothing and judges no signature; download_release then verifies" {
    _url_probe() { echo found; }
    _VERSION_IS_LATEST=true
    probe_release v1.0.0 pi 2>/dev/null
    [ ! -e "$TMP_DIR" ]
    run grep DOWNLOAD "$CALLS"
    [ "$status" -ne 0 ]
    [ -z "$_R2_MANIFEST" ]

    _try_download_candidate() { : > "$2"; return 0; }
    run download_release v1.0.0 pi
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
}

@test "a minisign-shaped signature over 1 KiB is refused" {
    { printf 'untrusted comment: x\nRW==\ntrusted comment: '; head -c 2000 /dev/zero | tr '\0' a; printf '\nRW==\n'; } \
        > "$SERVER/manifest.json.minisig"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "REFUSED: the stable channel's manifest.json.minisig is" "$output"
    contains "larger than any signature" "$output"
    [ ! -f "$RAN" ]
}

@test "the verifier's preflight runs before any signature is fetched" {
    STUB_PREFLIGHT_RC=126
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "could not run (exit 126)" "$output"
    run grep "manifest.json.minisig" "$CALLS"
    [ "$status" -ne 0 ]
}

# --- a wget that saves the error page for a 404 and exits 0, as the K2's python stand-in does ---

use_k2_wget() {
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    log_info() { echo "INFO: $1" >&2; }
    log_warn() { echo "WARN: $1" >&2; }
    log_error() { echo "ERROR: $1" >&2; }
    check_https_capability() { return 1; }
    _REAL_CURL=no
    export WGET_OK="$1" SERVER CALLS
    mkdir -p "$BATS_TEST_TMPDIR/k2bin"
    cat > "$BATS_TEST_TMPDIR/k2bin/wget" <<'SH'
#!/bin/sh
out=-
url=""
while [ $# -gt 0 ]; do
    case "$1" in
        -O) out=$2; shift ;;
        -qO-) out=- ;;
        -U | --timeout) shift ;;
        -*) ;;
        *) url=$1 ;;
    esac
    shift
done
echo "WGET $url" >> "$CALLS"
body='{"error":"Not found"}'
case " $WGET_OK " in
    *" ${url##*/} "*) body=$(cat "$SERVER/${url##*/}") ;;
esac
if [ "$out" = - ]; then printf '%s\n' "$body"; else printf '%s\n' "$body" > "$out"; fi
exit 0
SH
    chmod 755 "$BATS_TEST_TMPDIR/k2bin/wget"
    PATH="$BATS_TEST_TMPDIR/k2bin:$PATH"
}

@test "K2 wget: a 404 body for the signature reads as missing, never as a tampered signature" {
    use_k2_wget "manifest.json"
    cp "$SERVER/helix-verify" "$INSTALL_DIR/bin/helix-verify"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "Cannot verify the release: could not fetch the stable channel's manifest.json.minisig" "$output"
    lacks "REFUSED" "$output"
    [ ! -f "$RAN" ]
}

@test "K2 wget: a 404 body for the verifier fails its pin and is never run" {
    use_k2_wget "manifest.json manifest.json.minisig"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "Discarded a downloaded helix-verify that does not match its pin" "$output"
    contains "no helix-verify matching this installer's pin could be found" "$output"
    [ ! -f "$RAN" ]
}

@test "K2 wget: a 404 body for the manifest is no manifest at all" {
    use_k2_wget "manifest.json.minisig"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    lacks "Release signature" "$output"
    # Nothing was judged: no signature or verifier was even asked for.
    grep -q "WGET http://dl.test/stable/manifest.json$" "$CALLS"
    run grep -E "minisig|helix-verify" "$CALLS"
    [ "$status" -ne 0 ]
}
