#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A K1 that loses SSH has to leave a record of when it went missing: the
# install log says whether dropbear was up at each step of an install, and
# hooks-k1.sh appends a timestamped line to a log under /usr/data at every
# launch and stop. Both read dropbear's pids and whether port 22 listens.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"

setup() {
    load helpers

    export MOCK_ROOT="$BATS_TEST_TMPDIR/root"
    mkdir -p "$MOCK_ROOT/usr/data" "$MOCK_ROOT/etc/init.d" "$MOCK_ROOT/usr/sbin"
    export DROPBEAR_FLAG="$BATS_TEST_TMPDIR/dropbear.running"

    # dropbear is "running" while the flag file exists; port 22 listens with it.
    mock_command_script pidof '[ "$1" = dropbear ] && [ -f "$DROPBEAR_FLAG" ] && { echo 4242; exit 0; }; exit 1'
    mock_command_script netstat '[ -f "$DROPBEAR_FLAG" ] && echo "tcp 0 0 0.0.0.0:22 0.0.0.0:* LISTEN"; exit 0'

    HOOK="$BATS_TEST_TMPDIR/hooks-k1.sh"
    sed -e "s|/usr/data/|$MOCK_ROOT/usr/data/|g" \
        -e "s|/etc/init.d/|$MOCK_ROOT/etc/init.d/|g" \
        -e "s|/usr/sbin/dropbear|$MOCK_ROOT/usr/sbin/dropbear|g" \
        -e "s|/usr/bin/dropbear|$MOCK_ROOT/usr/bin/dropbear|g" \
        -e "s| /sbin/dropbear| $MOCK_ROOT/sbin/dropbear|g" \
        "$WORKTREE_ROOT/assets/config/platform/hooks-k1.sh" > "$HOOK"
    SSH_LOG="$MOCK_ROOT/usr/data/helixscreen-state/logs/helixscreen-ssh.log"
}

# An init script whose start brings dropbear up.
write_dropbear_init() {
    printf '#!/bin/sh\n[ "$1" = start ] && touch "%s"\nexit 0\n' "$DROPBEAR_FLAG" \
        > "$MOCK_ROOT/etc/init.d/S50dropbear"
    chmod +x "$MOCK_ROOT/etc/init.d/S50dropbear"
}

run_hook() { # function
    run sh -c '. "$1"; "$2"' _ "$HOOK" "$1"
}

# Columns: what the printer has, the hook entry point, then what each line of the
# log ends with, one per field.
@test "k1 ssh log: each launch and stop records SSH state, and how it came back" {
    local has fn first second
    while IFS='|' read -r has fn first second; do
        rm -f "$SSH_LOG" "$DROPBEAR_FLAG" "$MOCK_ROOT/etc/init.d/S50dropbear"
        case "$has" in
            up) touch "$DROPBEAR_FLAG" ;;
            init) write_dropbear_init ;;
        esac
        run_hook "$fn"
        [ "$status" -eq 0 ] || fail "$has $fn: $status $output"
        run cat "$SSH_LOG"
        [[ "${lines[0]}" =~ ^[0-9]{4}-[0-9]{2}-[0-9]{2}\ [0-9:]{8}\  ]] && [[ "${lines[0]}" == *"$first" ]] &&
            [[ "${lines[1]:-}" == *"${second//ROOT/$MOCK_ROOT}" ]] && { [ -n "$second" ] || [ "${#lines[@]}" -eq 1 ]; } ||
            fail "$has $fn: $output"
    done <<'EOF'
up|_ensure_ssh_running|launch: dropbear=4242 port22=yes|
init|_ensure_ssh_running|launch: dropbear=none port22=no|launch: started via ROOT/etc/init.d/S50dropbear: dropbear=4242 port22=yes
nothing|_ensure_ssh_running|launch: dropbear=none port22=no|launch: no dropbear binary found, SSH stays down
up|platform_post_stop|stop: dropbear=4242 port22=yes|
EOF
}

@test "k1 ssh log: goes to Moonraker's logs folder when printer_data has one" {
    mkdir -p "$MOCK_ROOT/usr/data/printer_data/logs"
    run_hook platform_post_stop
    [ ! -e "$SSH_LOG" ]
    run cat "$MOCK_ROOT/usr/data/printer_data/logs/helixscreen-ssh.log"
    [[ "${lines[0]}" == *"stop: dropbear=none port22=no" ]] || fail "$output"
}

@test "k1 ssh log: an oversized log keeps its newest half and the new line" {
    mkdir -p "$(dirname "$SSH_LOG")"
    { i=0; while [ $i -lt 2000 ]; do echo "old line $i padding padding padding"; i=$((i+1)); done; } > "$SSH_LOG"
    [ "$(wc -c < "$SSH_LOG")" -gt 65536 ]
    run_hook platform_post_stop
    [ "$(wc -c < "$SSH_LOG")" -le 65536 ]
    run tail -n 2 "$SSH_LOG"
    [[ "${lines[0]}" == "old line 1999 padding padding padding" ]] || fail "$output"
    [[ "${lines[1]}" == *"stop: dropbear=none port22=no" ]] || fail "$output"
}

@test "k1 ssh log: the installer writes SSH state into the install log" {
    unset _HELIX_COMMON_SOURCED _HELIX_COMPETING_UIS_SOURCED
    . "$WORKTREE_ROOT/scripts/lib/installer/common.sh"
    . "$WORKTREE_ROOT/scripts/lib/installer/competing_uis.sh"
    INSTALL_LOG="$BATS_TEST_TMPDIR/install.log"
    : > "$INSTALL_LOG"
    log_k1_ssh_state "install start"
    touch "$DROPBEAR_FLAG"
    log_k1_ssh_state "after ensure"
    run cat "$INSTALL_LOG"
    [[ "${lines[0]}" == *"INFO SSH state (install start): dropbear=none port22=no" ]] || fail "$output"
    [[ "${lines[1]}" == *"INFO SSH state (after ensure): dropbear=4242 port22=yes" ]] || fail "$output"
}
