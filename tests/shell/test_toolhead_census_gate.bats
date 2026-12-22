#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_toolhead_census.py, the commit-time form of the
# [job_holds_machine] census in tests/unit/test_job_holds_machine.cpp.
#
# The catch half: a new control-bearing XML file outside both tables fails with
# the test's own instruction, and so do a stale row and a drifted guard count.
# The quiet half: a file with no control, a classified file, and an unstaged
# working-tree file (another session's WIP) say nothing. The checker reads its
# tables and markers from the real test file, so the first test also proves it
# still parses the shipped one.

load helpers

REPO_ROOT="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
GATE="$REPO_ROOT/scripts/check_toolhead_census.py"

# A miniature repo whose census test has the shipped file's shape.
setup() {
    FIX="$BATS_TEST_TMPDIR/census"
    mkdir -p "$FIX/ui_xml/components" "$FIX/tests/unit"
    cd "$FIX" || return 1
    git init -q .
    git config user.email t@example.com
    git config user.name tester
    cat > tests/unit/test_job_holds_machine.cpp <<'CPP'
constexpr const char* kSubject = "job_holds_machine";
constexpr const char* kDisabled = "state=\"disabled\"";
constexpr const char* kGuardAttribute = "moves_machine=\"true\"";
constexpr const char* kGuardAttributeName = "moves_machine=\"";
constexpr const char* kSocketGuard = "moves_machine=\"$";
constexpr DerivedGuardUse kSaveUses[] = {
    {"ui_xml/motion.xml", "save"},
};
constexpr DerivedGuard kDerivedGuards[] = {
    {"<bind_state_if_eq subject=\"save_blocked\" state=\"disabled\" "
     "ref_value=\"1\"/>",
     "save_blocked follows the print", kSaveUses, std::size(kSaveUses)},
};
constexpr GuardedFile kGuardedFiles[] = {
    {"ui_xml/motion.xml", 1},
};
constexpr const char* kNoMachineControlFiles[] = {
    "ui_xml/components/about.xml",
};
bool declares_a_control(const std::string& xml) {
    for (const char* marker :
         {"callback=\"", "clickable=\"true\"", "<lv_button"}) {
        if (xml.find(marker) != std::string::npos) {
            REQUIRE(bind.find("print_active") == std::string::npos);
CPP
    printf '<view><lv_button moves_machine="true"/></view>\n' > ui_xml/motion.xml
    printf '<view><lv_obj clickable="true"/></view>\n' > ui_xml/components/about.xml
    printf '<view><lv_label text="hi"/></view>\n' > ui_xml/plain.xml
    git add -A
    git commit -qm base --no-verify
}

run_staged() {
    run python3 "$GATE" --staged-only
}

@test "a new XML file declaring an event_cb in neither table fails with the test's instruction" {
    printf '<view><lv_obj><event_cb callback="on_tap"/></lv_obj></view>\n' > ui_xml/new_panel.xml
    git add ui_xml/new_panel.xml
    run_staged
    [ "$status" -eq 1 ]
    contains "ui_xml/new_panel.xml" "$output"
    contains "Add each to kGuardedFiles" "$output"
    contains "kNoMachineControlFiles" "$output"
}

