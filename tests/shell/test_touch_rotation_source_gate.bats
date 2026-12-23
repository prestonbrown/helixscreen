#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for the touch-rotation-source rule of scripts/check_source_rules.py — the gate keeping the
# display backends' stored-touch-range check on the APPLIED display rotation
# rather than the `/display/rotate` config key.

load helpers

GATE="scripts/check_source_rules.py --rule touch-rotation-source"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/src/platform/display"

    # Both backends in their correct form: ask the display, and mention the key
    # only in prose.
    for f in display_backend_fbdev display_backend_drm; do
        cat > "$ROOT/src/platform/display/$f.cpp" <<'EOF'
// Asked of the display, not of `/display/rotate`, because the key is only the
// request and differs from the applied rotation both ways.
void create_input_pointer() {
    const int applied_rotation = display_rotation_degrees();
    if (applied_rotation != 0) {
        ignore_stored_range();
    }
}
EOF
    done
}

run_gate() {
    run python3 $GATE --root "$ROOT"
}

@test "flags a backend back on the config key, without the helper, or missing" {
    local backend body says dir="$ROOT/src/platform/display"
    cp "$dir/display_backend_fbdev.cpp" "$BATS_TEST_TMPDIR/good.cpp"
    while IFS='|' read -r backend body says; do
        cp "$BATS_TEST_TMPDIR/good.cpp" "$dir/display_backend_fbdev.cpp"
        cp "$BATS_TEST_TMPDIR/good.cpp" "$dir/display_backend_drm.cpp"
        if [ -n "$body" ]; then
            printf 'void create_input_pointer() { %s }\n' "$body" > "$dir/display_backend_$backend.cpp"
        else
            rm "$dir/display_backend_$backend.cpp"
        fi
        run_gate
        [ "$status" -eq 1 ] && [[ "$output" == *"$says"* && "$output" == *"display_backend_$backend"* ]] ||
            { echo "row $backend '$body': $output"; return 1; }
    done <<'ROWS'
fbdev|if (Config::get_instance()->get<int>("/display/rotate", 0)) ignore_stored_range();|reads /display/rotate
drm|apply_stored_range();|no call to display_rotation_degrees
drm||missing
ROWS
}
