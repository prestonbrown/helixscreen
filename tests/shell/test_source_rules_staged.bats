#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for --staged-only of scripts/check_source_rules.py: a file-set rule judges
# the paths the commit stages under its scope, each read as its staged blob, and never
# the working tree. section-returns stands in for every rule, because the mode belongs
# to the script and not to the rule; one case runs them all, and the rest hold what the
# mode refuses.

load helpers

RULES="python3 scripts/check_source_rules.py"
# Every rule --staged-only applies to.
FILE_SET_RULES="print-state-cast json-dump-utf8 raw-print-state xml-create-then-hide section-returns init-list-ternary getenv-setenv lvgl-subject-api nss-lookup"
# getenv-setenv's scan roots. A root the index holds no file under fails the rule, so a
# repo that runs it needs a file in each.
GETENV_ROOTS="tests src include tools firmware android server moonraker-plugin ui_xml"
# A return that hides a later sibling section: section-returns' site.
SECTIONS='TEST_CASE("x") {
    SECTION("a") { return; }
    SECTION("b") {}
}'
# An lv_subject_t held by value: lvgl-subject-api's site.
STORAGE='lv_subject_t by_value_;'

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    mkdir -p "$REPO"
    git -C "$REPO" init -q
    git -C "$REPO" config user.email t@t
    git -C "$REPO" config user.name t
}

# stage <path under the repo> <text>: writes the file and stages it.
stage() {
    mkdir -p "$REPO/$(dirname "$1")"
    printf '%s\n' "$2" > "$REPO/$1"
    git -C "$REPO" add "$1"
}

# The rules over the repo's staged blobs: `staged --rule NAME`, or every rule with no argument.
staged() {
    run $RULES --root "$REPO" "$@" --staged-only
}

# A committed file in each of getenv-setenv's roots, so none is missing.
rooted_tree() {
    local d
    for d in $GETENV_ROOTS; do
        stage "$d/base.cpp" 'int base;'
    done
    git -C "$REPO" commit -qm base
}

# One committed file per file-set rule, each holding a site of that rule.
site_tree() {
    rooted_tree
    stage src/cast.cpp 'int s = static_cast<PrintState>(lv_subject_get_int(state.get_print_state_enum_subject()));'
    stage src/dump.cpp 'void save() { std::ofstream ofs("a.json"); ofs << doc.dump(2); }'
    stage src/raw.cpp 'bool busy = s.get_print_job_state() == PrintJobState::PRINTING;'
    stage src/hide.cpp 'void build(lv_obj_t* parent) {
    auto* root = static_cast<lv_obj_t*>(lv_xml_create(parent, "demo", nullptr));
    lv_obj_set_hidden(root, true);
}'
    stage tests/unit/sections.cpp "$SECTIONS"
    stage src/ternary.cpp 'void pick(bool c) {
    const auto keys = c ? std::initializer_list<int>{1} : std::initializer_list<int>{2};
}'
    stage tests/unit/env.cpp 'TEST_CASE("env") {
    const char* original = std::getenv("PATH");
    setenv("PATH", "", 1);
    if (original) {}
}'
    stage src/subject.cpp "$STORAGE"
    stage src/nss.cpp 'int f(const char* h, addrinfo** o) { return getaddrinfo(h, nullptr, nullptr, o); }'
    git -C "$REPO" commit -qm sites
}

# ------------------------------------------------------------ what a commit stages

@test "a site in a staged blob fails, read from the index while the working copy is clean" {
    stage tests/unit/test_x.cpp "$SECTIONS"
    printf 'int clean;\n' > "$REPO/tests/unit/test_x.cpp"
    run $RULES --root "$REPO" --rule section-returns
    [ "$status" -eq 0 ] || fail "the working copy holds no site, yet the tree run failed: $output"
    staged --rule section-returns
    [ "$status" -eq 1 ] || fail "a staged site passed: $output"
    contains "tests/unit/test_x.cpp:2:" "$output"
}

@test "a site that exists only in an unstaged edit is not judged" {
    stage tests/unit/test_x.cpp 'int clean;'
    printf '%s\n' "$SECTIONS" > "$REPO/tests/unit/test_x.cpp"
    run $RULES --root "$REPO" --rule section-returns
    [ "$status" -eq 1 ] || fail "the site is on disk, yet the tree run passed: $output"
    staged --rule section-returns
    [ "$status" -eq 0 ] || fail "an unstaged edit failed the commit: $output"
    [ -z "$output" ] || fail "a passing rule printed something: $output"
}

# --------------------------------------------------------------- the scope held

# ---------------------------------------------------------------- the refusals

# ------------------------------------------------------- a scope that is not there

