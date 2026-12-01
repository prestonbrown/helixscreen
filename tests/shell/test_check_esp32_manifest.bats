#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/check-esp32-manifest.sh: the manifest's ESP32 entries agree with the
# zips on disk.

load helpers

SCRIPT="scripts/check-esp32-manifest.sh"

setup() {
    TEST_DIR="$(mktemp -d)"
    ZIP="$TEST_DIR/helixscreen-esp32-ktouch-v0.9.5.zip"
    printf 'PK\003\004dummyzip' > "$ZIP"
    SHA=$(sha256sum "$ZIP" | cut -d' ' -f1)
    APP="$TEST_DIR/helixscreen-esp32-ktouch-app-v0.9.5.bin"
    STORAGE="$TEST_DIR/helixscreen-esp32-ktouch-storage-v0.9.5.bin"
    printf 'app image' > "$APP"
    printf 'storage image!' > "$STORAGE"
}

# The esp32-ktouch entry for the zip, its app and its storage image, all as built.
entry() {
    local app_sha storage_sha
    app_sha=$(sha256sum "$APP" | cut -d' ' -f1)
    storage_sha=$(sha256sum "$STORAGE" | cut -d' ' -f1)
    printf ',"esp32-ktouch":{"url":"https://h/p/helixscreen-esp32-ktouch-v0.9.5.zip","sha256":"%s",' "$SHA"
    printf '"app":{"url":"https://h/p/%s","sha256":"%s","size":%s},' \
        "$(basename "$APP")" "$app_sha" "$(wc -c < "$APP" | tr -d ' ')"
    printf '"storage":{"url":"https://h/p/%s","sha256":"%s","size":%s}}' \
        "$(basename "$STORAGE")" "$storage_sha" "$(wc -c < "$STORAGE" | tr -d ' ')"
}

teardown() {
    rm -rf "$TEST_DIR"
}

manifest() {
    printf '{"assets":{"pi":{"url":"u","sha256":"x"}%s}}' "$1" > "$TEST_DIR/m.json"
}

@test "check-esp32-manifest.sh passes shellcheck" {
    command -v shellcheck &>/dev/null || skip "shellcheck not installed"
    shellcheck "$SCRIPT"
}

@test "a matching entry passes" {
    manifest "$(entry)"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a zip whose app or storage image was not built fails" {
    manifest "$(entry)"
    rm "$STORAGE"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"built no helixscreen-esp32-ktouch-storage-v0.9.5.bin"* ]] || fail "$output"
}

@test "an app or storage entry that does not match its image fails" {
    manifest "$(entry)"
    printf 'another app image' > "$APP"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"esp32-ktouch.app does not match"* ]] || fail "$output"
}

@test "a manifest without the app and storage entries fails" {
    manifest ",\"esp32-ktouch\":{\"url\":\"https://h/p/helixscreen-esp32-ktouch-v0.9.5.zip\",\"sha256\":\"$SHA\"}"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"no esp32-ktouch.app entry"* ]] || fail "$output"
    [[ "$output" == *"no esp32-ktouch.storage entry"* ]] || fail "$output"
}

@test "no zip and no entry passes" {
    rm "$ZIP"
    manifest ""
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -eq 0 ]
}

@test "a zip with no entry fails" {
    manifest ""
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"no esp32-ktouch entry"* ]]
}

@test "a wrong sha256 fails" {
    manifest ",\"esp32-ktouch\":{\"url\":\"https://h/p/helixscreen-esp32-ktouch-v0.9.5.zip\",\"sha256\":\"$(printf '0%.0s' {1..64})\"}"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"does not match"* ]]
}

@test "a url for another file fails" {
    manifest ",\"esp32-ktouch\":{\"url\":\"https://h/p/other.zip\",\"sha256\":\"$SHA\"}"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"does not end in"* ]]
}

@test "an entry with no zip fails" {
    rm "$ZIP"
    manifest ",\"esp32-ktouch\":{\"url\":\"https://h/p/helixscreen-esp32-ktouch-v0.9.5.zip\",\"sha256\":\"$SHA\"}"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ]
    [[ "$output" == *"built no matching zip"* ]]
}
