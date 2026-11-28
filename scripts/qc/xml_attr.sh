# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads
# (STAGED_ONLY, AUTO_FIX, FILES, QC_TMP, ...) and reads the QC_TRIGGER_<gate>
# assignment through qc_trigger_re.
# shellcheck disable=SC2034,SC2154

# ====================================================================
# XML Attribute Validation
# ====================================================================
qc_xml_attr() {
  local EXIT_CODE=0
echo "📄 Validating XML attributes..."

if [ -x "build/bin/validate-xml-attributes" ]; then
  if [ "$STAGED_ONLY" = true ]; then
    # Each staged file as the commit will hold it, not as the working tree
    # has it.
    STAGED_XML_READ=()
    while IFS= read -r -d '' qc_f; do
      STAGED_XML_READ+=("$(qc_read_path "$qc_f")")
    done < <(qc_xml_files)
    if [ "${#STAGED_XML_READ[@]}" -gt 0 ]; then
      if ./build/bin/validate-xml-attributes --warn-only "${STAGED_XML_READ[@]}" 2>/dev/null; then
        echo "✅ XML attribute validation passed"
      else
        echo "⚠️  Unknown XML attributes found (warnings only for now)"
        echo "   Run './build/bin/validate-xml-attributes' for details"
        # NOTE: Using --warn-only so this doesn't block commits during adoption
        # Remove --warn-only once all false positives are resolved
      fi
    else
      echo "ℹ️  No XML files staged for commit"
    fi
  else
    # CI mode: check all XML files with --warn-only
    if ./build/bin/validate-xml-attributes --warn-only 2>/dev/null; then
      echo "✅ XML attribute validation passed"
    else
      echo "⚠️  Unknown XML attributes found (warnings only for now)"
      echo "   Run './build/bin/validate-xml-attributes' for details"
    fi
  fi
else
  echo "⚠️  validate-xml-attributes not built - skipping"
  echo "   qc_xml_tools builds it when a staged .xml or the tool itself changes"
fi

echo ""

  return $EXIT_CODE
}

QC_TRIGGER_qc_xml_attr="$QC_TRIGGER_XML"
