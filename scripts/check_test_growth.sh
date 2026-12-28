#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A batch landing on main leaves no more test code than it found, and the whole
# suite stays under the ceilings in tests/ceiling.tsv.
#
#   scripts/check_test_growth.sh [BASE]     # BASE defaults to the merge-base with origin/main
#
# The batch: counts lines added and removed in test code between BASE and HEAD.
# Fixture data, vendored Catch2 and generated files are not test code. Support for
# new hardware may grow the suite: any commit of the batch says so on a
# `Test-growth: <reason>` line, and the reason is printed.
#
# The ceilings: all lines of test code at HEAD, the lines of them that test our
# own tooling, and the measured seconds of the
# fast C++ cases that take over 0.05 s (tests/shard_weights.tsv). No reason passes them. Only Preston raises one:
# the commit that does carries `Test-ceiling: approved by Preston, <reason>`. A suite
# that falls more than SLACK lines below its ceiling has to lower it, so freed room
# does not fill up again.
#
# Exit 0 within budget; 1 over it; 2 when it cannot count.
set -euo pipefail

SLACK=5000
CEILING=tests/ceiling.tsv
GROUPS_TABLE=tests/shell/tooling-triggers.tsv
PATHS=(tests moonraker-plugin/tests server ':!tests/fixtures' ':!tests/catch_amalgamated.*')
# Lines of `<path><tab><value>...` that are test code.
# shellcheck disable=SC2016 # awk's fields, not the shell's
is_test='$NF ~ /^server\// && $NF !~ /(test|spec)/ { next } $NF ~ /\.(cpp|h|py|bats|bash|sh|ts|js|lua)$/'

base=${1:-$(git merge-base origin/main HEAD)} || exit 2
bad=0

ceiling() { # <rev> <name>: the ceiling's value there, empty when that rev has none
    { git show "$1:$CEILING" 2>/dev/null || true; } | awk -F'\t' -v k="$2" '$1 == k { print $2 }'
}
counts=$(git grep -Ic '' HEAD -- "${PATHS[@]}" | sed 's/^HEAD://' | awk -F: '{ print $2 "\t" $1 }')
total=$(awk -F'\t' "$is_test { n += \$1 } END { print n + 0 }" <<<"$counts")

# Every file under tests/shell and tests/python has a row in the table.
table=$(git show "HEAD:$GROUPS_TABLE" | awk -F'\t' '!/^#/ && NF > 1') || exit 2
present=$(git ls-tree -r --name-only HEAD -- tests/shell tests/python |
    awk -v t="$GROUPS_TABLE" '$0 != t && !/\/fixtures\//')
while IFS= read -r f; do
    echo "✗ $f is in neither test group: give it a row in $GROUPS_TABLE:" >&2
    echo "  'product' for what ships, else its trigger paths (bats) or 'tooling'." >&2
    bad=1
done < <(awk -F'\t' 'NR == FNR { listed[$1]; next } NF && !($0 in listed)' <(echo "$table") <(echo "$present"))
while IFS= read -r f; do
    echo "✗ $GROUPS_TABLE lists $f, which does not exist." >&2
    bad=1
done < <(awk -F'\t' 'NR == FNR { have[$0]; next } NF && !($1 in have) { print $1 }' <(echo "$present") <(echo "$table"))
tooling=$(awk -F'\t' 'NR == FNR { if ($2 != "product") tool[$1]; next } $2 in tool { n += $1 } END { print n + 0 }' \
    <(echo "$table") <(echo "$counts"))
seconds=$(git show HEAD:tests/shard_weights.tsv | awk -F'\t' '!/^#/ { s += $1 } END { printf "%d", s }')
approved=$(git log --format=%B "$base..HEAD" | sed -n 's/^Test-ceiling: *\(approved by Preston, *..*\)$/\1/p')
for row in "lines $total" "tooling_lines $tooling" "fast_seconds $seconds"; do
    name=${row% *} now=${row#* }
    max=$(ceiling HEAD "$name") was=$(ceiling "$base" "$name")
    [ -n "$max" ] || { echo "✗ $CEILING has no $name row" >&2; exit 2; }
    [[ $max =~ ^[0-9]+$ ]] || { echo "✗ $CEILING row '$name' is not a whole number: '$max'" >&2; exit 2; }
    [[ -z $was || $was =~ ^[0-9]+$ ]] ||
        { echo "✗ $CEILING row '$name' at ${base:0:10} is not a whole number: '$was'" >&2; exit 2; }
    echo "→ test suite: $name $now of $max"
    if [ "$now" -gt "$max" ]; then
        echo "✗ the test suite is over its ceiling: $name $now, at most $max ($CEILING)." >&2
        echo "  Cut weaker tests. Only Preston raises the ceiling: ask, never edit it on your own." >&2
        bad=1
    fi
    if [ -n "$was" ] && [ "$max" -gt "$was" ]; then
        if [ -n "$approved" ]; then
            echo "→ $name ceiling raised $was to $max: ${approved//$'\n'/; }"
        else
            echo "✗ $CEILING raises $name from $was to $max without a 'Test-ceiling: approved by Preston, <reason>' line." >&2
            bad=1
        fi
    fi
done
if [ "$((total + SLACK))" -lt "$(ceiling HEAD lines)" ]; then
    echo "✗ the suite shrank: lower the lines row of $CEILING to $((total + SLACK / 2)) in this batch." >&2
    bad=1
fi

stat=$(git diff --numstat --no-renames "$base" HEAD -- "${PATHS[@]}") || exit 2
read -r added removed < <(awk -F'\t' "$is_test { a += \$1; r += \$2 } END { print a + 0, r + 0 }" <<<"$stat")
net=$((added - removed))
reason=$(git log --format=%B "$base..HEAD" | sed -n 's/^Test-growth: *\(..*\)$/\1/p')
if [ "$net" -le 0 ]; then
    echo "→ test code: $net lines (+$added -$removed)"
elif [ -n "$reason" ]; then
    echo "→ test code: +$net lines (+$added -$removed), allowed: ${reason//$'\n'/; }"
else
    echo "✗ test code grew by $net lines (+$added -$removed) since ${base:0:10}." >&2
    echo "  Fold or cut weaker tests in this batch, or give new hardware support a" >&2
    echo "  'Test-growth: <reason>' line in one of its commits (tests/CLAUDE.md § \"A test earns its place\")." >&2
    awk -F'\t' "$is_test { if (\$1 - \$2 > 0) printf \"    %+6d  %s\n\", \$1 - \$2, \$3 }" <<<"$stat" |
        sort -rn | awk 'NR <= 10' >&2
    bad=1
fi
exit "$bad"
