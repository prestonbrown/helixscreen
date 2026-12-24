#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Weekly: does each test case added since BASE catch a break the older cases miss?
# Reports only; it never fails on a finding.
#
#   scripts/new_test_value.sh [--base REV] [--workers N] [--older N]
#
# BASE defaults to HEAD's first-parent commit of 7 days ago. Run it from a clean tree at
# the commit to judge (a worktree at origin/main): the new cases are listed from git
# here, and the test host builds this tree as it is on disk. The report lands in
# build/new-test-value/report.md and on stdout.
#
# On the test host (scripts/test-host-run.sh's mirror of this tree):
#   1. <tree>-mutants beside the mirror: a copy whose src/ and include/
#      scripts/mutant_switches.py rewrote, synced by content so its build/ only
#      recompiles what changed; MUTANTS=1 scripts/covmap_run.sh builds the binary and
#      records which breaks every case reaches.
#   2. Stage one: every break a new case reaches, run with only the new cases.
#   3. Stage two: every break a new case failed, run with up to --older (400) of the
#      older cases reaching it, stopping at the first that fails.
#   4. scripts/new_test_value.py report: per new case, the breaks only it fails.
# Breaks run in scripts/mutant_run.py's sandboxed workers; --workers (54) also caps the
# coverage shards running at once.
set -euo pipefail

if [ "${1:-}" = --in-container ]; then
    # $2 step, $3 the mutants tree's name, $4 the output directory, as the container sees them.
    step=$2 mt=$3 out=$4
    case $step in
    build)
        dst=../$mt stage=$(mktemp -d)
        mkdir -p "$dst/build" "$out"
        rsync -a --delete --exclude=/build/ --exclude=/src/ --exclude=/include/ ./ "$dst/"
        cp -a src include "$stage/"
        python3 scripts/mutant_switches.py apply "$stage" --map "$dst/build/mutants.tsv"
        for d in src include; do rsync -a -c --delete "$stage/$d/" "$dst/$d/"; done
        rm -rf "$stage"
        cd "$dst"
        # A shard that died loses its cases; the report lists them as not run.
        MUTANTS=1 COVMAP_OUT=$out/cov bash scripts/covmap_run.sh 240 "$5" || echo "covmap_run.sh exited $?; going on"
        python3 scripts/new_test_value.py breaks "$out/cov" "$out/new.tsv" "$out"
        python3 scripts/mutant_run.py plan "$out/cov" "$out/s1" --only "$out/new-breaks.txt" \
            --among "$out/new-names.txt" --per-mutant 1000000 ;;
    older)
        cd "../$mt"
        python3 scripts/new_test_value.py caught "$out"
        python3 scripts/mutant_run.py plan "$out/cov" "$out/s2" --only "$out/caught.txt" \
            --outside "$out/new-names.txt" --per-mutant "$5" ;;
    report)
        cd "../$mt"
        python3 scripts/new_test_value.py report "$out" "$out/new.tsv" >"$out/report.md" ;;
    esac
    exit 0
fi

base="" workers=54 older=400
while [ $# -gt 0 ]; do
    case $1 in
    --base) base=$2; shift 2 ;;
    --workers) workers=$2; shift 2 ;;
    --older) older=$2; shift 2 ;;
    *) sed -n '3,12p' "$0" >&2; exit 2 ;;
    esac
done

cd "$(git rev-parse --show-toplevel)"
if [ -n "$(git status --porcelain --untracked-files=no -- src include tests scripts mk Makefile)" ]; then
    echo "✗ src/, include/, tests/ or the build files have uncommitted changes: the host would judge other code than git lists" >&2
    exit 2
fi
# shellcheck source-path=SCRIPTDIR source=lib/build_hosts.sh
. scripts/lib/build_hosts.sh
require_build_host HELIX_TEST_HOST || exit 2
host=$HELIX_TEST_HOST
# The same defaults as scripts/test-host-run.sh: the host's trees directory is the
# container's /work/trees, and their parents are one mount.
trees_host=${HELIX_TEST_TREES_HOST:-helix-test/trees} trees=${HELIX_TEST_TREES:-/work/trees}
case $trees_host in /*) ;; *) trees_host="$(ssh -o BatchMode=yes "$host" pwd)/$trees_host" ;; esac
tree=$(basename "$PWD") mt=$(basename "$PWD")-mutants
out_host=$(dirname "$trees_host")/new-test-value/$tree out=$(dirname "$trees")/new-test-value/$tree
local_out=build/new-test-value
mkdir -p "$local_out"
times=$local_out/times.tsv
: >"$times"
stamp() { echo "[$(date +%H:%M:%S)] $*" >&2; }
timed() { # <label> <command...>
    local t0=$SECONDS
    stamp "$1"
    "${@:2}"
    printf '%s\t%s\n' "$1" $((SECONDS - t0)) >>"$times"
}
in_container() { scripts/test-host-run.sh exec -- bash scripts/new_test_value.sh --in-container "$@"; }
on_host() { ssh -o BatchMode=yes "$host" "$@"; }

args=()
[ -z "$base" ] || args=(--base "$base")
timed list python3 scripts/new_test_value.py list "${args[@]}" >"$local_out/new.tsv"
count=$(grep -vc '^#' "$local_out/new.tsv" || true)
stamp "$count new cases"
if [ "$count" = 0 ]; then
    printf '## New test cases\n\nNo test case was added in %s.\n' "$(sed -n 's/^# base \(.\{10\}\).* head \(.\{10\}\).*/\1..\2/p' "$local_out/new.tsv")" |
        tee "$local_out/report.md"
    exit 0
fi
# The containers write here as root; each step replaces what it wrote last week.
on_host "mkdir -p '$out_host'"
# One run at a time per mutants tree: an ssh holds a flock on the test host for as long
# as this script lives, and its stdin closing (any exit, even a kill) releases it.
lock=$(dirname "$trees_host")/new-test-value/$mt.lock
coproc HOLD { on_host "exec 9>'$lock' && flock -n 9 && echo locked && exec cat >/dev/null"; }
read -r held <&"${HOLD[0]}" || true
if [ "${held:-}" != locked ]; then
    echo "✗ another new_test_value.sh run holds $host:$lock" >&2
    exit 1
fi
scp -q -o BatchMode=yes "$local_out/new.tsv" "$host:$out_host/new.tsv"
timed build+coverage in_container build "$mt" "$out" "$workers"
timed stage-one on_host "python3 '$trees_host/$mt/scripts/mutant_run.py' host '$(dirname "$trees_host")' '$mt' '$out_host/s1' $workers"
in_container older "$mt" "$out" "$older"
timed stage-two on_host "python3 '$trees_host/$mt/scripts/mutant_run.py' host '$(dirname "$trees_host")' '$mt' '$out_host/s2' $workers --first-fail"
scp -q -o BatchMode=yes "$times" "$host:$out_host/times.tsv"
in_container report "$mt" "$out"
scp -q -o BatchMode=yes "$host:$out_host/report.md" "$local_out/report.md"
cat "$local_out/report.md"
