#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-test for scripts/audit_codebase.sh --files - the memory-safety audit's
# pre-commit mode (quality-checks.sh's qc_mem_safety calls it this way).
#
# --files names the staged set (`git diff --cached --name-only`), but every
# check in FILE MODE greps a path on disk. Stage a violation and then revert
# the working file to something clean, and a plain `grep "$f"` finds the clean
# copy and reports nothing while the bad blob commits. This pins that the
# script instead scans each staged file's INDEX content.

GATE="scripts/audit_codebase.sh"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    GATE_ORIG="$(pwd)/$GATE"
}

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/audit-staged-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p src/ui
    printf 'void f() {\n    int x = 1;\n}\n' > src/ui/ui_panel_foo.cpp
    git add -A && git commit -qm base
}

# The path holds a space: audit_codebase.sh's own file filters must keep it whole.
@test "--files judges the STAGED blob, not a reverted working file" {
    setup_tmp_repo
    local f="src/ui/my dir/ui_panel_widget.cpp"
    mkdir -p "src/ui/my dir"
    printf 'void f() {\n    lv_obj_t* o = lv_obj_create(NULL);\n    lv_obj_set_user_data(o, new int(5));\n}\n' > "$f"
    git add "$f"
    printf 'void f() {\n    int x = 1;\n}\n' > "$f"
    run bash "$GATE_ORIG" --files "$f"
    [ "$status" -eq 1 ]
    [[ "$output" == *"allocates user_data with 'new' but has no LV_EVENT_DELETE handler"* ]]
}
