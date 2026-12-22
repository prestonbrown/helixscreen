#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_translation_identity.py — the base-locale key
# identity gate.
#
# English loads NO translation pack at runtime (translation_loader.cpp skips
# kIdentityLocale): lv_translation_get() returns the tag on a miss, which only
# renders correct UI when the tag IS the English string. A semantic key
# (value != key) ships a raw dotted identifier to English users — v0.99.114
# showed "pre_print_option.timelapse.label" on the timelapse toggle row and
# raw tour.step.* strings across the whole first-run tour.
#
# These tests pin both halves of the contract: the gate must FAIL on a
# non-identity entry (the shipped bug), and must STAY SILENT on the shapes a
# healthy en.yml legitimately contains — non-en locales are not its business,
# and values that merely quote/fold differently than their key are fine as
# long as the parsed strings match.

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

# must catch

@test "flags a semantic key whose value differs" {
    write_yml 'locale: en
translations:
  prints: prints
  pre_print_option.timelapse.label: Timelapse'
    [ "$status" -eq 1 ]
    [[ "$output" == *"pre_print_option.timelapse.label"* ]]
}

# must stay quiet

# malformed inputs

# the repo's own state
