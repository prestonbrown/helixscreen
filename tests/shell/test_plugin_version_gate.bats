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

@test "changed plugin code needs a new version; changed plugin tests do not" {
    local file version want base
    base=$(g rev-parse HEAD)
    while IFS='|' read -r file version want; do
        echo "row: $file"
        g reset -q --hard "$base"
        g tag -f v1.0.0 >/dev/null
        printf 'x = 2\n' > "$ROOT/moonraker-plugin/$file"
        printf 'PLUGIN_VERSION = "%s"\n' "$version" > "$ROOT/moonraker-plugin/helix_print.py"
        commit
        run python3 "$CHECK" --repo-root "$ROOT"
        [ "$status" -eq "$want" ] || { echo "row: $file $version: $output"; return 1; }
        [ "$want" -eq 0 ] || contains "moonraker-plugin/$file" "$output"
    done <<'ROWS'
klippy/mod.py|1.5.4|1
klippy/mod.py|1.5.5|0
tests/test_a.py|1.5.4|0
ROWS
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
