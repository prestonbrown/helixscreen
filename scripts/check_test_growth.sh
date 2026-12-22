#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A batch landing on main leaves no more test code than it found.
#
#   scripts/check_test_growth.sh [BASE]     # BASE defaults to the merge-base with origin/main
#
# Counts lines added and removed in test code between BASE and HEAD. Fixture
# data, vendored Catch2 and generated files are not test code. Support for new
# hardware may grow the suite: any commit of the batch says so on a
# `Test-growth: <reason>` line, and the reason is printed.
#
# Exit 0 within budget or with a reason; 1 over it; 2 when it cannot count.
set -euo pipefail

base=${1:-$(git merge-base origin/main HEAD)} || exit 2
stat=$(git diff --numstat --no-renames "$base" HEAD -- \
    tests moonraker-plugin/tests server \
    ':!tests/fixtures' ':!tests/catch_amalgamated.*') || exit 2
read -r added removed < <(awk -F'\t' '
    $3 ~ /^server\// && $3 !~ /(test|spec)/ { next }
    $3 ~ /\.(cpp|h|py|bats|bash|sh|ts|js|lua)$/ { a += $1; r += $2 }
    END { print a + 0, r + 0 }' <<<"$stat")
net=$((added - removed))
if [ "$net" -le 0 ]; then
    echo "→ test code: $net lines (+$added -$removed)"
    exit 0
fi
reason=$(git log --format=%B "$base..HEAD" | sed -n 's/^Test-growth: *\(..*\)$/\1/p')
if [ -n "$reason" ]; then
    echo "→ test code: +$net lines (+$added -$removed), allowed: ${reason//$'\n'/; }"
    exit 0
fi
echo "✗ test code grew by $net lines (+$added -$removed) since ${base:0:10}." >&2
echo "  Fold or cut weaker tests in this batch, or give new hardware support a" >&2
echo "  'Test-growth: <reason>' line in one of its commits (tests/CLAUDE.md § \"A test earns its place\")." >&2
git diff --numstat --no-renames "$base" HEAD -- tests moonraker-plugin/tests server ':!tests/fixtures' |
    awk -F'\t' '$3 ~ /^server\// && $3 !~ /(test|spec)/ { next } $1 - $2 > 0 { printf "    %+6d  %s\n", $1 - $2, $3 }' | sort -rn | awk 'NR <= 10' >&2
exit 1
