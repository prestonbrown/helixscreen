#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later

@test "launcher binary selection suite passes and runs all 8 checks" {
    run bash tests/test_launcher_select.sh
    [ "$status" -eq 0 ] && [[ "$output" == *"Total tests: 8"* ]] || { echo "$output"; return 1; }
}
