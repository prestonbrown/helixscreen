#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/generate-manifest.sh
# Verifies manifest JSON generation from release zips.

load helpers

SCRIPT="scripts/generate-manifest.sh"

# A stand-in release zip whose bytes differ per name, so digests tell them apart.
make_zip() {
    printf 'PK\003\004%s' "$1" > "$2"
}

run_manifest() {
    run bash "$SCRIPT" \
        --version "${2:-0.9.5}" --tag "v${2:-0.9.5}" --notes "Test release" \
        --dir "$1" \
        --base-url "https://releases.helixscreen.org/dev" \
        --output "$1/manifest.json"
}

setup() {
    TEST_DIR="$BATS_TEST_TMPDIR/release"
    mkdir -p "$TEST_DIR"
    for plat in pi pi32 ad5m k1; do
        make_zip "$plat" "$TEST_DIR/helixscreen-${plat}.zip"
    done
}

@test "a directory of platform zips and stray tarballs makes a manifest of the zips alone" {
    echo x | gzip > "$TEST_DIR/helixscreen-pi-v0.9.5.tar.gz"
    echo x | gzip > "$TEST_DIR/helixscreen-x86-v0.9.5.tar.gz"
    run_manifest "$TEST_DIR"
    [ "$status" -eq 0 ] || fail "generate-manifest.sh exited $status: $output"

    local m="$TEST_DIR/manifest.json"
    [ "$(jq -r '[.version, .tag, .notes] | join("|")' "$m")" = "0.9.5|v0.9.5|Test release" ]
    [[ "$(jq -r .published_at "$m")" =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}T ]] || fail "published_at: $(cat "$m")"
    [ "$(jq -r '.assets | keys | join(" ")' "$m")" = "ad5m k1 pi pi32" ] || fail "platforms: $(cat "$m")"
    # The installer looks a platform up by url, so url, sha256 and size mirror the zip fields.
    jq -e 'all(.assets[]; .url == .zip_url and .sha256 == .zip_sha256 and .size == .zip_size)' "$m" >/dev/null
    [ -z "$(jq -r '.. | strings | select(endswith(".tar.gz"))' "$m")" ] || fail "manifest names a tarball"
    local zip="$TEST_DIR/helixscreen-pi.zip"
    [ "$(jq -r '.assets.pi | "\(.zip_url) \(.zip_sha256) \(.zip_size)"' "$m")" = \
        "https://releases.helixscreen.org/dev/helixscreen-pi.zip $(sha256sum "$zip" | cut -d' ' -f1) $(wc -c < "$zip" | tr -d ' ')" ] ||
        fail "pi zip fields: $(cat "$m")"
}

@test "the ESP32 zip and its app, main and storage images are listed as esp32-ktouch" {
    make_zip esp32 "$TEST_DIR/helixscreen-esp32-ktouch-v0.9.5.zip"
    local part f
    for part in app main storage; do
        printf '%s image' "$part" > "$TEST_DIR/helixscreen-esp32-ktouch-${part}-v0.9.5.bin"
    done
    # Another version is never listed under this one.
    make_zip esp32 "$TEST_DIR/helixscreen-esp32-ktouch-v0.9.4.zip"
    printf 'old' > "$TEST_DIR/helixscreen-esp32-ktouch-app-v0.9.4.bin"
    run_manifest "$TEST_DIR"

    local m="$TEST_DIR/manifest.json"
    [ "$(jq -r '.assets | keys | join(" ")' "$m")" = "ad5m esp32-ktouch k1 pi pi32" ] || fail "$(cat "$m")"
    for part in "" app main storage; do
        f="$TEST_DIR/helixscreen-esp32-ktouch-v0.9.5.zip"
        [ -z "$part" ] || f="$TEST_DIR/helixscreen-esp32-ktouch-${part}-v0.9.5.bin"
        [ "$(jq -r --arg p "$part" '.assets["esp32-ktouch"] | (if $p == "" then . else .[$p] end) | "\(.url) \(.sha256) \(.size)"' "$m")" = \
            "https://releases.helixscreen.org/dev/$(basename "$f") $(sha256sum "$f" | cut -d' ' -f1) $(wc -c < "$f" | tr -d ' ')" ] ||
            fail "${part:-zip}: $(cat "$m")"
    done
    # An image is flashed, never self-installed: no zip_* fields an updater
    # could mistake for a package.
    run jq -e '.assets["esp32-ktouch"] | has("zip_url")' "$m"
    [ "$status" -ne 0 ]
}

@test "a directory with no release asset, or only an ESP32 zip, exits non-zero" {
    local dir="$BATS_TEST_TMPDIR/bare"
    mkdir -p "$dir"
    echo unrelated > "$dir/README.txt"
    echo unrelated > "$dir/helixscreen-notes.txt"
    run_manifest "$dir"
    [ "$status" -ne 0 ] || fail "a manifest was produced from no assets"
    make_zip esp32 "$dir/helixscreen-esp32-ktouch-v0.9.5.zip"
    run_manifest "$dir"
    [ "$status" -ne 0 ]
}

@test "hyphenated platform keys stay whole, and the k1/ad5x aliases match the mips zip" {
    # One MIPS archive ships under three names, so binaries reporting retired
    # keys keep updating. Hyphenated names are whole platform keys.
    local zip_dir="$BATS_TEST_TMPDIR/hyphens" plat
    mkdir -p "$zip_dir"
    for plat in snapmaker-u1 android-arm64 x86-desktop; do
        make_zip "$plat" "$zip_dir/helixscreen-${plat}.zip"
    done
    run_manifest "$zip_dir" "1.1.0-beta.1"
    [ "$status" -eq 0 ] || fail "generate-manifest.sh exited $status: $output"
    [ "$(jq -r '.assets | keys | join(",")' "$zip_dir/manifest.json")" = "android-arm64,snapmaker-u1,x86-desktop" ]

    local alias_dir="$BATS_TEST_TMPDIR/aliases"
    mkdir -p "$alias_dir"
    make_zip mips "$alias_dir/helixscreen-mips.zip"
    cp "$alias_dir/helixscreen-mips.zip" "$alias_dir/helixscreen-k1.zip"
    cp "$alias_dir/helixscreen-mips.zip" "$alias_dir/helixscreen-ad5x.zip"
    run_manifest "$alias_dir" "1.1.0"
    [ "$status" -eq 0 ] || fail "generate-manifest.sh exited $status: $output"

    local mips_sha
    mips_sha=$(jq -re '.assets.mips.zip_sha256' "$alias_dir/manifest.json")
    for key in k1 ad5x; do
        run jq -re --arg k "$key" '.assets[$k].zip_sha256' "$alias_dir/manifest.json"
        [ "$status" -eq 0 ] || fail "$key entry missing from the manifest"
        [ "$output" = "$mips_sha" ] || fail "$key digest differs from mips"
    done
}

@test "--installer lists the release's install.sh under the signature, at its versioned URL" {
    printf '#!/bin/sh\necho installer\n' > "$TEST_DIR/install.sh"
    run bash "$SCRIPT" --version 0.9.5 --tag v0.9.5 --notes n --dir "$TEST_DIR" \
        --base-url "https://releases.helixscreen.org/releases/v0.9.5" \
        --output "$TEST_DIR/manifest.json" --installer "$TEST_DIR/install.sh"
    [ "$status" -eq 0 ]
    [ "$(jq -r .installer.url "$TEST_DIR/manifest.json")" = "https://releases.helixscreen.org/releases/v0.9.5/install.sh" ]
    [ "$(jq -r .installer.sha256 "$TEST_DIR/manifest.json")" = "$(sha256sum "$TEST_DIR/install.sh" | awk '{print $1}')" ]
    [ "$(jq -r .installer.size "$TEST_DIR/manifest.json")" = "$(wc -c < "$TEST_DIR/install.sh" | tr -d ' ')" ]

    run_manifest "$TEST_DIR"
    [ "$(jq 'has("installer")' "$TEST_DIR/manifest.json")" = false ]

    run bash "$SCRIPT" --version 0.9.5 --tag v0.9.5 --notes n --dir "$TEST_DIR" \
        --base-url "https://x" --output "$TEST_DIR/manifest.json" --installer "$TEST_DIR/missing.sh"
    [ "$status" -ne 0 ]
}
