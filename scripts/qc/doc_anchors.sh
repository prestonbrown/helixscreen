# shellcheck shell=bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by scripts/quality-checks.sh, which owns the run state this reads.
# shellcheck disable=SC2034,SC2154

# ====================================================================
# Citation anchors: every `path#scope` citation in the docs a change touches
# resolves in the code (scripts/doc_anchors.py --check on those docs).
#
# Scoped to the change so it stays fast: at commit, the staged files; on a full
# run (pre-push, land-gate, CI), the files changed since the fork point. The
# docs checked are the changed markdown plus every doc that cites a changed
# non-markdown file (scripts/doc_anchors.py --citing), so a rename or delete in
# code fails here even when the citing doc is untouched. A renamed or deleted
# file counts as changed under its old path. At commit a doc that is only
# cited-into is judged on its citations into the staged files (--only-files),
# which keeps the hook under a second; a full run checks it whole. Choosing the
# docs costs about 0.1 s; one doc checks whole in about 0.2 to 0.6 s. The whole tree takes about ten seconds, so
# the whole-tree sweep is `make check-doc-anchors`, which CI also runs on every
# push and pull request. QC_DOC_ANCHORS_PATHS (space-separated) overrides the
# selection; QC_DOC_ANCHORS_STRICT=0 reports without failing.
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

# Changed non-markdown files, one per line.
qc_doc_anchors_code() {
  qc_doc_anchors_changed | grep -v '\.md$' || true
}

# Docs to check whole: the changed markdown, and on a full run also every doc
# citing a changed file.
qc_doc_anchors_paths() {
  if [ -n "${QC_DOC_ANCHORS_PATHS:-}" ]; then
    printf '%s\n' $QC_DOC_ANCHORS_PATHS
  else
    qc_doc_anchors_changed | grep -E '\.md$' || true
    [ "${STAGED_ONLY:-false}" = true ] || qc_doc_anchors_citing
  fi | sort -u | while read -r f; do [ -n "$f" ] && [ -f "$f" ] && printf '%s\n' "$f"; done
}

qc_doc_anchors_citing() {
  local code
  code=$(qc_doc_anchors_code)
  # shellcheck disable=SC2086
  [ -n "$code" ] && python3 scripts/doc_anchors.py --citing $code
  return 0
}

# At commit, a doc that only cites a staged file is judged on its citations
# into that file, which keeps the hook fast; the full run checks it whole.
qc_doc_anchors_narrow_paths() {
  [ -z "${QC_DOC_ANCHORS_PATHS:-}" ] && [ "${STAGED_ONLY:-false}" = true ] || return 0
  qc_doc_anchors_citing | sort -u | while read -r f; do [ -n "$f" ] && [ -f "$f" ] && printf '%s\n' "$f"; done
}

qc_doc_anchors() {
  local EXIT_CODE=0
SECTION_START=$(date +%s)
echo -n "⚓ Checking doc citation anchors..."

local strict="${QC_DOC_ANCHORS_STRICT:-$QC_DOC_ANCHORS_STRICT_DEFAULT}"
local paths narrow
paths=$(qc_doc_anchors_paths)
narrow=$(qc_doc_anchors_narrow_paths | grep -v -x -F -f <(printf '%s\n' "$paths") || true)
if [ -z "$paths" ] && [ -z "$narrow" ]; then
  section_time $SECTION_START
  echo ""
  echo "✅ Doc citation anchors: no changed docs to check"
  echo ""
  return 0
fi
# shellcheck disable=SC2086
: >"$QC_TMP/doc_anchors.out"
if [ -n "$paths" ]; then
  python3 scripts/doc_anchors.py --check $paths >>"$QC_TMP/doc_anchors.out" 2>&1
fi
if [ -n "$narrow" ]; then
  local code
  code=$(qc_doc_anchors_code)
  # shellcheck disable=SC2086
  python3 scripts/doc_anchors.py --check $narrow --only-files $code >>"$QC_TMP/doc_anchors.out" 2>&1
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
