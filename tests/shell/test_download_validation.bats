#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for download, fetch, and tarball validation functions
# in scripts/lib/installer/release.sh

RELEASE_SH="scripts/lib/installer/release.sh"
COMMON_SH="scripts/lib/installer/common.sh"
HOST_PROFILE_SH="scripts/lib/installer/host_profile.sh"

# Modules are sourced together, as install.sh bundles them: release.sh alone
# leaves _has_python undefined and takes every else path.
source_installer_modules() {
    unset _HELIX_RELEASE_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _PY_BIN _PY_PROBED
    source "$COMMON_SH"
    source "$HOST_PROFILE_SH"
    source "$RELEASE_SH"
}

setup() {
    source tests/shell/helpers.bash
    skip_line_tracking
    export GITHUB_REPO="prestonbrown/helixscreen"

    source_installer_modules

    # Pre-set the _has_real_curl cache so mock curl scripts don't need to
    # handle --version.  Tests that exercise the "no curl" path use subshells
    # with restricted PATH and re-source release.sh, so this won't affect them.
    _REAL_CURL=yes

    # Override log_error so validate_tarball output is testable
    # (helpers.bash stubs it as a no-op, but we need the messages)
    log_error() { echo "ERROR: $*"; }
    export -f log_error

    # Isolated test environment
    export TMP_DIR="$BATS_TEST_TMPDIR/tmp"
    export INSTALL_DIR="$BATS_TEST_TMPDIR/opt/helixscreen"
    export SUDO=""
    export CLEANUP_TMP=""

    mkdir -p "$TMP_DIR"
}

# Helper: create a valid gzip of a given size (in KB)
create_valid_gzip() {
    local dest=$1
    local size_kb=${2:-2048}
    dd if=/dev/urandom bs=1024 count="$size_kb" 2>/dev/null | gzip > "$dest"
}

# Helper: build a PATH dir containing ONLY a real python3 (no curl/wget).
# Lets us exercise the python urllib fallback in fetch_url/download_file/
# check_https_capability with no curl/wget to leak through.
make_pybin() {
    local pybin="$BATS_TEST_TMPDIR/pybin"
    mkdir -p "$pybin"
    local real
    real="$(command -v python3 2>/dev/null)" || real="$(command -v python 2>/dev/null)"
    [ -n "$real" ] || return 1
    ln -sf "$real" "$pybin/$(basename "$real")"
    echo "$pybin"
}

# Run CMD in a fresh bash with PATH set to $1, the installer modules sourced and
# log_error printing. The rest of the arguments are CMD's $1, $2, ...
with_path() { # path cmd [args...]
    local path="$1" cmd="$2"
    shift 2
    run env PATH="$path" HELIX_TEST_REAL_SYSTEMCTL=1 /bin/bash -c '
        source tests/shell/helpers.bash
        log_error() { echo "ERROR: $*"; }
        unset _HELIX_RELEASE_SOURCED _HELIX_COMMON_SOURCED _HELIX_HOST_PROFILE_SOURCED _PY_BIN _PY_PROBED _REAL_CURL
        source scripts/lib/installer/common.sh
        source scripts/lib/installer/host_profile.sh
        _has_no_new_privs() { return 1; }
        source scripts/lib/installer/release.sh
        '"$cmd" _ "$@"
}

# A PATH dir holding only the coreutils validate_archive needs, plus a BusyBox
# 1.31 unzip.
minimal_bin() { # dir
    make_fake_unzip "$1" busybox131
    local t real
    for t in dd du wc cut sed grep head basename; do
        real=$(command -v "$t" 2>/dev/null) && ln -sf "$real" "$1/$t"
    done
    ln -sf /bin/sh "$1/sh"
}

@test "download_file: only a 200 with a non-empty, written file succeeds" {
    mock_command_script "curl" '
        dest=""
        while [ $# -gt 0 ]; do
            case "$1" in
                -o) dest="$2"; shift 2 ;;
                *) shift ;;
            esac
        done
        [ -n "$dest" ] && printf "%s" "$BODY" > "$dest" 2>/dev/null
        echo "$CODE"
    '
    local code body dir want got
    while read -r code body dir want; do
        export CODE="$code" BODY="${body#-}"
        run download_file "http://example.com/x" "$BATS_TEST_TMPDIR/$dir/test-$code$body.tar.gz"
        [ "$status" -eq 0 ] && got=ok || got=fail
        [ "$got" = "$want" ] || fail "HTTP $code body=$body dir=$dir: $got, want $want"
    done <<'EOF'
200 content tmp ok
404 NotFound tmp fail
500 ServerError tmp fail
200 - tmp fail
200 content nonexistent/dir fail
EOF
}

# A curl stand-in shaped like libhv's example client, which Creality K1 firmware
# ships as /usr/bin/curl: it answers --version with "curl version 1.0.0" and
# rejects the flags the installer passes. Records every non-version call.
make_libhv_curl_bin() {
    local bin="$BATS_TEST_TMPDIR/libhv_curl_bin"
    mkdir -p "$bin"
    cat > "$bin/curl" << MOCK
#!/bin/sh
case "\$1" in
    --version|-V) echo "curl version 1.0.0"; exit 0 ;;
esac
echo "\$*" >> "$BATS_TEST_TMPDIR/libhv_curl_calls"
case "\$1" in
    -*) echo "curl: invalid option -- '\${1#-}'" >&2; exit 1 ;;
esac
exit 0
MOCK
    cat > "$bin/wget" << 'MOCK'
#!/bin/sh
dest=""
while [ $# -gt 0 ]; do
    case "$1" in
        -O) dest="$2"; shift 2 ;;
        *) shift ;;
    esac
done
[ -n "$dest" ] && echo "wget content" > "$dest"
exit 0
MOCK
    chmod +x "$bin/curl" "$bin/wget"
    echo "$bin"
}

@test "download_file: a libhv-style curl falls through to wget" {
    local bin
    bin=$(make_libhv_curl_bin)
    with_path "$bin:/usr/bin:/bin" "download_file 'http://example.com/test' '$TMP_DIR/libhv_curl_test.tar.gz'"
    [ "$status" -eq 0 ]
    grep -q "wget content" "$TMP_DIR/libhv_curl_test.tar.gz"
    [ ! -e "$BATS_TEST_TMPDIR/libhv_curl_calls" ]
}

# validate_tarball

@test "validate_tarball: accepts a gzip over 1 MB, refuses the rest with the context named" {
    create_valid_gzip "$TMP_DIR/good.tar.gz" 2048
    run validate_tarball "$TMP_DIR/good.tar.gz" "Test "
    [ "$status" -eq 0 ]
    echo "this is plain text" > "$TMP_DIR/text.tar.gz"
    echo "tiny" | gzip > "$TMP_DIR/tiny.tar.gz"
    : > "$TMP_DIR/empty.tar.gz"
    dd if=/dev/urandom bs=1024 count=2048 of="$TMP_DIR/garbage.tar.gz" 2>/dev/null
    local file says
    while IFS='|' read -r file says; do
        run validate_tarball "$TMP_DIR/$file.tar.gz" "Downloaded "
        [ "$status" -ne 0 ] || fail "$file accepted"
        [ -z "$says" ] || [[ "$output" == *"Downloaded "*"$says"* || "$output" == *"$says"*"Downloaded "* ]] || fail "$file: $output"
    done <<'EOF'
text|not a valid gzip archive
tiny|too small
empty|not a valid gzip archive
does_not_exist|
garbage|not a valid gzip archive
EOF
}

# validate_archive: .zip path (#993). `unzip -t` is missing on the AD5M and K1
# BusyBox, and their python may lack zlib.

# Build a zip larger than validate_archive's 1MB floor. Args: dest
create_valid_zip() {
    local dest=$1
    python3 - "$dest" << 'PY'
import os, sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("bin/helix-screen", b"\x7fELF" + os.urandom(1536 * 1024))
PY
}

# Build a zip whose compressed payload has a flipped byte, so the stored CRC no
# longer matches. Structurally intact: only a real CRC test catches this.
create_crc_corrupt_zip() {
    local dest=$1
    create_valid_zip "$dest"
    python3 - "$dest" << 'PY'
import sys
p = sys.argv[1]
data = bytearray(open(p, "rb").read())
data[len(data) // 2] ^= 0xFF
open(p, "wb").write(bytes(data))
PY
}

# Write a fake `unzip` emulating a BusyBox/info-zip flavour into a PATH dir.
# Args: bindir flavour(busybox131|busybox136)
make_fake_unzip() {
    local bindir=$1 flavour=$2
    mkdir -p "$bindir"
    case "$flavour" in
        busybox131)
            # BusyBox 1.31: -t is not a recognised option at all.
            cat > "$bindir/unzip" << 'MOCK'
#!/bin/sh
for arg in "$@"; do
    case "$arg" in
        -*t*) echo "unzip: invalid option -- 't'" >&2; exit 1 ;;
    esac
done
exec /usr/bin/unzip "$@"
MOCK
            ;;
        busybox136)
            # BusyBox 1.36: -t is accepted and always succeeds, testing nothing.
            cat > "$bindir/unzip" << 'MOCK'
#!/bin/sh
for arg in "$@"; do
    case "$arg" in
        -*t*) exit 0 ;;
    esac
done
exec /usr/bin/unzip "$@"
MOCK
            ;;
    esac
    chmod +x "$bindir/unzip"
}

@test "validate_archive: accepts a whole zip, refuses garbage, truncated, tiny and missing ones" {
    create_valid_zip "$TMP_DIR/good.zip"
    run validate_archive "$TMP_DIR/good.zip" "Test "
    [ "$status" -eq 0 ]
    dd if=/dev/urandom bs=1024 count=2048 of="$TMP_DIR/garbage.zip" 2>/dev/null
    # Losing the tail loses the end-of-central-directory record.
    head -c 700000 "$TMP_DIR/good.zip" > "$TMP_DIR/trunc.zip"
    create_crc_corrupt_zip "$TMP_DIR/crc.zip"
    python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1], "w").writestr("a.txt", "tiny")' "$TMP_DIR/tiny.zip"
    local file says
    while IFS='|' read -r file says; do
        run validate_archive "$TMP_DIR/$file.zip" "Test "
        [ "$status" -ne 0 ] || fail "$file accepted"
        [ -z "$says" ] || contains "$says" "$output"
    done <<'EOF'
garbage|not a valid zip archive
trunc|
crc|not a valid zip archive
tiny|too small
does_not_exist|
EOF
    # A BusyBox unzip with no -t does not fail a good zip, and one whose -t
    # tests nothing does not pass a corrupt one.
    make_fake_unzip "$BATS_TEST_TMPDIR/bb131" busybox131
    with_path "$BATS_TEST_TMPDIR/bb131:$PATH" 'validate_archive "$1" "Test "' "$TMP_DIR/good.zip"
    [ "$status" -eq 0 ] || fail "bb131: $output"
    make_fake_unzip "$BATS_TEST_TMPDIR/bb136" busybox136
    with_path "$BATS_TEST_TMPDIR/bb136:$PATH" 'validate_archive "$1" "Test "' "$TMP_DIR/crc.zip"
    [ "$status" -ne 0 ] || fail "bb136 passed a corrupt zip"
}

@test "validate_archive: without python, unzip -l decides; without unzip too, it errors" {
    local bin="$BATS_TEST_TMPDIR/nopy"
    minimal_bin "$bin"
    create_valid_zip "$TMP_DIR/good.zip"
    dd if=/dev/urandom bs=1024 count=2048 of="$TMP_DIR/garbage.zip" 2>/dev/null

    with_path "$bin" 'validate_archive "$1" "Test "' "$TMP_DIR/good.zip"
    [ "$status" -eq 0 ]
    with_path "$bin" 'validate_archive "$1" "Test "' "$TMP_DIR/garbage.zip"
    [ "$status" -ne 0 ]
    rm "$bin/unzip"
    with_path "$bin" 'validate_archive "$1" "Test "' "$TMP_DIR/good.zip"
    [ "$status" -ne 0 ]
    contains "neither unzip nor python3" "$output"
}

@test "validate_archive: accepts valid zip when python has no zlib (AD5M)" {
    # The AD5M's python3.7 has no zlib, so zipfile cannot read a deflated zip;
    # that is not corruption.
    local bin="$BATS_TEST_TMPDIR/nozlib"
    minimal_bin "$bin"

    # python3 shim whose zlib import always fails, mimicking the AD5M build.
    cat > "$bin/python3" << MOCK
#!/bin/sh
exec $(command -v python3) -c 'import sys; sys.modules["zlib"] = None; del sys.modules["zlib"]
import builtins
_real = builtins.__import__
def _blocked(name, *a, **k):
    if name == "zlib":
        raise ImportError("No module named zlib")
    return _real(name, *a, **k)
builtins.__import__ = _blocked
_argv = sys.argv[1:]
if _argv and _argv[0] == "-c":
    sys.argv = ["-c"] + _argv[2:]
    exec(_argv[1])
else:
    sys.argv = _argv or ["-"]
    exec(sys.stdin.read())
' "\$@"
MOCK
    chmod +x "$bin/python3"

    create_valid_zip "$TMP_DIR/good.zip"

    with_path "$bin" 'validate_archive "$1" "Test "' "$TMP_DIR/good.zip"
    [ "$status" -eq 0 ]
    [[ "$output" != *"not a valid zip archive"* ]]
}

# check_https_capability

@test "check_https_capability: non-zero with no curl or wget, or ones that cannot do HTTPS" {
    local bin="$BATS_TEST_TMPDIR/https_bin"
    mkdir -p "$bin"
    with_path "$bin" 'check_https_capability'
    [ "$status" -ne 0 ]
    printf '#!/bin/sh\nexit 1\n' > "$bin/curl"
    printf '#!/bin/sh\n[ "$1" = --help ] && echo "BusyBox wget" && exit 0\nexit 1\n' > "$bin/wget"
    chmod +x "$bin/curl" "$bin/wget"
    ln -sf /usr/bin/grep "$bin/grep" 2>/dev/null || true
    with_path "$bin" 'check_https_capability'
    [ "$status" -ne 0 ]
}

# python urllib fallback (no curl/wget in PATH)

@test "download_file: falls back to python when curl and wget absent" {
    local pybin
    pybin=$(make_pybin) || skip "no python interpreter available"

    local src="$BATS_TEST_TMPDIR/dl_src.bin"
    local dest="$TMP_DIR/dl_py.bin"
    printf 'py-fallback-download-9900\n' > "$src"

    with_path "$pybin" "download_file 'file://$src' '$dest'"
    [ "$status" -eq 0 ]
    [ -f "$dest" ]
    grep -q "py-fallback-download-9900" "$dest"
}

# use_local_tarball

@test "use_local_tarball: stages an absolute symlink, leaves itself alone, copies when ln fails" {
    # A relative link target resolves against the link's directory, not the cwd.
    create_valid_gzip "$BATS_TEST_TMPDIR/rel_release.tar.gz" 2048
    cd "$BATS_TEST_TMPDIR"
    run use_local_tarball "./rel_release.tar.gz"
    [ "$status" -eq 0 ] || fail "use_local_tarball failed: $output"
    [ -L "$TMP_DIR/helixscreen.tar.gz" ] && [ -r "$TMP_DIR/helixscreen.tar.gz" ] || fail "no resolving symlink"
    [[ "$(readlink "$TMP_DIR/helixscreen.tar.gz")" == /* ]] || fail "target is not absolute"

    rm "$TMP_DIR/helixscreen.tar.gz"
    cp rel_release.tar.gz "$TMP_DIR/helixscreen.tar.gz"
    run use_local_tarball "$TMP_DIR/helixscreen.tar.gz"
    [ "$status" -eq 0 ] && [ -f "$TMP_DIR/helixscreen.tar.gz" ] && [ ! -L "$TMP_DIR/helixscreen.tar.gz" ] ||
        fail "src == dest: replaced"

    rm "$TMP_DIR/helixscreen.tar.gz"
    mock_command_fail "ln"
    run use_local_tarball "$BATS_TEST_TMPDIR/rel_release.tar.gz"
    [ "$status" -eq 0 ] && [ -f "$TMP_DIR/helixscreen.tar.gz" ] || fail "no copy fallback"
}

# Manifest parsing

@test "parse_manifest_version and parse_manifest_platform_url read a manifest" {
    local m='{"version": "0.9.5", "assets": {"pi": {"url": "https://h/pi.tar.gz"}, "ad5m": {"url": "https://h/ad5m.tar.gz"}}}'
    [ "$(echo "$m" | parse_manifest_version)" = "0.9.5" ]
    [ "$(echo "$m" | parse_manifest_platform_url ad5m)" = "https://h/ad5m.tar.gz" ]
}

# Release integrity: the archive is extracted over the live install as root, so
# it must match the published hash; K1/AD5M BusyBox wget has no TLS.

MANIFEST_WITH_HASHES='{
    "version": "0.99.103",
    "tag": "v0.99.103",
    "assets": {
        "pi": {
            "url": "https://releases.helixscreen.org/releases/v0.99.103/helixscreen-pi-v0.99.103.tar.gz",
            "sha256": "1111111111111111111111111111111111111111111111111111111111111111",
            "size": 12345,
            "zip_url": "https://releases.helixscreen.org/releases/v0.99.103/helixscreen-pi.zip",
            "zip_sha256": "2222222222222222222222222222222222222222222222222222222222222222",
            "zip_size": 12346
        },
        "pi32": {
            "url": "https://releases.helixscreen.org/releases/v0.99.103/helixscreen-pi32-v0.99.103.tar.gz",
            "sha256": "3333333333333333333333333333333333333333333333333333333333333333"
        },
        "k1": {
            "url": "https://releases.helixscreen.org/releases/v0.99.103/helixscreen-k1-v0.99.103.tar.gz",
            "sha256": "4444444444444444444444444444444444444444444444444444444444444444"
        },
        "k2": {
            "zip_url": "https://releases.helixscreen.org/releases/v0.99.103/helixscreen-k2.zip",
            "zip_sha256": "5555555555555555555555555555555555555555555555555555555555555555"
        }
    }
}'

# parse_manifest_platform_sha256

@test "parse_manifest_platform_sha256: each platform and format reads only its own hash" {
    local platform format want got
    while read -r platform format want; do
        got=$(echo "$MANIFEST_WITH_HASHES" | parse_manifest_platform_sha256 "$platform" ${format#-})
        [ "${got:0:4}" = "${want#-}" ] || fail "$platform $format: [$got], want $want"
    done <<'EOF'
pi - 1111
pi zip 2222
pi32 - 3333
pi32 zip -
k2 - -
k2 zip 5555
windows - -
EOF
    [ -z "$(echo 'not json at all {{{' | parse_manifest_platform_sha256 pi)" ]
}

# _manifest_covers_version

@test "_manifest_covers_version: only the manifest's own version" {
    _R2_MANIFEST="$MANIFEST_WITH_HASHES"
    run _manifest_covers_version "v0.99.103"
    [ "$status" -eq 0 ]
    run _manifest_covers_version "v0.99.50"
    [ "$status" -ne 0 ]
    _R2_MANIFEST=""
    run _manifest_covers_version "v0.99.103"
    [ "$status" -ne 0 ]
}

# _sha256_file

@test "_sha256_file: empty (not a bogus digest) when no hashing tool exists" {
    # A missing tool reads as "unverifiable", never as a digest that matches.
    local bin="$BATS_TEST_TMPDIR/nohash"
    mkdir -p "$bin"
    local tool
    for tool in awk tr cat head sed grep mktemp; do
        local real
        real=$(command -v "$tool") && ln -sf "$real" "$bin/$tool"
    done
    printf 'x' > "$TMP_DIR/hashme"

    with_path "$bin" "_sha256_file '$TMP_DIR/hashme'"
    [ "$status" -eq 0 ]
    [ -z "$output" ]
}

# _verify_archive_hash

@test "_verify_archive_hash: by hash, transport and the unverified-HTTP override" {
    printf 'payload' > "$TMP_DIR/a.zip"
    local good bad hash transport allow want says
    good=$(_sha256_file "$TMP_DIR/a.zip")
    bad="${good//[0-9a-e]/f}"
    while IFS='|' read -r hash transport allow want says; do
        case "$hash" in good) hash="$good" ;; bad) hash="$bad" ;; none) hash="" ;; esac
        HELIX_ALLOW_UNVERIFIED_HTTP="$allow" run _verify_archive_hash "$TMP_DIR/a.zip" "$hash" "$transport"
        [ "$status" -eq "$want" ] || fail "$transport allow=$allow: status $status, want $want: $output"
        [ -z "$says" ] || contains "$says" "$output"
    done <<'EOF'
good|https||0|
good|http||0|
bad|https||1|SHA256 MISMATCH
bad|http||1|SHA256 MISMATCH
bad|http|1|1|SHA256 MISMATCH
none|https||0|
none|http||1|Refusing an unverified plain-HTTP download
none|http|1|0|UNVERIFIED
EOF
}

@test "download_release: an all-unverified HTTP cascade explains the override" {
    # Only the final "nothing worked" message names the override.
    create_valid_gzip "$BATS_TEST_TMPDIR/any.tar.gz" 2048
    export FAKE_BODY="$BATS_TEST_TMPDIR/any.tar.gz"
    _R2_MANIFEST=""                  # no hashes for anything
    _ensure_manifest() { return 1; }
    download_file()      { return 1; }   # HTTPS transports unreachable
    download_file_http() { cp "$FAKE_BODY" "$2"; }

    run download_release "v9.9.9" "ad5m"
    [ "$status" -ne 0 ]
    [[ "$output" == *"HELIX_ALLOW_UNVERIFIED_HTTP=1"* ]]
}

# Each channel's manifest describes only that channel's latest release, so a
# --version pinned from another channel is verified against the one listing it.
_channel_manifests() {
    STABLE_M='{"version": "1.0.3", "assets": {"pi": {"zip_sha256": "aaaa"}}}'
    BETA_M='{"version": "1.1.0-beta.4", "assets": {"pi": {"sha256": "dddd", "zip_sha256": "bbbb"}}}'
    R2_CHANNEL=stable
    _R2_MANIFEST=""
    serve_manifest() {
        case "$1" in
            */stable/manifest.json) echo "$STABLE_M" ;;
            */beta/manifest.json) echo "$BETA_M" ;;
            *) return 1 ;;
        esac
    }
    _try_download_candidate() { echo "CANDIDATE $1 sha=$4"; : > "$2"; return 0; }
}

@test "download_release: a pinned --version is verified against its own channel, over either transport" {
    local https
    for https in 0 1; do
        _channel_manifests
        eval "check_https_capability() { return $https; }"
        if [ "$https" = 0 ]; then
            fetch_url() { serve_manifest "$1"; }
            fetch_url_http() { return 1; }
        else
            fetch_url() { return 1; }
            fetch_url_http() { serve_manifest "$1"; }
        fi
        run download_release "v1.1.0-beta.4" "pi"
        [ "$status" -eq 0 ] || fail "https=$https: $output"
        contains "sha=bbbb" "$output"
        lacks "No release manifest" "$output"
    done
    contains "plain-HTTP mirror" "$output"
}

# _try_download_candidate integration

@test "download_release: a tampered mirror aborts every transport, the genuine archive installs" {
    create_valid_gzip "$BATS_TEST_TMPDIR/genuine.tar.gz" 2048
    create_valid_gzip "$BATS_TEST_TMPDIR/attacker.tar.gz" 2048
    local good_sha
    good_sha=$(_sha256_file "$BATS_TEST_TMPDIR/genuine.tar.gz")
    _R2_MANIFEST="{\"version\": \"9.9.9\", \"assets\": {\"ad5m\": {
        \"url\": \"https://cdn.example/releases/v9.9.9/helixscreen-ad5m-v9.9.9.tar.gz\",
        \"sha256\": \"$good_sha\"}}}"
    _R2_MANIFEST_TRANSPORT="http"
    _ensure_manifest() { return 0; }
    # Both transports succeed at the socket level and hand back FAKE_BODY.
    download_file()      { cp "$FAKE_BODY" "$2"; }
    download_file_http() { cp "$FAKE_BODY" "$2"; }

    export FAKE_BODY="$BATS_TEST_TMPDIR/attacker.tar.gz"
    run download_release "v9.9.9" "ad5m"
    [ "$status" -ne 0 ]
    contains "SHA256 MISMATCH" "$output"
    contains "Failed to download release" "$output"

    export FAKE_BODY="$BATS_TEST_TMPDIR/genuine.tar.gz"
    run download_release "v9.9.9" "ad5m"
    [ "$status" -eq 0 ]
    contains "SHA256 verified" "$output"
}

# parse_tarball_version

@test "parse_tarball_version: the version from an archive name, nothing from an unversioned one" {
    local name want
    while read -r name want; do
        run parse_tarball_version "$name"
        [ "$output" = "$want" ] || fail "$name: [$output], want [$want]"
    done <<'EOF'
helixscreen-pi-v0.99.118.tar.gz v0.99.118
helixscreen-snapmaker-u1-v0.99.118.tar.gz v0.99.118
helixscreen-android-arm64-v0.99.118.tar.gz v0.99.118
helixscreen-x86-desktop-v0.99.118.tar.gz v0.99.118
helixscreen-pi-v1.1.0-beta.1.tar.gz v1.1.0-beta.1
helixscreen-pi-v1.1.0-rc.2.tar.gz v1.1.0-rc.2
helixscreen-snapmaker-u1-v1.1.0-beta.1.tar.gz v1.1.0-beta.1
/tmp/downloads/helixscreen-android-arm64-v1.1.0-beta.1.tar.gz v1.1.0-beta.1
helixscreen-pi.zip
EOF
}

# The plain-HTTP mirror (server/dl-worker) serves the release zip and, for
# releases from before the zip-only ones, the tarball. Asked zip first.
_record_candidates() {
    R2_CHANNEL=beta
    _R2_MANIFEST='{"version": "1.1.0-rc.3", "assets": {"ad5m": {"zip_sha256": "zzzz", "sha256": "cccc"}}}'
    _R2_MANIFEST_TRANSPORT=http
    _ensure_manifest() { return 0; }
    _try_download_candidate() {
        echo "CANDIDATE $1"
        case "$1" in
            "${HTTP_BASE_URL}"/*.zip) : > "$2"; return 0 ;;
        esac
        return 1
    }
}

@test "download_release: asks the plain-HTTP mirror for the zip before the tarball" {
    _record_candidates
    check_https_capability() { return 0; }
    # A mirror without the zip (an older release) still yields the tarball.
    _try_download_candidate() {
        echo "CANDIDATE $1"
        case "$1" in
            "${HTTP_BASE_URL}"/*.tar.gz) : > "$2"; return 0 ;;
        esac
        return 1
    }

    run download_release "v1.1.0-rc.3" "ad5m"
    [ "$status" -eq 0 ]
    [ "$(echo "$output" | grep "^CANDIDATE ${HTTP_BASE_URL}")" = \
      "CANDIDATE ${HTTP_BASE_URL}/releases/v1.1.0-rc.3/helixscreen-ad5m.zip
CANDIDATE ${HTTP_BASE_URL}/releases/v1.1.0-rc.3/helixscreen-ad5m-v1.1.0-rc.3.tar.gz" ]
}

@test "download_release: a host without HTTPS asks the HTTP zip first, then the CDN" {
    _record_candidates
    check_https_capability() { return 1; }
    run download_release "v1.1.0-rc.3" "ad5m"
    [ "$status" -eq 0 ]
    [ "$(echo "$output" | grep '^CANDIDATE ')" = "CANDIDATE ${HTTP_BASE_URL}/releases/v1.1.0-rc.3/helixscreen-ad5m.zip" ]
    lacks "trying GitHub" "$output"

    # A version the mirror lacks still comes from the CDN.
    _try_download_candidate() {
        echo "CANDIDATE $1"
        case "$1" in
            "${R2_BASE_URL}"/*.zip) : > "$2"; return 0 ;;
        esac
        return 1
    }
    run download_release "v1.1.0-rc.3" "ad5m"
    [ "$status" -eq 0 ]
    contains "from CDN" "$output"
}

# Zip-only releases

@test "_release_candidates: a zip-only manifest gives the tar.gz candidates no url or hash of the zip" {
    # The manifest's url/sha256 mirror the zip. Read as a tarball they would
    # stage the zip under a .tar.gz name and fail gunzip after a full download.
    _R2_MANIFEST='{"version": "9.9.9", "assets": {"pi": {
        "url": "https://cdn.example/releases/v9.9.9/helixscreen-pi.zip", "sha256": "zzzz",
        "zip_url": "https://cdn.example/releases/v9.9.9/helixscreen-pi.zip", "zip_sha256": "zzzz"}}}'
    _ensure_manifest() { return 0; }
    local zip_filename tar_filename zip_r2 tar_r2 zip_gh tar_gh zip_http tar_http
    local zip_sha tar_sha manifest_ok
    _release_candidates "v9.9.9" "pi"
    [ "$zip_sha" = "zzzz" ]
    [ -z "$tar_sha" ] || fail "tar_sha took the zip's hash: $tar_sha"
    [ "$tar_r2" = "${R2_BASE_URL}/releases/v9.9.9/helixscreen-pi-v9.9.9.tar.gz" ] || fail "tar_r2: $tar_r2"
    [ "$tar_http" = "${HTTP_BASE_URL}/releases/v9.9.9/helixscreen-pi-v9.9.9.tar.gz" ] || fail "tar_http: $tar_http"
    [ "$zip_http" = "${HTTP_BASE_URL}/releases/v9.9.9/helixscreen-pi.zip" ] || fail "zip_http: $zip_http"
}

# GNU wget retries 20 times by default, so an unreachable host stalls every
# wget fetch for minutes. BusyBox wget has no --tries and must not be given it.
_wget_args_for() {
    local flavor=$1 fn=$2 bin="$BATS_TEST_TMPDIR/wget_$1"
    mkdir -p "$bin"
    cat > "$bin/wget" << MOCK
#!/bin/sh
if [ "\$1" = "--version" ]; then
    [ "$flavor" = gnu ] && echo "GNU Wget 1.21.4 built on linux-gnu."
    [ "$flavor" = gnu ] && exit 0
    echo "wget: unrecognized option '--version'" >&2
    exit 1
fi
echo "\$*" >> "$bin/args"
echo body
MOCK
    chmod +x "$bin/wget"
    with_path "$bin:$PATH" "$fn"
    [ "$status" -eq 0 ]
    cat "$bin/args"
}

@test "wget fetches ask GNU wget for one try, and give BusyBox wget no --tries" {
    local flavor fn
    for flavor in gnu busybox; do
        for fn in '_wget_fetch http://h/x' "download_file_http http://h/x $BATS_TEST_TMPDIR/d" \
            "download_file_any_tool http://h/x $BATS_TEST_TMPDIR/e 5"; do
            run _wget_args_for "$flavor" "$fn"
            contains "http://h/x" "$output"
            if [ "$flavor" = gnu ]; then contains "--tries=1" "$output"; else lacks "--tries" "$output"; fi
            rm -rf "$BATS_TEST_TMPDIR/wget_$flavor"
        done
    done
}
