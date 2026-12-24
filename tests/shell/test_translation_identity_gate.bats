#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_translation_identity.py — the base-locale key
# identity gate.

load helpers

GATE="scripts/check_translation_identity.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/trans_identity"
    mkdir -p "$FIXTURE_DIR"
}

write_yml() {
    printf '%s\n' "$1" > "$FIXTURE_DIR/en.yml"
    run python3 "$GATE" --file "$FIXTURE_DIR/en.yml"
}

@test "flags a semantic key whose value differs" {
    write_yml 'locale: en
translations:
  prints: prints
  pre_print_option.timelapse.label: Timelapse'
    [ "$status" -eq 1 ]
    [[ "$output" == *"pre_print_option.timelapse.label"* ]]
}
