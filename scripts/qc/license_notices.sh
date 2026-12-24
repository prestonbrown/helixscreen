# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads.
# shellcheck disable=SC2034,SC2154

# Third-party notices: what a release build refuses (a lib/ directory or an
# About entry COPYRIGHT does not name, a component with no license text) fails
# the sweep first
qc_license_notices() {
  local EXIT_CODE=0
SECTION_START=$(date +%s)
echo -n "📜 Checking the third-party license list..."

if python3 scripts/third_party_notices.py lint >"$QC_TMP/license_notices.out" 2>&1; then
  section_time "$SECTION_START"
  echo ""
  cat "$QC_TMP/license_notices.out"
else
  section_time "$SECTION_START"
  echo ""
  echo "❌ Third-party license list check failed"
  cat "$QC_TMP/license_notices.out"
  echo "   COPYRIGHT § THIRD-PARTY COMPONENTS names every lib/ directory and About entry"
  EXIT_CODE=1
fi

echo ""

  return $EXIT_CODE
}

QC_TRIGGER_qc_license_notices='^lib/|^COPYRIGHT$|^third_party_licenses/|^ui_xml/about_settings_overlay\.xml$|^scripts/third_party_notices\.py$|^scripts/qc/license_notices\.sh$'
