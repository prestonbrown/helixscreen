#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the grid-metrics-single-source rule of
# scripts/check_source_rules.py: only GridEditMode::current_metrics() computes
# grid dimensions, so grid_edit_mode.cpp holds at most 2 such lines.

GATE="scripts/check_source_rules.py --rule grid-metrics-single-source"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/grid_metrics"
    mkdir -p "$FIXTURE_DIR/src/ui/home"
}

# Write $1 into the fixture's src/ui/home/grid_edit_mode.cpp and run the rule on the fixture.
run_gate() {
    printf '%s\n' "$1" > "$FIXTURE_DIR/src/ui/home/grid_edit_mode.cpp"
    run python3 $GATE --root "$FIXTURE_DIR"
}

@test "fails on a fixture with three or more call sites" {
    run_gate 'int f(UiBreakpoint bp) {
    int cols = GridLayout::get_cols(bp);
    int rows = GridLayout::get_rows(bp);
    return cols + rows;
}
int g(UiBreakpoint bp) {
    return GridLayout::get_cols(bp);
}'
    [ "$status" -eq 1 ]
    contains "3 grid-dimension call sites" "$output"
    [[ "$output" == *"case.cpp"* || "$output" == *"grid_edit_mode.cpp"* ]]
}

@test "fails rather than silently passing when the target file is missing" {
    # No run_gate call — the fixture's src/ui/home/grid_edit_mode.cpp never gets
    # written, so the rule must report the miss, not exit 0.
    run python3 $GATE --root "$FIXTURE_DIR"
    [ "$status" -eq 1 ]
    [[ "$output" == *"not found"* ]]
}
