#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs the real helix-launcher.sh in a mock install: backend choice and probe,
# splash handoff, and the logging arguments the app is started with.

WORKTREE_ROOT="$(cd "$BATS_TEST_DIRNAME/../.." && pwd)"
LAUNCHER="$WORKTREE_ROOT/scripts/helix-launcher.sh"

setup() {
    load helpers

    # The launcher refuses to evaluate a group/world-writable env file; a host
    # umask of 0002 would otherwise land every fixture at 0664.
    umask 022

    # Mock system commands that helix-launcher.sh calls at startup.
    # Without these, the e2e tests hit the real systemctl/killall/setterm
    # on the dev machine (e.g. stopping display-sleep.service).
    mock_command_script "systemctl" 'exit 0'
    mock_command_script "killall" 'exit 0'
    mock_command_script "setterm" 'exit 0'

    # Create a mock install layout so the launcher can find binaries
    export MOCK_INSTALL="$BATS_TEST_TMPDIR/helixscreen"
    mkdir -p "$MOCK_INSTALL/bin"
    mkdir -p "$MOCK_INSTALL/config"

    # Create fake binaries that just exit
    printf '#!/bin/sh\nexit 0\n' > "$MOCK_INSTALL/bin/helix-screen"
    printf '#!/bin/sh\nexit 0\n' > "$MOCK_INSTALL/bin/helix-splash"
    chmod +x "$MOCK_INSTALL/bin/helix-screen" "$MOCK_INSTALL/bin/helix-splash"
    # No watchdog — launcher will run helix-screen directly

    install_recording_binary helix-screen

    # No DRM card unless a test adds one, so the launcher probes only when asked.
    export HELIX_DRI_DIR="$BATS_TEST_TMPDIR/dri"
    mkdir -p "$HELIX_DRI_DIR"

    # A bound fbcon, so a test reads whether the launcher unbound it.
    export HELIX_VTCONSOLE_DIR="$BATS_TEST_TMPDIR/vtconsole"
    mkdir -p "$HELIX_VTCONSOLE_DIR/vtcon1"
    echo 1 > "$HELIX_VTCONSOLE_DIR/vtcon1/bind"
}

# End-to-end: the display backend the chosen binary is started with

# A /dev/dri stand-in with a card node, so the launcher probes for rungs.
with_dri_card() {
    : > "$HELIX_DRI_DIR/card0"
}

# Replace $MOCK_INSTALL/bin/$1 with a mock that answers --probe-egl with
# ${MOCK_PROBE_RC:-1} and otherwise records its argv (one entry per line) and
# "<binary> <backend>" for the launcher to be checked against.
install_recording_binary() {
    cat > "$MOCK_INSTALL/bin/$1" << MOCKEOF
#!/bin/sh
if [ "\$1" = "--probe-egl" ]; then
    exit "\${MOCK_PROBE_RC:-1}"
fi
for arg in "\$@"; do
    printf '%s\n' "\$arg"
done > "$MOCK_INSTALL/helix_screen_args.txt"
echo "\$(basename "\$0") \${HELIX_DISPLAY_BACKEND-<unset>}" > "$MOCK_INSTALL/helix_screen_backend.txt"
exit 0
MOCKEOF
    chmod +x "$MOCK_INSTALL/bin/$1"
}

# Runs the real launcher once and prints "<binary> <backend>" as the app saw it.
launcher_backend() {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    rm -f "$MOCK_INSTALL/helix_screen_backend.txt"
    MOCK_INSTALL="$MOCK_INSTALL" sh "$MOCK_INSTALL/bin/helix-launcher.sh" >/dev/null 2>&1 || true
    cat "$MOCK_INSTALL/helix_screen_backend.txt"
}

# helix-screen that appends "<binary> <backend>" per run and crashes (SIGSEGV
# exit) on the backends named in $1.
install_crashing_binary() {
    cat > "$MOCK_INSTALL/bin/helix-screen" << MOCKEOF
#!/bin/sh
[ "\$1" = "--probe-egl" ] && exit 0
echo "\$(basename "\$0") \${HELIX_DISPLAY_BACKEND-<unset>}" >> "$MOCK_INSTALL/runs.txt"
case " $1 " in *" \${HELIX_DISPLAY_BACKEND:-} "*) exit 139 ;; esac
exit 0
MOCKEOF
    chmod +x "$MOCK_INSTALL/bin/helix-screen"
}

# Runs the real launcher with the VAR=VALUE in $1 (or none) and the flags after
# it, and prints the arguments helix-screen got, one per line.
launcher_args() {
    local setting="$1"
    shift
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    rm -f "$MOCK_INSTALL/helix_screen_args.txt"
    env -u HELIX_DEBUG -u HELIX_LOG_LEVEL -u HELIX_LOG_DEST -u HELIX_LOG_FILE ${setting:+"$setting"} \
        sh "$MOCK_INSTALL/bin/helix-launcher.sh" "$@" >/dev/null 2>&1 || true
    cat "$MOCK_INSTALL/helix_screen_args.txt"
}

run_launcher_once() {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    MOCK_INSTALL="$MOCK_INSTALL" sh "$MOCK_INSTALL/bin/helix-launcher.sh" >/dev/null 2>&1 || true
}

@test "e2e: a DRM crash that steps down to fbdev unbinds fbcon" {
    export HELIX_DISPLAY_BACKEND=drm
    install_crashing_binary drm

    run_launcher_once
    [ "$(cat "$MOCK_INSTALL/runs.txt")" = "helix-screen drm
helix-screen fbdev" ]
    [ "$(cat "$HELIX_VTCONSOLE_DIR/vtcon1/bind")" = "0" ]
}

@test "e2e: the forced backend, or the probe's answer on a DRM card, is what the app gets" {
    local forced card probe backend fbcon
    while read -r forced card probe backend fbcon; do
        unset HELIX_DISPLAY_BACKEND
        [ "$forced" = - ] || export HELIX_DISPLAY_BACKEND="$forced"
        rm -f "$HELIX_DRI_DIR/card0"
        [ "$card" = - ] || with_dri_card
        export MOCK_PROBE_RC="$probe"
        echo 1 > "$HELIX_VTCONSOLE_DIR/vtcon1/bind"
        run launcher_backend
        [ "$output" = "helix-screen $backend" ] || fail "$forced $card probe=$probe: $output"
        [ "$fbcon" = - ] || [ "$(cat "$HELIX_VTCONSOLE_DIR/vtcon1/bind")" = "$fbcon" ] ||
            fail "$forced: fbcon bind, want $fbcon"
    done <<'EOF'
egl - 1 egl -
drm - 1 drm 1
fbdev - 1 fbdev 0
- card 1 drm -
- card 3 fbdev -
- card 0 egl -
- card 2 <unset> -
- - 0 <unset> -
EOF
}

@test "e2e: helix-screen-egl and helix-screen-fbdev left by an older release are never run" {
    install_recording_binary helix-screen-egl
    install_recording_binary helix-screen-fbdev
    with_dri_card
    export MOCK_PROBE_RC=0
    run launcher_backend
    [ "$output" = "helix-screen egl" ]

    export HELIX_DISPLAY_BACKEND=egl
    run launcher_backend
    [ "$output" = "helix-screen egl" ]

    export HELIX_DISPLAY_BACKEND=fbdev
    run launcher_backend
    [ "$output" = "helix-screen fbdev" ]
}

# PATH as the test has it, minus `timeout`, the way BusyBox builds without the
# applet leave it.
path_without_timeout() {
    local d="$BATS_TEST_TMPDIR/no-timeout"
    mkdir -p "$d"
    # First match wins, as on PATH; the duplicates ln refuses are later dirs.
    ln -s /usr/local/bin/* /usr/bin/* /bin/* "$d"/ 2>/dev/null || true
    rm -f "$d/timeout"
    echo "$BATS_TEST_TMPDIR/bin:$d"
}

# Runs the real launcher under PATH $1 with shell $2 (default /bin/sh), at most
# 30 s, and prints the milliseconds it took.
run_launcher_timed() {
    local t0 t1
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    rm -f "$MOCK_INSTALL/helix_screen_backend.txt"
    t0=$(date +%s%3N)
    MOCK_INSTALL="$MOCK_INSTALL" PATH="$1" /usr/bin/timeout 30 ${2:-/bin/sh} "$MOCK_INSTALL/bin/helix-launcher.sh" >"$BATS_TEST_TMPDIR/launcher.log" 2>&1 || true
    t1=$(date +%s%3N)
    echo $((t1 - t0))
}

# The probe answers with MOCK_PROBE_RC, or hangs when MOCK_PROBE_HANG=1.
install_probe_binary() {
    cat > "$MOCK_INSTALL/bin/helix-screen" << MOCKEOF
#!/bin/sh
if [ "\$1" = "--probe-egl" ]; then
    [ "\${MOCK_PROBE_HANG:-0}" = 1 ] && exec sleep 300
    exit "\${MOCK_PROBE_RC:-1}"
fi
echo "\$(basename "\$0") \${HELIX_DISPLAY_BACKEND-<unset>}" > "$MOCK_INSTALL/helix_screen_backend.txt"
exit 0
MOCKEOF
    chmod +x "$MOCK_INSTALL/bin/helix-screen"
}

@test "e2e: without timeout, a probe that never answers is stopped at its deadline" {
    with_dri_card
    install_probe_binary
    export MOCK_PROBE_HANG=1 HELIX_EGL_PROBE_SECS=2
    local p ms
    p=$(path_without_timeout)
    [ ! -e "${p##*:}/timeout" ]

    ms=$(run_launcher_timed "$p")
    run cat "$MOCK_INSTALL/helix_screen_backend.txt"
    [ "$output" = "helix-screen drm" ]
    # The deadline fired, and nothing waited out the probe's 300 s hang. The
    # bound is far above the 2 s deadline: a loaded runner adds seconds.
    grep -q "EGL probe did not answer" "$BATS_TEST_TMPDIR/launcher.log"
    [ "$ms" -lt 60000 ]
}

@test "e2e: without timeout, a probe that answers at once is not held to the deadline" {
    with_dri_card
    install_probe_binary
    export MOCK_PROBE_RC=0 HELIX_EGL_PROBE_SECS=20
    local p ms
    p=$(path_without_timeout)

    ms=$(run_launcher_timed "$p")
    run cat "$MOCK_INSTALL/helix_screen_backend.txt"
    [ "$output" = "helix-screen egl" ]
    # The deadline never fired, and the launcher did not wait it out.
    if grep -q "EGL probe did not answer" "$BATS_TEST_TMPDIR/launcher.log" || [ "$ms" -ge 15000 ]; then
        echo "launcher took ${ms}ms; its log:"
        cat "$BATS_TEST_TMPDIR/launcher.log"
        return 1
    fi
}

# Runs the launcher's own probe_egl_with_deadline under shell $1 against the
# probe binary, and prints "<rc> <milliseconds>". BusyBox builds with a
# `timeout` applet would take the timeout branch in the whole launcher, so the
# deadline function is driven directly.
run_deadline_fn() {
    sed -n '/^probe_egl_with_deadline() {/,/^}/p' "$LAUNCHER" > "$BATS_TEST_TMPDIR/deadline_fn.sh"
    cat > "$BATS_TEST_TMPDIR/deadline_run.sh" << RUNEOF
log() { :; }
. "$BATS_TEST_TMPDIR/deadline_fn.sh"
probe_egl_with_deadline "$MOCK_INSTALL/bin/helix-screen"
echo "\$_pe_rc"
RUNEOF
    local t0 t1 rc
    t0=$(date +%s%3N)
    rc=$(/usr/bin/timeout 30 $1 "$BATS_TEST_TMPDIR/deadline_run.sh")
    t1=$(date +%s%3N)
    echo "$rc $((t1 - t0))"
}

@test "e2e: under BusyBox ash the probe deadline returns at once for a quick probe and at the deadline for a hung one" {
    command -v busybox >/dev/null || skip "no busybox on this host"
    install_probe_binary
    local rc ms

    # Bounds leave room for a loaded runner: the quick probe stays well under
    # its 20 s deadline, the hung one reaches its 2 s deadline and stops.
    export MOCK_PROBE_RC=0 HELIX_EGL_PROBE_SECS=20
    read -r rc ms < <(run_deadline_fn "busybox sh")
    echo "probe deadline: rc=$rc ms=$ms, clock $(date +%T.%3N)"
    [ "$rc" = 0 ]
    [ "$ms" -lt 10000 ]

    export MOCK_PROBE_HANG=1 HELIX_EGL_PROBE_SECS=2
    read -r rc ms < <(run_deadline_fn "busybox sh")
    echo "probe deadline: rc=$rc ms=$ms, clock $(date +%T.%3N)"
    [ "$rc" = 137 ]
    [ "$ms" -ge 2000 ]
    [ "$ms" -lt 10000 ]
}

@test "e2e: with timeout on PATH, the probe runs under timeout" {
    with_dri_card
    export MOCK_PROBE_RC=0
    mock_command_script "timeout" "echo \"\$*\" >> \"$MOCK_INSTALL/timeout_calls.txt\"; shift; exec \"\$@\""

    run launcher_backend
    [ "$output" = "helix-screen egl" ]
    run cat "$MOCK_INSTALL/timeout_calls.txt"
    [ "$output" = "10 $MOCK_INSTALL/bin/helix-screen --probe-egl" ]
}

@test "e2e: a crash on the EGL rung retries helix-screen with drm, not fbdev" {
    install_crashing_binary "egl"
    with_dri_card
    run_launcher_once

    run cat "$MOCK_INSTALL/runs.txt"
    [ "$output" = "$(printf 'helix-screen egl\nhelix-screen drm')" ]
}

# Each row: environment, env file, launcher flag -> the logging arguments the app gets.
@test "e2e: debug and log-level settings reach helix-screen as its arguments" {
    local env file flag want
    while IFS='|' read -r env file flag want; do
        rm -f "$MOCK_INSTALL/config/helixscreen.env"
        [ -z "$file" ] || printf '%b\n' "$file" > "$MOCK_INSTALL/config/helixscreen.env"
        run launcher_args "$env" $flag
        [ "$(echo "$output" | grep -E '^(-v+|--log-level)' | tr '\n' ' ')" = "$want" ] ||
            fail "env=[$env] file=[$file] flag=[$flag]: $output"
    done <<'EOF'
HELIX_DEBUG=1|||-vv 
|HELIX_DEBUG=1||-vv 
|||
||--debug|-vv 
|HELIX_LOG_LEVEL=trace||--log-level=trace 
|HELIX_LOG_LEVEL=warn\nHELIX_DEBUG=1||--log-level=warn 
EOF
}

# platform_pre_start exports HELIX_LOG_DEST / HELIX_LOG_FILE on most platforms,
# so the launcher resolves them after sourcing platform/hooks.sh (#1249).
@test "e2e: a platform hook's log settings reach helix-screen, under operator and CLI" {
    local hook env flag want
    mkdir -p "$MOCK_INSTALL/platform"
    while IFS=';' read -r hook env flag want; do
        rm -f "$MOCK_INSTALL/platform/hooks.sh"
        [ -z "$hook" ] || printf 'platform_pre_start() {\n export HELIX_LOG_DEST=file\n %s\n}\n' "$hook" \
            > "$MOCK_INSTALL/platform/hooks.sh"
        run launcher_args "$env" $flag
        [ "$(echo "$output" | grep -E '^--log-(dest|file)' | tr '\n' ' ')" = "$want" ] ||
            fail "hook=[$hook] env=[$env] flag=[$flag]: $output"
    done <<'EOF'
export HELIX_LOG_FILE=/tmp/x.log;;;--log-dest=file --log-file=/tmp/x.log 
[ -n "${HELIX_LOG_FILE:-}" ] || export HELIX_LOG_FILE=/tmp/hook.log;HELIX_LOG_FILE=/tmp/operator.log;;--log-dest=file --log-file=/tmp/operator.log 
export HELIX_LOG_FILE=/tmp/x.log;;--log-dest=console;--log-dest=console --log-file=/tmp/x.log 
;;;
EOF
}

@test "splash PID routing end-to-end with mock watchdog" {
    printf '#!/bin/sh\nfor arg in "$@"; do echo "$arg"; done > "$MOCK_INSTALL/watchdog_args.txt"\n' \
        > "$MOCK_INSTALL/bin/helix-watchdog"
    chmod +x "$MOCK_INSTALL/bin/helix-watchdog"
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"

    HELIX_SPLASH_PID=1476 HELIX_NO_SPLASH=0 sh "$MOCK_INSTALL/bin/helix-launcher.sh" 2>/dev/null || true

    # --splash-pid is one of the watchdog's own args, before the -- separator.
    sed '/^--$/,$d' "$MOCK_INSTALL/watchdog_args.txt" | grep -q '^--splash-pid=1476$'
}

# The launcher writes one status-file heartbeat before launching, so the boot
# splash stays up until helix-screen signals it.
@test "e2e: launcher seeds the splash heartbeat only when a splash is active" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    export HELIX_SPLASH_PID=4242 HELIX_SPLASH_STATUS_FILE="$BATS_TEST_TMPDIR/splash-status"
    unset HELIX_DEBUG HELIX_NO_SPLASH

    sh "$MOCK_INSTALL/bin/helix-launcher.sh" 2>/dev/null || true
    grep -q "HelixScreen" "$HELIX_SPLASH_STATUS_FILE"

    rm "$HELIX_SPLASH_STATUS_FILE"
    HELIX_NO_SPLASH=1 sh "$MOCK_INSTALL/bin/helix-launcher.sh" 2>/dev/null || true
    [ ! -f "$HELIX_SPLASH_STATUS_FILE" ]
}

@test "e2e: launcher stops display-sleep.service only while it is running" {
    cp "$LAUNCHER" "$MOCK_INSTALL/bin/helix-launcher.sh"
    local calls="$BATS_TEST_TMPDIR/systemctl-calls" active
    for active in 3 0; do
        rm -f "$calls"
        mock_command_script "systemctl" "echo \"\$*\" >> \"$calls\"
case \"\$1\" in is-active) exit $active ;; esac"
        sh "$MOCK_INSTALL/bin/helix-launcher.sh" 2>/dev/null || true
        grep -q '^is-active -q display-sleep.service$' "$calls"
        if [ "$active" = 0 ]; then
            grep -q '^stop display-sleep.service$' "$calls" || fail "running service not stopped"
        else
            refute_grep '^stop display-sleep' "$calls"
        fi
    done
}
