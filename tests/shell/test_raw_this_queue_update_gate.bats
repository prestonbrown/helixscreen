#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for scripts/check_raw_this_queue_update.py — the raw-`this`
# queue_update gate.

GATE="scripts/check_raw_this_queue_update.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    load helpers.bash
    FIXTURE_DIR="${BATS_TEST_TMPDIR:-$(mktemp -d)}/raw_this_qu"
    mkdir -p "$FIXTURE_DIR"
}

# row SITES SOURCE [EXPECTED]: run the gate over one file and count the sites it lists.
row() {
    printf '%b\n' "$2" > "$FIXTURE_DIR/site.cpp"
    run python3 "$GATE" --list "$FIXTURE_DIR/site.cpp"
    local want_status=1
    [ "$1" -ne 0 ] || want_status=0
    [ "$status" -eq "$want_status" ] && [[ "$output" == *"${3-}"* ]] \
        && { [ "$1" -eq 0 ] || grep -qE "^ *TOTAL +$1\$" <<<"$output"; } \
        || { echo "row '$2': status $status, want $1 sites ${3-}: $output"; return 1; }
}

@test "flags every queued lambda that captures this, whatever the spelling" {
    local q='helix::ui::queue_update'
    row 1 "void f() {\n    $q([this]() { apply(); });\n}" ':2:'
    row 2 'ui::queue_update([this, tok]() { apply(); });\nqueue_update([this, x]() { apply(x); });' ':2:'
    row 1 "$q(\"A::f\", [this]() { apply(); });"
    row 1 "$q<int>(std::make_unique<int>(0), [this, api](int*) { load(); });"
    row 1 "$q(\"A::f\",\n    [this, s = p[0]]() { update(s); });" ':2:'
    row 1 "$q([&]() { member_ = 1; });" '[&]'
    row 1 "$q([=]() { member_ = v; });" '[=]'
    row 2 "$q([&, x]() { member_ = x; });\n$q([=, &x]() { member_ = x; });" '[&]'
    contains '[=]' "$output"
    row 1 "$q([*this]() { use(member_); });" '*this'
    row 1 "$q([this, c]() {\n    schedule([this]() { finish(); });\n});" ':1:'
}

@test "quiet on guarded calls, by-value captures, comments and strings" {
    local q='helix::ui::queue_update'
    row 0 'api->create(name, lifetime_.bg_cb("ok", [this](const V& v) { done(v); }));'
    row 0 'tok.defer("a", [this, c]() { apply(c); });\nguard_.defer("b", [this]() { refresh(); });\nlifetime_.defer("c", [this]() { paint(); });'
    row 0 "$q([]() { set(1); });"
    row 0 "$q([progress, name]() { set(progress); });"
    row 0 "$q([&ctx]() { ctx.apply(); });"
    row 0 "$q([msg = err.message, cb = std::move(cb)]() { cb(msg); });"
    row 0 "$q(rows_[i], std::move(d), [](int*) { done(); });"
    row 0 "// was: $q([this]() { apply(); });\n/* also: $q([this, x]() { apply(x); }); */"
    row 0 "spdlog::debug(\"use $q([this]() {{ }}) here\");"
    row 0 '// Callers must use ui_queue_update() here.\nlifetime_.bg_cb("A::f", [this]() { apply(); });'
}

@test "QUEUE_RAW_THIS_OK covers its own call and no other" {
    local q='helix::ui::queue_update' ok='// QUEUE_RAW_THIS_OK: singleton'
    row 0 "$q([this]() { apply(); });  $ok"
    row 0 "$ok\n$q([this]() { apply(); });"
    row 0 "$q(\"A::f\",  $ok\n    [this]() { apply(); });"
    row 1 "$q([this]() { apply(); });  $ok\n$q([this]() { again(); });" ':2:'
    # A trailing comment belongs to its own line only.
    row 1 "int x = 0;  $ok\n$q([this]() { apply(); });" ':2:'
}

@test "--max-allowed below the count fails: the ratchet only turns one way" {
    printf '%s\n' '
void A::f() {
    helix::ui::queue_update([this]() { apply(); });
    helix::ui::queue_update([this, x]() { apply(x); });
    helix::ui::queue_update([this, y]() { apply(y); });
}' > "$FIXTURE_DIR/over.cpp"
    run python3 "$GATE" --max-allowed 2 "$FIXTURE_DIR/over.cpp"
    [ "$status" -eq 1 ]
    [[ "$output" == *'exceeds baseline'* ]]
}

@test "catches all nine sites in ui_spool_wizard.cpp as it stood before d54a943e5" {
    cp "$BATS_TEST_DIRNAME/fixtures/ui_spool_wizard_pre_d54a943e5.cpp.txt" \
       "$FIXTURE_DIR/spool_wizard_pre.cpp"
    run python3 "$GATE" --list "$FIXTURE_DIR/spool_wizard_pre.cpp"
    [ "$status" -eq 1 ]
    [[ "$output" == *'TOTAL       9'* ]]
}

GATE_ABS="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)/scripts/check_raw_this_queue_update.py"

setup_tmp_repo() {
    TMP_REPO="$(mktemp -d "${BATS_TEST_TMPDIR:-${BATS_TMPDIR:-/tmp}}/raw-this-XXXXXX")"
    cd "$TMP_REPO" || return 1
    git init -q
    git config user.email "test@example.com"
    git config user.name "Test"
    mkdir -p src/printer
    printf 'void f() {\n    helix::ui::queue_update([x]() { x->run(); });\n}\n' \
        > src/printer/foo.cpp
    git add -A && git commit -qm base
}

@test "--staged-only catches a violation in the STAGED blob, not a reverted working file" {
    setup_tmp_repo
    printf 'void f() {\n    helix::ui::queue_update([this]() { this->run(); });\n}\n' \
        > src/printer/foo.cpp
    git add src/printer/foo.cpp
    printf 'void f() {\n    helix::ui::queue_update([x]() { x->run(); });\n}\n' \
        > src/printer/foo.cpp
    run python3 "$GATE_ABS" --staged-only --max-allowed 0 --summary
    [ "$status" -eq 1 ]
    [[ "$output" == *'exceeds baseline'* ]]
}
