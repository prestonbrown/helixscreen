#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Is this push docs-only AND safe to leave unbuilt? Prints `true` or `false`.
#
#   scripts/ci-docs-only.sh <before-sha> [<head-sha>]
#
# build.yml's `changes` job runs it. A push skips the compile jobs only when
#   - every path from <before> to <head> is documentation (gate_select.py docs-only), and
#   - the Build workflow's push runs for <before> all completed with success.
# The second rule keeps a docs commit from turning a red or never-compiled base
# green: a failed, cancelled, running or missing Build run for <before> means the
# code under the docs was not proven, so this push builds it. Any error answers
# false. $GH (default gh) reads the runs; GITHUB_REPOSITORY names the repo.
set -uo pipefail

GH=${GH:-gh}
BEFORE=${1:-}
HEAD_SHA=${2:-HEAD}
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

no() { echo false; exit 0; }

case "$BEFORE" in '' | 0000000000000000000000000000000000000000) no ;; esac
changed=$(git diff --name-only --no-renames "$BEFORE" "$HEAD_SHA") || no
[ "$(printf '%s\n' "$changed" | python3 "$HERE/gate_select.py" docs-only --changed-from /dev/stdin 2>/dev/null)" = true ] || no

# One line per Build push run for <before>: its status/conclusion.
runs=$("$GH" api "repos/${GITHUB_REPOSITORY:?}/actions/runs?head_sha=$BEFORE&event=push&per_page=100" \
    --jq '.workflow_runs[] | select(.name == "Build") | "\(.status)/\(.conclusion)"') || no
[ -n "$runs" ] || no
while IFS= read -r r; do
    [ "$r" = completed/success ] || no
done <<<"$runs"
echo true
