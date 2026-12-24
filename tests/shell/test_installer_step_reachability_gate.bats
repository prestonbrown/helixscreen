#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_installer_step_reachability.py - the gate that
# fails an installer step function nothing in the flow calls.

GATE="scripts/check_installer_step_reachability.py"

setup() {
    load helpers
    cd "$BATS_TEST_DIRNAME/../.." || return 1

    # A miniature installer: a lib/ of modules plus one entry point that
    # sources them and calls main, mirroring scripts/install-dev.sh.
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/inst"
    mkdir -p "$ROOT/lib"

    cat > "$ROOT/lib/main.sh" <<'MAIN_EOF'
#!/bin/sh
main() {
    step_wired "$1"
}
MAIN_EOF

    cat > "$ROOT/lib/steps.sh" <<'STEPS_EOF'
#!/bin/sh
# A step main() actually wires in.
step_wired() {
    _helper_called "$1"
}

# An internal helper, reached only from step_wired.
_helper_called() {
    echo "$1"
}

# The bug: defined, unit-tested, never called by anything.
step_orphan() {
    echo orphan
}

# UNCALLED_OK: fixture - stands in for a deliberate compatibility alias
step_annotated() {
    echo annotated
}

# Only ever mentioned in prose like this: step_comment_only is not a call.
step_comment_only() {
    echo comment_only
}
STEPS_EOF

    cat > "$ROOT/entry.sh" <<'ENTRY_EOF'
#!/bin/sh
. lib/main.sh
. lib/steps.sh
main "$@"
ENTRY_EOF
}

run_gate() {
    run python3 "$GATE" --lib-root "$ROOT/lib" --caller "$ROOT/entry.sh"
}

# Wire the two orphans in, so a test can start from a clean fixture.
wire_everything() {
    cat > "$ROOT/lib/main.sh" <<'MAIN_EOF'
#!/bin/sh
main() {
    step_wired "$1"
    step_orphan
    step_comment_only
}
MAIN_EOF
}

@test "flags a step function with no call site (the #1343 case)" {
    run_gate
    [ "$status" -eq 1 ]
    contains "step_orphan" "$output"
    [[ "$output" == *"no production call site"* ]]
}

@test "wiring the orphans in turns the gate green" {
    wire_everything
    run_gate
    [ "$status" -eq 0 ]
    [[ "$output" == *"0 uncalled functions"* ]]
}

