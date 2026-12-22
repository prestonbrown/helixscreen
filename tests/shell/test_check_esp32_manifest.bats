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
    MAIN="$TEST_DIR/helixscreen-esp32-ktouch-main-v0.9.5.bin"
    STORAGE="$TEST_DIR/helixscreen-esp32-ktouch-storage-v0.9.5.bin"
    printf 'main image' > "$MAIN"
    printf 'storage image!' > "$STORAGE"
}

# The esp32-ktouch entry for the zip, its main and its storage image, all as built.
entry() {
    local main_sha storage_sha
    main_sha=$(sha256sum "$MAIN" | cut -d' ' -f1)
    storage_sha=$(sha256sum "$STORAGE" | cut -d' ' -f1)
    printf ',"esp32-ktouch":{"url":"https://h/p/helixscreen-esp32-ktouch-v0.9.5.zip","sha256":"%s",' "$SHA"
    printf '"main":{"url":"https://h/p/%s","sha256":"%s","size":%s},' \
        "$(basename "$MAIN")" "$main_sha" "$(wc -c < "$MAIN" | tr -d ' ')"
    printf '"storage":{"url":"https://h/p/%s","sha256":"%s","size":%s}}' \
        "$(basename "$STORAGE")" "$storage_sha" "$(wc -c < "$STORAGE" | tr -d ' ')"
}

teardown() {
    rm -rf "$TEST_DIR"
}

manifest() {
    printf '{"assets":{"pi":{"url":"u","sha256":"x"}%s}}' "$1" > "$TEST_DIR/m.json"
}

@test "a matching entry passes" {
    manifest "$(entry)"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -eq 0 ] || fail "$output"
}

# The zip's entry alone, with a url and sha256 of the caller's choosing.
bare() { printf ',"esp32-ktouch":{"url":"https://h/p/%s","sha256":"%s"}' "$1" "$2"; }

# Each row breaks a good manifest or its files one way.
@test "a manifest that disagrees with the built files fails, saying how" {
    local row edit want zip=helixscreen-esp32-ktouch-v0.9.5.zip good
    good=$(entry)
    for row in \
        'manifest "$good"; rm "$STORAGE"|built no helixscreen-esp32-ktouch-storage-v0.9.5.bin' \
        'manifest "$good"; echo other > "$MAIN"|esp32-ktouch.main does not match' \
        'manifest "$(bare $zip $SHA)"|no esp32-ktouch.main entry' \
        'manifest "$(bare $zip $SHA)"|no esp32-ktouch.storage entry' \
        'manifest ""|no esp32-ktouch entry' \
        'manifest "$(bare $zip 0000)"|does not match' \
        'manifest "$(bare other.zip $SHA)"|does not end in' \
        'manifest "$(bare $zip $SHA)"; rm "$ZIP"|built no matching zip'; do
        IFS='|' read -r edit want <<<"$row"
        teardown
        setup
        eval "$edit"
        run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
        [ "$status" -ne 0 ] && [[ "$output" == *"$want"* ]] || { echo "row: $row: $output"; return 1; }
    done
}

@test "a manifest longer than the recovery app reads fails" {
    local notes
    notes=$(head -c 34000 /dev/zero | tr '\0' 'x')
    printf '{"notes":"%s","assets":{%s}}' "$notes" "$(entry | cut -c2-)" > "$TEST_DIR/m.json"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -ne 0 ] || fail "passed a manifest the recovery app cannot read"
    [[ "$output" == *"reads at most 32768"* ]] || fail "$output"

    notes=$(head -c 31000 /dev/zero | tr '\0' 'x')
    printf '{"notes":"%s","assets":{%s}}' "$notes" "$(entry | cut -c2-)" > "$TEST_DIR/m.json"
    run bash "$SCRIPT" "$TEST_DIR/m.json" "$TEST_DIR"
    [ "$status" -eq 0 ] || fail "$output"
}
