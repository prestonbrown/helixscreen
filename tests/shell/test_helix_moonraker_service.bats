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

# A pkcheck as polkit >= 0.113 runs it for a caller that is not root: any
# --detail is refused (exit 127, polkit's "Only trusted callers" error); a
# plain question gets @1 (0 allowed, 1 refused). Every call is logged.
fake_pkcheck() {
    {
        echo '#!/bin/sh'
        echo 'echo "pkcheck $*" >> "$CALLS"'
        echo 'case " $* " in *" --detail "*) echo "Only trusted callers (e.g. uid 0 or an action owner) can use CheckAuthorization() and pass details" >&2; exit 127 ;; esac'
        echo "exit $1"
    } > "$HELIX_PKCHECK"
    chmod +x "$HELIX_PKCHECK"
}

# The rule ensure-polkit-rule.sh writes, for user @1.
polkit_rule_for() {
    printf 'polkit.addRule(function(action, subject) {\n    if (subject.user === "%s") {}\n});\n' "$1" \
        > "$HELIX_POLKIT_RULE"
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

# Columns: what the hook names, whether systemd runs, whether it has the unit.
@test "no known way: nothing is run" {
    local hook systemd unit says verb
    while IFS='|' read -r hook systemd unit says; do
        : > "$HELIX_HOOKS_FILE"
        rm -rf "$HELIX_SYSTEMD_RUN_DIR"
        [ -z "$hook" ] || hook_naming "$BATS_TEST_TMPDIR/absent"
        [ -z "$systemd" ] || mkdir -p "$HELIX_SYSTEMD_RUN_DIR"
        fake_systemctl "$unit"
        for verb in check restart; do
            run sh "$SCRIPT" "$verb"
            [ "$status" -eq 3 ] && [ ! -s "$CALLS" ] && [[ "$output" == *"$says"* ]] ||
                fail "hook=$hook systemd=$systemd unit=$unit $verb: $status $output"
        done
    done <<'EOF'
absent|systemd|unit|no Moonraker init script at
|systemd||
||unit|no known way
EOF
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

@test "systemd as a user: our rule for this user, else polkit's broad manage-units grant" {
    mkdir -p "$HELIX_SYSTEMD_RUN_DIR"
    fake_systemctl unit
    export HELIX_EUID=1000 HELIX_USER_NAME=pi

    # Our rule names this user: yes, whatever pkcheck would say
    fake_pkcheck 1
    polkit_rule_for pi
    run sh "$SCRIPT" check
    [ "$status" -eq 0 ]

    # A rule left from another service user is no grant
    polkit_rule_for olduser
    run sh "$SCRIPT" restart
    [ "$status" -eq 3 ]
    contains "polkit does not let" "$output"
    [ -z "$(grep '^systemctl' "$CALLS")" ]

    # No rule: pkcheck, asked without the details polkit refuses from a user
    rm -f "$HELIX_POLKIT_RULE"
    fake_pkcheck 0
    : > "$CALLS"
    run sh "$SCRIPT" check
    [ "$status" -eq 0 ]
    grep -q '^pkcheck --action-id org.freedesktop.systemd1.manage-units --process [0-9]*$' "$CALLS"

    rm -f "$HELIX_PKCHECK"
    run sh "$SCRIPT" check
    [ "$status" -eq 3 ]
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
