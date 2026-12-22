# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads.
# shellcheck disable=SC2034,SC2154

# Plugin version: HelixPrint code that differs from the last release's carries
# another PLUGIN_VERSION, or updated printers stay on the code they had loaded
qc_plugin_version() {
  local EXIT_CODE=0
SECTION_START=$(date +%s)
echo -n "🔌 Checking the HelixPrint plugin version against the last release..."

if python3 scripts/check_plugin_version.py >"$QC_TMP/plugin_version.out" 2>&1; then
  section_time "$SECTION_START"
  echo ""
  echo "✅ The plugin version covers its changes since the last release"
else
  section_time "$SECTION_START"
  echo ""
  echo "❌ HelixPrint plugin version check failed"
  cat "$QC_TMP/plugin_version.out"
  echo "   Plugin code changed: raise PLUGIN_VERSION in moonraker-plugin/helix_print.py (and README.md's status example)"
  EXIT_CODE=1
fi

echo ""

  return $EXIT_CODE
}

QC_TRIGGER_qc_plugin_version='^moonraker-plugin/([^/]+|klippy/.*)\.py$|^scripts/check_plugin_version\.py$|^scripts/qc/plugin_version\.sh$'
