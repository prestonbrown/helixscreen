#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# $(OBJ_DIR)/.build-flags is a prerequisite of every object, so its mtime is
# what decides whether a flag change rebuilds the tree. It must move only when
# the flag text changes: a rewrite of identical text, or a dry run parsing with
# someone else's flags, rebuilds every object for nothing. Each test points
# OBJ_DIR at a temp dir, so the tree's own stamp is never touched.

load helpers

setup() {
    cd "$(scratch_tree)" || return 1
    OBJ="${BATS_TEST_TMPDIR:-$(mktemp -d)}/obj"
    STAMP="$OBJ/.build-flags"
}

parse() {
    make --no-print-directory OBJ_DIR="$OBJ" "$@" print-var-CC >/dev/null 2>&1
}

age_stamp() {
    touch -d @946684800 "$STAMP"
}

@test "a parse with unchanged flags leaves the stamp's mtime alone" {
    parse
    [ -s "$STAMP" ]
    age_stamp
    parse
    [ "$(stat -c %Y "$STAMP")" = "946684800" ]
}

@test "a parse with changed flags rewrites the stamp" {
    parse
    age_stamp
    parse ENABLE_REMOTE_CONTROL=no
    [ "$(stat -c %Y "$STAMP")" != "946684800" ]
}

