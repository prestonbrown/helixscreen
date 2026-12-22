#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# What the commit hook's driver does besides tiering a gate: which repo-wide
# lints a commit leaves to the full sweep, how it times and fans out its gates,
# and the compile block only HELIX_QC_ALL_AT_COMMIT=1 runs. A commit waits for
# its slowest gate, so one repo-wide lint left in costs every commit.

load helpers

setup() {
  cd "$BATS_TEST_DIRNAME/../.." || return 1
  QC_TREE=$PWD
}

# Loads the tier lists, qc_trigger_re and qc_wanted from the real driver, then
# runs $2 with STAGED_ONLY=$1.
with_driver() {
  bash -c '
    STAGED_ONLY="$1"
    QC_STAGED_ALL="src/foo.cpp"
    eval "$(grep -E "^QC_(PER_FILE|WHOLE_TREE)=" scripts/quality-checks.sh)"
    eval "$(sed -n "/^qc_trigger_re() {/,/^}/p; /^QC_SKIPPED=/p; /^QC_LEFT_WHOLE=/p; /^qc_wanted() {/,/^}/p" scripts/quality-checks.sh)"
    eval "$2"
  ' _ "$1" "$2"
}

# qc_now_ms from the real driver, with a `date` stub that prints $1 for %s%N.
now_ms_with_date() {
  local bin="$BATS_TEST_TMPDIR/bin"
  mkdir -p "$bin"
  printf '#!/bin/sh\ncase "$1" in +%%s%%N) echo "%s" ;; *) echo 1700000000 ;; esac\n' "$1" > "$bin/date"
  chmod +x "$bin/date"
  PATH="$bin:$PATH" bash -c 'eval "$(sed -n "/^qc_now_ms() {/,/^}/p" scripts/quality-checks.sh)"; qc_now_ms'
}

# Runs the driver's real fan-out over four gates on two workers with wait -n refused,
# as bash 3.2 refuses it, and logs when each gate starts and ends.
fan_out_without_wait_n() {
  bash -c '
    log="$1"
    wait() { if [ "${1:-}" = -n ]; then return 2; fi; builtin wait; }
    qc_wanted() { return 0; }
    qc_run_buffered() { echo "start $1" >> "$log"; sleep 0.3; echo "end $1" >> "$log"; }
    QC_JOBS=2
    QC_PARALLEL="a b c d"
    eval "$(sed -n "/^running=0\$/,/^wait\$/p" scripts/quality-checks.sh)"
  ' _ "$1"
}

# qc_staged_compile_units over a staged list: each path an argument, handed to it
# NUL-terminated on standard input as the index gives paths; prints both results.
staged_units() {
  bash -c '. "$1/scripts/qc/_lib.sh"; shift; list=$(mktemp); printf "%s\0" "$@" > "$list"; qc_staged_compile_units < "$list"; rm -f "$list"; printf "UNITS<%s>\nUNREACHED<%s>\n" "$(printf "%s\n" "${CHECK_UNITS[@]}")" "$UNREACHED_HDR"' _ "$QC_TREE" "$@"
}

@test "the compile check takes each staged source and an includer of each staged header" {
  compile_repo
  cd "$BATS_TEST_TMPDIR/repo"
  # src/a.cpp does not include b.h, so its includer is a second unit in any traversal order.
  run staged_units src/a.cpp include/b.h docs/x.md
  [ "$status" -eq 0 ]
  [ "$output" = $'UNITS<src/a.cpp\nsrc/c.cpp>\nUNREACHED<>' ] || fail "$output"
}

# Runs phase2's own compile block (from the qc_staged_compile_units call to the
# branch's closing fi) in a scratch repo whose syntax_check.py is a stub that
# records the units it was handed and exits STUB_RC, or 1 for a unit named in
# STUB_FAIL_ON, or exits STUB_DIE_RC before printing anything. helix-claim is a
# stub too: `hold` logs its arguments to hold.log.
compile_block() {
  local repo="$BATS_TEST_TMPDIR/repo"
  bash -c '
    cd "$1" || exit 99
    . "$2/scripts/qc/_lib.sh"
    EXIT_CODE=0
    QC_TMP="$PWD/qc_tmp"; mkdir -p "$QC_TMP"
    SECTION_START=$(date +%s)
    eval "$(awk "/^  qc_staged_compile_units /{p=1} p{print} p&&/^  fi\$/{exit}" "$2/scripts/qc/phase2.sh")"
    echo "EXIT_CODE=$EXIT_CODE"
  ' _ "$repo" "$QC_TREE"
}

compile_repo() {
  local repo="$BATS_TEST_TMPDIR/repo"
  mkdir -p "$repo/src" "$repo/include" "$repo/scripts" "$repo/docs"
  git -C "$repo" init -q
  printf 'int a;\n' > "$repo/src/a.cpp"
  printf '#include "b.h"\n' > "$repo/src/c.cpp"
  printf 'int b;\n' > "$repo/include/b.h"
  printf 'x\n' > "$repo/docs/x.md"
  printf '[]\n' > "$repo/compile_commands.json"
  cat > "$repo/scripts/syntax_check.py" <<'PY'
import os, sys
if os.environ.get("STUB_DIE_RC"):
    sys.exit(int(os.environ["STUB_DIE_RC"]))
units = sys.argv[1:]
if units[0] == "--jobs":
    open("jobs.txt", "w").write(units[1] + "\n")
    units = units[2:]
open("called.txt", "w").write("\n".join(units) + "\n")
bad = os.environ.get("STUB_FAIL_ON")
for unit in units:
    print("%s: %s (0.1s)" % (unit, "FAILED" if unit == bad else "ok"))
print("summary: stub checked %d" % len(units))
sys.exit(1 if bad in units else int(os.environ.get("STUB_RC", "0")))
PY
  cat > "$repo/scripts/helix-claim" <<'SH'
#!/bin/sh
case "$1" in
  jobs) echo 6 ;;
  hold)
    shift
    echo "$*" > hold.log
    while [ "$1" != "--" ]; do shift; done
    shift
    JOBPOOL_SLOTS=3 exec "$@"
    ;;
esac
SH
  chmod +x "$repo/scripts/helix-claim"
  # qc_phase2 resolves the pinned clang-format before anything else: a stub that
  # reports the pin satisfies it, and with no .clang-format here it formats nothing.
  # `make` is a stub too: HELIX_QC_FULL_BUILD=1 builds through it.
  printf 'clang-format==18.1.8\n' > "$repo/requirements.txt"
  mkdir -p "$repo/bin"
  printf '#!/bin/sh\necho "clang-format version 18.1.8"\n' > "$repo/bin/clang-format"
  printf '#!/bin/sh\necho "$*" > built.txt\n' > "$repo/bin/make"
  chmod +x "$repo/bin/clang-format" "$repo/bin/make"
}

@test "phase2 fails the commit when a staged source does not compile" {
  compile_repo
  git -C "$BATS_TEST_TMPDIR/repo" add src/a.cpp
  STUB_RC=1 run compile_block
  contains "❌ A staged source does not compile" "$output"
  contains "EXIT_CODE=1" "$output"
}

# Runs qc_phase2 whole, as the driver calls it, in a repo with a compile database
# and a staged source: everything before the compile block runs too.
phase2_gate() {
  local repo="$BATS_TEST_TMPDIR/repo"
  bash -c '
    cd "$1" || exit 99
    PATH="$1/bin:$PATH" CLANG_FORMAT="$1/bin/clang-format"
    STAGED_ONLY=true AUTO_FIX=false EXIT_CODE=0 REPO_ROOT="$PWD" QC_JOBS=2
    QC_TMP="$PWD/qc_tmp"; mkdir -p "$QC_TMP"
    QC_COUNTS="$QC_TMP/counts"; : > "$QC_COUNTS"
    QC_STAGED_DIR=""
    . "$2/scripts/qc/_lib.sh" && . "$2/scripts/qc/phase2.sh" && qc_phase2
  ' _ "$repo" "$QC_TREE"
}

@test "a commit compiles nothing; HELIX_QC_ALL_AT_COMMIT=1 compiles the staged sources" {
  compile_repo
  git -C "$BATS_TEST_TMPDIR/repo" add src/a.cpp
  local repo="$BATS_TEST_TMPDIR/repo"

  run phase2_gate
  [ "$status" -eq 0 ] || fail "$output"
  lacks "Verifying staged sources compile" "$output"
  [ ! -e "$repo/called.txt" ] || fail "a commit compiled: $(cat "$repo/called.txt")"

  HELIX_QC_ALL_AT_COMMIT=1 run phase2_gate
  [ "$status" -eq 0 ] || fail "$output"
  contains "summary: stub checked 1" "$output"
  [ "$(cat "$repo/called.txt")" = "src/a.cpp" ] || fail "$(cat "$repo/called.txt")"
}

# Stages N sources under each of src/w, src/x and tests/y.
wide_repo() {
  compile_repo
  local repo="$BATS_TEST_TMPDIR/repo" d i
  for d in src/w src/x tests/y; do
    mkdir -p "$repo/$d"
    for i in $(seq 1 "$1"); do printf 'int v;\n' > "$repo/$d/u$i.cpp"; done
  done
  git -C "$repo" add src/w src/x tests/y
}

called_count() { grep -c . "$BATS_TEST_TMPDIR/repo/called.txt"; }

compile_serial_max() { bash -c '. "$1/scripts/qc/_lib.sh"; echo "$QC_COMPILE_SERIAL_MAX"' _ "$QC_TREE"; }
compile_jobs() { bash -c '. "$1/scripts/qc/_lib.sh"; echo "$QC_COMPILE_JOBS"' _ "$QC_TREE"; }

@test "a broken source in a parallel run fails the commit and its error survives the ok lines" {
  wide_repo 60
  local repo="$BATS_TEST_TMPDIR/repo" broken
  run compile_block
  broken=$(tail -1 "$repo/called.txt")
  STUB_FAIL_ON="$broken" run compile_block
  contains "❌ A staged source does not compile" "$output"
  contains "$broken: FAILED" "$output"
  contains "EXIT_CODE=1" "$output"
  lacks "u1.cpp: ok" "$output"
}

@test "a compile check that dies with no verdict fails the commit without blaming a source" {
  wide_repo 60
  STUB_DIE_RC=3 run compile_block
  contains "❌ The compile check stopped with exit 3" "$output"
  lacks "A staged source does not compile" "$output"
  contains "EXIT_CODE=1" "$output"
}

# Each fake compile waits for the other to start, so a run that compiles one at a
# time fails rather than merely running slower.
syntax_repo() {
  local repo="$BATS_TEST_TMPDIR/sc"
  mkdir -p "$repo/src"
  git -C "$repo" init -q
  cp "$QC_TREE/VERSION.txt" "$repo/VERSION.txt"
  printf 'int a;\n' > "$repo/src/a.cpp"
  printf 'int b;\n' > "$repo/src/b.cpp"
  cat > "$repo/cc.sh" <<'SH'
#!/bin/sh
for last; do :; done
name=$(basename "$last" .cpp)
: > "started.$name"
other=a; [ "$name" = a ] && other=b
i=0
while [ ! -e "started.$other" ]; do
  i=$((i + 1))
  [ "$i" -lt 50 ] || { echo "error: $name saw no peer" >&2; exit 1; }
  sleep 0.1
done
[ "$name" != b ] || [ -z "${CC_FAIL_B:-}" ] || { echo "error: b is broken" >&2; exit 1; }
SH
  chmod +x "$repo/cc.sh"
  local version; version=$(cat "$QC_TREE/VERSION.txt")
  printf '[{"directory": "%s", "file": "src/a.cpp", "command": "./cc.sh -DHELIX_VERSION=\\"%s\\" -c src/a.cpp"},{"directory": "%s", "file": "src/b.cpp", "command": "./cc.sh -DHELIX_VERSION=\\"%s\\" -c src/b.cpp"}]\n' \
    "$repo" "$version" "$repo" "$version" > "$repo/compile_commands.json"
}

@test "syntax_check --jobs still fails on one broken unit and prints its error" {
  syntax_repo
  CC_FAIL_B=1 run bash -c 'cd "$1" && python3 "$2/scripts/syntax_check.py" --jobs 2 src/a.cpp src/b.cpp 2>&1' _ "$BATS_TEST_TMPDIR/sc" "$QC_TREE"
  [ "$status" -eq 1 ] || fail "$output"
  contains "src/b.cpp: FAILED" "$output"
  contains "error: b is broken" "$output"
  contains "summary: 2 compiled, 0 skipped, 1 failed" "$output"
}

