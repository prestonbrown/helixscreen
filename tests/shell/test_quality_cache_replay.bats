#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# scripts/quality-checks.sh caches a passing full sweep on the working-tree
# state and short-circuits the next identical run. That cached pass has to say

load helpers

setup() {
  cd "$BATS_TEST_DIRNAME/../.." || return 1
  STAMP="$BATS_TEST_TMPDIR/stamps/abc"
  COUNTS="$BATS_TEST_TMPDIR/counts"
  export STAMP COUNTS
}

@test "a pass that did not need a link verdict cannot stand in for one that does" {
  hash_with() {
    HELIX_LINK_BOUNDARY_REQUIRED="$1" bash -c \
      'eval "$(sed -n "/^qc_state_hash() {/,/^}/p" scripts/quality-checks.sh)"; qc_state_hash'
  }
  [ -n "$(hash_with 1)" ]
  [ "$(hash_with 1)" != "$(hash_with 0)" ]
}

# The collect loop and the final verdict from the real driver, over gates whose
# rc files $1 writes into QC_TMP (gate:rc pairs).
with_gate_results() {
  bash -c '
    QC_TMP="$1"; shift
    QC_ALL=""
    for pair in "$@"; do
      QC_ALL="$QC_ALL ${pair%%:*}"
      echo "${pair#*:}" > "$QC_TMP/${pair%%:*}.rc"
    done
    qc_keep_gate_log() { :; }
    EXIT_CODE=0; FAILED_GATES=""; SCRIPT_START=$(date +%s); QC_STAMP=""
    eval "$(sed -n "/^for fn in \$QC_ALL; do/,/^done/p; /^if \[ \$EXIT_CODE -eq 0 \]; then/,/^fi/p" scripts/quality-checks.sh)"
  ' _ "$BATS_TEST_TMPDIR" "$@"
}

@test "a failed run names every gate that failed, and only those" {
  run with_gate_results qc_alpha:0 qc_beta:1 qc_gamma:0 qc_delta:2
  [ "$status" -eq 1 ] || fail "$output"
  contains "Quality checks failed!" "$output"
  contains "   Failed gates: qc_beta qc_delta" "$output"
  lacks "qc_alpha" "$output"
  lacks "qc_gamma" "$output"
}
