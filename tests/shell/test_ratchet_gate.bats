#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/ratchet.py, the under-baseline verdict every count ratchet
# shares. A count under its baseline passes at every stage and asks for the baseline to
# come down; nothing in the quality sweep makes it fail.

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1
}

@test "qc_ratchet_verdict passes a ratchet warning with its output and fails anything else" {
    out="$BATS_TEST_TMPDIR/out"
    printf 'first\n⚠️  grew\n' > "$out"
    run bash -c '. scripts/qc/_lib.sh; qc_ratchet_verdict 3 "$1"' _ "$out"
    [ "$status" -eq 0 ]
    contains "⚠️  grew" "$output"
    contains "blocks nothing" "$output"
    run bash -c '. scripts/qc/_lib.sh; qc_ratchet_verdict 0 "$1"' _ "$out"
    [ "$status" -eq 0 ]
    [ "$output" = "⚠️  grew" ]
    run bash -c '. scripts/qc/_lib.sh; qc_ratchet_verdict 1 "$1"' _ "$out"
    [ "$status" -eq 1 ]
    contains "first" "$output"
    run bash -c '. scripts/qc/_lib.sh; qc_ratchet_verdict 2 "$1"' _ "$out"
    [ "$status" -eq 1 ]
}

