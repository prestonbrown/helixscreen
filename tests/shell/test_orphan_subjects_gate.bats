#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_orphan_subjects.py — the gate catching LVGL
# subjects that C++ registers and keeps current but nothing ever reads.

load helpers

GATE="scripts/check_orphan_subjects.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/src" "$ROOT/include" "$ROOT/ui_xml"
}

# put FILE TEXT: write one file of the fixture tree.
put() {
    mkdir -p "$(dirname "$ROOT/$1")"
    printf '%b\n' "$2" > "$ROOT/$1"
}

# row "N of M" DEAD_NAMES LIVE_NAMES: run the gate over the tree, check the counts and
# which names are listed, then empty the tree.
row() {
    run python3 "$GATE" --repo-root "$ROOT" --list
    local name
    [[ "$output" == *"$1 registered"* ]] || { echo "row '$1 $2': $output"; return 1; }
    for name in $2; do
        [[ "$output" == *"$name"* ]] || { echo "row '$1 $2': $name not reported: $output"; return 1; }
    done
    for name in $3; do
        [[ "$output" != *"$name"* ]] || { echo "row '$1 $2': $name reported: $output"; return 1; }
    done
    rm -rf "$ROOT"
    mkdir -p "$ROOT/src" "$ROOT/include" "$ROOT/ui_xml"
}

reg() { printf 'lv_xml_register_subject(nullptr, "%s", &%s);' "$1" "$2"; }

@test "a dead subject beside live ones is still reported" {
    local dead live obs='observe<int>(&l_, cb);'
    dead=$(reg dead_one d_) live=$(reg live l_)
    # A registration spells its own name and member, so it must not count as a read.
    put src/a.cpp "$dead\n$live\n$obs"
    row "1 of 2" dead_one
    put src/a.cpp "$live\n$obs\n$dead"
    row "1 of 2" dead_one
    put src/a.cpp "$dead\n$(reg dead_two e_)\n$live\n$obs"
    row "2 of 3" "dead_one dead_two"
    put src/a.cpp 'UI_MANAGED_SUBJECT_INT(d_, 0, "managed_dead", subjects_);\nUI_MANAGED_SUBJECT_INT(l_, 0, "managed_live", subjects_);\n'"$obs"
    row "1 of 2" managed_dead managed_live
    # Member names are unique only within their class.
    put src/alpha.cpp "void Alpha::init() { $(reg alpha_status s_) }"
    put src/beta.cpp "void Beta::init() { $(reg beta_status s_) }"
    put ui_xml/alpha.xml '<view><lv_label bind_text="alpha_status"/></view>'
    row "1 of 2" beta_status alpha_status
}

@test "every way of reading a subject keeps it live" {
    put src/a.cpp 'helix::xml::register_subject_in_current_scope("wrapped",\n    &m_);\nobserve<int>(&m_, cb);'
    row "0 of 1"
    put src/a.cpp "$(reg fan_on f_)\nvoid apply() {\n    lv_subject_t* on = lv_xml_get_subject(nullptr, \"fan_on\");\n    set(lv_subject_get_int(on) != 1);\n}"
    row "0 of 1"
    put src/a.cpp "$(reg bound b_)"
    put ui_xml/p.xml '<view><lv_label bind_text="bound"/></view>'
    row "0 of 1"
    put src/a.cpp "$(reg conditional c_)"
    put ui_xml/p.xml '<view><skip_button hidden_when="conditional eq 0"/></view>'
    row "0 of 1"
    put src/a.cpp "$(reg gate_subject g_)\n$(reg dead_one d_)"
    put assets/config/default_layout.json '{"cells": [{"id": "w", "requires": ["gate_subject"], "note": "dead_one"}]}'
    row "1 of 2" dead_one
    put src/a.cpp 'INIT_SUBJECT_INT(pointer_read, 0, subjects_, x);'
    put src/w.cpp 'void attach(State* s) { lv_subject_add_observer(s->get_pointer_read_subject(), cb, this); }'
    row "0 of 1"
    # The accessor may be named after the member, not the subject.
    put src/a.cpp 'UI_MANAGED_SUBJECT_INT(diameter_, -1, "sensor_width", subjects_);'
    put src/w.cpp 'void attach() { observe<int>(wsm.get_diameter_subject(), cb); }'
    row "0 of 1"
}

# The gate keys on names, not on a count, so one orphan swapped for another still fails.
@test "the baseline accepts its names only, and --write-baseline round-trips" {
    local base="$ROOT/base.txt" gate=(python3 "$GATE" --repo-root "$ROOT" --baseline "$ROOT/base.txt")
    put src/a.cpp "$(reg known_debt k_)"
    run "${gate[@]}" --write-baseline
    [ "$status" -eq 0 ]
    contains "known_debt  # src/a.cpp:1" "$(cat "$base")"
    run "${gate[@]}"
    [ "$status" -eq 0 ]
    contains "all accepted debt" "$output"
    put src/a.cpp "$(reg known_debt k_)\n$(reg new_orphan n_)"
    run "${gate[@]}"
    [ "$status" -eq 1 ]
    contains "new_orphan" "$output"
    lacks "known_debt" "$output"
    put src/a.cpp "$(reg replacement r_)"
    run "${gate[@]}"
    [ "$status" -eq 1 ]
    contains "replacement" "$output"
    # A stale entry asks to be dropped without failing here.
    put src/a.cpp "$(reg known_debt k_)\nvoid attach() { observe<int>(&k_, cb); }"
    run "${gate[@]}"
    [ "$status" -eq 0 ] || fail "a stale baseline entry failed: $output"
    contains "--write-baseline" "$output"
    contains "known_debt" "$output"
}
