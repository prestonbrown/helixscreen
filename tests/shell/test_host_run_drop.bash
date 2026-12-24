# SPDX-License-Identifier: GPL-3.0-or-later
#
# What the test-host-run.sh suites share: their setup, their waits, and an ssh
# stand-in that can lose its link.
#
# install_drop_ssh replaces ssh with one that runs its command here and relays
# the output, and drops every connection open when MOCK_SSH_DROP appears: the
# output is cut and ssh exits 255. Connections made after the drop stay up. A
# detached job is no child of the connection and keeps running.
#
# The remote command's stderr is relayed with its stdout, so nothing it leaves
# running holds this ssh's own stderr open past the drop.
#
# The remote command is killed at the drop, as sshd's closing pipes end a shell
# blocked on its stdin.
#
# MOCK_SSH_DROP_AFTER names a string: the first connection to relay it creates
# MOCK_SSH_DROP, so the link drops while the job printing it is mid-run, with
# no race against the job. Every connection opened after the drop touches
# MOCK_SSH_RECONNECTED, so a job can hold its end until the run has reconnected.

# A named test host with everything under $BATS_TEST_TMPDIR, no jobpool and no
# ZFS on it, and ssh and sudo that run their command here. ssh goes through a
# shell, the way sshd hands the command to the remote login shell.
test_host_run_env() {
    # A land-gate running these files marks its own test-host runs as a gate's;
    # each case decides that for itself.
    unset HELIX_TEST_GATE HELIX_TEST_GATE_PRIORITY
    export HELIX_TEST_HOST=testhost.invalid
    export TMPDIR="$BATS_TEST_TMPDIR"
    export MOCK_DOCKER_LOG="$BATS_TEST_TMPDIR/docker.log"
    export HELIX_TEST_WATCHDOG_POLL_SECS=0.2
    export HELIX_TEST_PING_SECS=0.1
    export HELIX_TEST_JOBPOOL="$BATS_TEST_TMPDIR/no-jobpool"
    export HELIX_TEST_ARC_PARAM="$BATS_TEST_TMPDIR/no-zfs/zfs_arc_max"
    export HELIX_TEST_ARC_SYS_FREE="$BATS_TEST_TMPDIR/no-zfs/zfs_arc_sys_free"
    export HELIX_TEST_ARC_MARK="$BATS_TEST_TMPDIR/arc-mark"
    mock_command_script ssh '
while [ $# -gt 0 ]; do
    case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac
done
shift
exec bash -c "$*"'
    mock_command_script sudo 'shift; exec "$@"'
}

wait_for_file() { # <path>
    local _
    for _ in $(seq 1 200); do [ -e "$1" ] && return 0; sleep 0.05; done
    return 1
}

wait_for_line() { # <substring> <file>
    local _
    for _ in $(seq 1 200); do grep -qF "$1" "$2" 2>/dev/null && return 0; sleep 0.05; done
    return 1
}

install_drop_ssh() {
    export MOCK_SSH_DROP="$BATS_TEST_TMPDIR/link-down" HELIX_TEST_RECONNECT_PAUSE_SECS=0
    export MOCK_SSH_RECONNECTED="$BATS_TEST_TMPDIR/link-back"
    cat > "$BATS_TEST_TMPDIR/ssh-drop" <<'SSH'
#!/usr/bin/env bash
while [ $# -gt 0 ]; do
    case "$1" in -o) shift 2 ;; -*) shift ;; *) break ;; esac
done
shift
case "$1" in bash) ;; *) exec bash -c "$*" ;; esac
pre=0; [ ! -e "$MOCK_SSH_DROP" ] || { pre=1; touch "$MOCK_SSH_RECONNECTED"; }
out=$(mktemp "$BATS_TEST_TMPDIR/ssh-out.XXXXXX")
bash -c "$*" <&0 > "$out" 2>&1 &
pid=$!
sent=0
flush() {
    local size
    size=$(( $(wc -c < "$out") ))
    if [ "$size" -gt "$sent" ]; then tail -c +$((sent + 1)) "$out" | head -c $((size - sent)); sent=$size; fi
}
while kill -0 "$pid" 2>/dev/null; do
    flush
    if [ -n "${MOCK_SSH_DROP_AFTER:-}" ] && grep -qF -- "$MOCK_SSH_DROP_AFTER" "$out"; then touch "$MOCK_SSH_DROP"; fi
    if [ "$pre" = 0 ] && [ -e "$MOCK_SSH_DROP" ]; then
        kill "$pid" 2>/dev/null
        exit 255
    fi
    sleep 0.05
done
wait "$pid"; rc=$?; flush; exit "$rc"
SSH
    chmod +x "$BATS_TEST_TMPDIR/ssh-drop"
    mock_command_script ssh 'exec "$BATS_TEST_TMPDIR/ssh-drop" "$@"'
}
