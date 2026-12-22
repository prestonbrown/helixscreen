#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs tests/test_launcher_select.sh, which exercises app_display_backend() in
# scripts/helix-launcher.sh — the choice between helix-screen's EGL, DRM and
# fbdev rungs.
#
# The harness there extracts the real functions out of the launcher with sed
# and drives them against mock binaries, so it needs a shell rather than bats
# assertions. This wrapper is what puts it in `make test-shell`; without it the
# suite runs and the launcher's selection logic is covered by nothing.

@test "launcher binary selection suite passes and runs all 8 checks" {
    run bash tests/test_launcher_select.sh
    [ "$status" -eq 0 ] && [[ "$output" == *"Total tests: 8"* ]] || { echo "$output"; return 1; }
}
