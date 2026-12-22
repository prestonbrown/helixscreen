#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for scripts/merge_compile_commands.py — the post-build step every make
# target runs (mk/rules.mk). Its exit code becomes the target's, so a
# successful link-only build must not read as failure: .ccj fragments are a
# byproduct of COMPILING, and none are written when every object came from the
# cache. A target that returns failure on success teaches callers to stop
# reading its exit code.

load helpers

SCRIPT="scripts/merge_compile_commands.py"

setup() {
    cd "$BATS_TEST_DIRNAME/../.." || return 1
    TMP_DIR="$BATS_TMPDIR/merge-ccj-$$"
    mkdir -p "$TMP_DIR/build"
}

teardown() {
    rm -rf "$TMP_DIR"
}

# A fragment in the shape emit-compile-command writes, naming $2 as its source.
write_fragment() { # $1 fragment path, $2 source file
    printf '%s\n' \
        '{"directory": "'"$PWD"'", "file": "'"$2"'", "arguments": ["clang++", "'"$2"'"]}' > "$1"
}

@test "an empty fragment set is success, and the database is left alone" {
    printf 'sentinel\n' > "$TMP_DIR/db.json"
    run python3 "$SCRIPT" --build-dir "$TMP_DIR/build" --output "$TMP_DIR/db.json"
    [ "$status" -eq 0 ]
    [ "$(cat "$TMP_DIR/db.json")" = "sentinel" ]
    # The note says what happened, on stdout, even without --quiet.
    [[ "$output" == *"nothing recompiled"* ]]
}

# unreadable fragments
#
# `emit-compile-command` writes a fragment with a shell redirect, so one can be
# read half-written: a build killed mid-compile leaves its in-flight fragments
# truncated, and so does catching a peer's build in the act. A skipped fragment
# is a source file with no entry in the database, which surfaces only as clangd
# and syntax_check.py answering about that file with no flags - nothing points
# back here. So the count is carried, never swallowed.

# A fragment the writer had not finished.
write_truncated() { # $1 fragment path
    printf '{"directory": "/x", "file": "src/half' > "$1"
}

@test "a corrupt majority is refused, not written as a truncated database" {
    write_fragment "$TMP_DIR/build/live.ccj" scripts/version-compare.sh
    write_truncated "$TMP_DIR/build/cut1.ccj"
    write_truncated "$TMP_DIR/build/cut2.ccj"
    write_truncated "$TMP_DIR/build/cut3.ccj"
    printf 'sentinel\n' > "$TMP_DIR/db.json"
    run python3 "$SCRIPT" --build-dir "$TMP_DIR/build" --output "$TMP_DIR/db.json"
    [ "$status" -eq 1 ]
    [ "$(cat "$TMP_DIR/db.json")" = "sentinel" ]
    contains "3 of 4" "$output"
    contains "unreadable" "$output"
}

@test "a lone unreadable fragment warns and still merges the rest" {
    # A build running right now holds a few fragments mid-write beside the
    # thousands it already finished. Refusing on any one of them would fail a
    # build that succeeded, so below a majority this merges and says what it lost.
    write_fragment "$TMP_DIR/build/one.ccj" scripts/version-compare.sh
    write_fragment "$TMP_DIR/build/two.ccj" scripts/quality-checks.sh
    write_truncated "$TMP_DIR/build/cut.ccj"
    run python3 "$SCRIPT" --build-dir "$TMP_DIR/build" --output "$TMP_DIR/db.json"
    [ "$status" -eq 0 ]
    contains "1 of 3" "$output"
    run python3 -c 'import json,sys; e=json.load(open(sys.argv[1])); assert len(e) == 2' \
        "$TMP_DIR/db.json"
    [ "$status" -eq 0 ]
}

# the make callers
#
# Both recipes in mk/rules.mk capture the merge's stdout into a summary line, so
# stderr is the only place a refusal can be read. A green build with no
# compile database and no message is the shape this whole step is here to avoid.

