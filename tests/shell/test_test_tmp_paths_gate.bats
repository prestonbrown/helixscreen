#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_test_tmp_paths.py: a test must not name a /tmp
# path that another test process can name too. The shards of a parallel run are
# separate processes on one /tmp, so a fixture at a fixed path is rebuilt or
# removed under the case that wrote it. A path of the process's own passes, and
# so does one the case only compares or marks FIXED_TMP_OK.

GATE="scripts/check_test_tmp_paths.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    load helpers
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"
    mkdir -p "$WORK/tests/unit" "$WORK/tests/test_helpers"
}

gate() {
    run python3 "$REPO_ROOT/$GATE" --root "$WORK"
}

# Writes $1 to $2 (a path under tests/) and runs the gate.
source_is() {
    mkdir -p "$WORK/$(dirname "$2")"
    printf '%s\n' "$1" > "$WORK/$2"
    gate
}

# ------------------------------------------------ shapes that must be CAUGHT

@test "flags a fixture path a case builds at a fixed path under /tmp" {
    source_is 'void case_body() {
    const std::string page = "/tmp/helix_page_test.html";
    std::ofstream out(page);
}' tests/unit/test_page.cpp
    [ "$status" -eq 1 ]
    contains "tests/unit/test_page.cpp:2: /tmp/helix_page_test.html" "$output"
    contains "tests/CLAUDE.md" "$output"
}

@test "flags a path a helper builds from a fixed prefix" {
    source_is 'std::string fixture(const char* name) {
    return "/tmp/helix_zip_fixture_" + name + ".zip";
}' tests/unit/test_zip.cpp
    [ "$status" -eq 1 ]
    contains "tests/unit/test_zip.cpp:2: /tmp/helix_zip_fixture_" "$output"
}

@test "flags a literal handed to a writer inside a REQUIRE" {
    source_is 'void case_body() {
    REQUIRE(save_theme_to_file(theme, "/tmp/helix_theme.json"));
}' tests/unit/test_theme.cpp
    [ "$status" -eq 1 ]
    contains "test_theme.cpp:2: /tmp/helix_theme.json" "$output"
}

@test "flags a writer whose result is compared" {
    source_is 'void case_body() {
    CHECK(std::filesystem::remove_all("/tmp/helix_tree") == 0);
}' tests/unit/test_tree.cpp
    [ "$status" -eq 1 ]
    contains "test_tree.cpp:2: /tmp/helix_tree" "$output"
}

@test "two literals side by side are one path" {
    source_is 'void case_body() {
    const char* p = "/tmp/" "helix_split.json";
}' tests/unit/test_split.cpp
    [ "$status" -eq 1 ]
    contains "test_split.cpp:2: /tmp/helix_split.json" "$output"
}

@test "/var/tmp is as shared as /tmp" {
    source_is 'void case_body() {
    setenv("HELIX_CACHE_DIR", "/var/tmp/helix_cache_test", 1);
}' tests/unit/test_env.cpp
    [ "$status" -eq 1 ]
    contains "test_env.cpp:2: /var/tmp/helix_cache_test" "$output"
}

@test "a path under tests/test_helpers is a test's path too" {
    source_is 'inline const char* store = "/tmp/helix-plugin-host-test/settings.json";' \
        tests/test_helpers/rig.h
    [ "$status" -eq 1 ]
    contains "tests/test_helpers/rig.h:1: /tmp/helix-plugin-host-test/settings.json" "$output"
}

@test "a hatch covers its own line and the one below it, no more" {
    source_is 'void case_body() {
    // FIXED_TMP_OK: read-only input
    int gap = 0;
    const char* p = "/tmp/helix_gap.json";
}' tests/unit/test_gap.cpp
    [ "$status" -eq 1 ]
    contains "test_gap.cpp:4: /tmp/helix_gap.json" "$output"
}

@test "two literals in one statement are two findings" {
    source_is 'void case_body() {
    const std::vector<std::string> none = {"/tmp/helix_a.json", "/tmp/helix_b.json"};
}' tests/unit/test_pair.cpp
    [ "$status" -eq 1 ]
    contains "2 /tmp path(s)" "$output"
    contains "/tmp/helix_a.json" "$output"
    contains "/tmp/helix_b.json" "$output"
}

# ------------------------------------------------ idioms that must stay QUIET

@test "a mkdtemp template is the process's own" {
    source_is 'void case_body() {
    char tmpl[] = "/tmp/helix_x_XXXXXX";
    char* dir = mkdtemp(tmpl);
}' tests/unit/test_mkdtemp.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "the pid may come after the literal, on the next line" {
    source_is 'void Fixture::Fixture(const std::string& tag) {
    path_ = "/tmp/helix-sockdisc-" + tag + "-" +
            std::to_string(getpid());
}' tests/unit/test_pid.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a suffix held in a variable named for its pid counts" {
    source_is 'class TipsManagerTestFixture {
  protected:
    const std::string pid_suffix = std::to_string(getpid());
    const std::string test_tips_file = "/tmp/test_printing_tips_" + pid_suffix + ".json";
};' tests/unit/test_tips.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "the shared helpers under unique_temp_dir.h count" {
    source_is 'void case_body() {
    const std::string a = "/tmp/helix_ct_sub_" + helix::test::unique_suffix();
    const std::string b = "/tmp/helix_x_" + helix::test::unique_temp_dir("k");
}' tests/unit/test_suffix.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "an expected value that is compared passes" {
    source_is 'void case_body() {
    CHECK(plan.log_path == "/tmp/run.x/flasher.log");
    REQUIRE(plan.unpack_dir != "/tmp/other");
}' tests/unit/test_plan.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a read-only path passes with the hatch on its line or the line above" {
    source_is 'void case_body() {
    REQUIRE(helix::config_trust::log_path_allowed("/tmp/helix-screen.log"));  // FIXED_TMP_OK: read-only input
    // FIXED_TMP_OK: read-only input
    REQUIRE(parse_shaper_csv("/tmp/nonexistent_chart_test.csv", 'X').empty());
}' tests/unit/test_read.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "/tmp on its own names no file" {
    source_is 'void case_body() {
    helix::ScopedEnv home("HOME", "/tmp");
    REQUIRE(control_socket_dir() == "/tmp");
}' tests/unit/test_home.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "a comment and a raw string are data, not paths" {
    source_is '// never build a fixture at "/tmp/helix_in_comment.json"
auto doc = json::parse(R"({"socket":"/tmp/k.sock"})");' tests/unit/test_data.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

@test "the Catch2 amalgamation and the fixtures are not test code" {
    source_is 'const char* a = "/tmp/helix_a.json";' tests/catch_amalgamated.cpp
    source_is 'const char* b = "/tmp/helix_b.json";' tests/fixtures/bad.cpp
    [ "$status" -eq 0 ] || fail "$output"
}

# ---------------------------------------------------------------- wiring

@test "quality-checks runs the gate at a commit on the staged sources, and in the sweep" {
    run grep -q 'QC_ALL=.*qc_test_tmp_paths' scripts/quality-checks.sh
    [ "$status" -eq 0 ]
    run grep -q 'QC_PER_FILE=.*qc_test_tmp_paths' scripts/quality-checks.sh
    [ "$status" -eq 0 ]
    run grep -c 'check_test_tmp_paths.py' scripts/qc/test_tmp_paths.sh
    [ "$output" -ge 1 ]
    run grep -c -- '--staged-only' scripts/qc/test_tmp_paths.sh
    [ "$output" -ge 1 ]
    run qc_trigger test_tmp_paths
    [ "$status" -eq 0 ]
    contains 'tests/' "$output"
    contains 'check_test_tmp_paths' "$output"
}

@test "--staged-only scans the staged blob, not the working tree" {
    local repo="$BATS_TEST_TMPDIR/staged"
    mkdir -p "$repo/tests/unit" "$repo/scripts"
    cp "$GATE" scripts/source_strip.py scripts/staged_content.py "$repo/scripts/"
    git -C "$repo" init -q
    printf 'const char* p = "/tmp/helix_staged.json";\n' > "$repo/tests/unit/test_s.cpp"
    git -C "$repo" add tests/unit/test_s.cpp
    printf 'const char* p = "/tmp/helix_staged_" + std::to_string(getpid());\n' \
        > "$repo/tests/unit/test_s.cpp"
    run bash -c "cd '$repo' && python3 scripts/check_test_tmp_paths.py --staged-only"
    [ "$status" -eq 1 ]
    contains "tests/unit/test_s.cpp:1: /tmp/helix_staged.json" "$output"
}
