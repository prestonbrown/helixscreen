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
    run env -i PATH=/usr/bin:/bin bash "$SCRIPT" --platform nope
    [ "$status" -eq 1 ]
    contains "Invalid platform" "$output"
    lacks "aws CLI not found" "$output"
}
