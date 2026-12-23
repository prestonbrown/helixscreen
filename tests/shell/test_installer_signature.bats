#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

RELEASE_SH="scripts/lib/installer/release.sh"
FIXTURES="tests/fixtures/release_signing"

setup_file() {
    # The real helix-verify for the end-to-end cases, compiled straight from its sources (no
    # make: no test runs make in the tree under test).
    export E2E_VERIFY="$BATS_FILE_TMPDIR/helix-verify"
    local cxx=${CXX:-c++} cc=${CC:-cc} o="$BATS_FILE_TMPDIR"
    command -v "$cxx" >/dev/null 2>&1 && command -v "$cc" >/dev/null 2>&1 || return 0
    local pq=(-DMLD_CONFIG_FILE='"mldsa-native/helix_mldsa_config.h"' -isystem lib) objs=() src
    "$cc" -O1 -isystem lib/monocypher -c lib/monocypher/monocypher.c -o "$o/m.o" &&
        "$cc" -O1 -isystem lib/monocypher -c lib/monocypher/monocypher-ed25519.c -o "$o/me.o" ||
        { rm -f "$E2E_VERIFY"; return 0; }
    for src in lib/mldsa-native/mldsa/mldsa_native.c lib/slhdsa-c/slh_dsa.c lib/slhdsa-c/slh_shake.c \
        lib/slhdsa-c/sha3_api.c lib/slhdsa-c/sha3_f1600.c; do
        objs+=("$o/$(basename "$src" .c).o")
        "$cc" -O1 "${pq[@]}" -c "$src" -o "${objs[-1]}" || { rm -f "$E2E_VERIFY"; return 0; }
    done
    "$cxx" -std=c++17 -O1 -Iinclude -isystem lib/monocypher "${pq[@]}" \
        src/helix_verify_main.cpp src/update/helix_verify.cpp \
        src/update/release_signature.cpp src/core/version.cpp \
        "$o/m.o" "$o/me.o" "${objs[@]}" -o "$E2E_VERIFY" ||
        rm -f "$E2E_VERIFY"
}

setup() {
    load helpers
    skip_line_tracking
    export GITHUB_REPO="prestonbrown/helixscreen"
    unset HELIX_RELEASE_PUBKEY HELIX_RELEASE_PQ_PUBKEYS HELIX_ALLOW_UNSIGNED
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

    # What the server serves: a manifest and both signature files on every channel.
    MANIFEST='{"version": "1.0.0", "assets": {"pi": {"url": "u", "sha256": "aaaa"}}}'
    printf '%s\n' "$MANIFEST" > "$SERVER/manifest.json"
    write_signatures

    # The verifier the server hands out, and the pin this installer carries for it. STUB_RC is
    # what it exits with; it leaves $RAN behind when it runs.
    make_stub_verifier "$SERVER/helix-verify"
    cp "$SERVER/helix-verify" "$BATS_TEST_TMPDIR/verifier.keep"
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

write_signatures() {
    printf 'untrusted comment: x\nRW==\ntrusted comment: y\nRW==\n' > "$SERVER/manifest.json.minisig"
    printf 'untrusted comment: x\ntrusted comment: y\nTTg=\nUzE=\n' > "$SERVER/manifest.json.pqsig"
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
        */manifest.json.minisig|*/manifest.json.pqsig) [ -f "$SERVER/${1##*/}" ] && cat "$SERVER/${1##*/}" ;;
        *) return 1 ;;
    esac
}

serve_file() {
    case "$1" in
        */verify/pi/"$PIN"/helix-verify) [ -f "$SERVER/helix-verify" ] && cp "$SERVER/helix-verify" "$2" ;;
        */manifest.json.minisig|*/manifest.json.pqsig) [ -f "$SERVER/${1##*/}" ] && cp "$SERVER/${1##*/}" "$2" ;;
        *) return 1 ;;
    esac
}

@test "a verified signature is used, from R2 over HTTPS and from the mirror over plain HTTP" {
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    [ -f "$RAN" ]
    _fetch_channel_manifest stable 2>/dev/null
    [ "$_R2_MANIFEST_SIGNATURE" = verified ]
    [ "$_R2_MANIFEST_TRANSPORT" = http ]
    grep -q "DOWNLOAD http http://dl.test/stable/manifest.json.minisig" "$CALLS"
    grep -q "DOWNLOAD http http://dl.test/verify/pi/$PIN/helix-verify" "$CALLS"

    check_https_capability() { return 0; }
    : > "$CALLS"
    rm -rf "$TMP_DIR"
    _R2_MANIFEST=""
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    grep -q "DOWNLOAD https https://r2.test/stable/manifest.json.minisig" "$CALLS"
    grep -q "DOWNLOAD https https://r2.test/verify/pi/$PIN/helix-verify" "$CALLS"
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

@test "a refused signature tries no other channel and fetches no archive" {
    STUB_RC=1
    run _ensure_manifest v9.9.9
    [ "$status" -eq 1 ]
    contains "signature was REFUSED: the signature does not match the manifest" "$output"
    [ "$(grep -c "manifest.json$" "$CALLS")" = 1 ]
    lacks "/beta/" "$(cat "$CALLS")"
    lacks "/dev/" "$(cat "$CALLS")"
    _try_download_candidate() { echo "CANDIDATE $1" >> "$CALLS"; return 1; }
    run download_release v1.0.0 pi
    [ "$status" -eq 1 ]
    contains "REFUSED" "$output"
    lacks CANDIDATE "$(cat "$CALLS")"
}

@test "a missing signature, verifier or pin: refused when pinned, warned when unsigned is allowed" {
    local missing https platform allow want says
    while IFS='|' read -r missing https platform allow want says; do
        ( case "$missing" in
              signature) rm "$SERVER/manifest.json.minisig" ;;
              pqsig) rm "$SERVER/manifest.json.pqsig" ;;
              verifier) rm "$SERVER/helix-verify" ;;
              pins) unset -f _helix_verify_pin; unset _HELIX_SIGNATURE_SOURCED
                  source scripts/lib/installer/signature.sh
                  log_warn() { echo "WARN: $1" >&2; } ;;
          esac
          check_https_capability() { return "$https"; }
          download_platform="$platform" HELIX_ALLOW_UNSIGNED="$allow"
          run _fetch_channel_manifest stable
          [ "$status" -eq "$want" ] && [[ "$output" == *"$says"* ]] && { [ "$missing" = - ] || [ ! -f "$RAN" ]; } ||
              { echo "$missing https=$https $platform allow=$allow: $status $output"; exit 1; } ) || return 1
        cp "$BATS_TEST_TMPDIR/verifier.keep" "$SERVER/helix-verify"
        write_signatures
    done <<'EOF'
signature|1|pi||1|ERROR: Cannot verify the release: could not fetch the stable channel's manifest.json.minisig
pqsig|1|pi||1|ERROR: Cannot verify the release: could not fetch the stable channel's manifest.json.pqsig
pqsig|1|pi|1|0|WARN: Release signature not checked: could not fetch the stable channel's manifest.json.pqsig
signature|0|pi||1|manifest.json.minisig (not served, or the request failed)
signature|1|pi|1|0|WARN: Release signature not checked: could not fetch the stable channel's manifest.json.minisig
signature|1|x86||0|WARN: Release signature not checked: could not fetch the stable channel's manifest.json.minisig
-|1|x86||0|WARN: Release signature not checked: this installer pins no signature verifier for 'x86'
pins|1|pi||0|pins no signature verifier for 'pi'
verifier|1|pi||1|no helix-verify matching this installer's pin could be found
verifier|1|pi|1|0|WARN: Release signature not checked: no helix-verify matching
EOF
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

@test "a signature HTTPS cannot fetch comes from the plain-HTTP mirror, good or refused (#2312)" {
    # The manifest came over HTTPS, but nothing here can download a file over HTTPS.
    check_https_capability() { return 0; }
    download_file_any_tool() {
        echo "DOWNLOAD ${1%%://*} $1" >> "$CALLS"
        case "$1" in https://*) return 1 ;; esac
        serve_file "$1" "$2"
    }
    local rc want says
    while IFS='|' read -r rc want says; do
        STUB_RC="$rc"
        : > "$CALLS"
        rm -f "$RAN"
        run _fetch_channel_manifest stable
        [ "$status" -eq "$want" ] || fail "verifier rc=$rc: status $status: $output"
        contains "$says" "$output"
        lacks "Cannot verify the release" "$output"
        [ "$want" = 0 ] || lacks "Release signature verified" "$output"
        [ -f "$RAN" ]
        grep -q "DOWNLOAD http http://dl.test/stable/manifest.json.minisig" "$CALLS"
    done <<'EOF'
0|0|Release signature verified
1|1|signature was REFUSED: the signature does not match the manifest
EOF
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
    https://*/manifest.json.minisig|https://*/manifest.json.pqsig) cp "$SERVER/${url##*/}" "$out" ;;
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

@test "a downloaded verifier that fails its pin is never executed, and the install stops" {
    make_stub_verifier "$SERVER/helix-verify" "# a different build"
    run _fetch_channel_manifest stable
    [ "$status" -eq 1 ]
    contains "Discarded a downloaded helix-verify" "$output"
    contains "ERROR: Cannot verify the release: no helix-verify matching this installer's pin could be found" "$output"
    [ ! -f "$RAN" ]
    [ ! -e "$TMP_DIR/helix-verify" ]
}

@test "a verifier that will not run (noexec temp dir) warns before any signature is fetched" {
    STUB_PREFLIGHT_RC=126
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "WARN: Release signature not checked: helix-verify at $TMP_DIR/helix-verify could not run (exit 126)" "$output"
    [ ! -f "$RAN" ]
    lacks "manifest.json.minisig" "$(cat "$CALLS")"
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

@test "an oversized list or signature, or an unwritable list, is refused" {
    refused_saying() {
        run _fetch_channel_manifest stable
        [ "$status" -eq 1 ] || fail "$1: status $status: $output"
        contains "REFUSED: $1" "$output"
        [ ! -f "$RAN" ]
    }
    cp "$SERVER/manifest.json" "$BATS_TEST_TMPDIR/manifest.keep"
    { printf '{"version": "1.0.0", "pad": "'; head -c 4194400 /dev/zero | tr '\0' ' '; printf '"}\n'; } \
        > "$SERVER/manifest.json"
    refused_saying "the release list is larger than 4194304 bytes"

    cp "$BATS_TEST_TMPDIR/manifest.keep" "$SERVER/manifest.json"
    mkdir -p "$TMP_DIR/manifest-stable.json"
    refused_saying "the release list could not be written"

    rmdir "$TMP_DIR/manifest-stable.json"
    { printf 'untrusted comment: x\nRW==\ntrusted comment: '; head -c 2000 /dev/zero | tr '\0' a; printf '\nRW==\n'; } \
        > "$SERVER/manifest.json.minisig"
    refused_saying "the stable channel's manifest.json.minisig is"
    contains "larger than any signature" "$output"

    write_signatures
    { printf 'untrusted comment: x\ntrusted comment: y\n'; head -c 70000 /dev/zero | tr '\0' a; printf '\n'; } \
        > "$SERVER/manifest.json.pqsig"
    refused_saying "the stable channel's manifest.json.pqsig is"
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
            */manifest.json.minisig|*/manifest.json.pqsig) cat "$SERVER/${1##*/}" ;;
            *) return 1 ;;
        esac
    }
    serve_file() {
        case "$1" in
            */verify/pi/"$PIN"/helix-verify) cp "$SERVER/helix-verify" "$2" ;;
            */manifest.json.minisig|*/manifest.json.pqsig) cp "$SERVER/${1##*/}" "$2" ;;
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

@test "latest needs a signed list covering it when pinned; --version and unpinned do not" {
    run_row() { # manifest platform latest version
        _R2_MANIFEST=""
        [ "$1" = listed ] || rm -f "$SERVER/manifest.json" "$SERVER/manifest.json.minisig" \
            "$SERVER/manifest.json.pqsig"
        download_platform="$2" _VERSION_IS_LATEST="$3"
        run _release_candidates "$4" "$2"
    }
    run_row listed pi true v1.0.1
    [ "$status" -eq 1 ]
    contains "no signed release list covers v1.0.1" "$output"
    contains "Release signature verified" "$output"
    run_row listed pi true v1.0.0
    [ "$status" -eq 0 ]
    run_row none pi true v1.0.0
    [ "$status" -eq 1 ]
    contains "ERROR: Cannot verify the release: no signed release list covers v1.0.0" "$output"
    run_row none pi false v1.0.0
    [ "$status" -eq 0 ]
    run_row none x86 true v1.0.0
    [ "$status" -eq 0 ]
}

@test "the install's own helix-verify is used on a pin match, and never run otherwise" {
    cp "$SERVER/helix-verify" "$INSTALL_DIR/bin/helix-verify"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Release signature verified" "$output"
    lacks "/helix-verify" "$(cat "$CALLS")"

    make_stub_verifier "$INSTALL_DIR/bin/helix-verify" "# tampered"
    sed -i 's|: > "\$RAN"|: > "$RAN.local"|' "$INSTALL_DIR/bin/helix-verify"
    rm -rf "$TMP_DIR"
    run _fetch_channel_manifest stable
    [ "$status" -eq 0 ]
    contains "Ignoring $INSTALL_DIR/bin/helix-verify" "$output"
    contains "Release signature verified" "$output"
    [ ! -f "$RAN.local" ]
    grep -q "DOWNLOAD http .*/verify/pi/.*/helix-verify" "$CALLS"
}

@test "boards that share a release build share its pin" {
    _helix_verify_pin() { echo "pin-for-$1"; }
    for p in k1 ad5x; do download_platform=$p; [ "$(_helix_verify_platform)" = mips ]; done
    for p in ad5m cc1; do download_platform=$p; [ "$(_helix_verify_platform)" = armv7 ]; done
    download_platform=pi32
    [ "$(_helix_verify_platform)" = pi32 ]
}

use_real_verifier() {
    [ -x "$E2E_VERIFY" ] || skip "no host C/C++ compiler to build helix-verify"
    cp "$E2E_VERIFY" "$SERVER/helix-verify"
    PIN=$(_sha256_file "$SERVER/helix-verify")
    cp "$FIXTURES/manifest.json" "$SERVER/manifest.json"
    cp "$FIXTURES/good.minisig" "$SERVER/manifest.json.minisig"
    cp "$FIXTURES/good.pqsig" "$SERVER/manifest.json.pqsig"
    HELIX_RELEASE_PUBKEY=$(sed -n 2p "$FIXTURES/test.pub")
    HELIX_RELEASE_PQ_PUBKEYS="$FIXTURES/test.pq.pub"
    export HELIX_RELEASE_PUBKEY HELIX_RELEASE_PQ_PUBKEYS
}

@test "end to end: the real helix-verify accepts a good signature, not a changed byte or another key" {
    use_real_verifier
    run _fetch_channel_manifest dev
    [ "$status" -eq 0 ]
    contains "Release signature verified (dev release list)" "$output"
    contains "WARN: HELIX_RELEASE_PUBKEY / HELIX_RELEASE_PQ_PUBKEYS are set: trusting those keys" "$output"

    sed -i 's/"tag"/"tAg"/' "$SERVER/manifest.json"
    refute cmp -s "$SERVER/manifest.json" "$FIXTURES/manifest.json"
    run _fetch_channel_manifest dev
    [ "$status" -eq 1 ]
    contains "REFUSED: the signature does not match the manifest" "$output"

    cp "$FIXTURES/manifest.json" "$SERVER/manifest.json"
    cp "$FIXTURES/other.pqsig" "$SERVER/manifest.json.pqsig"
    run _fetch_channel_manifest dev
    [ "$status" -eq 1 ]
    contains "REFUSED: signed with a key this channel does not trust" "$output"

    cp "$FIXTURES/good.pqsig" "$SERVER/manifest.json.pqsig"
    unset HELIX_RELEASE_PUBKEY HELIX_RELEASE_PQ_PUBKEYS
    run _fetch_channel_manifest dev
    [ "$status" -eq 1 ]
    contains "REFUSED: signed with a key this channel does not trust" "$output"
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

use_k2_wget() {
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    log_info() { echo "INFO: $1" >&2; }
    log_warn() { echo "WARN: $1" >&2; }
    log_error() { echo "ERROR: $1" >&2; }
    check_https_capability() { return 1; }
    _REAL_CURL=no
    export SERVER CALLS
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

@test "K2 wget: a 404 body reads as a missing signature, verifier or manifest, never as tampered" {
    local served says
    use_k2_wget
    while IFS='|' read -r served says; do
        export WGET_OK="$served"
        : > "$CALLS"
        # The install's own verifier, for the row that needs one past a 404.
        rm -f "$INSTALL_DIR/bin/helix-verify"
        [ "$served" != manifest.json ] || cp "$SERVER/helix-verify" "$INSTALL_DIR/bin/helix-verify"
        run _fetch_channel_manifest stable
        [ "$status" -eq 1 ] || fail "served $served: status $status"
        lacks "REFUSED" "$output"
        [ ! -f "$RAN" ]
        if [ -n "$says" ]; then
            contains "$says" "$output"
        else
            # Nothing was judged: no signature or verifier was even asked for.
            lacks "Release signature" "$output"
            grep -q "WGET http://dl.test/stable/manifest.json$" "$CALLS"
            lacks "minisig" "$(cat "$CALLS")"
            lacks "helix-verify" "$(cat "$CALLS")"
        fi
    done <<'EOF'
manifest.json|Cannot verify the release: could not fetch the stable channel's manifest.json.minisig
manifest.json manifest.json.minisig|no helix-verify matching this installer's pin could be found
manifest.json.minisig|
EOF
}
