# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads
# (STAGED_ONLY, AUTO_FIX, FILES, QC_TMP, ...) and reads the QC_TRIGGER_<gate>
# assignment through qc_trigger_re.
# shellcheck disable=SC2034,SC2154

# ====================================================================
# No /tmp path in tests that another test process can name too
# ====================================================================
# A commit scans the staged test sources; pre-push and land-gate scan them all.
qc_test_tmp_paths() {
  local EXIT_CODE=0 out="$QC_TMP/test_tmp_paths.out" args=""
  SECTION_START=$(date +%s)
  echo -n "🗂️  Checking tests for /tmp paths another test process can name..."
  [ "$STAGED_ONLY" = true ] && args="--staged-only"
  # shellcheck disable=SC2086
  if python3 scripts/check_test_tmp_paths.py $args >"$out" 2>&1; then
    section_time "$SECTION_START"
    echo ""
    echo "✅ $(tail -1 "$out")"
  else
    section_time "$SECTION_START"
    echo ""
    cat "$out"
    EXIT_CODE=1
  fi
  echo ""
  return $EXIT_CODE
}

QC_TRIGGER_qc_test_tmp_paths='^tests/.*\.(cpp|h|hpp)$|^scripts/check_test_tmp_paths\.py$|^scripts/source_strip\.py$'
