#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Build the test binary with per-case coverage and run every visible case once,
# leaving <pid>.cov and <pid>.pcs files in build/covmap for scripts/test_covmap.py.
#
#   scripts/test-host-run.sh exec -- bash scripts/covmap_run.sh [SHARDS] [PARALLEL]
#
# MUTANTS=1 builds and runs the switchable-break binary (scripts/mutant_switches.py
# rewrote the tree) instead; COVMAP_OUT names another output directory.
#
# Needs clang. A shard that dies loses the cases after its crash; the summary
# names it and the script exits 1. Each shard takes a job pool slot where one runs.
set -uo pipefail
shards=${1:-240} par=${2:-$(($(nproc) * 3 / 4))}
if [ "${MUTANTS:-}" = 1 ]; then kind=MUTANTS bin=build/bin/helix-tests-mutants; else kind=COVMAP bin=build/bin/helix-tests-covmap; fi
make "$kind=1" CXX=clang++ CC=clang TEST_BIN=$bin $bin || exit 1
out=${COVMAP_OUT:-$PWD/build/covmap}
mkdir -p "$out/logs"
find "$out" -type f -delete
export HELIX_COVMAP_OUT=$out
pool=()
command -v jobpool >/dev/null && pool=(jobpool with-token --)
echo "[$(date +%H:%M:%S)] running $shards shards, $par at once"
seq 0 $((shards - 1)) | xargs -P "$par" -I{} "${pool[@]}" bash -c \
    'timeout -k 10 900 "$0" "~[.]" --shard-count "$1" --shard-index {} --allow-running-no-tests >"$2/logs/{}.log" 2>&1; echo "$? {}" >>"$2/logs/rc"' \
    "$bin" "$shards" "$out"
echo "[$(date +%H:%M:%S)] done; exits: $(cut -d' ' -f1 "$out/logs/rc" | sort | uniq -c | tr '\n' ' ')"
awk '$1 != 0 { print "shard " $2 " exit " $1 }' "$out/logs/rc" | head -40
du -sh "$out"
[ "$(wc -l <"$out/logs/rc")" -eq "$shards" ] && awk '$1 != 0 { exit 1 }' "$out/logs/rc"
