#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/dev-release.sh: --platform is checked against one list, and that list
# also builds the usage text and the error message.

load helpers

SCRIPT="scripts/dev-release.sh"

@test "dev-release rejects an unknown platform and lists the valid ones" {
    run bash "$SCRIPT" --platform bogus
    [ "$status" -eq 1 ]
    contains "Invalid platform 'bogus'" "$output"
    contains "pi, pi32, ad5m, cc1, k1, or all" "$output"
}

@test "dev-release usage names every platform the check accepts" {
    run bash "$SCRIPT" --help
    [ "$status" -eq 0 ]
    contains 'pi, pi32, ad5m, cc1, k1, or "all"' "$output"
}

@test "dev-release checks the platform before it asks for any tool or credential" {
    # The sandbox shims stay first: env -i also drops the exported function layer.
    run env -i PATH="$HELIX_TEST_SANDBOX_BIN:/usr/bin:/bin" \
        HELIX_TEST_SANDBOX_LEDGER="$HELIX_TEST_SANDBOX_LEDGER" bash "$SCRIPT" --platform nope
    [ "$status" -eq 1 ]
    contains "Invalid platform" "$output"
    lacks "aws CLI not found" "$output"
}
