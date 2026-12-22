#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/gen-contributors.sh
# Guards against the shallow-clone regression where CI produced a
# contributors.h containing only the last committer.

load helpers

SCRIPT="scripts/gen-contributors.sh"

setup() {
    TEST_DIR="$(mktemp -d)"
    WORK_DIR="$(mktemp -d)"
    # Copy the script into an isolated work dir so we control CONTRIBUTORS.txt
    # and the presence/absence of a git repo independently of the real checkout.
    mkdir -p "$WORK_DIR/scripts"
    cp "$SCRIPT" "$WORK_DIR/scripts/gen-contributors.sh"
    chmod +x "$WORK_DIR/scripts/gen-contributors.sh"
}

teardown() {
    rm -rf "$TEST_DIR" "$WORK_DIR"
}

@test "real CONTRIBUTORS.txt produces header with more than one contributor" {
    # This is the regression guard — the shallow-clone bug caused this count to be 1.
    BUILD_DIR="$TEST_DIR" ./scripts/gen-contributors.sh
    [ -f "$TEST_DIR/generated/contributors.h" ]
    count=$(grep -cE '^    "' "$TEST_DIR/generated/contributors.h")
    [ "$count" -gt 1 ]
}

@test "escapes double quotes in names" {
    cd "$WORK_DIR"
    cat > CONTRIBUTORS.txt <<'EOF'
Alice "Ace" Example
EOF
    BUILD_DIR=build ./scripts/gen-contributors.sh
    grep -q 'Alice \\"Ace\\" Example' build/generated/contributors.h
}

