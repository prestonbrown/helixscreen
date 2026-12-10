# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads.
# shellcheck disable=SC2034,SC2154

# ====================================================================
# Citation anchors: every `path#scope` citation in the docs a change touches
# resolves in the code (scripts/doc_anchors.py --check on those docs).
#
# Scoped to the change so it stays fast: at commit, the staged files (a rename
# counts under both paths); on a full run (pre-push, land-gate, CI), the files
# changed since the fork point. The docs checked are the changed markdown plus
# every doc that cites a changed file (scripts/doc_anchors.py --citing), so a
# rename or delete in code fails here even when the citing doc is untouched.
# At commit a doc that is only cited-into is judged on its citations into the
# staged files (--only-files); a full run checks it whole. A commit costs
# about a fifth of a second to under half a second; the whole tree takes
# 10 to 15 seconds, and CI sweeps it on every push and pull request
# (`make check-doc-anchors` runs the same sweep, advisory). A selection that
# cannot run fails the gate. QC_DOC_ANCHORS_PATHS (space-separated) overrides
# the selection; QC_DOC_ANCHORS_STRICT=0 reports without failing.
# ====================================================================
QC_DOC_ANCHORS_STRICT_DEFAULT=1

# The changed files, deletions and both sides of a rename included.
qc_doc_anchors_changed() {
  if [ "${STAGED_ONLY:-false}" = true ]; then
    printf '%s\n' "${QC_STAGED_ALL:-}"
  else
    local base
    base=$(python3 scripts/diff_base.py 2>/dev/null) || base=""
    [ -n "$base" ] && git diff --name-only --no-renames "$base"...HEAD 2>/dev/null
  fi | grep -v '^$' || true
}

# The docs citing a changed file (doc_anchors.py --citing): stdout is the list.
# A selection that cannot run must fail the gate, never select nothing, so the
# error is printed and the status returned.
qc_doc_anchors_citing() {
  local changed out
  changed=$(qc_doc_anchors_changed)
  [ -n "$changed" ] || return 0
  # shellcheck disable=SC2086
  if ! out=$(python3 scripts/doc_anchors.py --citing $changed 2>&1); then
    printf '%s\n' "$out"
    return 1
  fi
  printf '%s\n' "$out"
}

# Existing files among stdin's lines, sorted and unique.
# A filter: it succeeds whether or not any doc survives, so an empty selection is
# "nothing to check", never a failed selection.
qc_doc_anchors_existing() {
  sort -u | while read -r f; do
    if [ -n "$f" ] && [ -f "$f" ]; then printf '%s\n' "$f"; fi
  done
}

# Sets QC_DA_WHOLE (docs to check whole) and QC_DA_NARROW (docs judged only on
# their citations into the changed files), or returns 1 with the reason in
# QC_DA_ERROR. Whole: the changed markdown, plus on a full run every doc citing
# a changed file. At commit those citing docs are narrowed instead, which keeps
# the hook fast.
qc_doc_anchors_select() {
  QC_DA_WHOLE="" QC_DA_NARROW="" QC_DA_ERROR=""
  if [ -n "${QC_DOC_ANCHORS_PATHS:-}" ]; then
    QC_DA_WHOLE=$(printf '%s\n' $QC_DOC_ANCHORS_PATHS | qc_doc_anchors_existing)
    return 0
  fi
  local md citing
  md=$(qc_doc_anchors_changed | grep -E '\.md$' || true)
  if ! citing=$(qc_doc_anchors_citing); then
    QC_DA_ERROR="$citing"
    return 1
  fi
  if [ "${STAGED_ONLY:-false}" = true ]; then
    QC_DA_WHOLE=$(printf '%s\n' "$md" | qc_doc_anchors_existing)
    QC_DA_NARROW=$(printf '%s\n' "$citing" | qc_doc_anchors_existing | grep -v -x -F -f <(printf '%s\n' "$QC_DA_WHOLE") || true)
  else
    QC_DA_WHOLE=$(printf '%s\n%s\n' "$md" "$citing" | qc_doc_anchors_existing)
  fi
  return 0
}

qc_doc_anchors() {
  local EXIT_CODE=0
SECTION_START=$(date +%s)
echo -n "⚓ Checking doc citation anchors..."

local strict="${QC_DOC_ANCHORS_STRICT:-$QC_DOC_ANCHORS_STRICT_DEFAULT}"
if ! qc_doc_anchors_select; then
  section_time $SECTION_START
  echo ""
  echo "❌ Doc citation anchors: could not select the docs to check"
  printf '%s\n' "$QC_DA_ERROR"
  echo ""
  return 1
fi
local paths="$QC_DA_WHOLE" narrow="$QC_DA_NARROW"
if [ -z "$paths" ] && [ -z "$narrow" ]; then
  section_time $SECTION_START
  echo ""
  echo "✅ Doc citation anchors: no changed docs to check"
  echo ""
  return 0
fi
: >"$QC_TMP/doc_anchors.out"
if [ -n "$paths" ]; then
  # shellcheck disable=SC2086
  python3 scripts/doc_anchors.py --check $paths --strict >>"$QC_TMP/doc_anchors.out" 2>&1
fi
if [ -n "$narrow" ]; then
  local changed
  changed=$(qc_doc_anchors_changed)
  # shellcheck disable=SC2086
  python3 scripts/doc_anchors.py --check $narrow --strict --only-files $changed >>"$QC_TMP/doc_anchors.out" 2>&1
fi
local findings
findings=$(grep -c -v -E '^(✅|⚠️)' "$QC_TMP/doc_anchors.out")

section_time $SECTION_START
echo ""
if [ "$findings" -eq 0 ]; then
  echo "✅ Every doc citation anchor resolves"
else
  cat "$QC_TMP/doc_anchors.out"
  if [ "$strict" = "1" ]; then
    echo "   Point each citation at the symbol's current name (path#scope), or drop it if the code is gone."
    echo "   Check one doc: python3 scripts/doc_anchors.py --check <doc.md>"
    EXIT_CODE=1
  else
    echo "   Report only: $findings unresolved citation(s) (strict with QC_DOC_ANCHORS_STRICT=1)"
  fi
fi

echo ""

  return $EXIT_CODE
}

QC_TRIGGER_qc_doc_anchors='.'
