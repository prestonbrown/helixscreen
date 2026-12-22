#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the lvgl-subject-api rule of scripts/check_source_rules.py: the wall keeping
# every LVGL subject on helix::Subject (include/core/subject.h).
#
# The quiet half matters as much as the loud one: lv_subject_t* and lv_subject_t& appear
# at nearly every subject call site, and a gate that counted them would be switched off.

load helpers

GATE="scripts/check_source_rules.py --rule lvgl-subject-api"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    ROOT="${BATS_TEST_TMPDIR:-$(mktemp -d)}/tree"
    mkdir -p "$ROOT/src/core" "$ROOT/include" "$ROOT/tests/unit"
}

run_gate() {
    run python3 $GATE --root "$ROOT"
}

# The rule holds $1 site(s) for the fixture tree: --max-allowed one below that fails
# it, and $1 lets it pass. A line is listed once however many sites it holds, so the
# count is read off the verdict and not off the listing.
expect_sites() {
    run python3 $GATE --root "$ROOT" --max-allowed "$1"
    [ "$status" -eq 0 ] || fail "expected $1 site(s) to be allowed: $output"
    run python3 $GATE --root "$ROOT" --max-allowed "$(($1 - 1))"
    [ "$status" -eq 1 ] || fail "expected $1 site(s), and one more was allowed: $output"
}

@test "catches every call and storage shape, each counted once, in the owner too" {
    printf 'void f(lv_subject_t* s) {\n    lv_subject_init_int(s, 0);\n    lv_subject_deinit(s);\n}\n' > "$ROOT/src/calls.cpp"
    printf '%s\n' 'struct X {' \
        '    lv_subject_t count_;' \
        '    lv_subject_t rows_[4];' \
        '    lv_subject_t view = {};' \
        '    std::array<lv_subject_t, 3> cells_{};' \
        '    std::unique_ptr<lv_subject_t> dyn_;' \
        '    lv_subject_t a, b;' \
        '    lv_subject_t two_[2] = {}, c;' \
        '};' > "$ROOT/include/members.h"
    printf '%s\n' 'std::unique_ptr<lv_subject_t[]> rows;' \
        'auto more = std::make_unique<lv_subject_t[]>(4);' \
        'std::map<std::string, lv_subject_t> by_name;' \
        'std::optional<lv_subject_t> maybe;' \
        'std::pair<lv_subject_t, int> paired;' > "$ROOT/src/templates.cpp"
    printf 'auto a = std::make_unique<lv_subject_t>();\nauto* b = new lv_subject_t{};\n' > "$ROOT/tests/unit/heap.cpp"
    printf 'void f(lv_subject_t& s) { lv_subject_init_int(&s, 0); }\n' > "$ROOT/src/core/subject.cpp"
    run_gate
    [ "$status" -eq 1 ] || fail "$output"
    local want
    for want in calls.cpp:2 calls.cpp:3 members.h:2 members.h:3 members.h:4 members.h:5 members.h:6 members.h:7 \
        members.h:8 templates.cpp:1 templates.cpp:2 templates.cpp:3 templates.cpp:4 templates.cpp:5 \
        heap.cpp:1 heap.cpp:2 src/core/subject.cpp:1; do
        contains "$want:" "$output" || { echo "not caught: $want"; echo "$output"; return 1; }
    done
    # calls 2, members 9 (two declarators each on lines 7 and 8), templates 5, heap 2, owner 1
    expect_sites 19
}

@test "pointers, references, helix::Subject, comments, strings and SUBJECT_API_OK are quiet" {
    cat > "$ROOT/src/x.cpp" <<'CPP'
lv_subject_t* get_subject() { return &count_; }
void bind(lv_subject_t* subject, const lv_subject_t& ref, lv_subject_t *spaced);
helix::Subject count_;
std::vector<lv_subject_t*> table;
lv_subject_set_int(&count_, 1);
std::map<std::string, lv_subject_t*> index;
std::pair<int, const lv_subject_t*> found;
void param(lv_subject_t* a, lv_subject_t* b);
// lv_subject_init_int(&s, 0); lv_subject_t s;
const char* doc = "lv_subject_deinit(&s); lv_subject_t s;";
lv_subject_init_int(&s, 0); // SUBJECT_API_OK: exercises LVGL's own API
// SUBJECT_API_OK: exercises LVGL's own API
lv_subject_t raw;
CPP
    run_gate
    [ "$status" -eq 0 ] || fail "$output"
}
