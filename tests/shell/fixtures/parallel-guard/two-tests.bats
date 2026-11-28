#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Two tests of nothing, for test_bats_parallel_guard.bats: it runs the real
# bats on this file to see whether the suite's setup lets the run start.

@test "the first test" {
    [ 1 -eq 1 ]
}

@test "the second test" {
    [ 2 -eq 2 ]
}
