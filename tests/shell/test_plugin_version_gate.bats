#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for check_plugin_version.py and its qc_plugin_version wiring: plugin
# code that differs from the last release under the same PLUGIN_VERSION fails.

load helpers

setup() {
    CHECK="$BATS_TEST_DIRNAME/../../scripts/check_plugin_version.py"
    ROOT="$BATS_TEST_TMPDIR/repo"
    mkdir -p "$ROOT/moonraker-plugin/klippy" "$ROOT/moonraker-plugin/tests"
    g init -q
    printf 'PLUGIN_VERSION = "1.5.4"\n' > "$ROOT/moonraker-plugin/helix_print.py"
    printf 'x = 1\n' > "$ROOT/moonraker-plugin/klippy/mod.py"
    printf 'x = 1\n' > "$ROOT/moonraker-plugin/tests/test_a.py"
    commit
}

g() { git -C "$ROOT" -c user.name=t -c user.email=t@t -c core.hooksPath=.git/hooks "$@"; }
commit() { g add moonraker-plugin; g commit -qm c; }

@test "changed plugin code under the released version fails, naming the file" {
    g tag v1.0.0
    printf 'x = 2\n' > "$ROOT/moonraker-plugin/klippy/mod.py"
    commit
    run python3 "$CHECK" --repo-root "$ROOT"
    [ "$status" -eq 1 ]
    [[ "$output" == *"moonraker-plugin/klippy/mod.py"* ]]
}

@test "changed plugin code under a new version passes" {
    g tag v1.0.0
    printf 'x = 2\n' > "$ROOT/moonraker-plugin/klippy/mod.py"
    printf 'PLUGIN_VERSION = "1.5.5"\n' > "$ROOT/moonraker-plugin/helix_print.py"
    commit
    run python3 "$CHECK" --repo-root "$ROOT"
    [ "$status" -eq 0 ]
}

@test "a change to the plugin's tests needs no new version" {
    g tag v1.0.0
    printf 'x = 2\n' > "$ROOT/moonraker-plugin/tests/test_a.py"
    commit
    run python3 "$CHECK" --repo-root "$ROOT"
    [ "$status" -eq 0 ]
}

@test "a tree with no release tag fails instead of passing unchecked" {
    run python3 "$CHECK" --repo-root "$ROOT"
    [ "$status" -eq 1 ]
    [[ "$output" == *"no release tag"* ]]
}

@test "a release line compares with its own last tag, not a newer line's" {
    g branch line
    g tag v1.1.0
    printf 'PLUGIN_VERSION = "1.6.0"\n' > "$ROOT/moonraker-plugin/helix_print.py"
    commit
    g tag v1.2.0-beta.1
    g checkout -q line
    run python3 "$CHECK" --repo-root "$ROOT"
    [ "$status" -eq 0 ]
    printf 'x = 2\n' > "$ROOT/moonraker-plugin/klippy/mod.py"
    commit
    run python3 "$CHECK" --repo-root "$ROOT"
    [ "$status" -eq 1 ]
    [[ "$output" == *"since v1.1.0"* ]]
}

@test "qc_plugin_version is wired into the quality checks and triggers on plugin code" {
    grep -q ' qc_plugin_version ' "$BATS_TEST_DIRNAME/../../scripts/quality-checks.sh"
    run qc_trigger plugin_version
    [ "$status" -eq 0 ]
    [[ "moonraker-plugin/helix_print.py" =~ $output ]] || fail "the trigger misses the plugin"
    [[ "moonraker-plugin/klippy/helix_pa_gauge.py" =~ $output ]] || fail "the trigger misses klippy/"
    [[ ! "moonraker-plugin/tests/test_a.py" =~ $output ]]
}
