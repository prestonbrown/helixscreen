#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/quality-checks.sh caches a passing full sweep on the working-tree
# state and short-circuits the next identical run. That cached pass has to say
# what the full run examined: a tick that names no counts is indistinguishable
# from a gate that looked at nothing, which is the failure the counted verdicts
# exist to rule out (prestonbrown/helixscreen#1488).

load helpers

setup() {
  cd "$BATS_TEST_DIRNAME/../.." || return 1
  STAMP="$BATS_TEST_TMPDIR/stamps/abc"
  COUNTS="$BATS_TEST_TMPDIR/counts"
  export STAMP COUNTS
}

# Loads qc_stamp_write / qc_stamp_replay from the real driver and the count
# helpers from scripts/qc/_lib.sh, with QC_COUNTS pointed at the test's own file.
with_stamp_helpers() {
  bash -c '
    QC_COUNTS="$1"
    . scripts/qc/_lib.sh
    eval "$(sed -n "/^qc_stamp_write() {/,/^}/p; /^qc_stamp_replay() {/,/^}/p; /^qc_stamp_for_run() {/,/^}/p; /^qc_stamp_covering() {/,/^}/p" scripts/quality-checks.sh)"
    eval "$2"
  ' _ "$COUNTS" "$1"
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

