#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# `make full-test-run` runs the bats suite; no other local gate does.

load helpers

setup_file() {
    export GATE_DB="$BATS_FILE_TMPDIR/gate_db.txt"
    make_db > "$GATE_DB" || true
}

recipe_of() {
    awk -v t="^$1:" '$0 ~ t {f=1; next} /^[^\t#]/ {f=0} f' "$GATE_DB"
}

# The recipe hands off to scripts/full-test-run.sh, which runs the two targets
# by name (tests/shell/test_full_test_run.bats drives it in each mode).
@test "full-test-run invokes the bats shell suite" {
    contains "scripts/full-test-run.sh" "$(recipe_of full-test-run)"
    grep -q 'test-shell' "$BATS_TEST_DIRNAME/../../scripts/full-test-run.sh"
}
