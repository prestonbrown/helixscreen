#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
# The screensaver measurement scripts (scripts/screensaver-perf/): what perf_env.sh sends to a
# device and the names and helpers it shares with them. A device script reaches the board as

ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
PERF="$ROOT/scripts/screensaver-perf"
LIB="$PERF/device_lib.sh"

setup() {
    load helpers
    export HELIX_PERF_HOST=device.invalid
    export HELIX_PERF_SCRATCH="$BATS_TEST_TMPDIR/scratch"
    unset HELIX_PERF_PASSWORD HELIX_PERF_INSTALL HELIX_PERF_CTL_SOCK
    # Runs the command ssh was given (its last argument) locally, on ssh's stdin.
    mock_command_script ssh 'for arg; do last=$arg; done
printf "%s\n" "$last" >> "$BATS_TEST_TMPDIR/ssh-commands"
exec sh -c "$last"'
}

perf_env() {
    # shellcheck source=/dev/null
    . "$PERF/perf_env.sh"
}

body() {
    printf '%s\n' "$@" > "$BATS_TEST_TMPDIR/body.sh"
    echo "$BATS_TEST_TMPDIR/body.sh"
}

# Runs device_lib.sh then the given lines under POSIX sh, as a BusyBox board would.
lib_sh() {
    { cat "$LIB"; printf '%s\n' "$@"; } | sh
}

@test "perf_run_remote runs the script under bash with its values and the helpers defined" {
    perf_env
    script=$(body 'echo "extra=[$ENV_EXTRA] install=[$INSTALL]"' 'type gate_raw > /dev/null && echo helpers')
    run perf_run_remote "$script" "ENV_EXTRA=A=1 B='two words'"
    [ "$status" -eq 0 ]
    [ "${lines[0]}" = "extra=[A=1 B='two words'] install=[/home/pi/helixscreen]" ]
    [ "${lines[1]}" = "helpers" ]
    [ "$(cat "$BATS_TEST_TMPDIR/ssh-commands")" = "bash -s" ]
}

@test "sudo_ feeds the password on stdin and never on the command line" {
    mock_command_script sudo 'echo "args=$*"; echo "stdin=$(cat)"'
    run lib_sh 'PW=s3cret' 'sudo_ true'
    [ "$status" -eq 0 ]
    [ "${lines[0]}" = "args=-S -p  true" ]
    [ "${lines[1]}" = "stdin=s3cret" ]
    run lib_sh 'PW=' 'sudo_ true'
    [ "${lines[0]}" = "args=-n true" ]
}

# Every stable name in the kScreensavers table, read independently of perf_env.sh: inside the
# table the only all-lowercase string literals are the names (labels are capitalised).
registry_names() {
    awk '/kScreensavers\[\] = \{/ {inside = 1; next} inside && /^\};/ {exit} inside' \
        "${1:-$ROOT/include/screensaver_registry.h}" | grep -oE '"[a-z0-9_]+"' | tr -d '"'
}

@test "perf_saver_name accepts every name the registry defines, and nothing else" {
    perf_env
    names=$(registry_names)
    rows=$(awk '/kScreensavers\[\] = \{/ {inside = 1; next} inside && /^\};/ {exit} inside' \
        "$ROOT/include/screensaver_registry.h" | grep -c 'ScreensaverType::')
    [ "$(echo "$names" | wc -l)" -eq "$rows" ] || fail "registry_names found $(echo "$names" | wc -l) of $rows rows"
    contains fireflies "$names" || return 1
    for name in $names; do
        run perf_saver_name "$name"
        [ "$status" -eq 0 ] && [ "$output" = "$name" ] || fail "rejected registry name '$name': $output"
    done
    [ "$(perf_saver_names | sort)" = "$(echo "$names" | sort)" ] || fail "perf_saver_names: $(perf_saver_names)"
    run perf_saver_name toaster
    [ "$status" -ne 0 ]
    contains "unknown workload 'toaster'" "$output"
}
