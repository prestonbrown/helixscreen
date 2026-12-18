#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The shellcheck and clang-format stages of the quality gate (scripts/qc/) fan their
# file lists out through xargs. `xargs -a FILE` is a GNU extension; BSD xargs
# rejects it with "invalid option -- a", lints nothing, and both stages read
# an empty result as a clean one (prestonbrown/helixscreen#1488). These cases
# pin the portable spelling and the corpus count that makes an empty run a
# failure instead of a pass.

load helpers

setup() {
  cd "$BATS_TEST_DIRNAME/../.." || return 1
  export REAL_XARGS
  REAL_XARGS="$(command -v xargs)"
  # A shellcheck that finds nothing: the cases below are about whether the
  # files reach it at all, not what it says about them.
  mock_command_script "shellcheck" 'exit 0'
}

# Runs the real qc_shellcheck body in a full sweep with the timing helper
# stubbed and the scratch dir pointed at the test tmpdir.
run_shellcheck_gate() {
  bash -c '
    STAGED_ONLY=false
    QC_TMP="$1"
    QC_COUNTS="$1/counts"
    . scripts/qc/_lib.sh
    . scripts/qc/shellcheck.sh
    section_time() { :; }
    qc_shellcheck
  ' _ "$BATS_TEST_TMPDIR/qc"
}

@test "no gate reads its file list with xargs -a" {
  run bash -c "cat scripts/quality-checks.sh scripts/qc/*.sh | grep -n 'xargs -a'"
  [ "$status" -eq 1 ]
}

@test "the shellcheck gate lints every script it lists and says how many" {
  run run_shellcheck_gate
  [ "$status" -eq 0 ]
  [[ "$output" =~ \(([0-9]+)\ file\(s\)\ linted\) ]] || fail "no linted count in: $output"
  [ "${BASH_REMATCH[1]}" -gt 10 ] || fail "only ${BASH_REMATCH[1]} file(s) linted"
}

@test "the shellcheck gate survives an xargs that rejects -a" {
  # BSD behaviour: -a is an error, everything else is xargs.
  mock_command_script "xargs" 'if [ "$1" = "-a" ]; then echo "xargs: invalid option -- a" >&2; exit 1; fi; exec "$REAL_XARGS" "$@"'
  run run_shellcheck_gate
  [ "$status" -eq 0 ]
  lacks "invalid option" "$output"
  contains "file(s) linted" "$output"
}

@test "a fan-out that examines nothing fails the shellcheck gate" {
  # An xargs that exits clean without running anything is what a dead fan-out
  # looks like from the outside: no findings, no files. It must not touch
  # stdin: with the list fed by redirect that is harmless, but a gate that
  # still passed the list as an argument would leave the stub waiting on the
  # terminal instead of failing.
  mock_command_script "xargs" 'exit 0'
  run run_shellcheck_gate
  [ "$status" -eq 1 ]
  contains "examined 0 of" "$output"
  lacks "All shell scripts pass" "$output"
}

@test "the clang-format probe counts the files it covered" {
  # The probe lives inside qc_phase2 beside unrelated checks, so it is pinned
  # statically: the worker records every file it saw, and the verdict compares
  # that count against the candidate list. Both lists are NUL-separated, one
  # record a file, and xargs reads them with -0.
  run sed -n '/^qc_phase2() {/,/^}/p' scripts/qc/phase2.sh
  [ "$status" -eq 0 ]
  contains '< "$CF_CAND" xargs -0' "$output"
  contains 'CF_EXAMINED=$(qc_nul_count "$CF_SEEN")' "$output"
  contains 'CF_TOTAL=$(qc_nul_count "$CF_CAND")' "$output"
  contains '"$CF_EXAMINED" -ne "$CF_TOTAL"' "$output"
  contains 'printf "%s\0" "$f" >> "$2"' "$output"
}

@test "no gate leans on a NUL-data option that a BSD tool lacks" {
  # The lists are NUL-separated, and this hook runs on a Mac too. Its BSD grep
  # reads -z as decompress, and its sort has no -z. The gates take the records
  # apart in the shell instead. The pattern names an option token, first or
  # later, alone or bundled with other short flags; the guards prove it sees
  # each of those, and spares a character range that merely holds the letter.
  local pattern='grep( +[^|;&]*)?[[:space:]]-[a-zA-Z]*z|grep( +[^|;&]*)?[[:space:]]--null-data|sort( +[^|;&]*)?[[:space:]]-[a-zA-Z]*z|sort( +[^|;&]*)?[[:space:]]--zero|tr( +[^|;&]*)?[[:space:]]-[a-zA-Z]*c'
  local line
  for line in 'grep -z needle list' 'grep -qz needle list' 'sort -uz' "tr -cd '\\n'"; do
    printf '%s\n' "$line" | grep -qE "$pattern" || fail "the pattern does not see: $line"
  done
  for line in "tr -d 'a-c'" 'grep -q baz list'; do
    printf '%s\n' "$line" | grep -qE "$pattern" && fail "the pattern matches what it should spare: $line"
  done
  run bash -c "grep -vE '^[[:space:]]*#' scripts/qc/*.sh scripts/quality-checks.sh | grep -nE '$pattern'"
  [ "$status" -eq 1 ] || fail "a gate leans on a NUL-data option a BSD tool lacks: $output"
}

@test "no gate splits a list at its blanks in a for loop" {
  # A list of paths is NUL-separated and read one record at a time. `for f in
  # $LIST` splits a path with a space in it into names that match nothing, and
  # the file passes every check that reads the list. The loop is the one form
  # shellcheck does not refuse; an unquoted $LIST anywhere else is its SC2086.
  # The pattern reaches grep with a literal dollar: the guard below proves it.
  local pattern='for [A-Za-z_]+ in \$[A-Za-z_]+'
  printf '%s\n' 'for file in $FILES; do' | grep -qE "$pattern" || fail "the pattern does not match the loop it names"
  printf '%s\n' 'for fn in "$QC_ALL"; do' | grep -qE "$pattern" && fail "the pattern matches a quoted loop"
  run grep -nE "$pattern" scripts/qc/*.sh
  [ "$status" -eq 1 ] || fail "a gate word-splits a list in a for loop: $output"
}

