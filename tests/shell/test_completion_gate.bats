#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The completion gate's contract: `make full-test-run` runs the bats shell suite
# as well as the C++ unit sweep. No other local gate invokes bats - not the
# commit hook, not test-xml - so if this chain is broken the shell suite reaches
# CI unrun and nothing local reports it.
#
# The [.] and [slow] sets stay outside the gate deliberately: quality-checks.sh
# runs [.] on any staged code change and nightly CI runs [slow], which keeps the
# gate cheap enough to be worth reaching for when work is finished.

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

