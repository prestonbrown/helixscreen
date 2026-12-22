#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# libhv's `make libhv` rewrites include/hv/* on every run, and json.hpp there is
# a prerequisite of every C++ object. scripts/keep-unchanged-mtimes.sh wraps that
# run so a header whose bytes did not change keeps its mtime; mk/deps.mk must
# route every libhv sub-make through it, and keep a dry run dry.

bats_require_minimum_version 1.5.0
load helpers

REPO="$(cd "${BATS_TEST_DIRNAME}/../.." && pwd)"
KEEP="$REPO/scripts/keep-unchanged-mtimes.sh"
DEPS="$REPO/mk/deps.mk"

setup() {
    unset MAKEFLAGS MFLAGS MAKELEVEL
    SRC="$BATS_TEST_TMPDIR/src"
    OUT="$BATS_TEST_TMPDIR/include/hv"
    mkdir -p "$SRC"
    printf 'json v1\n' > "$SRC/json.hpp"
    printf 'hconfig\n' > "$SRC/hconfig.h"
    # The same unconditional copy libhv's Makefile does.
    GEN="$BATS_TEST_TMPDIR/gen.sh"
    cat > "$GEN" <<EOF
#!/bin/sh
mkdir -p "$OUT"
cp -r "$SRC"/* "$OUT"
EOF
    chmod +x "$GEN"
}

mtime() { stat -c %Y "$1"; }

@test "a header whose content changed gets the new mtime, its siblings do not" {
    "$GEN"
    touch -d '2020-01-01 00:00:00' "$OUT/json.hpp" "$OUT/hconfig.h"
    before_cfg="$(mtime "$OUT/hconfig.h")"
    printf 'json v2\n' > "$SRC/json.hpp"

    run "$KEEP" "$OUT" -- "$GEN"
    [ "$status" -eq 0 ]
    [ "$(cat "$OUT/json.hpp")" = "json v2" ]
    [ "$(mtime "$OUT/json.hpp")" -gt "$before_cfg" ]
    [ "$(mtime "$OUT/hconfig.h")" -eq "$before_cfg" ]
}

@test "the command's exit status is returned, and unchanged files are still restored" {
    "$GEN"
    touch -d '2020-01-01 00:00:00' "$OUT/json.hpp"
    before="$(mtime "$OUT/json.hpp")"
    run "$KEEP" "$OUT" -- sh -c "\"$GEN\"; exit 7"
    [ "$status" -eq 7 ]
    [ "$(mtime "$OUT/json.hpp")" -eq "$before" ]
}

