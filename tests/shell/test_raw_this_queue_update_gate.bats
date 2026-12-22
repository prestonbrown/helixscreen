#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_raw_this_queue_update.py — the raw-`this`
# queue_update gate.
#
# The gate exists because a queued lambda runs at the next process_pending()
# tick whether or not the object it captured is still alive. That is #1146:
# MoonrakerAPI::notify_build_volume_changed() queued `[this, …]`,
# ~MoonrakerAPI deinited the subject, and a later unrelated test drained the
# corpse — so the SIGSEGV landed on an innocent test and cost days.
#
# These tests pin both halves of the contract. The positive half is the shape
# that crashes, including the two spellings a `grep '\[this'` cannot see: a
# capture list on its own line, and the default captures `[&]` / `[=]`. The
# negative half is every correct idiom already in the tree — `lifetime_.bg_cb`,
# `tok.defer`, and by-value/init captures. A gate that fires on those is a gate
# that gets switched off, which is how the debt stops shrinking.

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

# ratchet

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

# the real tree

@test "catches all nine sites in ui_spool_wizard.cpp as it stood before d54a943e5" {
    # The strongest test in the file: a real file, a real fix, a known count.
    # Synthetic fixtures only prove the detector matches what its author
    # imagined; this proves it matches what actually shipped broken.
    #
    # The broken source is vendored rather than read back with `git show`: CI
    # checks out at fetch-depth 1, so the old object does not exist on the
    # runner and the test would fail on the fetch, never reaching the detector. Vendoring also keeps it
    # working in worktrees, archive exports, and any shallow clone.
    #
    # Stored .cpp.txt and copied to .cpp here on purpose. The gate filters
    # explicit paths by extension, so scanning the fixture in place would report
    # zero sites and exit 0 — a silent pass. The .txt suffix also keeps a
    # deliberately-broken file out of clang-format and the src/ tree scans.
    cp "$BATS_TEST_DIRNAME/fixtures/ui_spool_wizard_pre_d54a943e5.cpp.txt" \
       "$FIXTURE_DIR/spool_wizard_pre.cpp"
    run python3 "$GATE" --list "$FIXTURE_DIR/spool_wizard_pre.cpp"
    [ "$status" -eq 1 ]
    [[ "$output" == *'TOTAL       9'* ]]
}

# --staged-only content
#
# --staged-only picks its file SET from `git diff --cached`, but must read
# each file's STAGED content (the index blob), not the working tree. Stage a
# violation and then revert the working file to something clean, and a gate
# that reads the working tree reports nothing while the bad blob commits.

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

