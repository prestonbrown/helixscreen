#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Tests for helixscreen.init (SysV init script).

INIT_SCRIPT="config/helixscreen.init"

setup() {
    load helpers
}

# Pid file directory

# The whole script, run as `start` from a sandboxed install dir. /var/run is
# rewritten to $1; PATH hardening is dropped so the pidof mock resolves.
_run_init_start() { # run dir
    local T="$BATS_TEST_TMPDIR/inst"
    mkdir -p "$T/bin" "$T/config"
    printf '#!/bin/sh\necho "$HOME" > "%s/daemon_home"\nexec sleep 30\n' "$BATS_TEST_TMPDIR" \
        > "$T/bin/helix-screen"
    chmod +x "$T/bin/helix-screen"
    sed -e "s|/var/lib/helixscreen|${INIT_STATE_DIR:-$BATS_TEST_TMPDIR/var-lib}|g" -e "s|/var/run|$1|g" -e 's|/usr/sbin:/usr/bin:/sbin:/bin:||' \
        "$INIT_SCRIPT" > "$T/config/helixscreen.init"
    mock_command_script "pidof" 'exit 1'
    HOME="${INIT_HOME-$BATS_TEST_TMPDIR/home}" TMPDIR="$BATS_TEST_TMPDIR/tmp" \
        run sh "$T/config/helixscreen.init" start
}

_kill_started() {
    local f
    for f in "$@"; do
        [ -f "$f" ] && kill "$(cat "$f")" 2>/dev/null
    done
    return 0
}

@test "init start creates a missing pid directory and reports the start" {
    local rd="$BATS_TEST_TMPDIR/chroot/var/run"
    _run_init_start "$rd"
    _kill_started "$rd/helixscreen.pid"

    [ "$status" -eq 0 ] || fail "start failed: $output"
    lacks "Failed to start" "$output"
    [ -s "$rd/helixscreen.pid" ] || fail "no pid file in the created directory"
}

@test "init start keeps its pid file in TMPDIR when the run dir is a dangling link" {
    local rd="$BATS_TEST_TMPDIR/chroot/var/run"
    mkdir -p "$BATS_TEST_TMPDIR/chroot/var" "$BATS_TEST_TMPDIR/tmp"
    ln -s ../run "$rd"
    _run_init_start "$rd"
    _kill_started "$BATS_TEST_TMPDIR/tmp/helixscreen.pid"

    [ "$status" -eq 0 ] || fail "start failed: $output"
    lacks "Failed to start" "$output"
    [ -s "$BATS_TEST_TMPDIR/tmp/helixscreen.pid" ] || fail "no pid file in TMPDIR"
}

# HOME is where the config backup lives; BusyBox init may not set it.
@test "init start hands the daemon a HOME and makes a config backup dir" {
    local rd="$BATS_TEST_TMPDIR/var/run" home want _
    : > "$BATS_TEST_TMPDIR/blocked"
    while IFS='|' read -r home want; do
        rm -f "$BATS_TEST_TMPDIR/daemon_home"
        INIT_HOME="$home" _run_init_start "$rd"
        for _ in 1 2 3 4 5 6 7 8 9 10; do [ -s "$BATS_TEST_TMPDIR/daemon_home" ] && break; sleep 0.1; done
        _kill_started "$rd/helixscreen.pid"
        [ "$status" -eq 0 ] && [ "$(cat "$BATS_TEST_TMPDIR/daemon_home")" = "$want" ] ||
            fail "HOME='$home': $output"
        [ -d "$BATS_TEST_TMPDIR/var-lib" ] || fail "HOME='$home': no state directory"
    done <<EOF
|/root
$BATS_TEST_TMPDIR/home|$BATS_TEST_TMPDIR/home
EOF
    # A state directory that cannot be made falls back to one under HOME.
    INIT_STATE_DIR="$BATS_TEST_TMPDIR/blocked/lib" _run_init_start "$rd"
    _kill_started "$rd/helixscreen.pid"
    [ "$status" -eq 0 ] && [ -d "$BATS_TEST_TMPDIR/home/.helixscreen" ] || fail "no fallback dir: $output"
}

# Launcher log location

# Runs `start` with the install at $S/usr/data/helixscreen, /var/log absent
# (the K1's tmpfs case) and /usr/data remapped under $S. The launcher stand-in
# answers --print-env, then writes one line and stays up, like the supervisor.
_run_init_start_k1() { # sandbox-root
    local S="$1" T="$1/usr/data/helixscreen"
    mkdir -p "$T/bin" "$T/config" "$S/run"
    printf '#!/bin/sh\n[ "$1" = --print-env ] && exit 0\necho launcher-alive\nexec sleep 3\n' > "$T/bin/helix-launcher.sh"
    printf '#!/bin/sh\nexec sleep 30\n' > "$T/bin/helix-screen"
    chmod +x "$T/bin/helix-launcher.sh" "$T/bin/helix-screen"
    sed -e "s|DAEMON_DIR=\"/opt/helixscreen\"|DAEMON_DIR=\"$T\"|" \
        -e "s|/var/run|$S/run|g" -e "s|/var/log|$S/nolog|g" \
        -e "s|/usr/data/|$S/usr/data/|g" \
        -e 's|/usr/sbin:/usr/bin:/sbin:/bin:||' \
        "$INIT_SCRIPT" > "$T/config/helixscreen.init"
    mock_command_script "pidof" 'exit 1'
    HOME="$S/home" TMPDIR="$S/tmp" run sh "$T/config/helixscreen.init" start
    _kill_started "$S/run/helixscreen.pid"
}

@test "launcher log goes to the state root, else beside the install, and outlives an update's tree swap" {
    local S log _
    for S in "$BATS_TEST_TMPDIR/state" "$BATS_TEST_TMPDIR/nostate"; do
        log="$S/usr/data/.helixscreen/logs/launcher.log"
        if [ "${S##*/}" = state ]; then
            mkdir -p "$S/usr/data/helixscreen-state"
            log="$S/usr/data/helixscreen-state/logs/launcher.log"
        fi
        _run_init_start_k1 "$S"
        [ "$status" -eq 0 ] || fail "$S: start failed: $output"
        for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q launcher-alive "$log" 2>/dev/null && break; sleep 0.2; done

        # The update swap: the tree moves to .old, which is then deleted.
        mv "$S/usr/data/helixscreen" "$S/usr/data/helixscreen.old"
        rm -rf "$S/usr/data/helixscreen.old"
        grep -q launcher-alive "$log" || fail "launcher output not in $log after the swap"
    done
}

# Without pidof (Z-Mod's chroot ships none)

# The script with no pidof to call: the mock answers as the shell does for a
# missing command. Processes are found through a fake /proc whose entries name
# sleeps this test started, so nothing outside the test can match.
# $2 "absent": the copy names a pidof that cannot exist, since the suite's
# sandbox keeps a pidof on PATH; otherwise the mock answers 127, as the shell
# does for a command it cannot find.
_init_without_pidof() { # sandbox-root [absent]
    local S="$1" T="$1/inst"
    mkdir -p "$T/bin" "$T/config" "$S/run" "$S/proc"
    printf '#!/bin/sh\nexit 0\n' > "$T/bin/helix-screen"
    chmod +x "$T/bin/helix-screen"
    sed -e "s|/var/run|$S/run|g" -e 's|/usr/sbin:/usr/bin:/sbin:/bin:||' \
        "$INIT_SCRIPT" > "$T/config/helixscreen.init"
    if [ "${2:-}" = absent ]; then
        sed -i 's/command -v pidof/command -v pidof_absent_in_this_test/' "$T/config/helixscreen.init"
        mock_command_script "pidof" 'echo pidof-called >&2; exit 1'
    else
        mock_command_script "pidof" 'exit 127'
    fi
}

_fake_proc() { # sandbox-root pid name
    mkdir -p "$1/proc/$2"
    echo "$3" > "$1/proc/$2/comm"
}

# A signalled child of this shell stays a zombie until reaped, and kill -0
# still succeeds on a zombie, so liveness is read from the process state.
_running() { # pid
    local state
    state=$(awk '{print $3}' "/proc/$1/stat" 2>/dev/null) || return 1
    [ -n "$state" ] && [ "$state" != Z ]
}

_stop_without_pidof() { # mode
    local S="$BATS_TEST_TMPDIR/s" wd app decoy
    _init_without_pidof "$S" "$1"
    sleep 300 & wd=$!
    sleep 300 & app=$!
    sleep 300 & decoy=$!
    _fake_proc "$S" "$wd" helix-watchdog
    _fake_proc "$S" "$app" helix-screen
    _fake_proc "$S" "$decoy" helix-screen-x

    HOME="$S/home" HELIX_PROC_ROOT="$S/proc" run sh "$S/inst/config/helixscreen.init" stop
    local wd_alive=0 app_alive=0 decoy_alive=0
    _running "$wd" && wd_alive=1
    _running "$app" && app_alive=1
    _running "$decoy" && decoy_alive=1
    kill "$wd" "$app" "$decoy" 2>/dev/null || true

    [ "$status" -eq 0 ] || fail "stop failed: $output"
    [ "$wd_alive" -eq 0 ] || fail "helix-watchdog still running after stop"
    [ "$app_alive" -eq 0 ] || fail "helix-screen still running after stop"
    [ "$decoy_alive" -eq 1 ] || fail "stop ended a process whose name only starts with helix-screen"
    lacks "pidof-called" "$output"
}

@test "init stop with no pidof on PATH at all ends the watchdog and app it finds in /proc" {
    _stop_without_pidof absent
}

@test "init status without pidof reports an app it finds in /proc" {
    local S="$BATS_TEST_TMPDIR/s" app
    _init_without_pidof "$S"
    sleep 300 & app=$!
    _fake_proc "$S" "$app" helix-screen

    HOME="$S/home" HELIX_PROC_ROOT="$S/proc" run sh "$S/inst/config/helixscreen.init" status
    kill "$app" 2>/dev/null || true

    [ "$status" -eq 0 ] || fail "status said not running: $output"
}

# PATH

# The init's PATH line, evaluated with the given inherited PATH.
_init_path() { # inherited PATH
    local line
    line=$(grep '^export PATH=' "$INIT_SCRIPT")
    env -i PATH="$1" /bin/sh -c "$line; printf '%s' \"\$PATH\""
}

# /opt/bin holds Entware tools a boot environment omits; a shim there or in an
# inherited directory never wins over a system one.
@test "init PATH puts the system directories ahead of inherited ones and adds /opt/bin" {
    local inherited p
    for inherited in "/usr/sbin:/usr/bin:/sbin:/bin" "/mnt/UDISK/bin:/usr/bin"; do
        p=$(_init_path "$inherited")
        [[ "$p" == /usr/sbin:/usr/bin:/sbin:/bin:* && ":$p:" == *:/opt/bin:* ]] || fail "from $inherited: $p"
        [[ ":$p:" == *":${inherited%%:*}:"* ]] || fail "dropped ${inherited%%:*}: $p"
    done
}

# Service placement (prestonbrown/helixscreen#2326)

# A placement made by platform_place_service is inherited like a cgroup only if
# it happens in the init script's own shell before anything forks. The hook
# exports a marker as its stand-in; the pre-start hook and the launcher record
# whether they inherited it.
@test "init start places the service before pre-start and the launcher fork" {
    local S="$BATS_TEST_TMPDIR/place" T="$BATS_TEST_TMPDIR/place/inst"
    local rec="$S/record"
    mkdir -p "$T/bin" "$T/config" "$T/platform" "$S/run"
    printf '#!/bin/sh\ncase "$1" in --*) exit 0 ;; esac\necho "launcher placed=${PLACED:-no}" >> "%s"\nexec sleep 3\n' "$rec" > "$T/bin/helix-launcher.sh"
    printf '#!/bin/sh\nexec sleep 30\n' > "$T/bin/helix-screen"
    chmod +x "$T/bin/helix-launcher.sh" "$T/bin/helix-screen"
    cat > "$T/platform/hooks.sh" <<HOOKS
platform_place_service() { echo place >> "$rec"; export PLACED=yes; }
platform_pre_start() { echo "pre_start placed=\${PLACED:-no}" >> "$rec"; }
HOOKS
    sed -e "s|DAEMON_DIR=\"/opt/helixscreen\"|DAEMON_DIR=\"$T\"|" \
        -e "s|/var/run|$S/run|g" -e "s|/var/log|$S/log|g" \
        -e 's|/usr/sbin:/usr/bin:/sbin:/bin:||' \
        "$INIT_SCRIPT" > "$T/config/helixscreen.init"
    mock_command_script "pidof" 'exit 1'
    HOME="$S/home" TMPDIR="$S/tmp" run sh "$T/config/helixscreen.init" start
    local _
    for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q '^launcher' "$rec" 2>/dev/null && break; sleep 0.2; done
    _kill_started "$S/run/helixscreen.pid"

    [ "$status" -eq 0 ] || fail "start failed: $output"
    [ "$(cat "$rec")" = "place
pre_start placed=yes
launcher placed=yes" ] || fail "order: $(cat "$rec")"
}

# Start and stop latency

# The shipped script in a sandbox, with a stand-in daemon and a sleep that logs
# each call to $BATS_TEST_TMPDIR/slept. On the Centauri Carbon a Klipper shell
# command with a 5 s budget restarts the UI through this script (GUI_START).
_timed_init() { # start|stop
    local T="$BATS_TEST_TMPDIR/inst" rd="$BATS_TEST_TMPDIR/run"
    mkdir -p "$T/bin" "$T/config" "$rd"
    printf '#!/bin/sh\nexec /bin/sleep 30\n' > "$T/bin/helix-screen"
    chmod +x "$T/bin/helix-screen"
    sed -e "s|/var/run|$rd|g" -e 's|/usr/sbin:/usr/bin:/sbin:/bin:||' \
        "$INIT_SCRIPT" > "$T/config/helixscreen.init"
    mock_command_script "sleep" "echo \"\$1\" >> '$BATS_TEST_TMPDIR/slept'; exec /bin/sleep 0.2"
    : > "$BATS_TEST_TMPDIR/slept"
    HOME="$BATS_TEST_TMPDIR/home" run sh "$T/config/helixscreen.init" "$1"
}

_sleeps() { wc -l < "$BATS_TEST_TMPDIR/slept" | tr -d ' '; }

@test "init start: no fixed sleep, lets a dying daemon exit, and never doubles a live one" {
    # probes: how many times pidof still answers for helix-screen.
    local probes want waits n="$BATS_TEST_TMPDIR/probes"
    while read -r probes waits want; do
        echo 0 > "$n"
        mock_command_script "pidof" "[ \"\$1\" = helix-screen ] || exit 1
c=\$((\$(cat '$n') + 1)); echo \$c > '$n'; [ \$c -le $probes ] && echo 999"
        _timed_init start
        [ -f "$BATS_TEST_TMPDIR/run/helixscreen.pid" ] &&
            kill "$(cat "$BATS_TEST_TMPDIR/run/helixscreen.pid")" 2>/dev/null
        rm -f "$BATS_TEST_TMPDIR/run/helixscreen.pid"
        [ "$status" -eq 0 ] || fail "$probes probes: $output"
        contains "$want" "$output"
        [ "$(_sleeps)" = "$waits" ] || fail "$probes probes: $(_sleeps) sleeps, want $waits"
    done <<'EOF'
0 0 helixscreen started
2 1 helixscreen started
99 3 already running
EOF
}

@test "init stop: signals the watchdog first, so a launcher blocked on it exits at once" {
    # A shell runs no TERM trap while a foreground child lives, so signalling
    # the launcher alone would cost the whole 5 s wait and end in SIGKILL.
    local wd="$BATS_TEST_TMPDIR/wd" rd="$BATS_TEST_TMPDIR/run" launcher
    mkdir -p "$rd"
    printf 'trap "exit 0" TERM\nsh -c "echo \\$\\$ > %s; exec /bin/sleep 30"\n' "$wd" > "$BATS_TEST_TMPDIR/launcher"
    (sh "$BATS_TEST_TMPDIR/launcher" >/dev/null 2>&1 3>&- & echo $! > "$rd/helixscreen.pid")
    while [ ! -s "$wd" ]; do /bin/sleep 0.05; done
    mock_command_script "pidof" "[ \"\$1\" = helix-watchdog ] && kill -0 \$(cat '$wd') 2>/dev/null && cat '$wd'"
    launcher=$(cat "$rd/helixscreen.pid")

    _timed_init stop

    [ "$status" -eq 0 ] || fail "$output"
    ! kill -0 "$launcher" 2>/dev/null || { kill -9 "$launcher" "$(cat "$wd")"; fail "launcher survived"; }
    # One sleep in the launcher wait at most, plus the sweep's own.
    [ "$(_sleeps)" -le 2 ] || fail "stop slept $(_sleeps) times"
}

@test "cc1 hook: settles only when a competing UI was killed" {
    local fn="$BATS_TEST_TMPDIR/fn.sh"
    sed -n '/^platform_stop_competing_uis() {/,/^}/p' assets/config/platform/hooks-cc1.sh > "$fn"
    [ -s "$fn" ]
    local running want
    while read -r running want; do
        run sh -c 'RUNNING="$2"
            pidof() { [ "$1" = "$RUNNING" ] && echo 4242; }
            killall() { echo "KILLED $1"; }; ps() { :; }; sleep() { echo "SLEPT $1"; }
            . "$1"; platform_stop_competing_uis' _ "$fn" "$running"
        [ "$status" -eq 0 ] && [ "$(echo $output)" = "${want//_/ }" ] ||
            fail "$running running: [$output], want [$want]"
    done <<'EOF'
nothing
guppyscreen KILLED_guppyscreen_SLEPT_1
EOF
}
