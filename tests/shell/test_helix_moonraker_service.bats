#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/helix-moonraker-service.sh, which helix-screen runs to restart a
# Moonraker that died on this host. The hook file, the systemd marker,
# systemctl, pkcheck, the polkit rule and the user id are temp files and fakes;
# an "init script" is a fake that logs its arguments. The cases: a hook naming
# an init script (present, missing, run by a non-root user), a systemd host
# with and without moonraker.service, as root and as a user polkit allows or
# refuses, neither, a bad verb, and the init script each shipped hook names.

setup() {
    load helpers
    SCRIPT="$BATS_TEST_DIRNAME/../../scripts/helix-moonraker-service.sh"
    HOOKS_DIR="$BATS_TEST_DIRNAME/../../assets/config/platform"

    CALLS="$BATS_TEST_TMPDIR/calls.log"
    : > "$CALLS"
    export CALLS

    export HELIX_HOOKS_FILE="$BATS_TEST_TMPDIR/hooks.sh"
    export HELIX_SYSTEMD_RUN_DIR="$BATS_TEST_TMPDIR/run-systemd"
    export HELIX_SYSTEMCTL="$BATS_TEST_TMPDIR/systemctl"
    export HELIX_PKCHECK="$BATS_TEST_TMPDIR/pkcheck"
    export HELIX_POLKIT_RULE="$BATS_TEST_TMPDIR/49-helixscreen-moonraker.rules"
    export HELIX_EUID=0

    INIT="$BATS_TEST_TMPDIR/S61moonraker"
    printf '#!/bin/sh\necho "init $*" >> "$CALLS"\n' > "$INIT"
    chmod +x "$INIT"
}

# A systemctl that knows moonraker.service when $1 is "unit" (`cat` succeeds),
# and logs every other call.
fake_systemctl() {
    local cat_rc=1
    [ "${1:-}" = unit ] && cat_rc=0
    printf '#!/bin/sh\ncase "$1" in cat) exit %s ;; esac\necho "systemctl $*" >> "$CALLS"\n' \
        "$cat_rc" > "$HELIX_SYSTEMCTL"
    chmod +x "$HELIX_SYSTEMCTL"
}

# A pkcheck that answers @1 (0 allowed, 1 refused) and logs its arguments.
fake_pkcheck() {
    printf '#!/bin/sh\necho "pkcheck $*" >> "$CALLS"\nexit %s\n' "$1" > "$HELIX_PKCHECK"
    chmod +x "$HELIX_PKCHECK"
}

hook_naming() {
    printf 'platform_moonraker_init_script() {\n    echo %s\n}\n' "$1" > "$HELIX_HOOKS_FILE"
}

@test "a hook's init script: check passes and restart runs it with restart" {
    hook_naming "$INIT"
    run sh "$SCRIPT" check
    [ "$status" -eq 0 ]
    [ ! -s "$CALLS" ]

    run sh "$SCRIPT" restart
    [ "$status" -eq 0 ]
    [ "$(cat "$CALLS")" = "init restart" ]
}

@test "a hook's init script that is not there: no known way, nothing run" {
    hook_naming "$BATS_TEST_TMPDIR/absent"
    mkdir -p "$HELIX_SYSTEMD_RUN_DIR"
    fake_systemctl unit
    run sh "$SCRIPT" restart
    [ "$status" -eq 3 ]
    [ ! -s "$CALLS" ]
}

@test "systemd with moonraker.service: restart goes through systemctl, non-interactive" {
    : > "$HELIX_HOOKS_FILE"
    mkdir -p "$HELIX_SYSTEMD_RUN_DIR"
    fake_systemctl unit
    run sh "$SCRIPT" check
    [ "$status" -eq 0 ]

    : > "$CALLS"
    run sh "$SCRIPT" restart
    [ "$status" -eq 0 ]
    [ "$(cat "$CALLS")" = "systemctl --no-ask-password restart moonraker.service" ]
}

@test "an init script run by a user who is not root: no known way, nothing run" {
    hook_naming "$INIT"
    export HELIX_EUID=1000
    run sh "$SCRIPT" check
    [ "$status" -eq 3 ]
    contains "needs root" "$output"
    run sh "$SCRIPT" restart
    [ "$status" -eq 3 ]
    [ ! -s "$CALLS" ]
}

@test "systemd as a user: polkit's answer decides, through pkcheck or else the rule file" {
    mkdir -p "$HELIX_SYSTEMD_RUN_DIR"
    fake_systemctl unit
    export HELIX_EUID=1000

    fake_pkcheck 0
    run sh "$SCRIPT" check
    [ "$status" -eq 0 ]
    contains "--detail unit moonraker.service --detail verb restart" "$(cat "$CALLS")"

    fake_pkcheck 1
    : > "$HELIX_POLKIT_RULE" # pkcheck, where it exists, outranks the file
    run sh "$SCRIPT" restart
    [ "$status" -eq 3 ]
    contains "polkit does not let" "$output"
    [ -z "$(grep '^systemctl' "$CALLS")" ]

    rm -f "$HELIX_PKCHECK"
    run sh "$SCRIPT" check
    [ "$status" -eq 0 ]
    rm -f "$HELIX_POLKIT_RULE"
    run sh "$SCRIPT" check
    [ "$status" -eq 3 ]
}

@test "systemd without a moonraker.service unit: no known way" {
    mkdir -p "$HELIX_SYSTEMD_RUN_DIR"
    fake_systemctl
    run sh "$SCRIPT" restart
    [ "$status" -eq 3 ]
    [ ! -s "$CALLS" ]
}

@test "no hook and no systemd: no known way" {
    fake_systemctl unit
    run sh "$SCRIPT" check
    [ "$status" -eq 3 ]
    contains "no known way" "$output"
}

@test "any other verb is refused" {
    hook_naming "$INIT"
    run sh "$SCRIPT" stop
    [ "$status" -eq 2 ]
    [ ! -s "$CALLS" ]
}

@test "each shipped platform hook names its Moonraker init script, or none" {
    local f key got want
    for f in "$HOOKS_DIR"/hooks-*.sh; do
        key=$(basename "$f" .sh)
        key=${key#hooks-}
        got=$(sh -c '. "$1" >/dev/null 2>&1
            if command -v platform_moonraker_init_script >/dev/null 2>&1; then
                platform_moonraker_init_script
            else
                echo none
            fi' sh "$f")
        case "$key" in
            snapmaker-u1) want=/etc/init.d/S61moonraker ;;
            k1) want=/etc/init.d/S56moonraker_service ;;
            k2 | cc1) want=/etc/init.d/moonraker ;;
            *) want=none ;;
        esac
        [ "$got" = "$want" ] || fail "hooks-$key.sh: got '$got', want '$want'"
    done
}
