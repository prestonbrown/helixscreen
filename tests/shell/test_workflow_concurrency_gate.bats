#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# A long-running workflow that fires on every push to a shared branch namespace
# needs two things, or the runner queue becomes the bottleneck for everyone.

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    source tests/shell/helpers.bash
}

@test "the long-running workflows do not cancel their in-flight run on main" {
    local checked=0
    for wf in .github/workflows/build.yml .github/workflows/esp32-build.yml \
              .github/workflows/quality.yml .github/workflows/apple.yml; do
        [ -f "$wf" ] || fail "$wf: missing"
        checked=$((checked + 1))
        run python3 -c "
import yaml
cancel = str(yaml.safe_load(open('$wf'))['concurrency']['cancel-in-progress'])
assert cancel != 'True', (
    'cancels in-flight everywhere, so a burst of pushes to main completes '
    'nothing: cancel-in-progress=%s' % cancel)
assert 'refs/heads/main' in cancel, (
    'nothing exempts main from cancellation: cancel-in-progress=%s' % cancel)
"
        [ "$status" -eq 0 ] || fail "$wf: $output"
    done
    [ "$checked" -eq 4 ] || fail "examined $checked workflows, expected 4"
}
