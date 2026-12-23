#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# Meta-tests for --staged-only of scripts/check_source_rules.py: a file-set rule judges
# the paths the commit stages under its scope, each read as its staged blob, and never
# the working tree. section-returns stands in for every rule, because the mode belongs

load helpers

RULES="python3 scripts/check_source_rules.py"
# A return that hides a later sibling section: section-returns' site.
SECTIONS='TEST_CASE("x") {
    SECTION("a") { return; }
    SECTION("b") {}
}'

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
