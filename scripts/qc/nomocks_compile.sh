# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads
# (QC_TMP, QC_COMPILE_JOBS, ...) and reads the QC_TRIGGER_<gate> assignment
# through qc_trigger_re.
# shellcheck disable=SC2034,SC2154

qc_nomocks_compile() {
  local EXIT_CODE=0 units
SECTION_START=$(date +%s)
echo -n "🎭 Compiling RuntimeConfig users with mocks off..."

# Release builds define no HELIX_ENABLE_MOCKS, and include/runtime_config.h then
# offers a smaller RuntimeConfig. A source that includes it must still compile
# against that one; the dev build never sees the difference. Mock sources are
# included on purpose: a build may compile one without mocks.
units=$(grep -rlE --include='*.cpp' '#include[[:space:]]+"runtime_config\.h"' src | sort)
# shellcheck disable=SC2086
if python3 scripts/syntax_check.py --no-mocks --jobs "$QC_COMPILE_JOBS" $units >"$QC_TMP/nomocks_compile.out" 2>&1; then
  section_time $SECTION_START
  echo ""
  grep '^summary:' "$QC_TMP/nomocks_compile.out"
else
  section_time $SECTION_START
  echo ""
  echo "❌ A source that includes runtime_config.h does not compile with HELIX_ENABLE_MOCKS undefined"
  grep -v ': ok (' "$QC_TMP/nomocks_compile.out" | sed -n '1,40p'
  EXIT_CODE=1
fi

echo ""
  return $EXIT_CODE
}

QC_TRIGGER_qc_nomocks_compile='^(src|include)/.*\.(cpp|h)$|^scripts/syntax_check\.py$|^scripts/qc/nomocks_compile\.sh$'
