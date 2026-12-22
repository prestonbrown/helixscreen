#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_orphan_subjects.py — the gate catching LVGL
# subjects that C++ registers and keeps current but nothing ever reads.
#
# The gate runs at --max-allowed 0, so its whole value is that a dead subject
# cannot land. That makes a FALSE NEGATIVE the failure that matters: an orphan
# the gate clears is invisible, and the gate still reports green. Most of these
# tests therefore assert that a dead subject IS reported, in the layouts where
# clearing it would be easiest to do by accident.
#
# The opposing pressure is real. Registrations and observer calls live a few
# lines apart by construction, and a subject fetched by name is read through a
# pointer on the NEXT statement, so the name never appears at the read. A gate
# that ignored that shape would report live subjects and get switched off. Both
# directions are pinned here.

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

@test "every way of registering a subject is counted, and nothing else" {
    put src/a.cpp "$(reg dead_one m_)"
    row "1 of 1" dead_one
    put src/a.cpp 'subjects_.publish("dead_one", &d_);\nsubjects_.publish("live", &l_);\nobserve<int>(&l_, cb);'
    row "1 of 2" dead_one
    put src/a.cpp 'INIT_SUBJECT_INT(macro_dead, 0, subjects_, register_xml);'
    row "1 of 1" macro_dead
    put src/a.cpp 'UI_MANAGED_SUBJECT_INT(m_, 0, "managed_dead", subjects_);'
    row "1 of 1" managed_dead
    put src/a.cpp 'UI_SUBJECT_INIT_AND_REGISTER_INT(s_m_, 0, "registry_dead");'
    row "1 of 1" registry_dead
    put src/a.cpp 'helix::xml::register_subject_in_current_scope("scoped_dead", &d_);'
    row "1 of 1" scoped_dead
    # The name is the literal nearest the SubjectManager, not the initial value.
    put src/a.cpp 'UI_MANAGED_SUBJECT_STRING(m_, buf_, "Idle", "status_text",\n    subjects_);'
    put ui_xml/p.xml '<view><lv_label bind_text="status_text"/></view>'
    row "0 of 1" "" "status_text Idle"
    put src/a.cpp 'UI_MANAGED_SUBJECT_STRING(m_[i], b_[i], "empty",\n    slot_key(i).c_str(), subjects_);'
    row "0 of 0" "" empty
    put include/base.h '/**\n *     UI_MANAGED_SUBJECT_INT(my_, 0, "my_subject", subjects_);\n */\nclass Base {};'
    row "0 of 0" "" my_subject
    put src/a.cpp 'lv_xml_register_subject(nullptr, "plugin_state",\n    &p_); // SUBJECT_OK: read by name from XML'
    row "0 of 0"
}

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

@test "an accessor or an alias is a read only when something uses it" {
    # A definition or a doc comment naming an accessor sits among the class's own reads.
    put src/state.cpp 'void S::init_subjects() {\n    INIT_SUBJECT_STRING(lonely_text, "-", subjects_, x);\n    INIT_SUBJECT_STRING(busy_text, "-", subjects_, x);\n    INIT_SUBJECT_INT(sync_flag, 0, subjects_, x);\n}\nvoid S::sync() { lv_subject_set_int(&sync_flag_, lv_subject_get_int(&sync_flag_)); }\nlv_subject_t* S::get_lonely_text_subject() { return &lonely_text_; }\nlv_subject_t* S::get_busy_text_subject() { return &busy_text_; }'
    put src/card.cpp 'void setup() { lv_label_bind_text(l_, S::instance().get_busy_text_subject(), nullptr); }'
    row "1 of 3" lonely_text busy_text
    put src/state.cpp 'INIT_SUBJECT_INT(documented_flag, 0, subjects_, x);\nINIT_SUBJECT_INT(neighbor_flag, 0, subjects_, x);'
    put include/state.h '/// Derived from S::get_documented_flag_subject().\nbool set() const { return lv_subject_get_int(&neighbor_flag_) == 1; }'
    row "1 of 2" documented_flag
    # An alias published through an accessor clears its subject only when bound.
    local bind n
    for bind in "0 of 2" "2 of 2"; do
        put src/m.cpp 'UI_MANAGED_SUBJECT_INT(kind_, 0, "label_kind", subjects_);'
        put include/m.h 'lv_subject_t* subject_kind() { return &kind_; }'
        put src/o.cpp 'lv_xml_register_subject(nullptr, "kind_alias",\n    M::instance().subject_kind());'
        n=""
        [ "$bind" = "2 of 2" ] && n="label_kind kind_alias" \
            || put ui_xml/o.xml '<bind_flag_if_not_eq subject="kind_alias" flag="hidden" ref_value="0"/>'
        row "$bind" "$n"
    done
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
