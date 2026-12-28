#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Is this push docs-only AND safe to leave unbuilt? Prints `true` or `false`.
#
#   scripts/ci-docs-only.sh <before-sha> [<head-sha>]
#
# The `changes` job of build.yml and apple.yml runs it (through the
# detect-docs-only action). A push skips the compile jobs only when
#   - every path from <before> to <head> is documentation (gate_select.py docs-only), and
#   - the push runs for <before> of the calling workflow (CI_DOCS_ONLY_WORKFLOW,
#     default Build) all completed with success.
# The second rule keeps a docs commit from turning a red or never-compiled base
# green: a failed, cancelled, running or missing run for <before> means the
# code under the docs was not proven, so this push builds it. Any error answers
# false. $GH (default gh) reads the runs; GITHUB_REPOSITORY names the repo.
set -uo pipefail

GH=${GH:-gh}
BEFORE=${1:-}
HEAD_SHA=${2:-HEAD}
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
WORKFLOW=${CI_DOCS_ONLY_WORKFLOW:-Build}

no() { echo false; exit 0; }

case "$BEFORE" in '' | 0000000000000000000000000000000000000000) no ;; esac
changed=$(git diff --name-only --no-renames "$BEFORE" "$HEAD_SHA") || no
[ "$(printf '%s\n' "$changed" | python3 "$HERE/gate_select.py" docs-only --changed-from /dev/stdin 2>/dev/null)" = true ] || no

# One line per push run of the workflow for <before>: its status/conclusion.
runs=$("$GH" api "repos/${GITHUB_REPOSITORY:?}/actions/runs?head_sha=$BEFORE&event=push&per_page=100" \
    --jq ".workflow_runs[] | select(.name == \"$WORKFLOW\") | \"\(.status)/\(.conclusion)\"") || no
[ -n "$runs" ] || no
while IFS= read -r r; do
    [ "$r" = completed/success ] || no
done <<<"$runs"
echo true
