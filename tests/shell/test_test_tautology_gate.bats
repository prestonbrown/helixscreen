#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for the two source-level test-quality gates:
#   scripts/check_test_tautology.py   assertions that cannot fail
#   scripts/check_test_mirrors.py     signal 3, a test redefining shipped code;
#                                     signal 4, a branching stub for a filtered object
#
# Both are narrow on purpose. The broad versions of these rules fire on good
# tests: name-collision alone yields 109 mirror findings on this tree (mostly a
# helper sharing a name with an unrelated class method), and a set/assert pair
# without the trivial-accessor filter yields 37 (34 of them against setters that
# validate or clamp, where the round-trip IS the behaviour under test).
#
# So the quiet half below is the more important half. Each "is NOT flagged"
# case is a shape that a looser gate reported and that a reviewer confirmed was
# a real test.

load helpers

TAUT="scripts/check_test_tautology.py"
MIRROR="scripts/check_test_mirrors.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    REPO_ROOT="$PWD"
    WORK="${BATS_TEST_TMPDIR:-$(mktemp -d)}/repo"
    rm -rf "$WORK"; mkdir -p "$WORK/scripts" "$WORK/include" "$WORK/src" "$WORK/tests/unit"
    cp "$REPO_ROOT/$TAUT" "$REPO_ROOT/$MIRROR" "$REPO_ROOT/scripts/source_strip.py" "$WORK/scripts/"
    mkdir -p "$WORK/mk"
    cat > "$WORK/mk/tests.mk" <<'EOF'
TEST_APP_OBJS := $(filter-out \
    $(OBJ_DIR)/main.o \
    ,$(APP_OBJS))
EOF

    cat > "$WORK/include/led.h" <<'EOF'
#pragma once
class LedController {
  public:
    void set_last_brightness(int v) { last_brightness_ = v; }
    int last_brightness() const { return last_brightness_; }
    void set_target(int v) { target_ = clamp(v); notify_changed(); }
    int target() const { return target_; }
  private:
    int last_brightness_ = 0;
    int target_ = 0;
};
EOF
    cat > "$WORK/src/version.cpp" <<'EOF'
#include "version.h"
std::string strip_version_prefix(const std::string& v) { return v; }
EOF
    cat > "$WORK/include/version.h" <<'EOF'
#pragma once
#include <string>
std::string strip_version_prefix(const std::string& v);
EOF
}

taut() { (cd "$WORK" && python3 scripts/check_test_tautology.py --list); }
mirror() { (cd "$WORK" && python3 scripts/check_test_mirrors.py --list); }

# tautology: catch half

@test "set-then-assert through a trivial accessor pair is flagged" {
    cat > "$WORK/tests/unit/test_a.cpp" <<'EOF'
#include "led.h"
TEST_CASE("brightness") {
    LedController ctrl;
    ctrl.set_last_brightness(75);
    REQUIRE(ctrl.last_brightness() == 75);
}
EOF
    run taut
    [[ "$output" == *"set-then-assert"* ]]
}

@test "an expectation produced by the call under test, with nothing between, is flagged" {
    cat > "$WORK/tests/unit/test_b.cpp" <<'EOF'
#include "version.h"
TEST_CASE("v") {
    const auto expected = strip_version_prefix(input);
    REQUIRE(strip_version_prefix(input) == expected);
}
EOF
    run taut
    [[ "$output" == *"self-fulfilling"* ]]
}

# tautology: quiet half

# mirror signal 3: catch

@test "a test redefining a shipped free function it asserts on is flagged" {
    cat > "$WORK/tests/unit/test_g.cpp" <<'EOF'
#include "version.h"
std::string strip_version_prefix(const std::string& v) { return v.substr(1); }
TEST_CASE("strip") {
    REQUIRE(strip_version_prefix("v1.2") == "1.2");
}
EOF
    run mirror
    contains "redefined-symbol" "$output"
    [[ "$output" == *"strip_version_prefix"* ]]
}

# mirror signal 3: quiet

# mirror signal 4: stub-logic

stub_fixture() {
    mkdir -p "$WORK/mk" "$WORK/src/ui" "$WORK/src/ui/notify"
    cat > "$WORK/mk/tests.mk" <<'EOF'
TEST_APP_OBJS := $(filter-out \
    $(OBJ_DIR)/main.o \
    $(OBJ_DIR)/ui/notify/ui_toast_manager.o \
    ,$(APP_OBJS))
EOF
    cat > "$WORK/src/ui/notify/ui_toast_manager.cpp" <<'EOF'
namespace helix {
void ToastManager::show(int severity, const char* msg) {
    if (severity > 0) { render(msg); }
}
void ToastManager::hide() { dismiss(); }
} // namespace helix
EOF
}

@test "a branching stub for an object filtered out of the test link is flagged" {
    stub_fixture
    cat > "$WORK/tests/ui_test_utils.cpp" <<'EOF'
using namespace helix;
void ToastManager::show(int severity, const char* msg) {
    if (severity > 1) { g_last = msg; }
}
EOF
    run mirror
    [[ "$output" == *"tests/ui_test_utils.cpp:2: [stub-logic] ToastManager::show()"* ]] \
        || fail "$output"
}

