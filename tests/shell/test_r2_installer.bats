#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for R2 CDN integration in scripts/lib/installer/release.sh
# Verifies manifest parsing and config defaults. The helpers themselves are
# exercised in test_download_validation, test_arch_validation and
# test_extract_release; this file does not restate that they exist, which
# `setup()` guarantees by construction the moment it sources release.sh.

RELEASE_SH="scripts/lib/installer/release.sh"

setup() {
    # Source test helpers (stubs log_info, log_warn, etc.)
    source tests/shell/helpers.bash

    # Provide required globals that release.sh expects
    export GITHUB_REPO="prestonbrown/helixscreen"

    # Source the module under test
    source "$RELEASE_SH"
}

# --- Config defaults ---

@test "R2_BASE_URL and R2_CHANNEL default, and the environment overrides both" {
    unset R2_BASE_URL R2_CHANNEL _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    [ "$R2_BASE_URL $R2_CHANNEL" = "https://releases.helixscreen.org stable" ]
    export R2_BASE_URL="https://custom.example.com" R2_CHANNEL="dev"
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    [ "$R2_BASE_URL $R2_CHANNEL" = "https://custom.example.com dev" ]
}

# --- Manifest parsing ---

SAMPLE_MANIFEST='{
    "version": "0.9.5",
    "tag": "v0.9.5",
    "notes": "Test release",
    "published_at": "2025-01-15T12:00:00Z",
    "assets": {
        "pi": {
            "url": "https://releases.helixscreen.org/stable/helixscreen-pi-v0.9.5.tar.gz",
            "sha256": "abc123"
        },
        "pi32": {
            "url": "https://releases.helixscreen.org/stable/helixscreen-pi32-v0.9.5.tar.gz",
            "sha256": "def456"
        },
        "ad5m": {
            "url": "https://releases.helixscreen.org/stable/helixscreen-ad5m-v0.9.5.tar.gz",
            "sha256": "ghi789"
        },
        "k1": {
            "url": "https://releases.helixscreen.org/stable/helixscreen-k1-v0.9.5.tar.gz",
            "sha256": "jkl012"
        }
    }
}'

@test "the manifest and release parsers read pretty, single-line and unusable payloads" {
    local SPACED='{ "version" : "1.2.3" }' WRONG='{"not_version": "foo"}' EMPTY=""
    local url="https://releases.helixscreen.org/stable/helixscreen"
    local input parser arg want got
    while IFS='|' read -r input parser arg want; do
        got=$(echo "${!input}" | $parser $arg)
        [ "$got" = "${want/URL/$url}" ] || { echo "row: $input $parser $arg: '$got'"; return 1; }
    done <<'ROWS'
SAMPLE_MANIFEST|parse_manifest_version||0.9.5
SPACED|parse_manifest_version||1.2.3
COMPACT_MANIFEST|parse_manifest_version||0.9.5
WRONG|parse_manifest_version||
EMPTY|parse_manifest_version||
SAMPLE_MANIFEST|parse_manifest_platform_url|pi|URL-pi-v0.9.5.tar.gz
SAMPLE_MANIFEST|parse_manifest_platform_url|pi32|URL-pi32-v0.9.5.tar.gz
SAMPLE_MANIFEST|parse_manifest_platform_url|ad5m|URL-ad5m-v0.9.5.tar.gz
SAMPLE_MANIFEST|parse_manifest_platform_url|k1|URL-k1-v0.9.5.tar.gz
SAMPLE_MANIFEST|parse_manifest_platform_url|windows|
EMPTY|parse_manifest_platform_url|pi|
COMPACT_MANIFEST|parse_manifest_platform_url|k2|URL-k2-v0.9.5.tar.gz
COMPACT_MANIFEST|parse_manifest_platform_url|pi|URL-pi-v0.9.5.tar.gz
COMPACT_MANIFEST|parse_manifest_platform_url|pi32|URL-pi32-v0.9.5.tar.gz
COMPACT_MANIFEST|parse_manifest_platform_sha256|k2|ghi789
COMPACT_MANIFEST|parse_manifest_platform_sha256|k2 zip|zzz333
COMPACT_RELEASE|parse_json_string_field|tag_name|v0.99.116
COMPACT_RELEASE|parse_json_string_field|Indochina|
ROWS
}

# --- Edge cases ---


# --- Single-line JSON ---
#
# The GitHub API omits pretty-printing for requests that send no Accept header,
# which is every python urllib caller: our own _py_fetch, and the python wget
# shim Creality ships as /usr/bin/wget on the K2. A greedy regex resolves to the
# LAST quoted run on the line, so on a one-line payload it returned the tail of
# the release notes after their last escaped quote, and the installer then built
# a download URL and a staged filename out of 2KB of changelog.

COMPACT_RELEASE='{"tag_name":"v0.99.116","name":"v0.99.116","body":"### Fixed\n- **Time zones** (#1340) - UTC+7 was reachable only as \"Indochina\", which a reporter in Vietnam\n  never found.\n- **Graph colours come from the active theme** rather than a fixed palette.\n"}'

COMPACT_MANIFEST='{"version":"0.9.5","tag":"v0.9.5","notes":"Only as \"Indochina\", which a reporter never found.","assets":{"pi":{"url":"https://releases.helixscreen.org/stable/helixscreen-pi-v0.9.5.tar.gz","sha256":"abc123","zip_sha256":"zzz111"},"pi32":{"url":"https://releases.helixscreen.org/stable/helixscreen-pi32-v0.9.5.tar.gz","sha256":"def456","zip_sha256":"zzz222"},"k2":{"url":"https://releases.helixscreen.org/stable/helixscreen-k2-v0.9.5.tar.gz","sha256":"ghi789","zip_sha256":"zzz333"},"x86":{"url":"https://releases.helixscreen.org/stable/helixscreen-x86-v0.9.5.tar.gz","sha256":"jkl012","zip_sha256":"zzz444"}}}'

# --- Transport fallback ---
#
# fetch_url has no caller-side retry: an empty result reads as "the CDN is down"
# and costs the manifest, and with it SHA256 verification. Newer K2 firmware
# ships a python urllib shim as /usr/bin/wget, whose default Python-urllib/x.y
# User-Agent our CDN front answers with HTTP 403, so committing to wget because
# it exists left those printers unable to reach the CDN at all.

_stub_wget() {
    STUB_BIN="$BATS_TEST_TMPDIR/bin"
    mkdir -p "$STUB_BIN"
    printf '%s\n' '#!/bin/sh' "$@" > "$STUB_BIN/wget"
    chmod +x "$STUB_BIN/wget"
    PATH="$STUB_BIN:$PATH"
}

# $wget is the stub's body: "echo" answers, "-U rejected" answers only bare.
@test "fetch_url sends the installer User-Agent and falls back from wget to python" {
    _has_real_curl() { return 1; }
    _py_fetch() { echo "PYTHON_PAYLOAD"; }
    local name fn wget python want
    while IFS='|' read -r name fn wget python want; do
        _stub_wget "$wget"
        eval "_has_python() { return $python; }"
        run "$fn" "https://example.invalid/manifest.json"
        if [ -z "$want" ]; then
            [ "$status" -ne 0 ] && [ -z "$output" ] || { echo "row: $name: $status '$output'"; return 1; }
        else
            [[ "$output" == *"$want"* ]] || { echo "row: $name: '$output'"; return 1; }
        fi
    done <<'ROWS'
User-Agent|fetch_url|echo "$@"|1|-U helixscreen-installer/1.0
-U rejected|fetch_url|case "$*" in *-U*) exit 1;; esac; echo BARE_OK|1|BARE_OK
python fallback|fetch_url|exit 1|0|PYTHON_PAYLOAD
python fallback over http|fetch_url_http|exit 1|0|PYTHON_PAYLOAD
nothing works|fetch_url|exit 1|1|
ROWS
}

# --- Update channel resolution ---
#
# The app persists the user's channel at /update/channel (0=stable, 1=beta,
# 2=dev). An installer run that ignores it hands a beta user the stable
# build, so --update reads it back before fetching anything.

_settings_with_channel() {
    INSTALL_DIR="$BATS_TEST_TMPDIR/install"
    unset MIGRATE_FROM_DIR
    mkdir -p "$INSTALL_DIR/config"
    printf '{"beta_features": %s,"update":{"channel":%s},"language":"en"}\n' "${2:-false}" "$1" \
        > "$INSTALL_DIR/config/settings.json"
    export INSTALL_DIR
}

# The app's saved channel wins over the version; an env R2_CHANNEL wins over
# both. "seed" marks a channel the version chose, which gets written back.
@test "the update channel comes from the environment, then the saved setting, then the version" {
    export MIGRATE_FROM_DIR=""
    local name settings env version want seed
    while IFS='|' read -r name settings env version want seed; do
        unset R2_CHANNEL _HELIX_RELEASE_SOURCED _R2_CHANNEL_TO_SEED _R2_CHANNEL_FROM_SETTINGS MIGRATE_FROM_DIR
        export INSTALL_DIR="$BATS_TEST_TMPDIR/install"
        rm -rf "$INSTALL_DIR"
        mkdir -p "$INSTALL_DIR/config"
        [ -z "$settings" ] || printf '%s\n' "$settings" > "$INSTALL_DIR/config/settings.json"
        [ -z "$env" ] || export R2_CHANNEL="$env"
        source "$RELEASE_SH"
        resolve_update_channel
        [ -z "$version" ] || match_channel_to_version "$version"
        [ "$R2_CHANNEL|${_R2_CHANNEL_TO_SEED:-}" = "$want|$seed" ] ||
            { echo "row: $name: '$R2_CHANNEL|${_R2_CHANNEL_TO_SEED:-}'"; return 1; }
    done <<'ROWS'
saved beta|{"beta_features": false,"update":{"channel":1},"language":"en"}|||beta|
saved dev, beta features off|{"beta_features": false,"update":{"channel":2}}|||dev|
saved stable beats a beta|{"update":{"channel":0}}||v1.1.0-beta.4|stable|
saved beta beats an alpha|{"update":{"channel":1}}||v1.2.0-alpha.4|beta|
no settings file||||stable|
garbage settings|{"update":{"channel":"beta"},"note":"channel: 3"}|||stable|
out-of-range channel|{"update":{"channel":9}}|||stable|
beta version|||v1.1.0-beta.4|beta|yes
rc version|||v1.1.0-rc.1|beta|yes
alpha version|||v1.2.0-alpha.4|dev|yes
stable version|||v1.0.3|stable|
no channel key|{"config_version": 9, "update": {"auto": true}}||v1.1.0-beta.4|beta|yes
env wins||stable|v1.1.0-beta.4|stable|
ROWS
}

@test "helix_effective_channel answers the app's channel table" {
    # tests/fixtures/update_channel_mapping.tsv is read by the [2147] unit test too.
    local stored want got bad=""
    while IFS="$(printf '\t')" read -r stored want; do
        case "$stored" in '#'* | '') continue ;; esac
        got=$(helix_effective_channel "$stored")
        [ "$got" = "$want" ] || bad="$bad $stored=$got(want $want)"
    done < "$BATS_TEST_DIRNAME/../fixtures/update_channel_mapping.tsv"
    [ -z "$bad" ] || fail "mismatches:$bad"
}

@test "resolve_update_channel reads through the printer_data symlink" {
    # The real file lives in printer_data; the install dir only symlinks it.
    INSTALL_DIR="$BATS_TEST_TMPDIR/install"
    unset MIGRATE_FROM_DIR
    local pd="$BATS_TEST_TMPDIR/printer_data/config/helixscreen"
    mkdir -p "$INSTALL_DIR/config" "$pd"
    printf '{"update":{"channel":1}}\n' > "$pd/settings.json"
    ln -s "$pd/settings.json" "$INSTALL_DIR/config/settings.json"
    export INSTALL_DIR

    resolve_update_channel

    [ "$R2_CHANNEL" = "beta" ]
}

@test "resolve_update_channel keeps an env-provided R2_CHANNEL" {
    export R2_CHANNEL="dev"
    unset _HELIX_RELEASE_SOURCED
    source "$RELEASE_SH"
    _settings_with_channel 1

    resolve_update_channel

    [ "$R2_CHANNEL" = "dev" ]
}

@test "get_latest_version fetches the beta manifest for a beta-channel install" {
    _settings_with_channel 1
    resolve_update_channel
    [ "$R2_CHANNEL" = "beta" ]

    # get_latest_version runs fetch_url inside a command substitution, so the
    # stub records URLs in a file rather than a shell variable.
    local fetched="$BATS_TEST_TMPDIR/fetched_urls"
    : > "$fetched"
    check_https_capability() { return 0; }
    fetch_url() {
        printf '%s\n' "$1" >> "$fetched"
        echo "$SAMPLE_MANIFEST"
    }

    result=$(get_latest_version "pi")

    [ "$result" = "v0.9.5" ]
    [ "$(cat "$fetched")" = "https://releases.helixscreen.org/beta/manifest.json" ]
}

# --- Channel of an explicit --version ---
#
# A prerelease pinned on an install with no channel of its own is a beta
# install; the channel the installer reports and writes into moonraker.conf
# has to say so.

# --- GitHub fallback for the beta/dev channels ---

RELEASES_LIST='[
  {
    "url": "https://api.github.com/repos/prestonbrown/helixscreen/releases/3",
    "tag_name": "v1.0.0",
    "draft": false,
    "prerelease": false
  },
  {
    "url": "https://api.github.com/repos/prestonbrown/helixscreen/releases/2",
    "tag_name": "v1.1.0-beta.1",
    "draft": false,
    "prerelease": true
  },
  {
    "url": "https://api.github.com/repos/prestonbrown/helixscreen/releases/1",
    "tag_name": "v1.1.0-draft",
    "draft": true,
    "prerelease": true
  }
]'

@test "parse_newest_release_tag takes the newest published tag from any payload shape" {
    local pretty="$RELEASES_LIST" name payload want got
    local stable='[{"tag_name":"v1.0.0","draft":false,"prerelease":false},{"tag_name":"v0.9.0","draft":false,"prerelease":false}]'
    local oneline='[{"tag_name":"v1.0.0","draft":false,"prerelease":false},{"tag_name":"v1.1.0-beta.1","draft":false,"prerelease":true}]'
    local prose='[{"tag_name":"v1.0.0","draft":false,"prerelease":false,"body":"fixed \"prerelease\": true handling"}]'
    local junk='not json at all'
    while read -r payload want; do
        got=$(echo "${!payload}" | parse_newest_release_tag)
        [ "$got" = "$want" ] || { echo "row: $payload: '$got'"; return 1; }
    done <<'ROWS'
pretty v1.1.0-beta.1
stable v1.0.0
oneline v1.1.0-beta.1
prose v1.0.0
junk
ROWS
}

@test "get_latest_version asks GitHub for the release list on the beta channel" {
    R2_CHANNEL=beta
    local fetched="$BATS_TEST_TMPDIR/fetched_urls"
    : > "$fetched"
    check_https_capability() { return 0; }
    fetch_url() {
        printf '%s\n' "$1" >> "$fetched"
        case "$1" in
            *releases/latest) echo '{"tag_name":"v1.0.0"}' ;;
            *) echo "$RELEASES_LIST" ;;
        esac
    }

    result=$(get_latest_version "pi")

    [ "$result" = "v1.1.0-beta.1" ]
    grep -qx "https://api.github.com/repos/prestonbrown/helixscreen/releases" "$fetched"
    # The beta channel must not ask /releases/latest, which skips prereleases.
    refute_grep "releases/latest" "$fetched"
}
