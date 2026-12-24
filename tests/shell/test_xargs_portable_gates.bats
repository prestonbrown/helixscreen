#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The shellcheck and clang-format stages of the quality gate (scripts/qc/) fan their
# file lists out through xargs. `xargs -a FILE` is a GNU extension; BSD xargs

load helpers

setup() {
  cd "$BATS_TEST_DIRNAME/../.." || return 1
  export REAL_XARGS
  REAL_XARGS="$(command -v xargs)"
  # A shellcheck that finds nothing: the cases below are about whether the
  # files reach it at all, not what it says about them.
  mock_command_script "shellcheck" 'exit 0'
}

# Runs the real qc_shellcheck body in a full sweep with the timing helper
# stubbed and the scratch dir pointed at the test tmpdir.
run_shellcheck_gate() {
  bash -c '
    STAGED_ONLY=false
    QC_TMP="$1"
    QC_COUNTS="$1/counts"
    . scripts/qc/_lib.sh
    . scripts/qc/shellcheck.sh
    section_time() { :; }
    qc_shellcheck
  ' _ "$BATS_TEST_TMPDIR/qc"
}

@test "a fan-out that examines nothing fails the shellcheck gate" {
  mock_command_script "xargs" 'exit 0'
  run run_shellcheck_gate
  [ "$status" -eq 1 ]
  contains "examined 0 of" "$output"
  lacks "All shell scripts pass" "$output"
}
