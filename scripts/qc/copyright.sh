# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh. Unlike the other files here this is not
# a gate function: it runs inline, ahead of every gate. qc_cxx_sources (_lib.sh)
# names the files, and qc_phase1 and qc_phase2 read that same list.
# shellcheck disable=SC2034,SC2154

# ====================================================================
# Copyright (C) 2025-2026 356C LLC
# ====================================================================
SECTION_START=$(date +%s)
echo -n "📝 Checking copyright headers..."

# At a commit the staged files; in a full sweep src/ and include/.
CHECKED=0
MISSING_HEADERS=""
while IFS= read -r -d '' file; do
  CHECKED=$((CHECKED + 1))
    # At a commit the staged content; in a full sweep the working tree.
    qc_file="$(qc_read_path "$file")"
    if [ -f "$qc_file" ]; then
      if ! head -3 "$qc_file" | grep -q "SPDX-License-Identifier: GPL-3.0-or-later"; then
        echo "❌ Missing GPL v3 header: $file"
        MISSING_HEADERS=1
        EXIT_CODE=1
      fi
    fi
done < <(qc_cxx_sources)

if [ "$CHECKED" -gt 0 ]; then
  if [ -n "$MISSING_HEADERS" ]; then
    section_time $SECTION_START
    echo ""
    echo "See docs/devel/COPYRIGHT_HEADERS.md for the required header format"
  else
    section_time $SECTION_START
    echo ""
    echo "✅ All source files have proper copyright headers"
  fi
else
  if [ "$STAGED_ONLY" = true ]; then
    section_time $SECTION_START
    echo ""
    echo "ℹ️  No source files staged for commit"
  else
    section_time $SECTION_START
    echo ""
    echo "ℹ️  No source files found"
  fi
fi

echo ""
