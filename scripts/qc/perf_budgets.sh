# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads.
# shellcheck disable=SC2034,SC2154

# A printer budget raised since the branch left main needs Preston's approval line. It reads
# the commit messages, so a commit in the making (--staged-only) has nothing to judge yet.
qc_perf_budgets() {
  local EXIT_CODE=0
  [ "$STAGED_ONLY" = true ] && return 0
SECTION_START=$(date +%s)
echo -n "📈 Checking printer budget raises..."

if [ ! -f scripts/growth_gate.py ]; then
  echo ""
  echo "⚠️  NOT CHECKED: scripts/growth_gate.py is not in this tree"
elif python3 scripts/perf_budget_gate.py >"$QC_TMP/perf_budgets.out" 2>&1; then
  section_time "$SECTION_START"
  echo ""
  cat "$QC_TMP/perf_budgets.out"
else
  section_time "$SECTION_START"
  echo ""
  echo "❌ Printer budget check failed"
  cat "$QC_TMP/perf_budgets.out"
  EXIT_CODE=1
fi

echo ""

  return $EXIT_CODE
}

QC_TRIGGER_qc_perf_budgets='^config/perf_budgets\.json$|^scripts/(perf_budget_gate|growth_gate)\.py$|^scripts/qc/perf_budgets\.sh$'
