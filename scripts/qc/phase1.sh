# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads
# (STAGED_ONLY, AUTO_FIX, FILES, QC_TMP, ...) and reads the QC_TRIGGER_<gate>
# assignment through qc_trigger_re.
# shellcheck disable=SC2034,SC2154

# ====================================================================
# Phase 1: Critical Checks
# ====================================================================
qc_phase1() {
  local EXIT_CODE=0

# Merge Conflict Markers Check
echo "⚠️  Checking for merge conflict markers..."
# Each file is read as the commit will hold it, at a commit (qc_read_path), and
# reported under its own name.
CHECKED=0
CONFLICT_FILES=()
while IFS= read -r -d '' qc_f; do
  CHECKED=$((CHECKED + 1))
  qc_file="$(qc_read_path "$qc_f")"
  [ -f "$qc_file" ] || continue
  if grep -q "^<<<<<<< \|^=======$\|^>>>>>>> " "$qc_file" 2>/dev/null; then
    CONFLICT_FILES+=("$qc_f")
  fi
done < <(qc_cxx_sources)
if [ "$CHECKED" -gt 0 ]; then
  if [ "${#CONFLICT_FILES[@]}" -gt 0 ]; then
    echo "❌ Merge conflict markers found in:"
    printf '   %s\n' "${CONFLICT_FILES[@]}"
    EXIT_CODE=1
  else
    echo "✅ No merge conflict markers"
  fi
else
  echo "ℹ️  No files to check"
fi

echo ""

# Trailing Whitespace Check
echo "🧹 Checking for trailing whitespace..."
CHECKED=0
TRAILING_WS=""
while IFS= read -r -d '' qc_f; do
  CHECKED=$((CHECKED + 1))
  qc_file="$(qc_read_path "$qc_f")"
  [ -f "$qc_file" ] || continue
  qc_hits="$(grep -n "[[:space:]]$" "$qc_file" 2>/dev/null |
    qc_f="$qc_f" awk '{ print ENVIRON["qc_f"] ":" $0 }' || true)"
  if [ -n "$qc_hits" ]; then
    TRAILING_WS="$TRAILING_WS$qc_hits
"
  fi
done < <(qc_cxx_sources)
if [ "$CHECKED" -gt 0 ]; then
  if [ -n "$TRAILING_WS" ]; then
    echo "⚠️  Found trailing whitespace:"
    echo "$TRAILING_WS" | head -10 | sed 's/^/   /'
    if [ "$(echo "$TRAILING_WS" | wc -l)" -gt 10 ]; then
      echo "   ... and $(($(echo "$TRAILING_WS" | wc -l) - 10)) more"
    fi
    echo "ℹ️  Fix with: sed -i 's/[[:space:]]*$//' <file>"
  else
    echo "✅ No trailing whitespace"
  fi
else
  echo "ℹ️  No files to check"
fi

echo ""

# XML Validation
echo "📄 Validating XML files..."
XML_CHECKED=$(qc_xml_files | qc_nul_count /dev/stdin)
if [ "$XML_CHECKED" -eq 0 ]; then
  echo "ℹ️  No XML files to validate"
elif ! command -v xmllint >/dev/null 2>&1; then
  echo "⚠️  xmllint not found - skipping XML validation"
  echo "   Install with: brew install libxml2 (macOS) or apt install libxml2-utils (Linux)"
else
  XML_ERRORS=0
  while IFS= read -r -d '' xml; do
    if [ -f "$(qc_read_path "$xml")" ]; then
      # Use --recover to continue on namespace errors (LVGL uses colon syntax like
      # style_arc_color:indicator which xmllint interprets as namespace prefixes).
      # Filter: only keep error lines (file:line: format) and exclude namespace errors.
      XMLLINT_OUTPUT=$(qc_xmllint "$xml" | grep -E "^[^:]+:[0-9]+:" | grep -v "namespace error" || true)
      if [ -n "$XMLLINT_OUTPUT" ]; then
        echo "❌ Invalid XML: $xml"
        echo "$XMLLINT_OUTPUT"
        XML_ERRORS=$((XML_ERRORS + 1))
        EXIT_CODE=1
      fi
    fi
  done < <(qc_xml_files)
  if [ "$XML_ERRORS" -eq 0 ]; then
    echo "✅ All XML files are valid"
  fi
fi

echo ""

  return $EXIT_CODE
}
